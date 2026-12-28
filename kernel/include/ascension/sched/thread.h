/* struct thread and the state it embeds. */
#ifndef SCHED_THREAD_H
#define SCHED_THREAD_H

#include <ascension/cpu/features.h>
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

#include <ascension/sched/fd_table.h>
#include <ascension/sched/mm_struct.h>
#include <ascension/sched/signal_defs.h>

struct syscall_regs;
struct cgroupfs_group;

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
  /* Fastpath identity cache and flags placed in the first cache line.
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
  uint64_t stack_base __attribute__((aligned(64)));
  uint64_t stack_size;
  thread_state_t state;
  bool waiting_for_child;       // Blocked specifically inside wait4().
  bool adopted_orphan;          // Reparented here when its own parent exited.
  uint64_t wakeup_ticks;
  /* Optional exact form of wakeup_ticks, set by sched_set_wakeup_ns(). Only
   * honoured while wakeup_ticks is its ceiling, so code that rewrites
   * wakeup_ticks alone never inherits a stale value. */
  uint64_t wakeup_ns;
  /* Where the last file fault window ended: a fault landing exactly there is
   * sequential and gets a larger window (vmm_map_file_cluster()). */
  uint64_t file_fault_next;
  uint32_t file_fault_pages; /* window of the last clustered file fault */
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
  /* Its place in that tree. A waker clears wakeup_ticks before it takes the
   * runqueue lock; sorting by that field put later sleepers in the wrong place
   * and they woke seconds late. */
  uint64_t deadline_ns;
  bool deadline_queued;
  struct fd_table *files;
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
  bool reap_requested;         // Same lock: asked for while reap_queued was set
  /* Set by process_do_exit() from just before it publishes ZOMBIE/DEAD until
   * its final yield: the scheduler keeps such a thread on its CPU, because a
   * ZOMBIE/DEAD thread that is switched out is never run again. */
  bool exit_finishing;
  bool reap_remove_runqueue;   // Remote exit_group victim still needs unlink
  bool killed;                 // Sticky terminal kill (cannot be overwritten by RUNNING/BLOCKED)
  /* Set by an exit_group() that waits for this group leader to leave its
   * hold: the leader may finish the current one but not start another. */
  bool hold_stop;
  /* Nested sched_hold_enter() scopes. Written by the thread itself only. */
  uint32_t kernel_hold;
  /* sched_file_hold_enter(): the call may finish before the thread dies, but
   * its sleeps are interrupted and file_hold_expired ends it by force. */
  /* exit_group() ended this leader and its parent may collect it. `state` can
   * lose that for a moment: the leader may still be running and store RUNNING
   * over it. Protected by tid_lock. */
  bool zombie_published;
  bool file_hold;
  bool file_hold_expired;
  uint64_t killed_ms;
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
  /* prctl(PR_SPEC_INDIRECT_BRANCH): PR_SPEC_DISABLE or PR_SPEC_FORCE_DISABLE
   * asks for a branch predictor barrier around this task; 0 is the default. */
  uint8_t spec_indirect_branch;
  uint8_t fpu_streak; /* recent slices that used the FPU, see fpu_switch_to() */
  uint16_t fpu_cpu; /* CPU id + 1 whose registers last held fpu_state; 0: none */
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
  /* CPU time in TSC cycles, written by the CPU that runs the thread; see
   * sched/core/sched_cputime.c, which also owns the acct_ fields. */
  uint64_t utime_cycles;
  uint64_t stime_cycles;
  /* CPU time of reaped members, transferred to a remaining group member
   * under tid_lock. Process CPU clocks must not go backwards after join. */
  uint64_t reaped_utime_cycles;
  uint64_t reaped_stime_cycles;
  /* CPU time of the children this thread waited for, under tid_lock. */
  uint64_t children_utime_cycles;
  uint64_t children_stime_cycles;
  uint64_t acct_seen_user;     /* recent cycles whose mode was seen */
  uint64_t acct_seen_system;
  uint64_t acct_cgroup_user;   /* not yet passed on to the cgroup */
  uint64_t acct_cgroup_system;
  uint32_t acct_budget;        /* cycles that pay for timestamps */
  uint64_t acct_fault_rip;     /* where the last fault returned to, */
  uint64_t acct_fault_rcx;     /* see sched_cputime_tick_point() */
  bool acct_exact;             /* kernel entries and exits are timestamped */
  bool acct_system;            /* mode since the last timestamp */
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
  uint32_t tlb_defer_cpu; // CPU id + 1 holding our queued flushes, 0 if none
  uint32_t tlb_drain_cpu; // CPU id + 1 whose flushes we are carrying out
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
  uint64_t last_io_started_tsc; /* raw, only hang reports convert it */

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
  /* /proc/PID/oom_score_adj, same in every thread of a process; tid_lock. */
  int16_t oom_score_adj;
  int16_t oom_score_adj_min; /* lowest value allowed without privilege */
  /* Signals this thread is asleep in rt_sigtimedwait() for. They are blocked,
   * so whoever queues one must look here to know that it has to wake it. */
  uint64_t sigwait_mask;
  /* Saved XSAVE/FPU state. Must stay last: threads are allocated with only
   * cpu_fpu_area_size bytes of it (THREAD_ALLOC_SIZE), so never use its
   * sizeof, or that of struct thread, to copy or clear one. */
  uint8_t fpu_state[CPU_FPU_AREA_MAX] __attribute__((aligned(64)));
};

#define THREAD_ALLOC_SIZE (offsetof(struct thread, fpu_state) + cpu_fpu_area_size)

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
_Static_assert(sizeof(struct thread) ==
                   offsetof(struct thread, fpu_state) + CPU_FPU_AREA_MAX,
               "fpu_state must be the last field of struct thread");

#endif
