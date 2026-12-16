#include "early.h"
#include "early_net.h"
#include "elf_auxv.h"

#include <stddef.h>

#include "lib/string.h"
#include "hal/hal.h"
#include "lock/spinlock.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/vma.h>
#include <ascension/sched/elf.h>
#include "smp/smp.h"

#define EM_AARCH64 183
#define USER_IMAGE_MIN 0x10000UL
#define USER_IMAGE_END 0x04000000UL
#define USER_STACK_TOP 0x7fff0000UL
#define USER_STACK_BASE (USER_STACK_TOP - 16 * ARM_PAGE_SIZE)
#define USER_MAX_PAGES 768
#define USER_MMAP_BASE 0x50000000UL
#define USER_MMAP_END 0x60000000UL
#define USER_BRK_BASE 0x48000000UL
#define PAGE_NO_USER (1U << 16)

enum arm64_syscall {
    ARM64_NR_GETCWD = 17,
    ARM64_NR_DUP = 23,
    ARM64_NR_DUP3 = 24,
    ARM64_NR_FCNTL = 25,
    ARM64_NR_IOCTL = 29,
    ARM64_NR_RENAMEAT = 38,
    ARM64_NR_STATFS = 43,
    ARM64_NR_FTRUNCATE = 46,
    ARM64_NR_CHDIR = 49,
    ARM64_NR_OPENAT = 56,
    ARM64_NR_CLOSE = 57,
    ARM64_NR_PIPE2 = 59,
    ARM64_NR_GETDENTS64 = 61,
    ARM64_NR_LSEEK = 62,
    ARM64_NR_READ = 63,
    ARM64_NR_WRITE = 64,
    ARM64_NR_READV = 65,
    ARM64_NR_WRITEV = 66,
    ARM64_NR_PREAD64 = 67,
    ARM64_NR_NEWFSTATAT = 79,
    ARM64_NR_FSTAT = 80,
    ARM64_NR_EXIT = 93,
    ARM64_NR_EXIT_GROUP = 94,
    ARM64_NR_SET_TID_ADDRESS = 96,
    ARM64_NR_CLOCK_GETTIME = 113,
    ARM64_NR_CLOCK_GETRES = 114,
    ARM64_NR_SCHED_GETAFFINITY = 123,
    ARM64_NR_KILL = 129,
    ARM64_NR_RT_SIGACTION = 134,
    ARM64_NR_RT_SIGRETURN = 139,
    ARM64_NR_SETPGID = 154,
    ARM64_NR_GETPGID = 155,
    ARM64_NR_UNAME = 160,
    ARM64_NR_GETPID = 172,
    ARM64_NR_GETPPID = 173,
    ARM64_NR_GETUID = 174,
    ARM64_NR_GETEUID = 175,
    ARM64_NR_GETGID = 176,
    ARM64_NR_GETEGID = 177,
    ARM64_NR_GETCPU = 168,
    ARM64_NR_SOCKET = 198,
    ARM64_NR_CONNECT = 203,
    ARM64_NR_SENDTO = 206,
    ARM64_NR_RECVFROM = 207,
    ARM64_NR_BRK = 214,
    ARM64_NR_CLONE = 220,
    ARM64_NR_EXECVE = 221,
    ARM64_NR_MMAP = 222,
    ARM64_NR_MPROTECT = 226,
    ARM64_NR_WAIT4 = 260,
    ARM64_NR_RENAMEAT2 = 276,
};

enum linux_errno {
    LINUX_ENOENT = 2,
    LINUX_ENOEXEC = 8,
    LINUX_EBADF = 9,
    LINUX_ECHILD = 10,
    LINUX_EAGAIN = 11,
    LINUX_ENOMEM = 12,
    LINUX_EFAULT = 14,
    LINUX_EINVAL = 22,
    LINUX_ENOSYS = 38,
};

struct user_page {
    uint8_t *bytes;
    uintptr_t va;
    unsigned flags;
};

#define FILE_BASE 8
#define FILE_COUNT 8
#define FILE_TTY UINT32_MAX
#define FILE_NULL (UINT32_MAX - 1)
#define FILE_CONSOLE (UINT32_MAX - 2)
#define FILE_CLOSED (UINT32_MAX - 3)

struct user_file {
    struct arm_root_file file;
    uint64_t position;
    bool cloexec;
    unsigned access;
};

struct user_image {
    struct user_page pages[USER_MAX_PAGES];
    unsigned count;
    uint64_t root;
    unsigned pipe_fds;
    struct user_file files[FILE_COUNT];
    struct user_file stdio[3];
    char cwd[ARM_EXEC_PATH_MAX];
    struct vma_list vmas;
    uintptr_t entry, stack, clear_tid, mmap_next;
};

struct user_context {
    struct frame frame;
    uint64_t stack, tls;
    _Alignas(16) uint64_t fp[66]; // q0–q31, FPSR and FPCR.
};

static struct user_image init_image, fork_image, exec_image;
static struct user_image *active_images[MAX_CPUS];
#define current (active_images[cpu_get_current()->cpu_id])

static struct arm_kthread *child_worker;
static uintptr_t continuations[MAX_CPUS];
static uint32_t child_wait_code;
#define PIPE_BASE 4
#define PIPE_COUNT 2
#define PIPE_BYTES 64

static struct {
    uint8_t data[PIPE_BYTES];
    unsigned head, count;
} pipes[PIPE_COUNT];
static spinlock_t pipe_lock = SPINLOCK_INIT;

static spinlock_t user_net_lock = SPINLOCK_INIT;
static struct user_image *socket_owners[ARM_NET_SOCKET_COUNT];
static struct user_context parent, child;
static bool child_pending;
static unsigned child_pgid = 1, foreground_pgid = 1;
static bool child_stopped, child_stop_reported;
static struct user_image *stopped_image;

static uintptr_t wait_status;
static uintptr_t signal_frame_address;
static const void *exec_file;
static uint64_t exec_size;
static const void *interp_file;
static uint64_t interp_size;
static const void *dso_file;
static uint64_t dso_size;

void arm_user_set_interpreter(const void *file, uint64_t size) {
    interp_file = file;
    interp_size = size;
}

extern _Noreturn void arm_enter_user(uintptr_t entry, uintptr_t stack);
extern void arm_save_user_fp(uint64_t *registers);
extern void arm_restore_user_fp(const uint64_t *registers);
extern void arm_run_user_frame(const struct frame *frame, uintptr_t *continuation);
extern void arm_resume_kernel(void);

void arm_user_set_library(const void *file, uint64_t size) {
    dso_file = file;
    dso_size = size;
}

static uint8_t *allocate_user_page(struct user_image *image, uintptr_t va, unsigned flags) {
    if (image->count == USER_MAX_PAGES)
        return NULL;
    void *phys = pmm_alloc_page();
    if (!phys)
        return NULL;
    uint8_t *bytes = (uint8_t *)((uintptr_t)phys + pmm_get_hhdm_offset());
    memset(bytes, 0, ARM_PAGE_SIZE);
    image->pages[image->count++] = (struct user_page){bytes, va, flags};
    return bytes;
}

static void clear_image(struct user_image *image) {
    arm_space_destroy(image->root);
    image->root = 0;
    for (unsigned i = 0; i < image->count; ++i)
        pmm_free_page((void *)((uintptr_t)image->pages[i].bytes - pmm_get_hhdm_offset()));
    image->count = 0;
    memset(image->files, 0, sizeof(image->files));
    memset(image->stdio, 0, sizeof(image->stdio));
    image->clear_tid = 0;
    image->mmap_next = 0;
    vma_list_destroy(&image->vmas);
}

static void sync_image(const struct user_image *image) {
    // The ELF was populated through a kernel alias. Clean it to the point of
    // unification before invalidating instruction caches on this single CPU.
    uint64_t ctr;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    unsigned line = 4U << ((ctr >> 16) & 15);
    for (unsigned page = 0; page < image->count; ++page) {
        for (unsigned off = 0; off < ARM_PAGE_SIZE; off += line)
            asm volatile("dc cvau, %0" :: "r"(image->pages[page].bytes + off) : "memory");
    }
    asm volatile("dsb ish\nic ialluis\ndsb ish\nisb" ::: "memory");
}

static bool map_user_frame(const struct user_image *image, const struct user_page *page) {
    unsigned access = page->flags & PAGE_NO_USER ? 0 : ARM_PAGE_USER;
    return arm_space_map(image->root, page->va,
                         (uintptr_t)page->bytes - pmm_get_hhdm_offset(),
                         (page->flags & ~PAGE_NO_USER) | access);
}

static bool map_image(struct user_image *image) {
    if (image->root)
        return true;
    image->root = arm_space_create();
    if (!image->root)
        return false;
    sync_image(image);
    for (unsigned i = 0; i < image->count; ++i)
        if (!map_user_frame(image, &image->pages[i]))
            return false;
    return true;
}

static bool switch_image(struct user_image *image) {
    if (!map_image(image))
        return false;
    arm_space_activate(image->root);
    current = image;
    return true;
}

static uint8_t *user_byte(uintptr_t va, unsigned prot) {
    const struct vma *area = vma_find(&current->vmas, va);
    if (!area || (area->prot & prot) != prot)
        return NULL;
    uintptr_t base = va & ~(ARM_PAGE_SIZE - 1UL);
    for (unsigned i = 0; i < current->count; ++i) {
        const struct user_page *p = &current->pages[i];
        if (p->va == base && !(p->flags & PAGE_NO_USER) &&
            (!(prot & PROT_WRITE) || (p->flags & ARM_PAGE_WRITE)))
            return p->bytes + (va - base);
    }
    return NULL;
}

static bool copy_from_user(void *destination, uintptr_t source, size_t size) {
    uint8_t *out = destination;
    if (size && source > UINTPTR_MAX - (size - 1))
        return false;
    for (size_t i = 0; i < size; ++i) {
        const uint8_t *byte = user_byte(source + i, PROT_READ);
        if (!byte)
            return false;
        out[i] = *byte;
    }
    return true;
}

static bool copy_path(char path[ARM_EXEC_PATH_MAX], uintptr_t va) {
    for (unsigned i = 0; i < ARM_EXEC_PATH_MAX; ++i) {
        if (va > UINTPTR_MAX - i || !copy_from_user(path + i, va + i, 1))
            return false;
        if (!path[i])
            return true;
    }
    return false;
}

static int resolve_user_path(char path[ARM_EXEC_PATH_MAX], uintptr_t pointer) {
    char input[ARM_EXEC_PATH_MAX];
    if (!copy_path(input, pointer))
        return -LINUX_EFAULT;
    if (!input[0])
        return -LINUX_ENOENT;

    unsigned length = 1;
    path[0] = '/';
    path[1] = 0;
    if (input[0] != '/') {
        while (current->cwd[length])
            ++length;
        memcpy(path, current->cwd, length + 1);
    }
    struct arm_root_disk_stats root;
    bool mounted = arm_root_disk_stats(&root);
    for (const char *part = input; *part;) {
        if (*part == '/') {
            ++part;
            continue;
        }
        unsigned span = 0;
        while (part[span] && part[span] != '/')
            ++span;
        if (span == 2 && part[0] == '.' && part[1] == '.') {
            while (length > 1 && path[length - 1] != '/')
                --length;
            if (length > 1)
                --length;
        } else if (span != 1 || part[0] != '.') {
            if (length + (length > 1) + span >= ARM_EXEC_PATH_MAX)
                return -36; // ENAMETOOLONG
            if (length > 1)
                path[length++] = '/';
            memcpy(path + length, part, span);
            length += span;
        }
        path[length] = 0;
        part += span;
        if (mounted && *part == '/' && length > 1 && strcmp(path, "/proc") && strcmp(path, "/dev")) {
            struct arm_root_file directory;
            if (!arm_root_lookup(path, &directory))
                return -LINUX_ENOENT;
            if ((directory.mode & 0xf000) != 0x4000)
                return -20; // ENOTDIR
        }
    }
    return 0;
}

static struct user_file *get_file(uint64_t fd) {
    struct user_file *file;
    if (fd < 3)
        file = &current->stdio[fd];
    else if (fd >= FILE_BASE && fd < FILE_BASE + FILE_COUNT)
        file = &current->files[fd - FILE_BASE];
    else
        return NULL;
    return file->file.inode ? file : NULL;
}

static bool user_writable(uintptr_t destination, size_t size) {
    if (size && destination > UINTPTR_MAX - (size - 1))
        return false;
    for (size_t i = 0; i < size; ++i)
        if (!user_byte(destination + i, PROT_WRITE))
            return false;
    return true;
}

static void save_context(struct user_context *context, const struct frame *frame) {
    context->frame = *frame;
    asm volatile("mrs %0, sp_el0\nmrs %1, tpidr_el0" : "=r"(context->stack), "=r"(context->tls));
    arm_save_user_fp(context->fp);
}

static void restore_context(const struct user_context *context, struct frame *frame) {
    *frame = context->frame;
    asm volatile("msr sp_el0, %0\nmsr tpidr_el0, %1" ::
                 "r"(context->stack), "r"(context->tls) : "memory");
    arm_restore_user_fp(context->fp);
}

static bool pipe_fd(uint64_t fd) {
    return fd >= PIPE_BASE && fd < PIPE_BASE + PIPE_COUNT * 2;
}

static unsigned used_pipe_fds(void) {
    return init_image.pipe_fds | fork_image.pipe_fds | exec_image.pipe_fds;
}

static void close_all_pipes(struct user_image *image) {
    spinlock_acquire(&pipe_lock);
    image->pipe_fds = 0;
    spinlock_release(&pipe_lock);
}

static int64_t pipe_transfer(uint64_t fd, uintptr_t address, uint64_t length, bool write) {
    if (!pipe_fd(fd) || ((fd - PIPE_BASE) % 2 != write))
        return -LINUX_EBADF;
    unsigned bit = fd - PIPE_BASE, index = bit / 2;
    if (length > PIPE_BYTES)
        length = PIPE_BYTES;
    if (!length)
        return 0;
    uint8_t data[PIPE_BYTES];
    if (write ? !copy_from_user(data, address, length) : !user_writable(address, length))
        return -LINUX_EFAULT;

    uint64_t start = hal_cpu_cycle_count(), hz;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    for (;;) {
        spinlock_acquire(&pipe_lock);
        unsigned refs = used_pipe_fds();
        if (!(current->pipe_fds & (1U << bit))) {
            spinlock_release(&pipe_lock);
            return -LINUX_EBADF;
        }
        unsigned count = write ? PIPE_BYTES - pipes[index].count : pipes[index].count;
        if (!(refs & (1U << (bit ^ 1))) && (write || !count)) {
            spinlock_release(&pipe_lock);
            return write ? -32 : 0; // EPIPE or EOF.
        }
        if (count) {
            if (count > length)
                count = length;
            for (unsigned i = 0; i < count; ++i) {
                if (write) {
                    unsigned tail = (pipes[index].head + pipes[index].count) % PIPE_BYTES;
                    pipes[index].data[tail] = data[i];
                    ++pipes[index].count;
                } else {
                    data[i] = pipes[index].data[pipes[index].head];
                    pipes[index].head = (pipes[index].head + 1) % PIPE_BYTES;
                    --pipes[index].count;
                }
            }
            spinlock_release(&pipe_lock);
            if (!write)
                for (unsigned i = 0; i < count; ++i)
                    *user_byte(address + i, PROT_WRITE) = data[i];
            return count;
        }
        spinlock_release(&pipe_lock);
        if (hal_cpu_cycle_count() - start >= hz)
            return -LINUX_EAGAIN;
        hal_cpu_relax();
    }
}

static bool bash_console;
enum {
    TTY_ICRNL = 0000400,
    TTY_ICANON = 0000002,
    TTY_ECHO = 0000010,
    TTY_ISIG = 0000001,
};
static struct {
    uint32_t input, output, control, local;
    uint8_t line, cc[19];
} serial_termios = {
    .input = TTY_ICRNL, .output = 0000005, .control = 0000277,
    .local = TTY_ICANON | TTY_ECHO | TTY_ISIG,
    .cc = { [0] = 3, [2] = 127, [4] = 4, [6] = 1, [10] = 26 },
};

static bool same_tty_control_chars(const uint8_t *cc) {
    for (unsigned i = 0; i < sizeof(serial_termios.cc); ++i)
        if (cc[i] != serial_termios.cc[i])
            return false;
    return true;
}

enum { CONSOLE_EOF = -4096, CONSOLE_INTERRUPT = -4097, CONSOLE_STOP = -4098 };

static int console_read_byte(void) {
    static char line[512];
    static unsigned position, length;
    if (!bash_console)
        return arm_console_getc();

    uint32_t local = __atomic_load_n(&serial_termios.local, __ATOMIC_RELAXED);
    uint32_t input = __atomic_load_n(&serial_termios.input, __ATOMIC_RELAXED);
    if (!(local & TTY_ICANON) && position == length) {
        char ch = arm_console_getc();
        if (ch == '\r' && (input & TTY_ICRNL))
            ch = '\n';
        if (local & TTY_ECHO)
            arm_console_putc(ch);
        return ch;
    }

    if (position == length) {
        position = 0;
        length = 0;
        for (;;) {
            char ch = arm_console_getc();
            if (ch == '\r' && (input & TTY_ICRNL))
                ch = '\n';
            if ((local & TTY_ISIG) && (ch == 3 || ch == 26)) {
                length = 0;
                if (local & TTY_ECHO)
                    arm_log(ch == 3 ? "^C\n" : "^Z\n");
                return ch == 3 ? CONSOLE_INTERRUPT : CONSOLE_STOP;
            }
            if (ch == 4) {
                if (!length)
                    return CONSOLE_EOF;
                break;
            }
            if (ch == '\n') {
                if (local & TTY_ECHO)
                    arm_console_putc(ch);
                line[length++] = '\n';
                break;
            }
            if (ch == '\b' || ch == 127) {
                if (length) {
                    --length;
                    if (local & TTY_ECHO)
                        arm_log("\b \b");
                }
            } else if ((unsigned char)ch >= ' ' && length < sizeof(line) - 1) {
                line[length++] = ch;
                if (local & TTY_ECHO)
                    arm_console_putc(ch);
            }
        }
    }
    return line[position++];
}

static int64_t read_user(uint64_t fd, uintptr_t address, uint64_t length) {
    if (pipe_fd(fd))
        return pipe_transfer(fd, address, length, false);
    struct user_file *file = get_file(fd);
    if (file && file->file.inode == FILE_CLOSED)
        return -LINUX_EBADF;
    if (file && file->file.inode == FILE_CONSOLE) {
        fd = file->position;
        file = NULL;
    }
    if (file && file->access == 1)
        return -LINUX_EBADF;
    if (file && file->file.inode == FILE_NULL)
        return 0;
    if (fd != 0 && (!file || file->file.inode != FILE_TTY))
        return -LINUX_EBADF;
    if (!length)
        return 0;
    uint8_t *byte = user_byte(address, PROT_WRITE);
    if (!byte)
        return -LINUX_EFAULT;
    int input = console_read_byte();
    if (input < 0)
        return input == CONSOLE_EOF ? 0 : input;
    *byte = input;
    return 1;
}

static int64_t write_user(uint64_t fd, uintptr_t address, uint64_t length) {
    if (pipe_fd(fd))
        return pipe_transfer(fd, address, length, true);
    struct user_file *file = get_file(fd);
    if (file && file->file.inode == FILE_CLOSED)
        return -LINUX_EBADF;
    if (file && file->file.inode == FILE_CONSOLE) {
        fd = file->position;
        file = NULL;
    }
    if (file && !file->access)
        return -LINUX_EBADF;
    if (file && file->file.inode == FILE_NULL)
        return length <= INT64_MAX ? (int64_t)length : -LINUX_EINVAL;
    if (file && file->file.inode != FILE_TTY) {
        unsigned limit = ARM_PAGE_SIZE - file->position % ARM_PAGE_SIZE;
        unsigned count = length < limit ? length : limit;
        uint8_t data[ARM_PAGE_SIZE];
        if (!copy_from_user(data, address, count))
            return -LINUX_EFAULT;
        uint64_t end = file->position + count;
        if (count && end > file->file.size) {
            int resized = arm_root_resize(&file->file, end);
            if (resized)
                return resized;
        }
        int result = arm_root_overwrite(&file->file, file->position, data, count);
        if (result > 0)
            file->position += result;
        return result;
    }
    if (fd != 1 && fd != 2 && (!file || file->file.inode != FILE_TTY))
        return -LINUX_EBADF;
    if (length > ARM_PAGE_SIZE)
        return -LINUX_EINVAL;
    if (!length)
        return 0;
    if (address > UINTPTR_MAX - (length - 1))
        return -LINUX_EFAULT;

    uint64_t first_size = ARM_PAGE_SIZE - (address & (ARM_PAGE_SIZE - 1));
    if (first_size > length)
        first_size = length;
    const uint8_t *first = user_byte(address, PROT_READ);
    const uint8_t *second = length > first_size ? user_byte(address + first_size, PROT_READ) : 0;
    if (!first || (length > first_size && !second))
        return -LINUX_EFAULT;

    for (uint64_t i = 0; i < first_size; ++i)
        arm_console_putc(first[i]);
    for (uint64_t i = 0; i < length - first_size; ++i)
        arm_console_putc(second[i]);
    return length;
}

static bool valid_header(const Elf64_Ehdr *elf, uint64_t size) {
    return size >= sizeof(*elf) && elf->e_ident[0] == 0x7f &&
           elf->e_ident[1] == 'E' && elf->e_ident[2] == 'L' && elf->e_ident[3] == 'F' &&
           elf->e_ident[4] == 2 && elf->e_ident[5] == 1 && elf->e_ident[6] == 1 &&
           (elf->e_type == ET_EXEC || elf->e_type == ET_DYN) && elf->e_machine == EM_AARCH64 && elf->e_version == 1 &&
           elf->e_ehsize == sizeof(*elf) && elf->e_phentsize == sizeof(Elf64_Phdr) &&
           elf->e_phnum && elf->e_phoff <= size &&
           elf->e_phnum <= (size - elf->e_phoff) / sizeof(Elf64_Phdr);
}

static bool load_segment(struct user_image *image, const uint8_t *file, uint64_t size,
                         const Elf64_Phdr *ph) {
    if (!ph->p_memsz || ph->p_filesz > ph->p_memsz || ph->p_offset > size ||
        ph->p_filesz > size - ph->p_offset ||
        ph->p_vaddr % ARM_PAGE_SIZE != ph->p_offset % ARM_PAGE_SIZE ||
        ph->p_vaddr < USER_IMAGE_MIN || ph->p_vaddr >= USER_IMAGE_END ||
        ph->p_memsz > USER_IMAGE_END - ph->p_vaddr ||
        !(ph->p_flags & PF_R) || (ph->p_flags & (PF_W | PF_X)) == (PF_W | PF_X))
        return false;
    unsigned prot = PROT_READ;
    if (ph->p_flags & PF_X)
        prot |= PROT_EXEC;
    if (ph->p_flags & PF_W)
        prot |= PROT_WRITE;
    uint64_t head = ph->p_vaddr % ARM_PAGE_SIZE;
    uintptr_t start = ph->p_vaddr - head;
    uint64_t span = (head + ph->p_memsz + ARM_PAGE_SIZE - 1) & ~(ARM_PAGE_SIZE - 1UL);
    if (vma_add(&image->vmas, start, start + span, prot,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, NULL, 0))
        return false;

    unsigned flags = 0;
    if (ph->p_flags & PF_X)
        flags |= ARM_PAGE_EXECUTE;
    if (ph->p_flags & PF_W)
        flags |= ARM_PAGE_WRITE;
    for (uint64_t offset = 0; offset < span; offset += ARM_PAGE_SIZE) {
        uint8_t *page = allocate_user_page(image, start + offset, flags);
        if (!page)
            return false;
        uint64_t first = offset < head ? head - offset : 0;
        for (uint64_t i = first; i < ARM_PAGE_SIZE && offset + i - head < ph->p_filesz; ++i)
            page[i] = file[ph->p_offset + offset + i - head];
    }
    return true;
}

enum elf_interpreter { ELF_INTERP_NONE, ELF_INTERP_AVORY, ELF_INTERP_MUSL };

struct loaded_elf {
    uintptr_t phdr, entry;
    unsigned phnum;
    enum elf_interpreter interpreter;
};

static bool load_elf(struct user_image *image, const void *file, uint64_t size,
                     uintptr_t bias, bool allow_interpreter, struct loaded_elf *out) {
    static const char avory[] = "/lib/ld-avory-aarch64.so";
    static const char musl[] = "/lib/ld-musl-aarch64.so.1";
    const Elf64_Ehdr *elf = file;
    if (!elf || !valid_header(elf, size) ||
        (elf->e_type == ET_DYN) != (bias != 0) || elf->e_entry >= USER_IMAGE_END - bias)
        return false;
    const Elf64_Phdr *headers = (const Elf64_Phdr *)((const uint8_t *)file + elf->e_phoff);
    uint64_t headers_size = elf->e_phnum * sizeof(*headers);
    out->phnum = elf->e_phnum;
    out->entry = elf->e_entry + bias;
    bool executable_entry = false;
    for (unsigned i = 0; i < elf->e_phnum; ++i) {
        const Elf64_Phdr *ph = &headers[i];
        if (ph->p_type == PT_INTERP) {
            if (!allow_interpreter || out->interpreter || ph->p_offset > size ||
                ph->p_filesz > size - ph->p_offset)
                return false;
            const char *path = (const char *)file + ph->p_offset;
            if (ph->p_filesz == sizeof(avory) && !strncmp(path, avory, sizeof(avory)))
                out->interpreter = ELF_INTERP_AVORY;
            else if (ph->p_filesz == sizeof(musl) && !strncmp(path, musl, sizeof(musl)))
                out->interpreter = ELF_INTERP_MUSL;
            else
                return false;
        }
        if (ph->p_type != PT_LOAD)
            continue;
        if (ph->p_vaddr >= USER_IMAGE_END - bias)
            return false;
        Elf64_Phdr relocated = *ph;
        relocated.p_vaddr += bias;
        if (!load_segment(image, file, size, &relocated))
            return false;
        if ((ph->p_flags & PF_X) && elf->e_entry >= ph->p_vaddr &&
            elf->e_entry - ph->p_vaddr < ph->p_filesz)
            executable_entry = true;
        if (elf->e_phoff >= ph->p_offset && headers_size <= ph->p_filesz &&
            elf->e_phoff - ph->p_offset <= ph->p_filesz - headers_size)
            out->phdr = relocated.p_vaddr + (elf->e_phoff - ph->p_offset);
    }
    return executable_entry && !(out->entry % 4) && out->phdr;
}

static bool load_user_image(struct user_image *image, const void *file, uint64_t size,
                            const char *name, bool bash) {
    const Elf64_Ehdr *header = file;
    if (!header || !valid_header(header, size))
        return false;
    uintptr_t bias = header->e_type == ET_DYN ? 0x400000 : 0;
    struct loaded_elf executable = {0};
    if (!load_elf(image, file, size, bias, true, &executable))
        return false;
    uintptr_t interpreter_base = 0, library_base = 0;
    struct loaded_elf library = {0};
    image->entry = executable.entry;
    image->mmap_next = USER_MMAP_BASE;
    if (bias && !executable.interpreter)
        return false;
    if (executable.interpreter) {
        struct loaded_elf interpreter = {0};
        interpreter_base = 0x2000000;
        if (!load_elf(image, interp_file, interp_size, interpreter_base, false, &interpreter))
            return false;
        image->entry = interpreter.entry;
        if (dso_file && executable.interpreter == ELF_INTERP_AVORY) {
            library_base = 0x3000000;
            if (!load_elf(image, dso_file, dso_size, library_base, false, &library))
                return false;
        }
    }

    if (vma_add(&image->vmas, USER_STACK_BASE, USER_STACK_TOP,
                PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK,
                -1, 0, NULL, 0))
        return false;
    for (uintptr_t va = USER_STACK_BASE; va < USER_STACK_TOP - ARM_PAGE_SIZE;
         va += ARM_PAGE_SIZE)
        if (!allocate_user_page(image, va, ARM_PAGE_WRITE))
            return false;
    uint8_t *stack_page = allocate_user_page(image, USER_STACK_TOP - ARM_PAGE_SIZE, ARM_PAGE_WRITE);
    if (!stack_page)
        return false;
    uint64_t name_va = USER_STACK_TOP - ARM_EXEC_PATH_MAX;
    for (unsigned i = 0; i + 1 < ARM_EXEC_PATH_MAX && name[i]; ++i)
        stack_page[ARM_PAGE_SIZE - ARM_EXEC_PATH_MAX + i] = name[i];

    static const char options[] = "--noediting\0-i";
    static const char environment[] = "PS1=root@AvoryOS:\\w# \0PATH=/bin\0TERM=vt100\0HOME=/root";
    uintptr_t strings = name_va - (bash ? sizeof(options) + sizeof(environment) : 0);
    uintptr_t env = strings + sizeof(options);
    if (bash) {
        memcpy(stack_page + strings - (USER_STACK_TOP - ARM_PAGE_SIZE), options, sizeof(options));
        memcpy(stack_page + env - (USER_STACK_TOP - ARM_PAGE_SIZE), environment, sizeof(environment));
    }
    uint64_t initial_stack[] = {
        3, name_va, strings, strings + sizeof("--noediting"), 0,
        env, env + sizeof("PS1=root@AvoryOS:\\w# "),
        env + sizeof("PS1=root@AvoryOS:\\w# \0PATH=/bin"),
        env + sizeof("PS1=root@AvoryOS:\\w# \0PATH=/bin\0TERM=vt100"), 0,
        AT_PHDR, executable.phdr, AT_PHENT, sizeof(Elf64_Phdr), AT_PHNUM, executable.phnum,
        AT_PAGESZ, ARM_PAGE_SIZE, AT_ENTRY, executable.entry, AT_EXECFN, name_va,
        AT_BASE, interpreter_base,
        AT_AVORY_DSO_BASE, library_base, AT_AVORY_DSO_PHDR, library.phdr,
        AT_AVORY_DSO_PHNUM, library.phnum,
        AT_NULL, 0,
    };
    unsigned skip = 0;
    if (!bash) {
        skip = 6;
        initial_stack[skip] = 1;
        initial_stack[skip + 1] = name_va;
        initial_stack[skip + 2] = 0;
    }
    uintptr_t sp = (strings - (sizeof(initial_stack) - skip * sizeof(uint64_t))) & ~15UL;
    uint8_t *initial_bytes = stack_page + (sp - (USER_STACK_TOP - ARM_PAGE_SIZE));
    const uint8_t *stack_image = (const uint8_t *)(initial_stack + skip);
    for (unsigned i = 0; i < sizeof(initial_stack) - skip * sizeof(uint64_t); ++i)
        initial_bytes[i] = stack_image[i];

    image->stack = sp;
    return true;
}

static void enable_user_fp(void) {
    uint64_t control;
    asm volatile("mrs %0, cpacr_el1" : "=r"(control));
    asm volatile("msr cpacr_el1, %0\nisb" :: "r"(control | (3UL << 20)) : "memory");
}

static void run_child(void *unused) {
    (void)unused;
    unsigned cpu = cpu_get_current()->cpu_id;
    hal_irq_state_t state = hal_irq_save();
    arm_space_activate(fork_image.root);
    current = &fork_image;
    enable_user_fp();
    asm volatile("msr sp_el0, %0\nmsr tpidr_el0, %1" ::
                 "r"(child.stack), "r"(child.tls) : "memory");
    arm_restore_user_fp(child.fp);
    arm_run_user_frame(&child.frame, &continuations[cpu]);
    continuations[cpu] = 0;
    hal_irq_restore(state);
}

static int64_t fork_user(const struct frame *frame) {
    if (child_pending || signal_frame_address || current != &init_image)
        return -LINUX_EAGAIN;
    vma_list_init(&fork_image.vmas);
    for (unsigned i = 0; i < current->count; ++i) {
        const struct user_page *p = &current->pages[i];
        const struct vma *v = vma_find(&current->vmas, p->va);
        if (!v || (!vma_find(&fork_image.vmas, p->va) &&
            vma_add(&fork_image.vmas, v->start, v->end, v->prot, v->flags,
                    -1, 0, NULL, 0))) {
            clear_image(&fork_image);
            return -LINUX_ENOMEM;
        }
        uint8_t *copy = allocate_user_page(&fork_image, p->va, p->flags);
        if (!copy) {
            clear_image(&fork_image);
            return -LINUX_ENOMEM;
        }
        memcpy(copy, p->bytes, ARM_PAGE_SIZE);
    }
    fork_image.mmap_next = current->mmap_next;
    memcpy(fork_image.files, current->files, sizeof(fork_image.files));
    memcpy(fork_image.stdio, current->stdio, sizeof(fork_image.stdio));
    memcpy(fork_image.cwd, current->cwd, sizeof(fork_image.cwd));
    spinlock_acquire(&pipe_lock);
    fork_image.pipe_fds = current->pipe_fds;
    spinlock_release(&pipe_lock);
    __atomic_store_n(&child_stopped, false, __ATOMIC_RELAXED);
    child_stop_reported = false;
    stopped_image = NULL;
    __atomic_store_n(&child_pgid, 1, __ATOMIC_RELAXED);
    save_context(&child, frame);
    child.frame.x[0] = 0;
    if (arm_smp_cpu_count() > 1) {
        if (!map_image(&fork_image)) {
            close_all_pipes(&fork_image);
            clear_image(&fork_image);
            return -LINUX_ENOMEM;
        }
        unsigned cpu = cpu_get_current()->cpu_id == 2 ? 3 : 2;
        child_worker = arm_kthread_create_on(arm_smp_cpu(cpu), run_child, NULL);
        if (!child_worker) {
            close_all_pipes(&fork_image);
            clear_image(&fork_image);
            return -LINUX_ENOMEM;
        }
    }
    child_pending = true;
    return 2;
}

static void reset_registers(struct frame *frame, uintptr_t entry, uintptr_t stack) {
    memset(frame, 0, sizeof(*frame));
    frame->pc = entry;
    frame->pstate = 0x3c0;
    asm volatile("msr sp_el0, %0\nmsr tpidr_el0, xzr" :: "r"(stack) : "memory");
    static const uint64_t zero_fp[66];
    arm_restore_user_fp(zero_fp);
}

// Copy the argument vectors while the caller's address space is still active.
static int64_t build_exec_stack(struct user_image *image, uintptr_t argv, uintptr_t envp) {
    // load_user_image allocates the top stack page last.
    uint8_t *page = image->pages[image->count - 1].bytes;
    const uintptr_t base = USER_STACK_TOP - ARM_PAGE_SIZE;
    uint64_t entries[120];
    unsigned count = 1;
    uintptr_t strings = image->stack;
    for (unsigned vector = 0; vector < 2; ++vector) {
        uintptr_t list = vector ? envp : argv;
        for (unsigned n = 0; list; ++n) {
            uint64_t address;
            if (count >= sizeof(entries) / sizeof(entries[0]) - 2)
                return -7; // E2BIG
            if (list > UINTPTR_MAX - n * sizeof(address) ||
                !copy_from_user(&address, list + n * sizeof(address), sizeof(address)))
                return -LINUX_EFAULT;
            if (!address)
                break;
            unsigned length = 0;
            char str[512];
            do {
                if (length == sizeof(str))
                    return -7;
                if (address > UINTPTR_MAX - length ||
                    !copy_from_user(&str[length], address + length, 1))
                    return -LINUX_EFAULT;
            } while (str[length++]);
            if (strings - base < length)
                return -7;
            strings -= length;
            memcpy(page + strings - base, str, length);
            entries[count++] = strings;
        }
        if (!vector)
            entries[0] = count - 1;
        entries[count++] = 0;
    }
    const uint64_t *aux = (const uint64_t *)(page + image->stack - base) + 4;
    unsigned aux_words = 2;
    while (aux[aux_words - 2] != AT_NULL)
        aux_words += 2;
    size_t header_size = count * sizeof(entries[0]), aux_size = aux_words * sizeof(aux[0]);
    if (strings - base < header_size + aux_size + 15)
        return -7;
    image->stack = (strings - header_size - aux_size) & ~15UL;
    memcpy(page + image->stack - base, entries, header_size);
    memcpy(page + image->stack - base + header_size, aux, aux_size);
    return 0;
}

static int64_t exec_user(struct frame *frame) {
    char path[ARM_EXEC_PATH_MAX];
    int path_status = resolve_user_path(path, frame->x[0]);
    if (path_status)
        return path_status;
    if (!*path)
        return -LINUX_ENOENT;
    if (current != &fork_image)
        return -LINUX_EINVAL;
    uint64_t size = 0;
    const void *file = arm_root_exec(path, &size);
    if (!file && !strcmp(path, "/bin/hello")) {
        file = exec_file;
        size = exec_size;
    }
    if (!file)
        return -LINUX_ENOENT;
    vma_list_init(&exec_image.vmas);
    if (!load_user_image(&exec_image, file, size, path, false)) {
        clear_image(&exec_image);
        return -LINUX_ENOEXEC;
    }
    int64_t stack_status = build_exec_stack(&exec_image, frame->x[1], frame->x[2]);
    if (stack_status) {
        clear_image(&exec_image);
        return stack_status;
    }
    if (!switch_image(&exec_image)) {
        clear_image(&exec_image);
        return -LINUX_ENOMEM;
    }
    spinlock_acquire(&user_net_lock);
    for (unsigned i = 0; i < ARM_NET_SOCKET_COUNT; ++i)
        if (socket_owners[i] == &fork_image)
            socket_owners[i] = &exec_image;
    spinlock_release(&user_net_lock);
    spinlock_acquire(&pipe_lock);
    exec_image.pipe_fds = fork_image.pipe_fds;
    fork_image.pipe_fds = 0;
    spinlock_release(&pipe_lock);
    for (unsigned i = 0; i < FILE_COUNT; ++i)
        if (!fork_image.files[i].cloexec)
            exec_image.files[i] = fork_image.files[i];
    memcpy(exec_image.stdio, fork_image.stdio, sizeof(exec_image.stdio));
    memcpy(exec_image.cwd, fork_image.cwd, sizeof(exec_image.cwd));
    clear_image(&fork_image);
    reset_registers(frame, exec_image.entry, exec_image.stack);
    return 0;
}

static _Noreturn void shutdown_user(uint64_t status) {
    if ((status & 0xff) == 0) {
        arm_log("AArch64 EL0 exit: PASS\n");
        arm_log("AvoryOS AArch64 boot: PASS\n");
    } else {
        arm_log("AArch64 EL0 init exited with status ");
        arm_hex(status & 0xff);
        arm_log("\n");
    }
    arm_power_off();
    for (;;) asm volatile("wfe");
}

static void exit_user(struct frame *frame, uint64_t status, bool signaled) {
    close_all_pipes(current);
    spinlock_acquire(&user_net_lock);
    for (unsigned i = 0; i < ARM_NET_SOCKET_COUNT; ++i) {
        if (socket_owners[i] == current) {
            arm_net_close(ARM_NET_FD_BASE + i);
            socket_owners[i] = NULL;
        }
    }
    spinlock_release(&user_net_lock);
    if (current->clear_tid && user_writable(current->clear_tid, sizeof(uint32_t))) {
        for (unsigned i = 0; i < sizeof(uint32_t); ++i)
            *user_byte(current->clear_tid + i, PROT_WRITE) = 0;
    }
    if (current == &init_image) {
        arm_space_activate(0);
        clear_image(current);
        if (child_pending && !child_worker)
            clear_image(&fork_image);
        shutdown_user(signaled ? 128 + status : status);
    }

    unsigned cpu = cpu_get_current()->cpu_id;
    if (continuations[cpu]) {
        arm_space_activate(0);
        clear_image(current);
        current = NULL;
        child_wait_code = signaled ? (status & 0x7f) : (status & 0xff) << 8;
        frame->pc = (uintptr_t)arm_resume_kernel;
        frame->pstate = 0x3c5; // EL1h with IRQs masked until the worker resumes.
        frame->x[0] = continuations[cpu];
        return;
    }

    struct user_image *exited = current;
    if (!switch_image(&init_image))
        shutdown_user(1);
    clear_image(exited);
    restore_context(&parent, frame);
    if (wait_status) {
        uint32_t code = signaled ? (status & 0x7f) : (status & 0xff) << 8;
        const uint8_t *bytes = (const uint8_t *)&code;
        for (unsigned i = 0; i < sizeof(code); ++i)
            *user_byte(wait_status + i, PROT_WRITE) = bytes[i];
    }
    frame->x[0] = 2;
    child_pending = false;
}

#define SIGUSR1 10
#define SA_SIGINFO 4
#define SA_RESTORER 0x04000000
#define FPSIMD_MAGIC 0x46508001
#define USER_PSTATE_MASK 0xf0000000UL

struct user_sigaction {
    uint64_t handler, flags, restorer, mask;
};

// Linux arm64 rt_sigframe: 128-byte siginfo, then the ucontext and
// the aligned sigcontext extension records.
struct user_signal_frame {
    int32_t info[32];
    uint64_t uc_flags, uc_link, altstack_sp;
    uint32_t altstack_flags, altstack_padding;
    uint64_t altstack_size, signal_mask;
    uint8_t signal_mask_padding[120];
    _Alignas(16) uint64_t fault_address;
    uint64_t x[31], sp, pc, pstate;
    _Alignas(16) uint8_t records[4096];
};

struct user_fp_record {
    uint32_t magic, size, fpsr, fpcr;
    uint64_t vectors[64];
};

_Static_assert(offsetof(struct user_signal_frame, records) == 592, "arm64 signal ABI");
_Static_assert(sizeof(struct user_fp_record) == 528, "arm64 SIMD signal ABI");

static struct user_sigaction signal_action;
static struct user_signal_frame signal_frame;
static _Alignas(16) uint64_t signal_fp[66];

static bool copy_to_user(uintptr_t destination, const void *source, size_t size) {
    if (!user_writable(destination, size))
        return false;
    const uint8_t *bytes = source;
    for (size_t i = 0; i < size; ++i)
        *user_byte(destination + i, PROT_WRITE) = bytes[i];
    return true;
}

static int64_t set_signal(uint64_t number, uintptr_t action, uintptr_t old, uint64_t mask_size) {
    if (current != &init_image || number != SIGUSR1 || mask_size != 8)
        return -LINUX_EINVAL;
    struct user_sigaction next;
    if (action) {
        if (!copy_from_user(&next, action, sizeof(next)))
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

static int64_t deliver_signal(struct frame *frame) {
    if (current != &init_image || frame->x[0] != 1 || frame->x[1] != SIGUSR1 ||
        !signal_action.handler || signal_frame_address)
        return -LINUX_EINVAL;
    uint64_t sp;
    asm volatile("mrs %0, sp_el0" : "=r"(sp));
    if (sp < sizeof(signal_frame))
        return -LINUX_EFAULT;
    uintptr_t address = (sp - sizeof(signal_frame)) & ~15UL;
    memset(&signal_frame, 0, sizeof(signal_frame));
    signal_frame.info[0] = SIGUSR1;
    signal_frame.info[4] = 1; // SI_USER sender PID.
    // uc_stack.ss_flags = SS_DISABLE. This profile has no alternate stack.
    signal_frame.altstack_flags = 2;
    memcpy(signal_frame.x, frame->x, sizeof(frame->x));
    signal_frame.x[0] = 0; // kill succeeded before the handler ran.
    signal_frame.sp = sp;
    signal_frame.pc = frame->pc;
    signal_frame.pstate = frame->pstate & USER_PSTATE_MASK;
    arm_save_user_fp(signal_fp);
    struct user_fp_record fp = { .magic = FPSIMD_MAGIC, .size = sizeof(fp),
                                 .fpsr = signal_fp[64], .fpcr = signal_fp[65] };
    memcpy(fp.vectors, signal_fp, sizeof(fp.vectors));
    memcpy(signal_frame.records, &fp, sizeof(fp));
    if (!copy_to_user(address, &signal_frame, sizeof(signal_frame)))
        return -LINUX_EFAULT;

    signal_frame_address = address;
    asm volatile("msr sp_el0, %0" :: "r"(address) : "memory");
    frame->x[0] = SIGUSR1;
    frame->x[1] = address;
    frame->x[2] = address + sizeof(signal_frame.info);
    frame->x[30] = signal_action.restorer;
    frame->pc = signal_action.handler;
    return 0;
}

static bool return_from_signal(struct frame *frame) {
    uint64_t sp;
    asm volatile("mrs %0, sp_el0" : "=r"(sp));
    if (current != &init_image || !signal_frame_address || sp != signal_frame_address ||
        !copy_from_user(&signal_frame, sp, sizeof(signal_frame)) ||
        (signal_frame.pc & 3) || (signal_frame.sp & 15) ||
        (signal_frame.pstate & ~USER_PSTATE_MASK) ||
        !user_byte(signal_frame.pc, PROT_EXEC) ||
        !signal_frame.sp || !user_byte(signal_frame.sp - 1, PROT_WRITE))
        return false;
    struct user_fp_record fp;
    memcpy(&fp, signal_frame.records, sizeof(fp));
    uint64_t terminator;
    memcpy(&terminator, signal_frame.records + sizeof(fp), sizeof(terminator));
    if (fp.magic != FPSIMD_MAGIC || fp.size != sizeof(fp) || terminator)
        return false;

    memcpy(frame->x, signal_frame.x, sizeof(frame->x));
    frame->pc = signal_frame.pc;
    frame->pstate = signal_frame.pstate | 0x3c0;
    asm volatile("msr sp_el0, %0" :: "r"(signal_frame.sp) : "memory");
    memcpy(signal_fp, fp.vectors, sizeof(fp.vectors));
    signal_fp[64] = fp.fpsr;
    signal_fp[65] = fp.fpcr;
    arm_restore_user_fp(signal_fp);
    signal_frame_address = 0;
    return true;
}

struct frame *arm_user_fault(struct frame *frame) {
    exit_user(frame, 11, true); // SIGSEGV
    return frame;
}

static int64_t protect_user(uintptr_t start, uint64_t size, uint64_t prot) {
    if (start % ARM_PAGE_SIZE || size > UINTPTR_MAX - start ||
        (prot != PROT_NONE && prot != PROT_READ && prot != (PROT_READ | PROT_WRITE)))
        return -LINUX_EINVAL;
    if (!size)
        return 0;
    uint64_t count = (size - 1) / ARM_PAGE_SIZE + 1;
    if (count > current->count)
        return -LINUX_ENOMEM;
    struct user_page *pages[USER_MAX_PAGES];
    for (unsigned slot = 0; slot < count; ++slot) {
        uintptr_t va = start + slot * ARM_PAGE_SIZE;
        unsigned i = 0;
        while (i < current->count && current->pages[i].va != va)
            ++i;
        if (i == current->count || (current->pages[i].flags & ARM_PAGE_EXECUTE))
            return -LINUX_ENOMEM;
        const struct vma *area = vma_find(&current->vmas, va);
        if (!area || (area->prot & prot) != prot)
            return -LINUX_EINVAL;
        pages[slot] = &current->pages[i];
    }
    for (unsigned slot = 0; slot < count; ++slot) {
        struct user_page *page = pages[slot];
        unsigned old_flags = page->flags;
        if (!arm_space_unmap(current->root, page->va))
            return -LINUX_ENOMEM;
        page->flags = (old_flags & ~(ARM_PAGE_WRITE | PAGE_NO_USER)) |
                      ((prot & PROT_WRITE) ? ARM_PAGE_WRITE : 0) |
                      (prot == PROT_NONE ? PAGE_NO_USER : 0);
        if (!map_user_frame(current, page)) {
            page->flags = old_flags;
            map_user_frame(current, page);
            return -LINUX_ENOMEM;
        }
    }
    return 0;
}

static struct user_page *find_user_page(uintptr_t va) {
    for (unsigned i = 0; i < current->count; ++i)
        if (current->pages[i].va == va)
            return &current->pages[i];
    return NULL;
}

static bool allocate_mapping(struct user_page *page, uintptr_t va, unsigned flags,
                             const struct user_file *file, uint64_t offset) {
    void *phys = pmm_alloc_page();
    if (!phys)
        return false;
    uint8_t *data = (uint8_t *)((uintptr_t)phys + pmm_get_hhdm_offset());
    memset(data, 0, ARM_PAGE_SIZE);
    if (file && arm_root_read(&file->file, offset, data, ARM_PAGE_SIZE) < 0) {
        pmm_free_page(phys);
        return false;
    }
    *page = (struct user_page){data, va, flags};
    return true;
}

static void free_user_page(const struct user_page *page) {
    pmm_free_page((void *)((uintptr_t)page->bytes - pmm_get_hhdm_offset()));
}

static int64_t mmap_user(const struct frame *frame) {
    uint64_t size = frame->x[1], prot = frame->x[2], flags = frame->x[3];
    uint64_t file_offset = frame->x[5];
    bool fixed = flags & MAP_FIXED, anonymous = flags & MAP_ANONYMOUS;
    const unsigned allowed = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_STACK | 0x4000;
    const struct user_file *file = anonymous ? NULL : get_file(frame->x[4]);
    if (!size || (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) ||
        ((prot & PROT_WRITE) && (prot & PROT_EXEC)) ||
        (prot && !(prot & PROT_READ)) || (flags & ~allowed) || !(flags & MAP_PRIVATE) ||
        (anonymous ? ((int32_t)frame->x[4] != -1 || file_offset || (prot & PROT_EXEC)) :
                     (!file || file->access == 1 || (file->file.mode & 0xf000) != 0x8000 ||
                      file_offset % ARM_PAGE_SIZE || file_offset > UINT64_MAX - size)))
        return -LINUX_EINVAL;
    uint64_t count = (size - 1) / ARM_PAGE_SIZE + 1;
    uintptr_t start = fixed ? frame->x[0] : current->mmap_next;
    if (start % ARM_PAGE_SIZE || start < USER_MMAP_BASE || start >= USER_MMAP_END ||
        count > (USER_MMAP_END - start) / ARM_PAGE_SIZE ||
        count > USER_MAX_PAGES || (!fixed && count > USER_MAX_PAGES - current->count))
        return -LINUX_ENOMEM;
    uintptr_t end = start + count * ARM_PAGE_SIZE;
    if (fixed) {
        const struct vma *region = vma_find(&current->vmas, start);
        if (!region || end > region->end)
            return -LINUX_EINVAL;
        for (uintptr_t va = start; va < end; va += ARM_PAGE_SIZE)
            if (!find_user_page(va))
                return -LINUX_ENOMEM;
    }

    unsigned access = (prot & PROT_WRITE ? ARM_PAGE_WRITE : 0) |
                      (prot & PROT_EXEC ? ARM_PAGE_EXECUTE : 0) |
                      (prot == PROT_NONE ? PAGE_NO_USER : 0);
    struct user_page pending[USER_MAX_PAGES];
    unsigned prepared = 0;
    for (; prepared < count; ++prepared) {
        uint64_t delta = (uint64_t)prepared * ARM_PAGE_SIZE;
        if (!allocate_mapping(&pending[prepared], start + delta, access, file, file_offset + delta))
            goto fail;
    }

    if (fixed) {
        for (unsigned i = 0; i < prepared; ++i) {
            struct user_page *page = find_user_page(pending[i].va);
            struct user_page previous = *page;
            if (!arm_space_unmap(current->root, page->va))
                goto fail;
            if (!map_user_frame(current, &pending[i])) {
                map_user_frame(current, &previous);
                goto fail;
            }
            *page = pending[i];
            free_user_page(&previous);
            // The page is now owned by the address space.
            pending[i].bytes = NULL;
        }
    } else {
        unsigned mapped = 0;
        for (; mapped < prepared; ++mapped)
            if (!map_user_frame(current, &pending[mapped]))
                break;
        if (mapped != prepared || vma_add(&current->vmas, start, end,
            PROT_READ | PROT_WRITE | (anonymous ? 0 : PROT_EXEC),
            flags, -1, 0, NULL, 0)) {
            while (mapped)
                arm_space_unmap(current->root, pending[--mapped].va);
            goto fail;
        }
        memcpy(current->pages + current->count, pending, prepared * sizeof(*pending));
        current->count += prepared;
        current->mmap_next = end;
    }
    if (prot & PROT_EXEC)
        sync_image(current);
    return start;

fail:
    while (prepared) {
        const struct user_page *page = &pending[--prepared];
        if (page->bytes)
            free_user_page(page);
    }
    return -LINUX_ENOMEM;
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
        pipes[i].head = pipes[i].count = 0;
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

static int64_t net_syscall(const struct frame *frame) {
    uint64_t nr = frame->x[8], fd = frame->x[0];
    if (nr == ARM64_NR_SOCKET) {
        int result = arm_net_socket(fd, frame->x[1], frame->x[2]);
        if (result >= 0)
            socket_owners[result - ARM_NET_FD_BASE] = current;
        return result;
    }
    if (fd < ARM_NET_FD_BASE || fd >= ARM_NET_FD_BASE + ARM_NET_SOCKET_COUNT ||
        socket_owners[fd - ARM_NET_FD_BASE] != current)
        return -LINUX_EBADF;
    if (nr == ARM64_NR_CLOSE) {
        socket_owners[fd - ARM_NET_FD_BASE] = NULL;
        return arm_net_close(fd);
    }
    if (nr == ARM64_NR_CONNECT) {
        uint8_t address[16];
        if (frame->x[2] < sizeof(address))
            return -LINUX_EINVAL;
        if (!copy_from_user(address, frame->x[1], sizeof(address)))
            return -LINUX_EFAULT;
        if (address[0] != 2 || address[1])
            return -LINUX_EINVAL;
        uint16_t port = (uint16_t)address[2] << 8 | address[3];
        uint32_t ip = (uint32_t)address[4] << 24 | (uint32_t)address[5] << 16 |
                      (uint32_t)address[6] << 8 | address[7];
        return arm_net_connect(fd, ip, port);
    }
    uint8_t transfer[512];
    uint64_t size = frame->x[2];
    if (size > sizeof(transfer) || frame->x[3] || frame->x[4] || frame->x[5])
        return -LINUX_EINVAL;
    if (nr == ARM64_NR_SENDTO) {
        if (!copy_from_user(transfer, frame->x[1], size))
            return -LINUX_EFAULT;
        return size ? arm_net_send(fd, transfer, size) : 0;
    }
    if (!user_writable(frame->x[1], size))
        return -LINUX_EFAULT;
    int result = arm_net_recv(fd, transfer, size);
    if (result > 0 && !copy_to_user(frame->x[1], transfer, result))
        return -LINUX_EFAULT;
    return result;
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
    struct user_file *fd = get_file(number);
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
    struct user_file *fd = get_file(frame->x[0]);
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
        struct user_file *fd = get_file(frame->x[0]);
        return fd ? file_stat(&fd->file, frame->x[2]) : -LINUX_EBADF;
    }
    int path_status = resolve_user_path(path, frame->x[1]);
    if (path_status)
        return path_status;
    struct arm_root_file file;
    return lookup_user_file(path, &file) ? file_stat(&file, frame->x[2]) : -LINUX_ENOENT;
}

static int64_t file_seek(const struct frame *frame) {
    struct user_file *fd = get_file(frame->x[0]);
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
    struct user_file *existing = get_file(source);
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
        while (file_fd(fd) && get_file(fd))
            ++fd;
        result = file_fd(fd) ? duplicate_fd(frame->x[0], fd, false) : -24;
        break;
    }
    case ARM64_NR_DUP3:
        result = frame->x[0] == frame->x[1] || (frame->x[2] & ~02000000ULL) ?
                 -LINUX_EINVAL : duplicate_fd(frame->x[0], frame->x[1], frame->x[2] != 0);
        break;
    case ARM64_NR_FCNTL: {
        struct user_file *file = get_file(frame->x[0]);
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
            while (file_fd(fd) && get_file(fd))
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
        struct user_file *file = get_file(frame->x[0]);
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
            if (!copy_from_user(&state, frame->x[2], sizeof(state)))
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
            if (!copy_from_user(&group, frame->x[2], sizeof(group)))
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
        struct user_file *file = get_file(frame->x[0]);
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
        struct user_file *file = get_file(frame->x[0]);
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
            struct user_file *file = get_file(frame->x[0]);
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
        struct user_file *file = get_file(frame->x[0]);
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
            if (!copy_from_user(&vector, frame->x[1] + i * sizeof(vector), sizeof(vector))) {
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
            save_context(&parent, frame);
            if (__atomic_load_n(&child_stopped, __ATOMIC_ACQUIRE)) {
                result = -LINUX_EAGAIN;
                break;
            }
            if (switch_image(stopped_image ? stopped_image : &fork_image)) {
                stopped_image = NULL;
                restore_context(&child, frame);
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
        } else if (continuations[cpu_get_current()->cpu_id]) {
            __atomic_store_n(&child_stopped, true, __ATOMIC_RELEASE);
            while (__atomic_load_n(&child_stopped, __ATOMIC_ACQUIRE))
                hal_cpu_relax();
            frame->pc -= 4;
            return frame;
        } else {
            stopped_image = current;
            save_context(&child, frame);
            child.frame.pc -= 4;
            if (!switch_image(&init_image))
                shutdown_user(1);
            restore_context(&parent, frame);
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
