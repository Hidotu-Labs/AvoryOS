#ifndef SCHED_H
#define SCHED_H

#include <ascension/cpu/isr.h>
#include <ascension/fs/vfs.h>
#include "lib/rbtree.h"
#include <ascension/mm/vma.h>
#include <ascension/mm/mempolicy.h>
#include "smp/smp.h"
#include <ascension/sched/sched_policy.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_SUPPLEMENTARY_GROUPS 32

// Forward declaration for embedded wait queue entry
struct wait_queue_entry;
typedef struct wait_queue_entry wait_queue_entry_t;

#include "lock/spinlock.h"

// Shared memory management structure for 1:1 threads
struct mm_struct {
  struct vma_list vmas;    // Virtual memory areas
  uint64_t brk_base;       // Base of the heap
  uint64_t brk_current;    // Current end of the heap
  uint64_t mmap_next_addr; // Bump-pointer for anonymous mmap
  bool compat32;          // Address space uses the Linux i386 ABI
  bool mlockall_future;   // Conservatively keep this address space out of zram reclaim
  uint64_t mlocked_bytes; // Tracked locked memory bytes for unprivileged mlock limits
  uint16_t pkey_alloc_mask; // Bitmask of allocated PKU keys (bit 0 reserved)
  int ref_count;           // Reference count for sharing across threads
  uint16_t pcid;           // Hardware PCID tag (0 = kernel/unassigned)
  spinlock_t lock;         // Lock for thread-safe MM state updates
  uint64_t saved_auxv[64]; // Auxiliary vector (type, val pairs)
  uint32_t auxv_count;     // Number of uint64_t entries
  /*
   * argv snapshot for /proc/<pid>/cmdline, stored exactly as Linux stores it:
   * the argument strings back to back, each NUL terminated.  Userspace matches
   * command lines against this blob (busybox/procps `pgrep -f`, `pkill -f`,
   * `ps`, jps, and every "already running?" guard in the desktop scripts), so
   * substituting comm here silently breaks any pattern that contains a path -
   * e.g. Alpine's pipewire-launcher waits for `pgrep -f /usr/bin/pipewire`,
   * which can never match the 15-character name "pipewire" and therefore spins
   * exec'ing sleep+pgrep once per second forever.
   *
   * Bounded copy: a caller with a megabyte of argv must not be able to grow
   * per-process kernel memory, and no reader needs more than the invocation.
   * arg_start/arg_end are the user VA bounds of the real blob (what Linux
   * reports so setproctitle() can be supported later).
   */
  char     saved_cmdline[512];
  uint32_t cmdline_len; // Valid bytes in saved_cmdline (0 = unknown/kernel thread)
  uint64_t arg_start;   // User VA of argv[0] string
  uint64_t arg_end;     // User VA just past the last argv string
  uint64_t zram_scan_cursor;
  uint64_t ksm_scan_cursor; // Next VA for a bounded background scan; mm->lock
  /* Page-fault accounting since this address space was created by fork or
   * reset by execve (atomic, no lock).  Reported as minflt/majflt in
   * /proc/<pid>/stat and getrusage(), and as "Faults:" in /proc/<pid>/status
   * so process startup cost can be measured per launch. */
  uint64_t nr_faults;    // every fault handled against this mm
  uint64_t maj_flt;      // faults that had to read the file (cold page cache)
  uint64_t fault_cycles; // TSC cycles spent inside vmm_handle_page_fault()
  /* Split by error code: [0] not-present read/exec, [1] not-present write,
   * [2] present write (copy-on-write). */
  uint64_t fault_class_count[3];
  uint64_t fault_class_cycles[3];
  /* Syscalls entered by this image and TSC cycles spent inside them (wall
   * time, so blocking calls such as poll and futex wait count in full). */
  uint64_t nr_syscalls;
  uint64_t syscall_cycles;
};

struct syscall_regs;
struct cgroupfs_group;

/*
 * Drop one lifetime reference on an mm (the reference is taken with an atomic
 * ref_count++ while holding tid_lock, exactly as vma_unmap_mapping_range()
 * does).  The last one frees the page tables at `cr3` and then the mm itself,
 * so a caller that borrowed a reference from a thread lookup has to hand it
 * back through here rather than simply decrementing.
 */
void mm_put(struct mm_struct *mm, uint64_t cr3);


#define FD_INITIAL_CAPACITY 32
#define MAX_FDS 4096

/* Per-open metadata, shared by dup and fork. The name and file position
 * have the same lifetime; independent opens allocate independent objects. */
struct fd_path {
  uint64_t offset;
  uint32_t ref_count;
  char value[];
};

/*
 * CLONE_FILES makes this object shared by all pthreads in a process. Keep
 * the arrays indirectly referenced from struct thread so existing syscall
 * code can continue to use t->fds[n] while observing one common table.
 */
struct fd_table {
  /* Unpublished Linux file wrappers, allocated before fd_install(). */
  struct vfs_node **reserved_nodes;
  vfs_node_t **fds;
  uint64_t *fd_offsets;
  uint64_t *fd_flags;
  struct fd_path **fd_paths;
  uint64_t *description_ids;
  void *array_buf;
  /* Lowest descriptor which may be free. Protected by lock. */
  uint32_t next_fd;
  uint32_t max_fd;
  uint32_t capacity;
  uint32_t ref_count;
  spinlock_t lock;
};

static inline void fd_table_note_fd_locked(struct fd_table *files, uint32_t fd) {
  if (files && fd + 1 > files->max_fd)
    files->max_fd = fd + 1;
}

// Signal constants
#define SIGHUP 1
#define SIGINT 2
#define SIGQUIT 3
#define SIGILL 4
#define SIGTRAP 5
#define SIGABRT 6
#define SIGBUS 7
#define SIGFPE 8
#define SIGKILL 9
#define SIGUSR1 10
#define SIGSEGV 11
#define SIGUSR2 12
#define SIGPIPE 13
#define SIGALRM 14
#define SIGTERM 15
#define SIGSTKFLT 16
#define SIGCHLD 17
#define SIGCONT 18
#define SIGSTOP 19
#define SIGTSTP 20
#define SIGTTIN 21
#define SIGTTOU 22
#define SIGURG 23
#define SIGXCPU 24
#define SIGXFSZ 25
#define SIGVTALRM 26
#define SIGPROF 27
#define SIGWINCH 28
#define SIGIO 29
#define SIGPWR 30
#define SIGSYS 31

#define SIG_DFL 0
#define SIG_IGN 1

// sigaltstack flags
#define SS_ONSTACK 1
#define SS_DISABLE 2
#define SS_AUTODISARM (1U << 31)

// sigaction flags
#define SA_SIGINFO 0x00000004
#define SA_NOCLDWAIT 0x00000002
#define SA_ONSTACK 0x08000000
#define SA_RESTART 0x10000000
#define SA_RESTORER 0x04000000
#define SA_NODEFER 0x40000000
#define SA_RESETHAND 0x80000000U

struct k_sigaction {
  void (*sa_handler)(int);
  uint64_t sa_flags;
  void (*sa_restorer)(void);
  uint64_t sa_mask;
};

typedef enum {
  THREAD_RUNNING,
  THREAD_READY,
  THREAD_BLOCKED,
  THREAD_SLEEPING,
  THREAD_DEAD,
  THREAD_ZOMBIE
} thread_state_t;

#define SCHED_PRIORITY_LEVELS 32
#define SCHED_PRIORITY_INTERACTIVE 0
#define SCHED_PRIORITY_DEFAULT 16
#define SCHED_PRIORITY_BACKGROUND 24
#define SCHED_PRIORITY_IDLE 31
#define SCHED_AGING_SCAN_INTERVAL_MS 50
#define SCHED_AGING_STEP_MS 250

// Information saved on context switch.
// We push callee-saved registers manually in switch.asm.
struct context {
  uint64_t r15;
  uint64_t r14;
  uint64_t r13;
  uint64_t r12;
  uint64_t rbp;
  uint64_t rbx;
  uint64_t rflags;   // RFLAGS (carries the coarse SMAP AC window)
  uint64_t ret_addr; // RIP (pushed automatically by call)
} __attribute__((packed));

#define THREAD_POLL_HIST 16
struct thread_poll_record {
  uint64_t end_us;    /* monotonic time the wait returned */
  uint32_t slept_us;  /* time spent inside the wait */
  int32_t timeout_ms; /* requested timeout, -1 = infinite */
  int16_t result;     /* ready count or negative errno */
  int16_t wake_fd;    /* first fd with revents, -1 = none (timeout) */
};

struct thread {
  uint64_t rsp; // Must be first field (offset 0) for optimal assembly
  uint32_t tid;
  uint32_t tgid; // Thread group ID (== tid for group leader)
  /* True from the moment the dispatcher publishes the thread as its CPU's
   * current thread until switch_context finishes saving rsp and switches to
   * the incoming stack. Placed at offset 16 so switch.asm can clear it
   * atomically after switching off the outgoing stack. */
  volatile bool on_cpu;
  /* Fastpath identity cache and flags placed in the 47-byte padding before fpu_state.
   * Offset 20: fastpath_disabled (1 if ptrace, seccomp, rseq, signals, or namespaces)
   * Offset 24: cached pid
   * Offset 28: cached tid
   * Offset 32: cached uid
   * Offset 36: cached gid
   * Offset 40: cached euid
   * Offset 44: cached egid
   * Offset 48: restore_callee_regs (1 if execve, ptrace or signal handler modified rbx..r15)
   */
  uint8_t _pad_align[3];
  uint32_t fastpath_disabled;
  uint32_t identity_cached_pid;
  uint32_t identity_cached_tid;
  uint32_t identity_cached_uid;
  uint32_t identity_cached_gid;
  uint32_t identity_cached_euid;
  uint32_t identity_cached_egid;
  uint32_t restore_callee_regs;
  uint32_t _pad_canary;
  uint64_t stack_canary;
  uint8_t fpu_state[4096] __attribute__((aligned(64))); // Saved XSAVE/FPU state (at offset 64)
  uint64_t stack_base;
  uint64_t stack_size;
  thread_state_t state;
  bool waiting_for_child;       // Blocked specifically inside wait4().
  uint64_t wakeup_ticks;
  /* KPI timeout-sleep rendezvous; see linuxkpi_schedule_timeout_ms().
   * kpi_wake_pending is armed by linuxkpi_wake_thread() only while
   * kpi_timeout_active or kpi_wait_prepared is set, so a fence wake between
   * set_current_state() and schedule_timeout() is retained. Unprepared
   * wakes that target waitqueue/kthread-start
   * sleeps (which do not use schedule_timeout) cannot leak into a later
   * timeout and turn it into an early return. */
  bool kpi_wake_pending;
  bool kpi_timeout_active;
  bool kpi_wait_prepared;
  /* Plain-block notification, scoped to a prepared/active KPI wait and
   * consumed under queue_lock before publishing THREAD_BLOCKED. Cleared
   * when a wait is prepared or completed so timed waits cannot poison it. */
  bool kpi_block_pending;
  void *kpi_wait_mutex; /* Opaque Linux mutex, for on-demand owner diagnostics. */
  struct rb_node deadline_node; // Linkage in the per-CPU deadline tree
  bool deadline_queued;
  struct fd_table *files;
  vfs_node_t **fds;
  uint64_t *fd_offsets;  // Track seek offset per file descriptor
  uint64_t *fd_flags;    // Track flags (O_NONBLOCK, etc.) for each FD
  struct fd_path **fd_paths; // Shared, reference-counted descriptor paths
  uint32_t fd_capacity;  // Current allocated capacity of descriptor arrays
  uint64_t cr3;                 // Per-process page table (0 = inherited/kernel)
  bool is_forked_child;         // True for forked children (affects sys_exit)
  bool is_idle;                 // True for idle thread (cannot be terminated)
  /* Linux PF_KTHREAD: a kernel-created thread that never execve'd. Shown in
   * /proc/<pid>/stat flags so systemd-shutdown's killall skips it instead of
   * waiting its full SIGTERM and SIGKILL timeouts for threads that never die. */
  bool is_kthread;
  bool is_net_worker;           // True for the shared network RX worker threads
  void *fork_ctx;               // Saved register state for child entry
  bool is_main_session;    // True if this is the primary user session (Bash)
  uint64_t clone_flags;    // Flags passed to clone()
  struct thread *parent;   // Pointer to parent thread (for wait4)
  struct thread *children; // Head of children list
  struct thread *sibling_next; // Link to next sibling in parent's children list
  uint32_t pgid;               // Process group ID
  uint32_t sid;                // Session ID
  int exit_status;             // Status code when exiting (for wait4)
  uint64_t *tid_address;       // Pointer to user-space TID for set_tid_address
  uint64_t robust_list;        // Futex robust-list head from set_robust_list(2)
  struct thread *global_next;  // Used to link all threads together
  struct thread *global_prev;  // Doubly linked global thread list
  struct thread *rq_next;      // Next thread in circular run queue
  struct thread *rq_prev;      // Previous thread in circular run queue
  bool on_runqueue;            // Protected by owning CPU queue_lock
  /* Deferred preemption request.  Set by sched_wakeup() when a thread more
   * eligible than whatever is running becomes runnable on *this* CPU, and
   * consumed by sched_check_resched() at interrupt/syscall exit.  Without it
   * a same-CPU wake had to wait for the next LAPIC tick (~1 ms) before the
   * woken thread ran, which is the dominant cost of every X11 request/reply
   * round trip and every input event. */
  volatile bool need_resched;
  uint8_t queued_priority;     // Queue containing this thread
  uint64_t ready_since_ms;     // Start of current runnable wait
  struct thread *reap_next;    // Used for automatic reaping of detached threads
  bool reap_queued;            // Protected by reap_queue_lock; includes in-flight reap
  /* Set by process_do_exit() from just before it publishes ZOMBIE/DEAD until
   * its final yield: the scheduler keeps such a thread on its CPU, because a
   * ZOMBIE/DEAD thread that is switched out is never run again. */
  bool exit_finishing;
  bool reap_remove_runqueue;   // Remote exit_group victim still needs unlink
  bool killed;                 // Sticky terminal kill (cannot be overwritten by RUNNING/BLOCKED)
  char cwd_path[256];          // Current working directory
  vfs_node_t *cwd_node;        // Current working directory VFS node
  spinlock_t namespace_lock;
  struct uts_namespace *uts_ns;
  struct ipc_namespace *ipc_ns;
  struct pid_namespace *pid_ns;
  struct pid_namespace *pid_children_ns;
  uint32_t namespace_pids[32];
  uint64_t namei_resolve_flags; /* Scoped openat2 policy; never inherited. */
  int namei_error;
  vfs_node_t *namei_path_root; /* Borrowed original root for scoped openat2 d_path. */
  struct mount_namespace *mount_ns;
  vfs_node_t *fs_root_node;
  uint64_t fs_share_id;
  struct seccomp_filter *seccomp_filter;
  bool no_new_privs;
  /* prctl(PR_SET_DUMPABLE, 0). Stored inverted so zeroed thread state stays
   * dumpable; sandbox helpers set it and read it back to verify. */
  bool nondumpable;
  bool caps_initialized;
  uint64_t cap_effective, cap_permitted, cap_inheritable;
  uint64_t cap_bounding, cap_ambient;
  uint32_t securebits;
  struct user_namespace *user_ns; /* NULL: the initial user namespace. */
  /* User namespace that created this thread's mount, UTS, IPC and net
   * namespaces (indexed by enum user_ns_owned_kind). Compared, never
   * dereferenced. */
  struct user_namespace *ns_owner[4];
  struct net_namespace *net_ns;
  bool seccomp_compat_dispatch;
  bool seccomp_sigsys;
  /* Set by the seccomp scrape when a filter is about to answer this syscall
   * with RET_ERRNO instead of letting the handler run; consumed by SYSDIAG so
   * recorded syscall "errors" can say which denials came from a filter. */
  bool seccomp_deny_pending;
  uint16_t seccomp_trap_data;
  uint32_t seccomp_trap_arch;
  uint8_t termination_signal;
  uint64_t child_set_tid;
  struct mm_struct *mm;        // Shared memory management state
  uint64_t fs_base;            // User FS_BASE (TLS) — inherited across fork
  uint64_t gs_base;            // User GS_BASE (TLS) — inherited across fork
  uint32_t pkru;               // User PKRU (Protection Key Rights)
  uint64_t compat_tls[3];
  uint16_t compat_fs, compat_gs;
  uint32_t uid;                // User ID
  uint32_t gid;                // Group ID
  uint32_t euid;               // Effective User ID
  uint32_t egid;               // Effective Group ID
  uint32_t suid;               // Saved set-user-ID
  uint32_t sgid;               // Saved set-group-ID
  uint32_t fsuid;              // File system User ID
  uint32_t fsgid;              // File system Group ID
  uint32_t supplementary_groups[MAX_SUPPLEMENTARY_GROUPS];
  uint32_t supplementary_group_count;
  uint32_t umask;              // File creation mask

  // Real-time interval timer (ITIMER_REAL)
  uint64_t it_real_value;    // Remaining ticks until signal (0 = disabled)
  uint64_t it_real_interval; // Reload value in ticks
  uint64_t it_real_next;     // Absolute tick count when timer expires

  // Controlling terminal (set when opening PTY slave as session leader)
  vfs_node_t *ctty; // Controlling terminal (PTY slave or console)

  // Signal state
  struct k_sigaction signal_handlers[64];
  uint64_t pending_signals;
  /* Subset queued to this task, rather than mirrored process-wide. */
  uint64_t thread_directed_signals;
  struct queued_siginfo *queued_siginfo; /* Full user-supplied siginfo, tid_lock. */
  uint32_t signal_sender_pid[64];
  int32_t signal_sender_code[64]; /* SI_USER or SI_TKILL for queued signals */
  int pdeath_signal;
  uint32_t tracer_tid; // ptrace tracer tid (0 = not traced)
  uint64_t signal_mask;
  uint64_t saved_signal_mask;
  bool has_saved_signal_mask;
  uint64_t fault_addr;
  uint32_t fault_code;
  /* Preserve the original synchronous fault frame when delivery is deferred
   * until a later syscall (for example, while SIGSEGV is temporarily blocked).
   * The syscall return frame is not the instruction that caused the fault. */
  bool fault_regs_valid;
  struct registers fault_regs;
  uint64_t last_report_rip;
  uint64_t last_report_addr;
  int last_report_sig;
  struct registers sigreturn_regs; // Safe kernel-side register store for IRETQ restoration

  /* Per-thread Linux syscall user dispatch; never inherited by fork/clone. */
  bool syscall_dispatch_enabled;
  uint64_t syscall_dispatch_offset;
  uint64_t syscall_dispatch_length;
  uint64_t syscall_dispatch_selector;
  bool syscall_dispatch_sigsys;
  uint64_t syscall_dispatch_call_addr;
  int32_t syscall_dispatch_number;

  // Alternate signal stack (sigaltstack)
  uint64_t ss_sp;   // Base of alternate signal stack
  uint64_t ss_size; // Size of alternate signal stack
  int ss_flags;     // SS_DISABLE, SS_ONSTACK, etc.

  // Active wait queue entries registered by this thread
  spinlock_t wait_entries_lock;
  struct wait_queue_entry *wait_entries_head;
  struct vfs_node *active_epoll_node;
  struct epitem *active_epoll_items[64];

  // Embedded wait queue entry for safe blocking across context switches
  // Using stack-allocated entries is unsafe because the stack frame becomes
  // invalid when the thread is descheduled, leading to corrupted wait queues
  struct wait_queue_entry *wq_entry_next; // For multi-wait (epoll)

  // Scheduling policy entity
  sched_entity_t se;       // Scheduling entity (EEVDF or PULSE)
  uint32_t cpu_index;      // Index of CPU this thread is enqueued on
  bool has_started;        // True once dispatched at least once
  uint8_t priority;        // Current dynamic priority (0-31)
  uint8_t static_priority; // Base priority
  int8_t nice_value;       // Userspace nice value (-20..19)
  uint8_t sched_policy;    // Linux policy, independent of nice value
  uint8_t sched_rt_priority; // Compatibility FIFO/RR priority (1..99)
  bool sched_reset_on_fork;
  uint64_t time_slice;     // Remaining ticks in current quantum
  uint64_t
      runtime_total; // Total CPU time consumed (in LAPIC ticks, 1 tick = 1ms)
  uint64_t runtime_user_ms;
  uint64_t runtime_system_ms;
  /* CPU time of reaped members, transferred to a remaining group member
   * under tid_lock. Process CPU clocks must not go backwards after join. */
  uint64_t reaped_user_ms;
  uint64_t reaped_system_ms;
  uint64_t start_time_ms;
  bool in_syscall;
  uint64_t runtime_burst; // CPU time used in current quantum (for MLFQ)
  char comm[16];          // Executable name (basename, max 15 chars + NUL)
  char exe_path[256];     // Full path of the current executable (for /proc/self/exe)
  /* Adaptive uname (syscalls/sys_process.c): the program identity the policy
   * learns against - the script for an interpreted program (kept across an
   * env -> interpreter re-exec), otherwise exe_path. */
  char uname_key[256];
  bool uname_key_script;
  bool uname_force;          // this process sees "Linux"
  bool uname_force_children; // descendants inherit uname_force (script verdicts)
  bool uname_trial;          // running a provisional "Linux" verdict pending verification
  bool uname_diag_match;     // wrote OS/uname/Ascension diagnostic after seeing "Ascension"
  uint16_t uname_ascension_calls; // uname() calls returning "Ascension" in this tree
  uint32_t uname_post_writes;     // non-matching stderr writes after seeing "Ascension"
  uint64_t uname_seen_ms;    // last time it or a descendant saw "Ascension"
  uint64_t uname_diag_ms;    // when the OS/uname diagnostic was written
  bool uname_group_exit;     // exiting for the whole thread group (exit_group)
  uint64_t cpu_affinity;  // Bitmask of allowed CPUs

  // Subsystem & Site Diagnostics
  const char *last_subsystem;
  const char *last_kernel_file;
  uint32_t last_kernel_line;
  const char *last_kernel_func;
  int64_t last_error_code;
  /* Set only by access() after resolving a regular file without execute bits. */
  bool last_access_nonexec_probe;
  uint64_t last_syscall_num;
  uint64_t last_syscall_args[6];
  int64_t last_syscall_ret;
  /* Last ppoll/poll/select timeout seen on entry (raw timespec). Lets
   * /proc/PID/syscall distinguish "userspace asked for zero" from
   * "kernel expired early" on event-loop spins. */
  int64_t last_poll_sec;
  int64_t last_poll_nsec;
  uint64_t last_poll_nfds;
  int32_t last_poll_fds[8];
  int16_t last_poll_events[8];
  char last_poll_paths[8][48];

  // Futex parking diagnostics (lock/lockdiag.c).  A thread blocked on a futex
  // with no timeout armed is the shape of a lost wakeup, and these three are
  // what let the hang report name it.  Appended at the end: assembly pins
  // offsets earlier in this struct, not these.
  uint64_t blocked_since_ms; // 0 when not parked in futex_wait()
  bool in_futex_wait;
  bool blocked_reported; // already named once by the stuck-waiter warning
  uint32_t futex_bucket; // futex_hash bucket, 0xFFFFFFFF when not waiting
  uint32_t futex_active_waiters;
  /* Deferred futex wake ownership count (sys_futex.c).  A waker unlinks one of
   * this thread's waiters under a bucket lock, claims the thread, and delivers
   * sched_wakeup() after dropping the lock; the reaper waits for this to reach
   * zero in futex_remove_thread_waiters() before releasing the stack that
   * hosted the unlinked waiter. */
  uint32_t futex_wake_claims;

  /* LinuxKPI use only (kernel/src/linuxkpi/native_sched.c): start argument
   * for kernel threads.  Appended at the end: assembly pins offsets earlier
   * in this struct, not these. */
  void *kpi_data;

  /* LinuxKPI per-thread task_struct shadow (allocated lazily by
   * linuxkpi_current_task()); `current` in imported code is this pointer. */
  void *kpi_task;

  /* LinuxKPI mmap bridge: the Linux-facing vm_area_struct produced by the
   * last device mmap() in this thread.  sys_mmap() consumes it right after
   * node->mmap() returns and hands it to the newly created native VMA
   * (kernel/linuxkpi/src/mmap.c). */
  void *kpi_pending_vma;

  /* LinuxKPI hardirq/softirq nesting depth (kernel/src/linuxkpi/native_sched.c,
   * via the native ISR hooks).  Per-thread, not per-CPU: the scheduler can
   * switch to another thread from inside an interrupt handler, and that thread
   * must not observe the suspended handler's context. */
  uint32_t kpi_irq_depth;
  uint32_t kpi_softirq_depth;

  /* Filtered syscall tracing (debug builds, SYSCALL_LOG=2/3).  Set when this
   * task execs a matching path (browser or sddm/Xorg) and inherited by its
   * children, so the whole process tree can be traced without
   * drowning the log in every other process.  Appended at the end: assembly
   * pins offsets earlier in this struct, not these. */
  bool trace_syscalls;
  uint64_t last_error_syscall_num;
  char last_error_path[128];
  char last_stderr[256];

  // NUMA Memory Policy
  struct mempolicy numa_policy;

  /* Restartable sequences (rseq(2)) per-thread registration. Appended at
   * the end: assembly pins offsets earlier in this struct, not these.
   * rseq_addr is a user pointer to struct rseq (0 = not registered). */
  uint64_t rseq_addr;
  uint32_t rseq_len;
  uint32_t rseq_sig;
  uint32_t rseq_last_cpu_id;

  /* User entry coordinates for bounded hang-report stack scans. Keep these
   * at the end: syscall/context-switch assembly pins earlier field offsets. */
  uint64_t last_syscall_user_rip;
  uint64_t last_syscall_user_rsp;
  uint64_t last_io_started_ms;

  /* Real vfork rendezvous. vfork_child is the borrowing child's tid while
   * this thread is blocked in sys_vfork (0 otherwise); vfork_done is set by
   * the child on exec/_exit - or by the reaper if the child dies any other
   * way - before the parent is woken. The parent loops on the flag so a
   * signal-induced spurious wakeup cannot resume it while the child still
   * borrows its address space. Appended at the end like the fields above. */
  uint32_t vfork_child;
  bool vfork_done;
  /* TSC at completion, published with vfork_done under the runqueue lock. */
  uint64_t vfork_release_tsc;

  /* readdir callbacks return borrowed storage until the next call by this
   * thread. A filesystem-global buffer races with other CPUs and preemption. */
  struct dirent readdir_result;

  /* Native Linux ptrace state. The debugger-owned snapshot and live frame
   * pointers are valid only while ptrace_stopped is true; the target parks
   * with its kernel stack intact until the tracer resumes or detaches it. */
  /* Job control (see jobctl.c). job_stop_signal is nonzero while the thread
   * group is in a group stop; the flags below are consumed by wait4/waitid
   * (WUNTRACED / WCONTINUED) and by jobctl_flush_continued(). All of them
   * are protected by tid_lock. */
  uint8_t job_stop_signal;
  bool job_stop_reported;
  bool job_continued;
  bool job_resume_wake;
  bool job_cont_notify;
  bool ptrace_stopped;
  bool ptrace_stop_pending;
  bool ptrace_stop_waited;
  bool ptrace_exit_waited;
  bool ptrace_seized;
  bool ptrace_syscall_trace;
  bool ptrace_syscall_entry_stop;
  bool ptrace_syscall_exit_stop;
  bool ptrace_signal_delivery;
  uint32_t ptrace_pending_event;
  uint64_t ptrace_options;
  uint64_t ptrace_message;
  uint32_t ptrace_resume_pid;
  uint64_t ptrace_regs[27]; /* x86-64 struct user_regs_struct */
  /* struct user u_debugreg[8] as seen through PTRACE_PEEKUSR/POKEUSR. Stored,
   * not programmed into DR0-DR7: wineserver reads these for every
   * CONTEXT_DEBUG_REGISTERS request and fails the call if the read errors. */
  uint64_t ptrace_debugreg[8];
  uint8_t ptrace_siginfo[128];
  uint8_t ptrace_syscall_info[128];
  int32_t ptrace_stop_signal;
  int32_t ptrace_stop_event;
  int32_t ptrace_resume_signal;
  struct registers *ptrace_live_regs;
  struct syscall_regs *ptrace_live_syscall_regs;
  uint32_t current_io_flags;
  /* Per-thread hint only: the next page of a sequential anonymous write
   * stream. Mapping/protection checks always use the live VMA under lock. */
  uint64_t anon_write_next;
  uint64_t anon_write_start;
  uint8_t anon_write_cluster_pages;
  struct cgroupfs_group *cgroup;
  uint64_t kheap_alloc_bytes;
  uint64_t pmm_alloc_bytes;
  /* Last THREAD_POLL_HIST poll/ppoll waits, newest at poll_hist_next - 1, for
   * /proc/PID/task/TID/pollhist: how long an event loop really slept, what it
   * asked for, and which fd woke it. Written only by the thread itself. */
  struct thread_poll_record poll_hist[THREAD_POLL_HIST];
  uint32_t poll_hist_next;
};

_Static_assert(offsetof(struct thread, on_cpu) == 16,
               "update switch.asm on_cpu offset");
_Static_assert(offsetof(struct thread, fastpath_disabled) == 20,
               "update syscall_entry.asm fastpath_disabled offset");
_Static_assert(offsetof(struct thread, identity_cached_pid) == 24,
               "update syscall_entry.asm identity_cached_pid offset");
_Static_assert(offsetof(struct thread, identity_cached_tid) == 28,
               "update syscall_entry.asm identity_cached_tid offset");
_Static_assert(offsetof(struct thread, identity_cached_uid) == 32,
               "update syscall_entry.asm identity_cached_uid offset");
_Static_assert(offsetof(struct thread, identity_cached_gid) == 36,
               "update syscall_entry.asm identity_cached_gid offset");
_Static_assert(offsetof(struct thread, identity_cached_euid) == 40,
               "update syscall_entry.asm identity_cached_euid offset");
_Static_assert(offsetof(struct thread, identity_cached_egid) == 44,
               "update syscall_entry.asm identity_cached_egid offset");
_Static_assert(offsetof(struct thread, restore_callee_regs) == 48,
               "update syscall_entry.asm restore_callee_regs offset");
_Static_assert(offsetof(struct thread, stack_canary) == 56,
               "update switch.asm stack_canary offset");
_Static_assert(offsetof(struct thread, fpu_state) == 64,
               "update fpu_state 64-byte alignment offset");

/*
 * Stable copy used by procfs. Returning a raw thread pointer after dropping
 * tid_lock is unsafe because the reaper may free it immediately.
 */
struct sched_thread_snapshot {
  uint64_t blocked_signals;
  uint64_t caught_signals;
  uint64_t pending_signals;
  uint64_t ignored_signals;
  uint32_t uts_namespace_id;
  uint32_t ipc_namespace_id;
  uint32_t pid_namespace_id;
  uint32_t net_namespace_id;
  uint32_t mount_namespace_id;
  uint64_t cap_inheritable, cap_permitted, cap_effective, cap_bounding, cap_ambient;
  uint32_t seccomp_mode;
  bool no_new_privs;
  uint32_t tid;
  uint32_t tgid;
  uint32_t parent_tid;
  uint32_t pgid;
  uint32_t sid;
  bool is_kthread;
  uint8_t job_stop_signal;
  thread_state_t state;
  uint64_t runtime_total;
  uint64_t runtime_user_ms;
  uint64_t runtime_system_ms;
  uint64_t start_time_ms;
  uint32_t uid, gid, euid, egid, suid, sgid;
  bool nondumpable;          // PR_SET_DUMPABLE 0: hide from same-uid ptrace/procfs
  uint32_t cpu_index;
  uint64_t last_syscall_num;
  int64_t last_syscall_ret;
  uint64_t last_syscall_args[6];
  int64_t last_poll_sec;
  int64_t last_poll_nsec;
  uint64_t last_poll_nfds;
  int32_t last_poll_fds[8];
  int16_t last_poll_events[8];
  char last_poll_paths[8][48];
  struct thread_poll_record poll_hist[THREAD_POLL_HIST];
  uint32_t poll_hist_next;
  bool on_cpu;
  bool in_syscall;
  char comm[16];
  char exe_path[256];
  char cwd_path[256];
  uint64_t nr_faults;
  uint64_t maj_flt;
  uint64_t fault_cycles;
  uint64_t fault_class_count[3];
  uint64_t fault_class_cycles[3];
  uint64_t nr_syscalls;
  uint64_t syscall_cycles;
  uint64_t kheap_alloc_bytes;
  uint64_t pmm_alloc_bytes;
};

/* Caller holds files->lock. Anonymous descriptors without path metadata keep
 * their existing table-local position (pipes and sockets have no position). */
static inline uint64_t fd_offset_get_locked(struct thread *t, uint64_t fd) {
  struct fd_path *description = t->files->fd_paths[fd];
  return description ? __atomic_load_n(&description->offset, __ATOMIC_RELAXED)
                     : t->files->fd_offsets[fd];
}
static inline void fd_offset_set_locked(struct thread *t, uint64_t fd, uint64_t value) {
  struct fd_path *description = t->files->fd_paths[fd];
  if (description)
    __atomic_store_n(&description->offset, value, __ATOMIC_RELAXED);
  t->files->fd_offsets[fd] = value;
}
static inline void fd_offset_add_locked(struct thread *t, uint64_t fd, uint64_t value) {
  struct fd_path *description = t->files->fd_paths[fd];
  if (description)
    t->files->fd_offsets[fd] = __atomic_add_fetch(&description->offset, value, __ATOMIC_RELAXED);
  else
    t->files->fd_offsets[fd] += value;
}

static inline uint64_t fd_offset_get(struct thread *t, uint64_t fd) {
  spinlock_acquire(&t->files->lock);
  uint64_t value = fd < t->files->capacity ? fd_offset_get_locked(t, fd) : 0;
  spinlock_release(&t->files->lock);
  return value;
}
static inline void fd_offset_set(struct thread *t, uint64_t fd, uint64_t value) {
  spinlock_acquire(&t->files->lock);
  if (fd < t->files->capacity)
    fd_offset_set_locked(t, fd, value);
  spinlock_release(&t->files->lock);
}

/* File-table lock held (or private unpublished table); identity is per open. */
uint64_t fd_description_id_locked(struct thread *t, int fd);
void fd_description_set_locked(struct thread *t, int fd, uint64_t id);
bool sched_copy_files(struct thread *child, struct thread *parent);
bool sched_unshare_files(struct thread *t);
bool fd_table_expand_locked(struct fd_table *files, uint32_t needed_fd);

static inline void sched_sync_files(struct thread *t) {
  /* Pointer identity, not just capacity: a concurrent CLONE_FILES expansion
   * swaps the arrays (and frees the old buffer) under files->lock, so an
   * equal capacity attribute does not prove the cached pointers are live. */
  if (t && t->files && (t->fd_capacity != t->files->capacity ||
                        t->fds != t->files->fds)) {
    t->fds = t->files->fds;
    t->fd_offsets = t->files->fd_offsets;
    t->fd_flags = t->files->fd_flags;
    t->fd_paths = t->files->fd_paths;
    t->fd_capacity = t->files->capacity;
  }
}

static inline bool fd_in_range(struct thread *t, int64_t fd) {
  if (!t || !t->files || fd < 0)
    return false;
  if (t->fd_capacity != t->files->capacity)
    sched_sync_files(t);
  return (uint64_t)fd < t->fd_capacity;
}

#define FD_IN_RANGE(t, fd) fd_in_range((t), (int64_t)(fd))
#define FD_NODE(t, fd) (FD_IN_RANGE((t), (fd)) ? (t)->fds[(fd)] : NULL)

bool fd_path_set(struct thread *t, int fd, const char *path);
void fd_path_dup(struct thread *t, int dst, int src);
void fd_path_clear(struct thread *t, int fd);
const char *fd_path_value(struct thread *t, int fd);

void sched_init(void);
void sched_wakeup(struct thread *t);
void sched_wakeup_after_exec(struct thread *t);
/* Scoped priority protection for sleeping kernel critical sections. User nice,
 * policy and requested slice remain unchanged. Balance only outer ownership. */
void sched_critical_enter(void);
void sched_critical_exit(void);
void sched_yield(void);
/* Keep the caller running while devices are being quiesced for system sleep. */
bool sched_power_freeze_current(void);
void sched_power_thaw_current(void);
void sched_resume_from_s3(void);

/* Releases a thread blocked in sys_vfork once its borrowing child is gone
 * (exec success, _exit, or kill/reap backstop). Sets the parent's completion
 * flag before waking so a waiter that races the release observes it. Safe to
 * call for any thread: non-vfork children are ignored. */
void vfork_release_parent(struct thread *child);

struct cpu_info;
struct thread *sched_create_kernel_thread(void (*entry_point)(void),
                                          struct cpu_info *explicit_cpu,
                                          bool enqueue);
struct thread *sched_create_kernel_thread_sized(
    void (*entry_point)(void), struct cpu_info *explicit_cpu, bool enqueue,
    size_t stack_size);
struct thread *sched_create_clone_thread(void (*entry_point)(void),
                                         struct cpu_info *explicit_cpu);
void sched_mark_cpu_idle(uint32_t cpu_id, bool idle);

void sched_tick(struct registers *regs);
void sched_yield_user(void);
void sched_itimer_arm(struct thread *t, uint64_t next_ms, uint64_t interval_ms, uint64_t value_ms);
void sched_itimer_disarm(struct thread *t);
void sched_itimer_set_group(struct thread *caller, uint64_t now_ms,
                            uint64_t value_ms, uint64_t interval_ms,
                            uint64_t *old_remaining_ms,
                            uint64_t *old_interval_ms);

/* Deferred preemption point for the interrupt and syscall return paths.
 * to_user is true when the caller is about to return to ring 3. Kernel IRQ
 * callers must check the interrupted frame had IF set before calling. */
void sched_check_resched(bool to_user);

/* Restartable sequences (rseq(2)): refresh user cpu_id/node_id for the
 * current CPU. Fault-safe (uses copy_to_user); no-op when unregistered.
 * Returns true when the user area was updated (or no registration exists). */
bool rseq_update_cpu_id(struct thread *t);

/* If *rip_inout lies inside an active rseq critical section, redirect it to
 * the section's abort_ip and clear rseq_cs. Returns true when redirected.
 * Fault-safe: any user-memory fault means "leave RIP alone". */
bool rseq_maybe_abort(struct thread *t, uint64_t *rip_inout);

// Returns the current thread *for the CPU currently executing this code*
static inline struct thread *sched_get_current(void) {
  return cpu_get_current_thread();
}

// Load balancing / dispatching
void sched_enqueue_thread(struct thread *t, struct cpu_info *explicit_cpu);
void sched_try_idle_steal(void);
void sched_enforce_affinity(struct thread *t);
uint64_t sched_current_runtime_ns(void);
bool sched_set_priority(struct thread *t, uint8_t priority, int8_t nice_value);
bool sched_set_slice(struct thread *t, uint64_t slice_ns);
bool sched_set_attributes(struct thread *t, uint8_t priority, int8_t nice_value,
                          uint8_t policy, uint8_t rt_priority, bool reset_on_fork);
bool sched_validate_runqueues(struct cpu_info *cpu);

// Task management for shell
void sched_print_tasks(void);
bool sched_terminate_thread(uint32_t tid);
struct thread *sched_get_thread_by_tid(uint32_t tid);
bool sched_vfork_child_settled(uint32_t tid);
void sched_assume_init_tid_locked(struct thread *t);

/* PID 1's orphan fallback auto-reaps children it is not waiting for at exit.
 * An init that blocks SIGCHLD (systemd reads it from a signalfd and reaps
 * through pidfds) collects every child itself, so they must stay waitable. */
static inline bool sched_init_collects_children(const struct thread *init) {
  return (init->signal_mask & (1ULL << (SIGCHLD - 1))) != 0;
}
bool sched_get_thread_snapshot(uint32_t tid,
                               struct sched_thread_snapshot *snapshot);

/*
 * Virtual and resident bytes behind a thread's address space, for
 * /proc/<pid>/{status,statm}.  Deliberately not part of
 * sched_get_thread_snapshot(): this walks the process's page tables, which is
 * correct but far too expensive to run on every procfs probe - and on the
 * futex fast path, which shares the snapshot helper.  Returns false when the
 * thread (or its mm) is gone, having zeroed both outputs.
 */
bool sched_get_mem_snapshot(uint32_t tid, uint64_t *virt_bytes,
                            uint64_t *resident_bytes);
size_t sched_read_thread_auxv(uint32_t tid, uint32_t offset, uint32_t size,
                              uint8_t *buffer);
/* /proc/<pid>/cmdline backing store: copies out of the argv snapshot taken at
 * exec.  Returns bytes copied (0 once past the end / no argv recorded). */
size_t sched_read_thread_cmdline(uint32_t tid, uint32_t offset, uint32_t size,
                                 uint8_t *buffer);
/* Total readable length of that snapshot, or 0 if there is none. */
size_t sched_thread_cmdline_size(uint32_t tid);
int sched_get_mount_snapshot(uint32_t tid, vfs_mount_info_t *mounts, int count);
bool sched_get_nth_thread_tid(uint32_t index, uint32_t *tid);
/* Live members only; copy IDs/count under tid_lock without exposing pointers. */
uint32_t sched_get_group_threads(uint32_t tgid, uint32_t index, uint32_t *tid);
bool sched_get_cpu_time_ms(uint32_t id, bool group, bool user_only,
                           uint64_t *ms);
bool sched_get_cpu_usage_ms(uint32_t id, bool group, uint64_t *user_ms,
                            uint64_t *system_ms);
bool sched_get_nth_open_fd(uint32_t tid, uint32_t index, uint32_t *fd);
vfs_node_t *sched_get_fd_node_snapshot(uint32_t tid, uint32_t fd,
                                      bool socket_metadata_only);
bool sched_get_fd_path_snapshot(uint32_t tid, uint32_t fd, char *path,
                                size_t path_size);
bool sched_get_fd_info_snapshot(uint32_t tid, uint32_t fd, uint64_t *out_pos,
                                uint32_t *out_flags, uint32_t *out_ino,
                                bool *out_is_pidfd, uint32_t *out_target_pid);

// Reap a zombie thread (remove from runqueue, free resources)
void signal_release_queued_info(struct thread *t);
bool sched_reap_thread(struct thread *t);
bool sched_start_reaper(void);
void sched_kick_reaper(void);
void sched_queue_reap(struct thread *t);
void sched_queue_reap_and_wait(struct thread *t);
bool sched_prepare_thread_reap(struct thread *t);
void sched_terminate_thread_group(struct thread *current);

static inline bool sched_thread_killed(const struct thread *t) {
  return t && __atomic_load_n(&t->killed, __ATOMIC_ACQUIRE);
}
uint32_t sched_collect_child_waiters_locked(struct thread *parent,
                                            struct thread **out, uint32_t cap);
void sched_wake_child_waiters(struct thread **waiters, uint32_t n);
uint32_t sched_exec_kill_siblings(struct thread *current);
bool sched_share_files(struct thread *child, struct thread *parent);
void sched_release_files(struct thread *t);
bool sched_ensure_files(struct thread *t);
void sched_share_fs(struct thread *child, struct thread *parent);
void sched_set_cwd(struct thread *t, vfs_node_t *node, const char *path);

// Returns the total number of threads in the global thread list
/* Exact length of global_thread_count's list, maintained atomically at the
 * insert/unlink sites so readers never walk global_thread_list. */
extern uint32_t global_thread_count;
uint16_t sched_get_thread_count(void);
uint16_t sched_get_runnable_thread_count(void);

// Aggregates CPU time across all threads.
// *out_user_ms = sum of runtime_total for non-idle threads (ms)
// *out_idle_ms = total elapsed CPU-ms minus user_ms (ms)
void sched_get_total_cpu_ms(uint64_t *out_user_ms, uint64_t *out_idle_ms);
void sched_get_cpu_times(uint32_t cpu_id, uint64_t *out_user_ms,
                         uint64_t *out_system_ms, uint64_t *out_idle_ms);

// Returns the head of the global thread list (caller must hold no locks;
// used by procfs for read-only enumeration under tid_lock)
struct thread *sched_get_thread_list_head(void);

// Reparent children to init
void sched_reparent_children(struct thread *parent);

// Reap dead orphaned zombies attached to init
void sched_reap_orphaned_zombies(void);

int alloc_fd(struct thread *t);
void fd_release_reserved(struct thread *t, int fd);

/*
 * Returns true if the calling thread has an actionable unmasked signal.
 * Used by blocking syscalls to break out of their wait loops and return
 * -EINTR, allowing signal delivery before re-entering the syscall.
 */
static inline bool thread_has_pending_signal(struct thread *t) {
  if (__builtin_expect(!t, 0)) return false;
  /* Fast path: 99.999% of cycles have neither pending signals nor ptrace stops.
   * Return immediately without loading signal_mask or computing unmaskable sets. */
  /* A pending group stop (job_stop_signal set by a sibling thread) must kick
   * this thread out of blocking syscalls so it parks at user return. */
  if (__builtin_expect(t->pending_signals == 0, 1))
    return __builtin_expect(t->ptrace_stop_pending || t->job_stop_signal, 0);
  if (t->ptrace_stop_pending || t->job_stop_signal) return true;
  uint64_t unmaskable = (1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1));
  uint64_t pending = t->pending_signals & (~t->signal_mask | unmaskable);
  if (pending & unmaskable)
    return true;
  while (pending) {
    unsigned index = (unsigned)__builtin_ctzll(pending);
    pending &= pending - 1;
    const struct k_sigaction *action = &t->signal_handlers[index];
    if (action->sa_handler == (void *)SIG_IGN)
      continue;
    unsigned sig = index + 1;
    /* Keep default-ignore signals pending for signalfd, but do not turn a
     * pidfd/event-loop wake into EINTR merely because the same child exit
     * also queued an unhandled SIGCHLD. Default SIGCONT likewise has no
     * handler to interrupt a running thread. Match signal_deliver's list. */
    if (action->sa_handler == (void *)SIG_DFL &&
        (sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGCONT))
      continue;
    return true;
  }
  return false;
}

// Userspace Management
#include <ascension/sched/elf.h>
#include <stdbool.h>
/* Consumes the caller's reference to `file` (closed on every path). */
bool elf_load(vfs_node_t *file, uint64_t *pml4, elf_info_t *out_info);
// Linux-style stack: path string near top, then auxv/envp/argv/argc; RSP points
// at argc.
uint64_t process_build_initial_stack(uint64_t stack_top, const char *path,
                                     const char **argv, const char **envp,
                                     const elf_info_t *elf_info);
bool process_exec_argv(const char **argv);
void process_do_exit(uint64_t status);
void uname_policy_on_fork(struct thread *child, const struct thread *parent);
void uname_policy_on_write(struct thread *t, int fd, const char *buf, size_t len);
void uname_policy_gather_group(struct thread *t);
/* Should a stdout/stderr write be scanned for an OS/uname diagnostic? Either
 * the process saw "Ascension", or it runs a provisional "Linux" trial whose
 * verdict depends on whether it still complains about the OS. */
static inline bool uname_policy_watch_write(const struct thread *t) {
  if (!t || t->uname_diag_match) return false;
  return t->uname_trial || (t->uname_seen_ms && !t->uname_force);
}

#define ASCENTOS_USER_STACK_TOP 0x00007FFFF0000000ULL

#endif
