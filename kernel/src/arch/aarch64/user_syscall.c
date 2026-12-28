#include "user_internal.h"
#define USER_BRK_BASE 0x48000000UL
#define SA_SIGINFO 4
#define SA_RESTORER 0x04000000

static bool same_tty_control_chars(const uint8_t *cc) {
    for (unsigned i = 0; i < sizeof(serial_termios.cc); ++i)
        if (cc[i] != serial_termios.cc[i])
            return false;
    return true;
}

static int64_t set_signal(uint64_t number, uintptr_t action, uintptr_t old, uint64_t mask_size) {
    if (current != &init_image || number != SIGUSR1 || mask_size != 8)
        return -LINUX_EINVAL;
    struct user_sigaction next;
    if (action) {
        if (!user_copy_from_user(&next, action, sizeof(next)))
            return -LINUX_EFAULT;
        if (next.flags != (SA_RESTORER | SA_SIGINFO) || next.mask ||
            (next.handler & 3) || (next.restorer & 3) ||
            !user_byte(next.handler, PROT_EXEC) || !user_byte(next.restorer, PROT_EXEC))
            return -LINUX_EINVAL;
    }
    if (old && !copy_to_user(old, &signal_action, sizeof(signal_action)))
        return -LINUX_EFAULT;
    if (action)
        signal_action = next;
    return 0;
}

static int64_t open_pipe(uintptr_t output, uint64_t flags) {
    if (flags)
        return -LINUX_EINVAL;
    if (!user_writable(output, 2 * sizeof(int)))
        return -LINUX_EFAULT;
    spinlock_acquire(&pipe_lock);
    unsigned refs = used_pipe_fds();
    for (unsigned i = 0; i < PIPE_COUNT; ++i) {
        unsigned mask = 3U << (2 * i);
        if (refs & mask)
            continue;
        user_pipes[i].head = user_pipes[i].count = 0;
        current->pipe_fds |= mask;
        spinlock_release(&pipe_lock);
        int fds[] = {PIPE_BASE + 2 * i, PIPE_BASE + 2 * i + 1};
        copy_to_user(output, fds, sizeof(fds));
        return 0;
    }
    spinlock_release(&pipe_lock);
    return -24; // EMFILE
}

static int64_t close_pipe(unsigned fd) {
    unsigned bit = 1U << (fd - PIPE_BASE);
    spinlock_acquire(&pipe_lock);
    bool open = current->pipe_fds & bit;
    current->pipe_fds &= ~bit;
    spinlock_release(&pipe_lock);
    return open ? 0 : -LINUX_EBADF;
}

static bool file_fd(uint64_t fd) {
    return fd >= FILE_BASE && fd < FILE_BASE + FILE_COUNT;
}

static bool lookup_user_file(const char *path, struct arm_root_file *file) {
    if (!strcmp(path, "/dev/tty") && bash_console) {
        *file = (struct arm_root_file){.inode = FILE_TTY, .mode = 0020666};
        return true;
    }
    if (!strcmp(path, "/dev/null")) {
        *file = (struct arm_root_file){.inode = FILE_NULL, .mode = 0020666};
        return true;
    }
    return arm_root_lookup(path, file);
}

static int64_t file_open(const struct frame *frame) {
    const uint64_t directory = 0040000;
    const uint64_t cloexec = 02000000;
    const uint64_t access = frame->x[2] & 3;
    const uint64_t create = 0100, exclusive = 0200, truncate = 01000;
    uint64_t flags = frame->x[2];
    const uint64_t allowed_flags = directory | cloexec | 0400000 | 0004000 | 3 |
                                   create | exclusive | truncate;
    if (access == 3 || (flags & ~allowed_flags) ||
        ((flags & truncate) && !access) || ((flags & create) && (flags & directory)))
        return -LINUX_EINVAL;
    char path[ARM_EXEC_PATH_MAX];
    int path_status = resolve_user_path(path, frame->x[1]);
    if (path_status)
        return path_status;
    struct arm_root_file file;
    unsigned slot = 0;
    while (slot < FILE_COUNT && current->files[slot].file.inode)
        ++slot;
    if (slot == FILE_COUNT)
        return -24;
    if (!lookup_user_file(path, &file)) {
        if (!(flags & create))
            return -LINUX_ENOENT;
        int created = arm_root_create(path, frame->x[3], &file);
        if (created)
            return created;
    } else if ((flags & (create | exclusive)) == (create | exclusive)) {
        return -17;
    }
    if (access && (file.mode & 0xf000) == 0x4000)
        return -21; // EISDIR
    if ((frame->x[2] & directory) && (file.mode & 0xf000) != 0x4000)
        return -20;
    if ((flags & truncate) && (file.mode & 0xf000) == 0x8000 && file.size) {
        int resized = arm_root_resize(&file, 0);
        if (resized)
            return resized;
    }
    current->files[slot] = (struct user_file){
        .file = file, .access = access, .cloexec = (flags & cloexec) != 0,
    };
    return FILE_BASE + slot;
}

static int64_t file_read(uint64_t number, uintptr_t buffer, uint64_t length,
                         bool positioned, uint64_t offset) {
    struct user_file *fd = user_get_file(number);
    if (!fd || fd->access == 1)
        return -LINUX_EBADF;
    if (fd->file.inode >= FILE_CLOSED)
        return positioned ? -29 : read_user(number, buffer, length);
    unsigned count = length > ARM_PAGE_SIZE ? ARM_PAGE_SIZE : length;
    if (!user_writable(buffer, count))
        return -LINUX_EFAULT;
    uint8_t data[ARM_PAGE_SIZE];
    int n = arm_root_read(&fd->file, positioned ? offset : fd->position, data, count);
    if (n > 0) {
        if (!copy_to_user(buffer, data, n))
            return -LINUX_EFAULT;
        if (!positioned)
            fd->position += n;
    }
    return n;
}

static int64_t file_readdir(const struct frame *frame) {
    struct user_file *fd = user_get_file(frame->x[0]);
    if (!fd)
        return -LINUX_EBADF;
    unsigned capacity = frame->x[2] > ARM_PAGE_SIZE ? ARM_PAGE_SIZE : frame->x[2];
    if (!user_writable(frame->x[1], capacity))
        return -LINUX_EFAULT;
    struct {
        uint64_t inode, offset;
        uint16_t length;
        uint8_t type;
        char name[256];
    } record;
    _Static_assert(offsetof(__typeof__(record), name) == 19, "linux_dirent64 layout");
    unsigned done = 0;
    while (done < capacity) {
        memset(&record, 0, sizeof(record));
        uint32_t inode;
        uint64_t next = fd->position;
        int name = arm_root_next(&fd->file, &next, &inode, &record.type, record.name);
        if (name <= 0)
            return done ? (int64_t)done : name;
        unsigned span = (19 + name + 1 + 7) & ~7;
        if (span > capacity - done)
            return done ? (int64_t)done : -LINUX_EINVAL;
        record.inode = inode;
        record.offset = next;
        record.length = span;
        if (!copy_to_user(frame->x[1] + done, &record, span))
            return -LINUX_EFAULT;
        fd->position = next;
        done += span;
    }
    return done;
}

static int64_t file_stat(const struct arm_root_file *file, uintptr_t output) {
    struct {
        uint64_t device, inode;
        uint32_t mode, nlink, uid, gid;
        uint64_t rdev, pad1, size;
        uint32_t block_size, pad2;
        uint64_t blocks, times[6];
        uint32_t unused[2];
    } stat;
    _Static_assert(sizeof(stat) == 128, "asm-generic stat layout");
    memset(&stat, 0, sizeof(stat));
    stat.device = 8UL << 8;
    stat.inode = file->inode;
    stat.mode = file->mode;
    stat.nlink = 1;
    stat.size = file->size;
    stat.block_size = ARM_PAGE_SIZE;
    stat.blocks = (file->size + 511) / 512;
    return copy_to_user(output, &stat, sizeof(stat)) ? 0 : -LINUX_EFAULT;
}

static int64_t file_stat_at(const struct frame *frame) {
    char path[ARM_EXEC_PATH_MAX];
    if (!copy_path(path, frame->x[1]))
        return -LINUX_EFAULT;
    if (!*path && (frame->x[3] & 0x1000)) { // AT_EMPTY_PATH
        struct user_file *fd = user_get_file(frame->x[0]);
        return fd ? file_stat(&fd->file, frame->x[2]) : -LINUX_EBADF;
    }
    int path_status = resolve_user_path(path, frame->x[1]);
    if (path_status)
        return path_status;
    struct arm_root_file file;
    return lookup_user_file(path, &file) ? file_stat(&file, frame->x[2]) : -LINUX_ENOENT;
}

static int64_t file_seek(const struct frame *frame) {
    struct user_file *fd = user_get_file(frame->x[0]);
    if (!fd)
        return -LINUX_EBADF;
    if (fd->file.inode == FILE_TTY)
        return -29; // ESPIPE
    if (fd->file.inode == FILE_NULL)
        return 0;
    uint64_t base;
    switch (frame->x[2]) {
    case 0: base = 0; break;
    case 1: base = fd->position; break;
    case 2: base = fd->file.size; break;
    default: return -LINUX_EINVAL;
    }
    int64_t next;
    if (base > INT64_MAX || __builtin_add_overflow((int64_t)base, (int64_t)frame->x[1], &next) ||
        next < 0)
        return -LINUX_EINVAL;
    fd->position = next;
    return next;
}

static int64_t duplicate_fd(uint64_t source, uint64_t destination, bool cloexec) {
    struct user_file *existing = user_get_file(source);
    if ((!existing && source > 2) || (existing && existing->file.inode == FILE_CLOSED))
        return -LINUX_EBADF;
    struct user_file copy = existing ? *existing : (struct user_file){
        .file.inode = FILE_CONSOLE, .position = source,
    };
    copy.cloexec = cloexec;
    if (destination < 3)
        current->stdio[destination] = copy;
    else if (file_fd(destination))
        current->files[destination - FILE_BASE] = copy;
    else
        return -LINUX_EBADF;
    return destination;
}

struct frame *arm_user_syscall(struct frame *frame) {
    int64_t result;
    switch (frame->x[8]) {
    case ARM64_NR_DUP: {
        uint64_t fd = FILE_BASE;
        while (file_fd(fd) && user_get_file(fd))
            ++fd;
        result = file_fd(fd) ? duplicate_fd(frame->x[0], fd, false) : -24;
        break;
    }
    case ARM64_NR_DUP3:
        result = frame->x[0] == frame->x[1] || (frame->x[2] & ~02000000ULL) ?
                 -LINUX_EINVAL : duplicate_fd(frame->x[0], frame->x[1], frame->x[2] != 0);
        break;
    case ARM64_NR_FCNTL: {
        struct user_file *file = user_get_file(frame->x[0]);
        uint64_t operation = frame->x[1];
        result = -LINUX_EBADF;
        if (!file && frame->x[0] > 2)
            break;
        if (operation == 1) // F_GETFD
            result = file && file->cloexec;
        else if (operation == 2) { // F_SETFD
            if (file)
                file->cloexec = frame->x[2] & 1;
            result = 0;
        } else if (operation == 0 || operation == 1030) { // F_DUPFD / F_DUPFD_CLOEXEC
            uint64_t fd = frame->x[2] < FILE_BASE ? FILE_BASE : frame->x[2];
            while (file_fd(fd) && user_get_file(fd))
                ++fd;
            result = file_fd(fd) ? duplicate_fd(frame->x[0], fd, operation == 1030) : -24;
        } else {
            result = -LINUX_EINVAL;
        }
        break;
    }
    case ARM64_NR_GETPID:
        result = current == &init_image ? 1 : 2;
        break;
    case ARM64_NR_GETPPID:
        result = current == &init_image ? 0 : 1;
        break;
    case ARM64_NR_GETPGID:
    case ARM64_NR_SETPGID: {
        unsigned self = current == &init_image ? 1 : 2;
        uint64_t pid = frame->x[0] ? frame->x[0] : self;
        if (pid != 1 && (pid != 2 || (self == 1 && !child_pending))) {
            result = -3; // ESRCH
            break;
        }
        if (frame->x[8] == ARM64_NR_GETPGID) {
            result = pid == 1 ? 1 : __atomic_load_n(&child_pgid, __ATOMIC_RELAXED);
            break;
        }
        uint64_t group = frame->x[1] ? frame->x[1] : pid;
        if ((pid == 1 && (self != 1 || group != 1)) || (group != 1 && group != 2)) {
            result = -1; // EPERM
            break;
        }
        if (pid == 2)
            __atomic_store_n(&child_pgid, group, __ATOMIC_RELAXED);
        result = 0;
        break;
    }
    case ARM64_NR_IOCTL: {
        static const uint16_t winsize[4] = {24, 80, 0, 0};
        struct user_file *file = user_get_file(frame->x[0]);
        if (!bash_console || (file ? (file->file.inode != FILE_TTY &&
                                      file->file.inode != FILE_CONSOLE) : frame->x[0] > 2))
            result = -25; // ENOTTY
        else if (frame->x[1] == 0x5401) { // TCGETS
            typeof(serial_termios) state = {
                .output = serial_termios.output, .control = serial_termios.control,
            };
            memcpy(state.cc, serial_termios.cc, sizeof(state.cc));
            state.input = __atomic_load_n(&serial_termios.input, __ATOMIC_RELAXED);
            state.local = __atomic_load_n(&serial_termios.local, __ATOMIC_RELAXED);
            result = copy_to_user(frame->x[2], &state, sizeof(state)) ? 0 : -LINUX_EFAULT;
        } else if (frame->x[1] == 0x5402 || frame->x[1] == 0x5403) { // TCSETS or TCSETSW
            typeof(serial_termios) state;
            if (!user_copy_from_user(&state, frame->x[2], sizeof(state)))
                result = -LINUX_EFAULT;
            else if ((state.input & ~TTY_ICRNL) || (state.local & ~(TTY_ICANON | TTY_ECHO | TTY_ISIG)) ||
                     state.output != serial_termios.output || state.control != serial_termios.control ||
                     state.line || !same_tty_control_chars(state.cc))
                result = -LINUX_EINVAL;
            else {
                __atomic_store_n(&serial_termios.input, state.input, __ATOMIC_RELAXED);
                __atomic_store_n(&serial_termios.local, state.local, __ATOMIC_RELAXED);
                result = 0;
            }
        }
        else if (frame->x[1] == 0x540f) { // TIOCGPGRP
            uint32_t group = __atomic_load_n(&foreground_pgid, __ATOMIC_RELAXED);
            result = copy_to_user(frame->x[2], &group, sizeof(group)) ? 0 : -LINUX_EFAULT;
        } else if (frame->x[1] == 0x5410) { // TIOCSPGRP
            uint32_t group;
            if (!user_copy_from_user(&group, frame->x[2], sizeof(group)))
                result = -LINUX_EFAULT;
            else if (group != 1 && (group != 2 || (current == &init_image && !child_pending) ||
                                     __atomic_load_n(&child_pgid, __ATOMIC_RELAXED) != 2))
                result = -1;
            else {
                __atomic_store_n(&foreground_pgid, group, __ATOMIC_RELAXED);
                result = 0;
            }
        }
        else if (frame->x[1] == 0x5413) // TIOCGWINSZ, default serial geometry
            result = copy_to_user(frame->x[2], winsize, sizeof(winsize)) ? 0 : -LINUX_EFAULT;
        else
            result = -25;
        break;
    }
    case ARM64_NR_RENAMEAT:
    case ARM64_NR_RENAMEAT2: {
        char source[ARM_EXEC_PATH_MAX], destination[ARM_EXEC_PATH_MAX];
        if ((frame->x[8] == ARM64_NR_RENAMEAT2 && frame->x[4]) ||
            (int32_t)frame->x[0] != -100 || (int32_t)frame->x[2] != -100)
            result = -LINUX_EINVAL;
        else if (!copy_path(source, frame->x[1]) || !copy_path(destination, frame->x[3]))
            result = -LINUX_EFAULT;
        else
            result = arm_root_rename(source, destination);
        break;
    }
    case ARM64_NR_FTRUNCATE: {
        struct user_file *file = user_get_file(frame->x[0]);
        result = file && file->access ? arm_root_resize(&file->file, frame->x[1]) :
                 -LINUX_EBADF;
        break;
    }
    case ARM64_NR_STATFS: {
        char path[ARM_EXEC_PATH_MAX];
        struct arm_root_file file;
        struct arm_root_disk_stats stats;
        if (!copy_path(path, frame->x[0])) {
            result = -LINUX_EFAULT;
            break;
        }
        if (!arm_root_lookup(path, &file) || !arm_root_disk_stats(&stats)) {
            result = -LINUX_ENOENT;
            break;
        }
        // Linux arm64 struct statfs uses 64-bit words around the 8-byte fsid.
        const uint64_t statfs[15] = {
            0xef53, stats.block_size, stats.blocks, stats.free_blocks,
            stats.available_blocks, stats.inodes, stats.free_inodes, 0,
            255, stats.block_size, 32, // ST_VALID
        };
        result = copy_to_user(frame->x[1], statfs, sizeof(statfs)) ? 0 : -LINUX_EFAULT;
        break;
    }
    case ARM64_NR_SCHED_GETAFFINITY: {
        uint64_t mask = (1ULL << arm_smp_cpu_count()) - 1;
        uint64_t pid = current == &init_image ? 1 : 2;
        if (frame->x[0] && frame->x[0] != pid)
            result = -3; // ESRCH
        else if (frame->x[1] < sizeof(mask) || frame->x[1] % sizeof(mask))
            result = -LINUX_EINVAL;
        else
            result = copy_to_user(frame->x[2], &mask, sizeof(mask)) ? sizeof(mask) : -LINUX_EFAULT;
        break;
    }
    case ARM64_NR_CLOCK_GETTIME:
    case ARM64_NR_CLOCK_GETRES: {
        uint64_t clock = frame->x[0];
        if (clock != 1 && clock != 4 && clock != 6 && clock != 7) {
            result = -LINUX_EINVAL;
            break;
        }
        uint64_t frequency;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
        uint64_t time[2] = {0, (1000000000ULL + frequency - 1) / frequency};
        if (frame->x[8] == ARM64_NR_CLOCK_GETTIME) {
            uint64_t ticks = hal_cpu_cycle_count();
            time[0] = ticks / frequency;
            time[1] = (ticks % frequency) * 1000000000ULL / frequency;
        } else if (!frame->x[1]) {
            result = 0;
            break;
        }
        result = copy_to_user(frame->x[1], time, sizeof(time)) ? 0 : -LINUX_EFAULT;
        break;
    }
    case ARM64_NR_CHDIR: {
        char path[ARM_EXEC_PATH_MAX];
        struct arm_root_file directory;
        result = resolve_user_path(path, frame->x[0]);
        if (result)
            break;
        if (!arm_root_lookup(path, &directory))
            result = -LINUX_ENOENT;
        else if ((directory.mode & 0xf000) != 0x4000)
            result = -20;
        else {
            memset(current->cwd, 0, sizeof(current->cwd));
            for (unsigned i = 0; path[i]; ++i)
                current->cwd[i] = path[i];
        }
        break;
    }
    case ARM64_NR_GETCWD: {
        unsigned length = 0;
        while (current->cwd[length])
            ++length;
        ++length;
        result = frame->x[1] < length ? -34 :
                 copy_to_user(frame->x[0], current->cwd, length) ? length : -LINUX_EFAULT;
        break;
    }
    case ARM64_NR_UNAME: {
        static const char identity[6][65] = {
            "AvoryOS", "AvoryOS", AVORY_BUILD_VERSION,
            AVORY_BUILD_NAME " " AVORY_BUILD_VERSION,
            "aarch64", "",
        };
        result = copy_to_user(frame->x[0], identity, sizeof(identity)) ? 0 : -LINUX_EFAULT;
        break;
    }
    case ARM64_NR_GETUID:
    case ARM64_NR_GETEUID:
    case ARM64_NR_GETGID:
    case ARM64_NR_GETEGID:
        result = 0; // The current profile runs every process as root.
        break;
    case ARM64_NR_GETCPU: {
        uint32_t cpu = cpu_get_current()->cpu_id, node = 0;
        result = (frame->x[0] && !copy_to_user(frame->x[0], &cpu, sizeof(cpu))) ||
                 (frame->x[1] && !copy_to_user(frame->x[1], &node, sizeof(node))) ?
                 -LINUX_EFAULT : 0;
        break;
    }
    case ARM64_NR_PIPE2:
        result = open_pipe(frame->x[0], frame->x[1]);
        break;
    case ARM64_NR_OPENAT:
        result = file_open(frame);
        break;
    case ARM64_NR_GETDENTS64:
        result = file_readdir(frame);
        break;
    case ARM64_NR_LSEEK:
        result = file_seek(frame);
        break;
    case ARM64_NR_PREAD64:
        result = file_read(frame->x[0], frame->x[1], frame->x[2], true, frame->x[3]);
        break;
    case ARM64_NR_NEWFSTATAT:
        result = file_stat_at(frame);
        break;
    case ARM64_NR_FSTAT: {
        struct user_file *file = user_get_file(frame->x[0]);
        result = file ? file_stat(&file->file, frame->x[1]) : -LINUX_EBADF;
        break;
    }
    case ARM64_NR_CLOSE:
        if (frame->x[0] < 3) {
            struct user_file *slot = &current->stdio[frame->x[0]];
            result = slot->file.inode == FILE_CLOSED ? -LINUX_EBADF : 0;
            *slot = (struct user_file){.file.inode = FILE_CLOSED};
            break;
        }
        if (file_fd(frame->x[0])) {
            struct user_file *file = user_get_file(frame->x[0]);
            if (file)
                file->file.inode = 0;
            result = file ? 0 : -LINUX_EBADF;
            break;
        }
        if (pipe_fd(frame->x[0])) {
            result = close_pipe(frame->x[0]);
            break;
        }
        // Fall through to the socket close path.
        __attribute__((fallthrough));
    case ARM64_NR_SOCKET:
    case ARM64_NR_CONNECT:
    case ARM64_NR_SENDTO:
    case ARM64_NR_RECVFROM:
        spinlock_acquire(&user_net_lock);
        result = net_syscall(frame);
        spinlock_release(&user_net_lock);
        break;
    case ARM64_NR_READ: {
        struct user_file *file = user_get_file(frame->x[0]);
        result = file && file->file.inode < FILE_CLOSED ? file_read(frame->x[0], frame->x[1], frame->x[2], false, 0) :
                 read_user(frame->x[0], frame->x[1], frame->x[2]);
        break;
    }
    case ARM64_NR_READV:
    case ARM64_NR_WRITEV: {
        bool reading = frame->x[8] == ARM64_NR_READV;
        struct { uint64_t base, length; } vector;
        result = 0;
        if (frame->x[2] > 1024) {
            result = -LINUX_EINVAL;
            break;
        }
        for (uint64_t i = 0; i < frame->x[2]; ++i) {
            if (!user_copy_from_user(&vector, frame->x[1] + i * sizeof(vector), sizeof(vector))) {
                if (!result)
                    result = -LINUX_EFAULT;
                break;
            }
            int64_t n;
            if (!reading)
                n = write_user(frame->x[0], vector.base, vector.length);
            else if (file_fd(frame->x[0]))
                n = file_read(frame->x[0], vector.base, vector.length, false, 0);
            else
                n = read_user(frame->x[0], vector.base, vector.length);
            if (n < 0) {
                if (!result)
                    result = n;
                break;
            }
            result += n;
            if ((uint64_t)n != vector.length)
                break;
        }
        break;
    }
    case ARM64_NR_WRITE:
        result = write_user(frame->x[0], frame->x[1], frame->x[2]);
        break;
    case ARM64_NR_KILL:
        if (bash_console && current == &init_image && child_pending &&
            (frame->x[0] == 2 || (int64_t)frame->x[0] == -2) && frame->x[1] == 18) {
            child_stop_reported = false;
            __atomic_store_n(&child_stopped, false, __ATOMIC_RELEASE);
            result = 0;
            break;
        }
        result = deliver_signal(frame);
        if (!result)
            return frame;
        break;
    case ARM64_NR_RT_SIGACTION:
        result = set_signal(frame->x[0], frame->x[1], frame->x[2], frame->x[3]);
        break;
    case ARM64_NR_RT_SIGRETURN:
        if (return_from_signal(frame))
            return frame;
        exit_user(frame, 11, true);
        return frame;
    case ARM64_NR_CLONE:
        result = (frame->x[0] != 17 || frame->x[1]) ? -LINUX_EINVAL : fork_user(frame);
        break;
    case ARM64_NR_EXECVE:
        result = exec_user(frame);
        break;
    case ARM64_NR_BRK:
        result = USER_BRK_BASE;
        break;
    case ARM64_NR_MMAP:
        result = mmap_user(frame);
        break;
    case ARM64_NR_MPROTECT:
        result = protect_user(frame->x[0], frame->x[1], frame->x[2]);
        break;
    case ARM64_NR_WAIT4:
        if (!child_pending || current != &init_image ||
            (frame->x[0] != 2 && frame->x[0] != UINT64_MAX)) {
            result = -LINUX_ECHILD;
        } else if ((frame->x[2] & ~11ULL) || frame->x[3]) {
            result = -LINUX_EINVAL;
        } else if ((frame->x[2] & 1) &&
                   (!((frame->x[2] & 2) && !child_stop_reported &&
                      __atomic_load_n(&child_stopped, __ATOMIC_ACQUIRE)) &&
                    (!child_worker || !arm_kthread_done(child_worker)))) {
            result = 0;
        } else if (frame->x[1] && !user_writable(frame->x[1], sizeof(uint32_t))) {
            result = -LINUX_EFAULT;
        } else if (child_worker) {
            while (!arm_kthread_done(child_worker)) {
                if ((frame->x[2] & 2) && !child_stop_reported &&
                    __atomic_load_n(&child_stopped, __ATOMIC_ACQUIRE)) {
                    uint32_t status = (20U << 8) | 0x7f;
                    if (frame->x[1])
                        copy_to_user(frame->x[1], &status, sizeof(status));
                    child_stop_reported = true;
                    frame->x[0] = 2;
                    return frame;
                }
                hal_cpu_relax();
            }
            arm_kthread_reap(child_worker);
            child_worker = NULL;
            child_pending = false;
            if (frame->x[1])
                copy_to_user(frame->x[1], &child_wait_code, sizeof(child_wait_code));
            if (!bash_console)
                arm_log("AArch64 child ran in a separate EL0 address space on another CPU: PASS\n");
            result = 2;
        } else {
            wait_status = frame->x[1];
            save_context(&user_parent, frame);
            if (__atomic_load_n(&child_stopped, __ATOMIC_ACQUIRE)) {
                result = -LINUX_EAGAIN;
                break;
            }
            if (switch_image(stopped_image ? stopped_image : &fork_image)) {
                stopped_image = NULL;
                restore_context(&user_child, frame);
                return frame;
            }
            result = -LINUX_ENOMEM;
        }
        break;
    case ARM64_NR_SET_TID_ADDRESS:
        // This profile has one thread per process and no futex waiters.
        current->clear_tid = frame->x[0];
        result = current == &init_image ? 1 : 2;
        break;
    case ARM64_NR_EXIT:
    case ARM64_NR_EXIT_GROUP:
        exit_user(frame, frame->x[0], false);
        return frame;
    default:
        result = -LINUX_ENOSYS;
        break;
    }
    if (result == CONSOLE_INTERRUPT || result == CONSOLE_STOP) {
        if (current == &init_image) {
            result = -4; // EINTR
        } else if (result == CONSOLE_INTERRUPT) {
            exit_user(frame, 2, true);
            return frame;
        } else if (user_continuations[cpu_get_current()->cpu_id]) {
            __atomic_store_n(&child_stopped, true, __ATOMIC_RELEASE);
            while (__atomic_load_n(&child_stopped, __ATOMIC_ACQUIRE))
                hal_cpu_relax();
            frame->pc -= 4;
            return frame;
        } else {
            stopped_image = current;
            save_context(&user_child, frame);
            user_child.frame.pc -= 4;
            if (!switch_image(&init_image))
                shutdown_user(1);
            restore_context(&user_parent, frame);
            uint32_t status = (20U << 8) | 0x7f;
            if (wait_status)
                copy_to_user(wait_status, &status, sizeof(status));
            child_stop_reported = true;
            __atomic_store_n(&child_stopped, true, __ATOMIC_RELEASE);
            frame->x[0] = 2;
            return frame;
        }
    }
    frame->x[0] = result;
    return frame;
}

static _Noreturn void run_init(void *unused) {
    (void)unused;
    arm_space_activate(init_image.root);
    current = &init_image;
    enable_user_fp();
    static const uint64_t zero_fp[66];
    arm_restore_user_fp(zero_fp);
    asm volatile("msr tpidr_el0, xzr" ::: "memory");
    arm_log("Starting AArch64 /init at EL0 on CPU ");
    arm_hex(cpu_get_current()->cpu_id);
    arm_log("\n");
    if (cpu_get_current()->cpu_id)
        arm_log("AArch64 EL0 on secondary CPU: PASS\n");
    arm_enter_user(init_image.entry, init_image.stack);
}

bool arm_user_boot(const void *file, uint64_t size, const void *program, uint64_t program_size, bool bash) {
    exec_file = program;
    exec_size = program_size;
    bash_console = bash;
    init_image.cwd[0] = '/';
    vma_list_init(&init_image.vmas);
    if (!load_user_image(&init_image, file, size, bash ? "/bin/bash" : "/init", bash) || !map_image(&init_image)) {
        clear_image(&init_image);
        return false;
    }
    if (arm_smp_cpu_count() == 1)
        run_init(NULL);
    struct cpu_info *remote = arm_smp_cpu(1);
    if (!arm_kthread_create_on(remote, run_init, NULL)) {
        clear_image(&init_image);
        return false;
    }
    // Keep the boot CPU available while /init starts on a secondary CPU.
    for (;;) asm volatile("wfe");
}
