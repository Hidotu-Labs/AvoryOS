#ifndef SCHED_H
#define SCHED_H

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
#include <ascension/sched/thread.h>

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
  uint32_t parent_pid; /* tgid of the parent */
  uint32_t pgid;
  uint32_t sid;
  bool is_kthread;
  uint8_t job_stop_signal;
  thread_state_t state;
  uint64_t runtime_total;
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

/* The table's arrays move when it grows, and any thread sharing the table can
 * make it grow. Always go through t->files; a copy of an array pointer goes
 * stale. A lockless reader that loses the race reads a retired array, which
 * stays allocated until the table is destroyed. The capacity is published
 * last, so an index below it is valid for the pointers loaded afterwards. */
static inline uint32_t thread_fd_capacity(const struct thread *t) {
  return t && t->files ? __atomic_load_n(&t->files->capacity, __ATOMIC_ACQUIRE)
                       : 0;
}

static inline bool fd_in_range(const struct thread *t, int64_t fd) {
  return fd >= 0 && (uint64_t)fd < thread_fd_capacity(t);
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
/* While a thread is inside a hold it owns something the whole system waits
 * for (a disk command slot, the journal). exit_group(), execve() and a cgroup
 * freeze must not take it off the CPU for good there: only the thread itself
 * can give the resource back in time, since the reaper may be waiting for the
 * same journal. They take effect once the outermost hold ends. Holds nest,
 * and every sched_critical_enter() scope is one. The outermost enter does not
 * return if the thread has been killed. */
void sched_hold_enter(void);
void sched_hold_exit(void);
/* The same for a file system call or a page fault, which holds references to
 * files and folders on its stack: a thread that dies there keeps a mount busy
 * and a deleted file's blocks allocated for good. Unlike a storage hold it
 * may sleep on something that never comes (a pipe, a FUSE server), so
 * thread_has_pending_signal() is true while someone waits for it to end, and
 * after FILE_HOLD_LIMIT_MS the thread dies where it is. Does not nest; returns
 * whether the caller has to call sched_file_hold_exit(). */
#define FILE_HOLD_LIMIT_MS 5000u
bool sched_file_hold_enter(void);
void sched_file_hold_exit(void);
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
void sched_signal_timer_changed(void);
uint64_t posix_timer_next_ms(void);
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
/* Idle loop only: wait briefly for work before halting. True: look again. */
bool sched_idle_poll(struct cpu_info *cpu);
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

/* PID 1's orphan fallback auto-reaps orphans it is not waiting for at exit.
 * An init that blocks SIGCHLD (systemd reads it from a signalfd and reaps
 * through pidfds) collects every child itself, so they must stay waitable. */
static inline bool sched_init_collects_children(const struct thread *init) {
  return (init->signal_mask & (1ULL << (SIGCHLD - 1))) != 0;
}

/* The fallback covers orphans only. A child PID 1 created itself stays a
 * zombie until it is waited for, however late: init cannot be inside wait4()
 * at every moment one of its children happens to exit. */
static inline bool sched_init_drops_child(const struct thread *parent,
                                          const struct thread *child) {
  return (parent->tgid == 1 || parent->tid == 1) && child->adopted_orphan &&
         !sched_init_collects_children(parent);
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
/* Memory of the process that thread tid belongs to, or NULL. Release it with
 * mm_put(). */
struct mm_struct *sched_pin_mm(uint32_t tid, uint64_t *cr3);
bool sched_get_mem_usage(uint32_t tid, uint64_t *virt_bytes,
                         uint64_t *resident_bytes, uint64_t *swap_bytes);
bool sched_get_mem_snapshot(uint32_t tid, uint64_t *virt_bytes,
                            uint64_t *resident_bytes);
/* The same, but up to a second old. Counting walks all page tables, too much
 * for files that monitors read for every process again and again. */
bool sched_get_mem_recent(uint32_t tid, uint64_t *virt_bytes,
                          uint64_t *resident_bytes);
size_t sched_read_thread_auxv(uint32_t tid, uint32_t offset, uint32_t size,
                              uint8_t *buffer);
/* /proc/<pid>/cmdline backing store: copies out of the argv snapshot taken at
 * exec.  Returns bytes copied (0 once past the end / no argv recorded). */
size_t sched_read_thread_cmdline(uint32_t tid, uint32_t offset, uint32_t size,
                                 uint8_t *buffer);
/* Total readable length of that snapshot, or 0 if there is none. */
size_t sched_thread_cmdline_size(uint32_t tid);
size_t mm_read_remote(struct mm_struct *mm, uint64_t cr3, uint64_t remote,
                      void *buffer, size_t length);
int sched_get_mount_snapshot(uint32_t tid, vfs_mount_info_t *mounts, int count);
bool sched_get_nth_thread_tid(uint32_t index, uint32_t *tid);
/* Live members only; copy IDs/count under tid_lock without exposing pointers. */
uint32_t sched_get_group_threads(uint32_t tgid, uint32_t index, uint32_t *tid);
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

/* Inside a storage hold, or a file hold that may still finish. */
static inline bool sched_thread_held(const struct thread *t) {
  return __atomic_load_n(&t->kernel_hold, __ATOMIC_SEQ_CST) != 0 ||
         (__atomic_load_n(&t->file_hold, __ATOMIC_SEQ_CST) &&
          !__atomic_load_n(&t->file_hold_expired, __ATOMIC_SEQ_CST));
}
/* Killed, and free to die right now (see sched_hold_enter). */
static inline bool sched_thread_killed(const struct thread *t) {
  return t && __atomic_load_n(&t->killed, __ATOMIC_ACQUIRE) &&
         !sched_thread_held(t);
}
/* The state a killed thread ends in. */
static inline uint8_t sched_dead_state(const struct thread *t) {
  return t->zombie_published ? THREAD_ZOMBIE : THREAD_DEAD;
}
static inline bool sched_thread_is_zombie(const struct thread *t) {
  return t->state == THREAD_ZOMBIE || t->zombie_published;
}
/* Sleep about one tick. Never overwrites a terminal state that another CPU
 * has just published for the caller. */
void sched_nap_tick(struct thread *self);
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

/* Load averages over 1, 5 and 15 minutes with SCHED_LOAD_SHIFT fraction bits.
 * A kernel thread calls sched_update_load() about every SCHED_LOAD_MS. */
#define SCHED_LOAD_SHIFT 11
#define SCHED_LOAD_MS 5000u
void sched_update_load(void);
void sched_get_load(uint64_t load[3]);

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
void sched_request_zombie_memory(void);

int alloc_fd(struct thread *t);
void fd_release_reserved(struct thread *t, int fd);

/*
 * Returns true if the calling thread has an actionable unmasked signal.
 * Used by blocking syscalls to break out of their wait loops and return
 * -EINTR, allowing signal delivery before re-entering the syscall.
 */
/* Timed sleep until an absolute lapic_timer_get_ns() value. */
static inline void sched_set_wakeup_ns(struct thread *t, uint64_t deadline_ns) {
  t->wakeup_ns = deadline_ns;
  t->wakeup_ticks = deadline_ns / 1000000ULL + (deadline_ns % 1000000ULL != 0);
}

/* Get ready to sleep until a lapic_timer_get_ticks() value; sched_yield() next.
 * The wake time must be set before the state: a tick that preempts a SLEEPING
 * thread without one takes it off the CPU with nothing left to wake it. */
static inline void sched_prepare_sleep(struct thread *t, uint64_t wake_tick) {
  t->wakeup_ticks = wake_tick;
  __atomic_store_n(&t->state, THREAD_SLEEPING, __ATOMIC_RELEASE);
}

/* The time a timed sleeper is due, in nanoseconds. */
static inline uint64_t sched_wakeup_due_ns(const struct thread *t) {
  uint64_t ns = t->wakeup_ns;
  uint64_t ticks = t->wakeup_ticks;
  if (ns && ns / 1000000ULL + (ns % 1000000ULL != 0) == ticks)
    return ns;
  return ticks > UINT64_MAX / 1000000ULL ? UINT64_MAX : ticks * 1000000ULL;
}

static inline bool thread_has_pending_signal(struct thread *t) {
  if (__builtin_expect(!t, 0)) return false;
  /* Fast path: 99.999% of cycles have neither pending signals nor ptrace stops.
   * Return immediately without loading signal_mask or computing unmaskable sets. */
  /* A pending group stop (job_stop_signal set by a sibling thread) must kick
   * this thread out of blocking syscalls so it parks at user return. */
  if (__builtin_expect(t->pending_signals == 0, 1))
    return __builtin_expect(t->ptrace_stop_pending || t->job_stop_signal ||
                            t->killed || t->hold_stop, 0);
  if (t->ptrace_stop_pending || t->job_stop_signal || t->killed ||
      t->hold_stop)
    return true;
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
