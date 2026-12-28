#include "user_internal.h"

#define EM_AARCH64 183
#define USER_IMAGE_MIN 0x10000UL
#define USER_IMAGE_END 0x04000000UL
#define USER_STACK_BASE (USER_STACK_TOP - 16 * ARM_PAGE_SIZE)

struct user_image init_image, fork_image, exec_image;
struct user_image *active_images[MAX_CPUS];

struct arm_kthread *child_worker;
uintptr_t user_continuations[MAX_CPUS];
uint32_t child_wait_code;
struct pipes_def user_pipes[PIPE_COUNT];
spinlock_t pipe_lock = SPINLOCK_INIT;

spinlock_t user_net_lock = SPINLOCK_INIT;
struct user_context user_parent, user_child;
bool child_pending;
unsigned child_pgid = 1, foreground_pgid = 1;
bool child_stopped, child_stop_reported;
struct user_image *stopped_image;

uintptr_t wait_status;
const void *exec_file;
uint64_t exec_size;
static const void *interp_file;
static uint64_t interp_size;
static const void *dso_file;
static uint64_t dso_size;

void arm_user_set_interpreter(const void *file, uint64_t size) {
    interp_file = file;
    interp_size = size;
}

void arm_user_set_library(const void *file, uint64_t size) {
    dso_file = file;
    dso_size = size;
}

uint8_t *allocate_user_page(struct user_image *image, uintptr_t va, unsigned flags) {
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

void clear_image(struct user_image *image) {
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

void sync_image(const struct user_image *image) {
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

bool map_image(struct user_image *image) {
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

uint8_t *user_byte(uintptr_t va, unsigned prot) {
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

bool user_copy_from_user(void *destination, uintptr_t source, size_t size) {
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

bool copy_path(char path[ARM_EXEC_PATH_MAX], uintptr_t va) {
    for (unsigned i = 0; i < ARM_EXEC_PATH_MAX; ++i) {
        if (va > UINTPTR_MAX - i || !user_copy_from_user(path + i, va + i, 1))
            return false;
        if (!path[i])
            return true;
    }
    return false;
}

int resolve_user_path(char path[ARM_EXEC_PATH_MAX], uintptr_t pointer) {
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

struct user_file *user_get_file(uint64_t fd) {
    struct user_file *file;
    if (fd < 3)
        file = &current->stdio[fd];
    else if (fd >= FILE_BASE && fd < FILE_BASE + FILE_COUNT)
        file = &current->files[fd - FILE_BASE];
    else
        return NULL;
    return file->file.inode ? file : NULL;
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
    if (write ? !user_copy_from_user(data, address, length) : !user_writable(address, length))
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
        unsigned count = write ? PIPE_BYTES - user_pipes[index].count : user_pipes[index].count;
        if (!(refs & (1U << (bit ^ 1))) && (write || !count)) {
            spinlock_release(&pipe_lock);
            return write ? -32 : 0; // EPIPE or EOF.
        }
        if (count) {
            if (count > length)
                count = length;
            for (unsigned i = 0; i < count; ++i) {
                if (write) {
                    unsigned tail = (user_pipes[index].head + user_pipes[index].count) % PIPE_BYTES;
                    user_pipes[index].data[tail] = data[i];
                    ++user_pipes[index].count;
                } else {
                    data[i] = user_pipes[index].data[user_pipes[index].head];
                    user_pipes[index].head = (user_pipes[index].head + 1) % PIPE_BYTES;
                    --user_pipes[index].count;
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

bool bash_console;
struct serial_termios_def serial_termios = {
    .input = TTY_ICRNL, .output = 0000005, .control = 0000277,
    .local = TTY_ICANON | TTY_ECHO | TTY_ISIG,
    .cc = { [0] = 3, [2] = 127, [4] = 4, [6] = 1, [10] = 26 },
};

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

int64_t read_user(uint64_t fd, uintptr_t address, uint64_t length) {
    if (pipe_fd(fd))
        return pipe_transfer(fd, address, length, false);
    struct user_file *file = user_get_file(fd);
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

int64_t write_user(uint64_t fd, uintptr_t address, uint64_t length) {
    if (pipe_fd(fd))
        return pipe_transfer(fd, address, length, true);
    struct user_file *file = user_get_file(fd);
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
        if (!user_copy_from_user(data, address, count))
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

bool load_user_image(struct user_image *image, const void *file, uint64_t size,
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
