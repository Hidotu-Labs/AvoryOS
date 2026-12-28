#include "sys_ptrace_internal.h"
bool ptrace_ever_used = false;
#define PTRACE_O_MASK (0x000000ffULL | (1ULL << 20) | (1ULL << 21))
#define PTRACE_EVENT_FORK 1
#define PTRACE_EVENT_VFORK 2
#define PTRACE_EVENT_CLONE 3
#define PTRACE_EVENT_EXEC 4
#define PTRACE_EVENT_EXIT 6
#define PTRACE_SYSCALL_INFO_ENTRY 1
#define PTRACE_SYSCALL_INFO_EXIT 2
#define SIGTRAP_NUM 5
#define SI_KERNEL_CODE 128

_Static_assert(sizeof(struct ptrace_syscall_info) == 88,
               "Linux x86-64 ptrace syscall info ABI");

static void user_regs_from_syscall(uint64_t out[USER_REG_COUNT],
                                   const struct syscall_regs *r,
                                   const struct thread *t) {
  memset(out, 0, USER_REG_BYTES);
  out[0] = r->r15; out[1] = r->r14; out[2] = r->r13; out[3] = r->r12;
  out[4] = r->rbp; out[5] = r->rbx; out[6] = r->rflags;
  out[7] = r->r10; out[8] = r->r9; out[9] = r->r8; out[10] = r->rax;
  out[11] = r->rip; out[12] = r->rdx; out[13] = r->rsi; out[14] = r->rdi;
  out[15] = t->last_syscall_num; out[16] = r->rip;
  out[17] = r->user_cs; out[18] = r->rflags; out[19] = r->rsp;
  out[20] = 0x2b; out[21] = t->fs_base; out[22] = t->gs_base;
  out[23] = out[24] = out[25] = out[26] = 0;
}

static void user_regs_from_isr(uint64_t out[USER_REG_COUNT],
                               const struct registers *r,
                               const struct thread *t) {
  memset(out, 0, USER_REG_BYTES);
  out[0] = r->r15; out[1] = r->r14; out[2] = r->r13; out[3] = r->r12;
  out[4] = r->rbp; out[5] = r->rbx; out[6] = r->r11; out[7] = r->r10;
  out[8] = r->r9; out[9] = r->r8; out[10] = r->rax; out[11] = r->rcx;
  out[12] = r->rdx; out[13] = r->rsi; out[14] = r->rdi;
  out[15] = t->last_syscall_num; out[16] = r->rip; out[17] = r->cs;
  out[18] = r->rflags; out[19] = r->rsp; out[20] = r->ss;
  out[21] = t->fs_base; out[22] = t->gs_base;
}

void user_regs_to_syscall(const uint64_t in[USER_REG_COUNT],
                                 struct syscall_regs *r,
                                 struct thread *t) {
  r->r15 = in[0]; r->r14 = in[1]; r->r13 = in[2]; r->r12 = in[3];
  r->rbp = in[4]; r->rbx = in[5]; r->rflags = in[18]; r->r10 = in[7];
  r->r9 = in[8]; r->r8 = in[9]; r->rax = in[10]; r->rip = in[16];
  r->rdx = in[12]; r->rsi = in[13]; r->rdi = in[14]; r->rsp = in[19];
  if (t->ptrace_syscall_entry_stop)
    r->rax = in[15];
  t->fs_base = in[21]; t->gs_base = in[22];
}

void user_regs_to_isr(const uint64_t in[USER_REG_COUNT],
                             struct registers *r, struct thread *t) {
  r->r15 = in[0]; r->r14 = in[1]; r->r13 = in[2]; r->r12 = in[3];
  r->rbp = in[4]; r->rbx = in[5]; r->r11 = in[6]; r->r10 = in[7];
  r->r9 = in[8]; r->r8 = in[9]; r->rax = in[10]; r->rcx = in[11];
  r->rdx = in[12]; r->rsi = in[13]; r->rdi = in[14]; r->rip = in[16];
  r->cs = in[17]; r->rflags = in[18]; r->rsp = in[19]; r->ss = in[20];
  t->fs_base = in[21]; t->gs_base = in[22];
}

static void syscall_info_entry(struct thread *t, const struct syscall_regs *r) {
  struct ptrace_syscall_info info;
  memset(&info, 0, sizeof(info));
  info.op = PTRACE_SYSCALL_INFO_ENTRY;
  info.arch = 0xC000003E;
  info.instruction_pointer = r->rip;
  info.stack_pointer = r->rsp;
  info.data.entry.nr = r->rax;
  info.data.entry.args[0] = r->rdi; info.data.entry.args[1] = r->rsi;
  info.data.entry.args[2] = r->rdx; info.data.entry.args[3] = r->r10;
  info.data.entry.args[4] = r->r8; info.data.entry.args[5] = r->r9;
  memcpy(t->ptrace_syscall_info, &info, sizeof(info));
}

static void syscall_info_exit(struct thread *t, const struct syscall_regs *r) {
  struct ptrace_syscall_info info;
  memset(&info, 0, sizeof(info));
  info.op = PTRACE_SYSCALL_INFO_EXIT;
  info.arch = 0xC000003E;
  info.instruction_pointer = r->rip;
  info.stack_pointer = r->rsp;
  info.data.exit.rval = (int64_t)r->rax;
  info.data.exit.is_error = (int64_t)r->rax < 0 && (int64_t)r->rax >= -4095;
  memcpy(t->ptrace_syscall_info, &info, sizeof(info));
}

/* The stop frame remains on the tracee's kernel stack while it is blocked.
 * The tracer updates the private register snapshot and publishes the resume
 * under tid_lock before waking this loop. */
static int ptrace_stop_frame(struct registers *regs,
                             struct syscall_regs *sysregs, int signal,
                             int event, bool signal_delivery,
                             const void *siginfo) {
  struct thread *task = sched_get_current();
  if (!task)
    return -1;

  struct thread *tracer = NULL;
  spinlock_acquire(&tid_lock);
  if (!task->tracer_tid) {
    spinlock_release(&tid_lock);
    return -1;
  }
  if (sysregs)
    user_regs_from_syscall(task->ptrace_regs, sysregs, task);
  else if (regs)
    user_regs_from_isr(task->ptrace_regs, regs, task);
  task->ptrace_live_regs = regs;
  task->ptrace_live_syscall_regs = sysregs;
  task->ptrace_stop_signal = signal;
  task->ptrace_stop_event = event;
  task->ptrace_signal_delivery = signal_delivery;
  task->ptrace_stop_waited = false;
  task->ptrace_stopped = true;
  task->ptrace_stop_pending = false;
  task->ptrace_pending_event = 0;
  if (siginfo)
    memcpy(task->ptrace_siginfo, siginfo, sizeof(task->ptrace_siginfo));
  else {
    memset(task->ptrace_siginfo, 0, sizeof(task->ptrace_siginfo));
    ((int32_t *)task->ptrace_siginfo)[0] = signal;
    ((int32_t *)task->ptrace_siginfo)[2] = SI_KERNEL_CODE;
  }
  task->state = THREAD_BLOCKED;
  tracer = find_thread_by_tid_locked(task->tracer_tid);
  spinlock_release(&tid_lock);
  if (tracer)
    sched_wakeup(tracer);

  for (;;) {
    sched_yield();
    spinlock_acquire(&tid_lock);
    if (!task->ptrace_stopped) {
      int resume_signal = task->ptrace_resume_signal;
      task->ptrace_live_regs = NULL;
      task->ptrace_live_syscall_regs = NULL;
      task->ptrace_resume_signal = 0;
      spinlock_release(&tid_lock);
      return resume_signal;
    }
    task->state = THREAD_BLOCKED;
    spinlock_release(&tid_lock);
  }
}

void ptrace_syscall_enter(struct thread *task, struct syscall_regs *regs) {
  if (!task || !regs || !task->tracer_tid || !task->ptrace_syscall_trace)
    return;
  task->restore_callee_regs = 1;
  syscall_info_entry(task, regs);
  task->ptrace_syscall_entry_stop = true;
  (void)ptrace_stop_frame(NULL, regs, SIGTRAP_NUM, 0, false, NULL);
  task->ptrace_syscall_entry_stop = false;
}

void ptrace_syscall_exit(struct thread *task, struct syscall_regs *regs) {
  if (!task || !regs || !task->tracer_tid || !task->ptrace_syscall_trace)
    return;
  task->restore_callee_regs = 1;
  syscall_info_exit(task, regs);
  task->ptrace_syscall_exit_stop = true;
  (void)ptrace_stop_frame(NULL, regs, SIGTRAP_NUM, 0, false, NULL);
  task->ptrace_syscall_exit_stop = false;
}

void ptrace_user_return_stop(struct registers *regs) {
  struct thread *task = sched_get_current();
  if (!task || !regs || !task->ptrace_stop_pending)
    return;
  int event = task->ptrace_pending_event ? (int)task->ptrace_pending_event
                                         : PTRACE_EVENT_STOP;
  (void)ptrace_stop_frame(regs, NULL, SIGTRAP_NUM, event, false, NULL);
}

void ptrace_vfork_done(struct thread *parent, uint32_t child_tid) {
  if (!parent)
    return;
  spinlock_acquire(&tid_lock);
  if (parent->tracer_tid &&
      (parent->ptrace_options & PTRACE_O_TRACEVFORKDONE)) {
    parent->ptrace_message = child_tid;
    parent->ptrace_pending_event = 5; /* PTRACE_EVENT_VFORK_DONE */
    parent->ptrace_stop_pending = true;
  }
  spinlock_release(&tid_lock);
}

void ptrace_fork_event(struct syscall_regs *regs, struct thread *child,
                       uint32_t child_tid, uint64_t clone_flags) {
  struct thread *parent = sched_get_current();
  if (!parent || !child || !regs || (clone_flags & CLONE_UNTRACED))
    return;
  uint64_t event_option;
  int event;
  if (clone_flags & CLONE_VFORK) {
    event = PTRACE_EVENT_VFORK;
    event_option = PTRACE_O_TRACEVFORK;
  } else if (!(clone_flags & CLONE_THREAD) &&
             (clone_flags & 0xff) == SIGCHLD) {
    event = PTRACE_EVENT_FORK;
    event_option = PTRACE_O_TRACEFORK;
  } else {
    event = PTRACE_EVENT_CLONE;
    event_option = PTRACE_O_TRACECLONE;
  }

  spinlock_acquire(&tid_lock);
  uint32_t tracer_tid = parent->tracer_tid;
  if (!tracer_tid || !(parent->ptrace_options & event_option)) {
    spinlock_release(&tid_lock);
    return;
  }
  child->tracer_tid = tracer_tid;
  if (tracer_tid)
    __atomic_store_n(&ptrace_ever_used, true, __ATOMIC_RELEASE);
  child->ptrace_options = parent->ptrace_options;
  child->ptrace_seized = parent->ptrace_seized;
  child->ptrace_exit_waited = false;
  __atomic_or_fetch(&child->pending_signals, 1ULL << (SIGSTOP_NUM - 1), __ATOMIC_SEQ_CST);
  child->thread_directed_signals |= 1ULL << (SIGSTOP_NUM - 1);
  struct thread *tracer = find_thread_by_tid_locked(tracer_tid);
  child->signal_sender_pid[SIGSTOP_NUM - 1] =
      tracer ? (tracer->tgid ? tracer->tgid : tracer->tid) : parent->tid;
  child->signal_sender_code[SIGSTOP_NUM - 1] = SI_USER_CODE;
  parent->ptrace_message = child_tid;
  spinlock_release(&tid_lock);
  (void)ptrace_stop_frame(NULL, regs, SIGTRAP_NUM, event, false, NULL);
}

void ptrace_exec_event(struct syscall_regs *regs) {
  struct thread *task = sched_get_current();
  if (!task || !regs)
    return;
  spinlock_acquire(&tid_lock);
  if (!task->tracer_tid) {
    spinlock_release(&tid_lock);
    return;
  }
  bool event_stop = (task->ptrace_options & PTRACE_O_TRACEEXEC) != 0;
  if (event_stop) {
    task->ptrace_message = 0;
  } else {
    __atomic_or_fetch(&task->pending_signals, 1ULL << (SIGTRAP_NUM - 1), __ATOMIC_SEQ_CST);
    task->thread_directed_signals |= 1ULL << (SIGTRAP_NUM - 1);
    task->signal_sender_pid[SIGTRAP_NUM - 1] = 0;
    task->signal_sender_code[SIGTRAP_NUM - 1] = SI_KERNEL_CODE;
  }
  spinlock_release(&tid_lock);
  if (event_stop)
    (void)ptrace_stop_frame(NULL, regs, SIGTRAP_NUM, PTRACE_EVENT_EXEC, false,
                            NULL);
}

void ptrace_exit_event(struct thread *tracee, int status) {
  if (!tracee)
    return;
  spinlock_acquire(&tid_lock);
  bool event_stop = tracee->tracer_tid &&
                    (tracee->ptrace_options & PTRACE_O_TRACEEXIT);
  if (event_stop) {
    tracee->ptrace_message = tracee->termination_signal
        ? tracee->termination_signal : ((uint64_t)(status & 0xff) << 8);
  }
  spinlock_release(&tid_lock);
  if (event_stop)
    (void)ptrace_stop_frame(NULL, NULL, SIGTRAP_NUM, PTRACE_EVENT_EXIT, false,
                            NULL);
}

void ptrace_tracer_exit(struct thread *tracer) {
  if (!tracer)
    return;
  for (;;) {
    struct thread *target = NULL;
    bool wake = false;
    spinlock_acquire(&tid_lock);
    for (struct thread *t = global_thread_list; t; t = t->global_next) {
      if (t->tracer_tid != tracer->tid)
        continue;
      target = t;
      bool exit_kill = (t->ptrace_options & (1ULL << 20)) != 0;
      if (t->ptrace_stopped) {
        if (t->ptrace_live_syscall_regs)
          user_regs_to_syscall(t->ptrace_regs, t->ptrace_live_syscall_regs, t);
        if (t->ptrace_live_regs)
          user_regs_to_isr(t->ptrace_regs, t->ptrace_live_regs, t);
        t->ptrace_resume_signal = exit_kill ? SIGKILL_NUM :
            (t->ptrace_signal_delivery && t->ptrace_stop_signal != SIGSTOP_NUM
                 ? t->ptrace_stop_signal : 0);
        t->ptrace_resume_pid = tracer->tgid ? tracer->tgid : tracer->tid;
        if (t->ptrace_resume_signal && !t->ptrace_signal_delivery) {
          unsigned sig = (unsigned)t->ptrace_resume_signal;
          __atomic_or_fetch(&t->pending_signals, 1ULL << (sig - 1), __ATOMIC_SEQ_CST);
          t->thread_directed_signals |= 1ULL << (sig - 1);
          t->signal_sender_pid[sig - 1] = tracer->tgid ? tracer->tgid : tracer->tid;
          t->signal_sender_code[sig - 1] = SI_USER_CODE;
        }
        t->ptrace_stopped = false;
        wake = true;
      } else if (exit_kill) {
        __atomic_or_fetch(&t->pending_signals, 1ULL << (SIGKILL_NUM - 1), __ATOMIC_SEQ_CST);
        t->thread_directed_signals |= 1ULL << (SIGKILL_NUM - 1);
        t->signal_sender_pid[SIGKILL_NUM - 1] = tracer->tgid ? tracer->tgid : tracer->tid;
        t->signal_sender_code[SIGKILL_NUM - 1] = SI_USER_CODE;
        wake = true;
      }
      if (t->signal_sender_pid[SIGSTOP_NUM - 1] ==
          (tracer->tgid ? tracer->tgid : tracer->tid)) {
        __atomic_and_fetch(&t->pending_signals, ~(1ULL << (SIGSTOP_NUM - 1)), __ATOMIC_SEQ_CST);
        t->thread_directed_signals &= ~(1ULL << (SIGSTOP_NUM - 1));
      }
      t->tracer_tid = 0;
      t->ptrace_options = 0;
      t->ptrace_seized = false;
      t->ptrace_syscall_trace = false;
      t->ptrace_stop_pending = false;
      t->ptrace_pending_event = 0;
      break;
    }
    spinlock_release(&tid_lock);
    if (!target)
      break;
    if (wake)
      sched_wakeup(target);
  }
}

void ptrace_tracee_exit(struct thread *tracee) {
  if (!tracee)
    return;
  struct thread *tracer = NULL;
  spinlock_acquire(&tid_lock);
  if (tracee->tracer_tid) {
    tracee->ptrace_exit_waited = false;
    tracer = find_thread_by_tid_locked(tracee->tracer_tid);
  }
  spinlock_release(&tid_lock);
  if (tracer)
    sched_wakeup(tracer);
}

int ptrace_signal_delivery_stop(struct registers *regs, int signal,
                                const void *siginfo) {
  struct thread *task = sched_get_current();
  if (!task || signal == SIGKILL_NUM || !task->tracer_tid)
    return -1;
  int replacement = ptrace_stop_frame(regs, NULL, signal, 0, true, siginfo);
  if (replacement > 0 && replacement <= 64) {
    task->signal_sender_pid[replacement - 1] = task->ptrace_resume_pid;
    task->signal_sender_code[replacement - 1] = SI_USER_CODE;
  }
  return replacement;
}
