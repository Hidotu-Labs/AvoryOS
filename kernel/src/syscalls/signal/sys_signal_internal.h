/* Shared by sys_signal.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_SIGNAL_SYS_SIGNAL_INTERNAL_H
#define SRC_SYSCALLS_SIGNAL_SYS_SIGNAL_INTERNAL_H

#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/capability.h>
// Signal Syscalls: rt_sigaction, rt_sigprocmask
#include "../../apic/lapic.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/cpu/features.h>
#include <ascension/cpu/fpu.h>
#include <ascension/cpu/isr.h>
#include <ascension/cpu/msr.h>
#include <ascension/fault/fault.h>
#include "../../hal/hal.h"
#include <ascension/sched/elf.h>
#include <ascension/fs/vfs.h>
#include "../../include/arch/uaccess.h"
#include "../../lib/string.h"
#include "../../lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/sched_internal.h>
#include <ascension/sched/jobctl.h>
#include <ascension/sched/wait.h>
#include "../../smp/smp.h"
#include <ascension/socket/epoll.h>
#include <ascension/syscalls/sys_io_shared.h>
#include <ascension/syscalls/sys_ptrace.h>
#include <ascension/syscalls/syscall.h>
#include <stddef.h>
#include <stdint.h>

#define SIG_BLOCK 0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

struct kernel_siginfo {
  int32_t si_signo;
  int32_t si_errno;
  int32_t si_code;
  int32_t __pad0;
  union {
    struct {
      uint32_t si_pid;
      uint32_t si_uid;
    } _kill;
    struct {
      uint64_t si_addr;
    } _sigfault;
    struct {
      uint64_t si_call_addr;
      int32_t si_syscall;
      uint32_t si_arch;
    } _sigsys;
    uint8_t data[112];
  };
} __attribute__((packed));

/* Keep complete x86-64 siginfo payloads: crash rethrows carry positive fault
 * codes and addresses, while SI_QUEUE carries a sigval at union offset 8. */
struct queued_siginfo {
  struct queued_siginfo *next;
  struct kernel_siginfo info;
};

struct kernel_sigaltstack {
  uint64_t ss_sp;
  int32_t ss_flags;
  uint32_t __pad;
  uint64_t ss_size;
};

struct kernel_mcontext {
  uint64_t gregs[23];
  uint64_t fpregs;
  uint64_t reserved[8];
};

struct kernel_ucontext {
  uint64_t uc_flags;
  uint64_t uc_link;
  struct kernel_sigaltstack uc_stack;
  struct kernel_mcontext uc_mcontext;
  uint64_t uc_sigmask[16];
  uint64_t fpregs_mem[64];
};

/* Staged signal frame. The first two members are the user-visible part and
 * follow Linux's rt_sigframe layout (ucontext, then siginfo, with the restorer
 * return address just below ucontext). libgcc's x86_64 signal-frame unwinder
 * reads the interrupted context at cfa + 0x28 (gregs) and the RIP at
 * cfa + 0xA8, where cfa is the ucontext address. Keep regs/mask after them and
 * never copy them to user memory: that is kernel staging only. */
struct sigframe {
  struct kernel_ucontext ucontext;
  struct kernel_siginfo info;
  struct registers regs;
  uint64_t mask;
} __attribute__((aligned(16)));
struct fpx_sw_bytes {
  uint32_t magic1;
  uint32_t extended_size;
  uint64_t xfeatures;
  uint32_t xstate_size;
  uint32_t padding[7];
};

// Signal Delivery
extern bool process_core_dump_enabled;

// Forward declarations
static bool on_sig_stack(struct thread *t, uint64_t sp);

static void
signal_frame_terminate(struct thread *current);
extern void process_dump_core(struct thread *t, struct registers *regs,
                              int sig);

// tgkill, sigaltstack, and helpers
// Forward declaration - defined after signalfd types below
void signal_notify_thread(struct thread *t, int sig);

void restore_signal_context(struct registers *regs,
                                   const struct kernel_ucontext *uc);
void fill_signal_context(struct sigframe *frame, int sig,
                                struct thread *current);
uint64_t sys_rt_sigaction(uint64_t signum, uint64_t act_ptr,
                                 uint64_t oldact_ptr, uint64_t sigsetsize,
                                 uint64_t a4, uint64_t a5);
uint64_t sys_rt_sigtimedwait(uint64_t set_ptr, uint64_t info_ptr,
                                    uint64_t timeout_ptr, uint64_t sigsetsize,
                                    uint64_t a4, uint64_t a5);
uint64_t sys_rt_sigprocmask(uint64_t how, uint64_t set_ptr,
                                   uint64_t oldset_ptr, uint64_t sigsetsize,
                                   uint64_t a4, uint64_t a5);
uint64_t sys_rt_sigpending(uint64_t set_ptr, uint64_t sigsetsize,
                                  uint64_t a2, uint64_t a3, uint64_t a4,
                                  uint64_t a5);
uint64_t sys_rt_sigsuspend(uint64_t unewset, uint64_t sigsetsize,
                                  uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_pause(uint64_t a0, uint64_t a1, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_rt_sigreturn(struct syscall_regs *sregs);
bool signal_dequeue_locked(struct thread *current, uint64_t bit,
                                  struct kernel_siginfo *info);
uint64_t sys_tgkill(uint64_t tgid, uint64_t tid, uint64_t sig,
                           uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_rt_tgsigqueueinfo(uint64_t tgid, uint64_t tid,
                                     uint64_t sig, uint64_t info,
                                     uint64_t a4, uint64_t a5);
uint64_t sys_rt_sigqueueinfo(uint64_t pid, uint64_t sig, uint64_t info,
                                   uint64_t a3, uint64_t a4, uint64_t a5);
uint64_t sys_sigaltstack(uint64_t ss_ptr, uint64_t old_ss_ptr,
                                uint64_t a2, uint64_t a3, uint64_t a4,
                                uint64_t a5);

/* Wake signalfd readers/pollers in `t` for `sig` without waking the thread
 * itself.  A consumer that blocks a signal and reads it through signalfd is
 * exactly the case signal_notify_thread's thread wakeup is skipped for, but
 * its poll()/read() still has to end.  Defined after the signalfd types. */
void signal_notify_signalfds(struct thread *t, int sig);
void signal_notify_thread(struct thread *t, int sig);

/* Signals whose default disposition is to be discarded rather than to terminate
 * or stop the process.  Both the delivery path and anyone queueing a signal have
 * to agree on this list: Linux drops such signals before they ever reach a
 * pending mask, and a pending-but-inert signal is not harmless here because a
 * blocking poll() reports EINTR for it. */
static inline bool signal_default_is_ignore(int sig) {
  return sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH;
}

static inline void signal_frame_terminate(struct thread *current) {
  /* An undeliverable signal is fatal to the process, including siblings
   * sharing the failed address space. Leaving those workers alive retains
   * the memory whose exhaustion may have prevented frame construction. */
  current->exit_status = 128 + SIGSEGV;
  sched_terminate_thread_group(current);
  process_do_exit(current->exit_status);
}

// Helper: check if the current RSP is within the alternate signal stack
static inline bool on_sig_stack(struct thread *t, uint64_t sp) {
  if (t->ss_flags & SS_DISABLE)
    return false;
  return sp >= t->ss_sp && sp < (t->ss_sp + t->ss_size);
}

#include <ascension/syscalls/sys_signal_compat.h>

#endif
