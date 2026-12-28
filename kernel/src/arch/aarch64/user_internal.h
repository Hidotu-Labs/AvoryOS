/* Shared by user.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_ARCH_AARCH64_USER_INTERNAL_H
#define SRC_ARCH_AARCH64_USER_INTERNAL_H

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
#define USER_STACK_TOP 0x7fff0000UL
#define USER_MAX_PAGES 768
#define USER_MMAP_BASE 0x50000000UL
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
#define current (active_images[cpu_get_current()->cpu_id])
#define PIPE_BASE 4
#define PIPE_COUNT 2
#define PIPE_BYTES 64
enum {
    TTY_ICRNL = 0000400,
    TTY_ICANON = 0000002,
    TTY_ECHO = 0000010,
    TTY_ISIG = 0000001,
};

enum { CONSOLE_EOF = -4096, CONSOLE_INTERRUPT = -4097, CONSOLE_STOP = -4098 };

#define SIGUSR1 10

struct user_sigaction {
    uint64_t handler, flags, restorer, mask;
};

struct pipes_def {
    uint8_t data[PIPE_BYTES];
    unsigned head, count;
};

struct serial_termios_def {
    uint32_t input, output, control, local;
    uint8_t line, cc[19];
};

extern _Noreturn void arm_enter_user(uintptr_t entry, uintptr_t stack);
extern void arm_save_user_fp(uint64_t *registers);
extern void arm_restore_user_fp(const uint64_t *registers);
extern void arm_run_user_frame(const struct frame *frame, uintptr_t *continuation);
extern void arm_resume_kernel(void);
static _Alignas(16) uint64_t signal_fp[66];

extern struct user_image init_image, fork_image, exec_image;
extern struct user_image *active_images[MAX_CPUS];
extern struct arm_kthread *child_worker;
extern uintptr_t user_continuations[MAX_CPUS];
extern uint32_t child_wait_code;
extern struct pipes_def user_pipes[PIPE_COUNT];
extern spinlock_t pipe_lock;
extern spinlock_t user_net_lock;
extern struct user_context user_parent, user_child;
extern bool child_pending;
extern unsigned child_pgid, foreground_pgid;
extern bool child_stopped, child_stop_reported;
extern struct user_image *stopped_image;
extern uintptr_t wait_status;
extern const void *exec_file;
extern uint64_t exec_size;
uint8_t *allocate_user_page(struct user_image *image, uintptr_t va, unsigned flags);
void clear_image(struct user_image *image);
void sync_image(const struct user_image *image);
bool map_image(struct user_image *image);
uint8_t *user_byte(uintptr_t va, unsigned prot);
bool user_copy_from_user(void *destination, uintptr_t source, size_t size);
bool copy_path(char path[ARM_EXEC_PATH_MAX], uintptr_t va);
int resolve_user_path(char path[ARM_EXEC_PATH_MAX], uintptr_t pointer);
struct user_file *user_get_file(uint64_t fd);
extern bool bash_console;
extern struct serial_termios_def serial_termios;
int64_t read_user(uint64_t fd, uintptr_t address, uint64_t length);
int64_t write_user(uint64_t fd, uintptr_t address, uint64_t length);
bool load_user_image(struct user_image *image, const void *file, uint64_t size,
                            const char *name, bool bash);
int64_t fork_user(const struct frame *frame);
int64_t exec_user(struct frame *frame);
_Noreturn void shutdown_user(uint64_t status);
void exit_user(struct frame *frame, uint64_t status, bool signaled);
extern struct user_sigaction signal_action;
int64_t deliver_signal(struct frame *frame);
bool return_from_signal(struct frame *frame);
int64_t protect_user(uintptr_t start, uint64_t size, uint64_t prot);
int64_t mmap_user(const struct frame *frame);
int64_t net_syscall(const struct frame *frame);

static inline bool map_user_frame(const struct user_image *image, const struct user_page *page) {
    unsigned access = page->flags & PAGE_NO_USER ? 0 : ARM_PAGE_USER;
    return arm_space_map(image->root, page->va,
                         (uintptr_t)page->bytes - pmm_get_hhdm_offset(),
                         (page->flags & ~PAGE_NO_USER) | access);
}

static inline bool switch_image(struct user_image *image) {
    if (!map_image(image))
        return false;
    arm_space_activate(image->root);
    current = image;
    return true;
}

static inline bool user_writable(uintptr_t destination, size_t size) {
    if (size && destination > UINTPTR_MAX - (size - 1))
        return false;
    for (size_t i = 0; i < size; ++i)
        if (!user_byte(destination + i, PROT_WRITE))
            return false;
    return true;
}

static inline void save_context(struct user_context *context, const struct frame *frame) {
    context->frame = *frame;
    asm volatile("mrs %0, sp_el0\nmrs %1, tpidr_el0" : "=r"(context->stack), "=r"(context->tls));
    arm_save_user_fp(context->fp);
}

static inline void restore_context(const struct user_context *context, struct frame *frame) {
    *frame = context->frame;
    asm volatile("msr sp_el0, %0\nmsr tpidr_el0, %1" ::
                 "r"(context->stack), "r"(context->tls) : "memory");
    arm_restore_user_fp(context->fp);
}

static inline bool pipe_fd(uint64_t fd) {
    return fd >= PIPE_BASE && fd < PIPE_BASE + PIPE_COUNT * 2;
}

static inline unsigned used_pipe_fds(void) {
    return init_image.pipe_fds | fork_image.pipe_fds | exec_image.pipe_fds;
}

static inline void enable_user_fp(void) {
    uint64_t control;
    asm volatile("mrs %0, cpacr_el1" : "=r"(control));
    asm volatile("msr cpacr_el1, %0\nisb" :: "r"(control | (3UL << 20)) : "memory");
}

static inline bool copy_to_user(uintptr_t destination, const void *source, size_t size) {
    if (!user_writable(destination, size))
        return false;
    const uint8_t *bytes = source;
    for (size_t i = 0; i < size; ++i)
        *user_byte(destination + i, PROT_WRITE) = bytes[i];
    return true;
}

#endif
