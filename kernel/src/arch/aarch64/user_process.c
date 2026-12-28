#include "user_internal.h"
#define USER_MMAP_END 0x60000000UL
static struct user_image *socket_owners[ARM_NET_SOCKET_COUNT];
static uintptr_t signal_frame_address;

static void close_all_pipes(struct user_image *image) {
    spinlock_acquire(&pipe_lock);
    image->pipe_fds = 0;
    spinlock_release(&pipe_lock);
}

static void run_child(void *unused) {
    (void)unused;
    unsigned cpu = cpu_get_current()->cpu_id;
    hal_irq_state_t state = hal_irq_save();
    arm_space_activate(fork_image.root);
    current = &fork_image;
    enable_user_fp();
    asm volatile("msr sp_el0, %0\nmsr tpidr_el0, %1" ::
                 "r"(user_child.stack), "r"(user_child.tls) : "memory");
    arm_restore_user_fp(user_child.fp);
    arm_run_user_frame(&user_child.frame, &user_continuations[cpu]);
    user_continuations[cpu] = 0;
    hal_irq_restore(state);
}

int64_t fork_user(const struct frame *frame) {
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
    save_context(&user_child, frame);
    user_child.frame.x[0] = 0;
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
                !user_copy_from_user(&address, list + n * sizeof(address), sizeof(address)))
                return -LINUX_EFAULT;
            if (!address)
                break;
            unsigned length = 0;
            char str[512];
            do {
                if (length == sizeof(str))
                    return -7;
                if (address > UINTPTR_MAX - length ||
                    !user_copy_from_user(&str[length], address + length, 1))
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

int64_t exec_user(struct frame *frame) {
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

_Noreturn void shutdown_user(uint64_t status) {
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

void exit_user(struct frame *frame, uint64_t status, bool signaled) {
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
    if (user_continuations[cpu]) {
        arm_space_activate(0);
        clear_image(current);
        current = NULL;
        child_wait_code = signaled ? (status & 0x7f) : (status & 0xff) << 8;
        frame->pc = (uintptr_t)arm_resume_kernel;
        frame->pstate = 0x3c5; // EL1h with IRQs masked until the worker resumes.
        frame->x[0] = user_continuations[cpu];
        return;
    }

    struct user_image *exited = current;
    if (!switch_image(&init_image))
        shutdown_user(1);
    clear_image(exited);
    restore_context(&user_parent, frame);
    if (wait_status) {
        uint32_t code = signaled ? (status & 0x7f) : (status & 0xff) << 8;
        const uint8_t *bytes = (const uint8_t *)&code;
        for (unsigned i = 0; i < sizeof(code); ++i)
            *user_byte(wait_status + i, PROT_WRITE) = bytes[i];
    }
    frame->x[0] = 2;
    child_pending = false;
}
#define FPSIMD_MAGIC 0x46508001
#define USER_PSTATE_MASK 0xf0000000UL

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

struct user_sigaction signal_action;
static struct user_signal_frame signal_frame;

int64_t deliver_signal(struct frame *frame) {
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

bool return_from_signal(struct frame *frame) {
    uint64_t sp;
    asm volatile("mrs %0, sp_el0" : "=r"(sp));
    if (current != &init_image || !signal_frame_address || sp != signal_frame_address ||
        !user_copy_from_user(&signal_frame, sp, sizeof(signal_frame)) ||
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

int64_t protect_user(uintptr_t start, uint64_t size, uint64_t prot) {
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

int64_t mmap_user(const struct frame *frame) {
    uint64_t size = frame->x[1], prot = frame->x[2], flags = frame->x[3];
    uint64_t file_offset = frame->x[5];
    bool fixed = flags & MAP_FIXED, anonymous = flags & MAP_ANONYMOUS;
    const unsigned allowed = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_STACK | 0x4000;
    const struct user_file *file = anonymous ? NULL : user_get_file(frame->x[4]);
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

int64_t net_syscall(const struct frame *frame) {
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
        if (!user_copy_from_user(address, frame->x[1], sizeof(address)))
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
        if (!user_copy_from_user(transfer, frame->x[1], size))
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
