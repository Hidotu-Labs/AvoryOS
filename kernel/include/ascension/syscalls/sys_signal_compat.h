/* Linux i386 signal frames, used by sys_signal_compat.c. These frames must
 * never use the x86-64 stack ABI. */
#ifndef ASCENSION_SYSCALLS_SYS_SIGNAL_COMPAT_H
#define ASCENSION_SYSCALLS_SYS_SIGNAL_COMPAT_H

struct compat_signal_stack {
  uint32_t sp, flags, size;
};
struct compat_sigcontext {
  uint32_t gs, fs, es, ds;
  uint32_t di, si, bp, sp, bx, dx, cx, ax;
  uint32_t trapno, err, ip, cs, flags, sp_at_signal, ss;
  uint32_t fpstate, oldmask, cr2;
};
struct compat_signal_context {
  uint32_t flags, link;
  struct compat_signal_stack stack;
  struct compat_sigcontext sc;
  uint32_t mask[2];
};
struct compat_legacy_frame {
  uint32_t restorer, sig;
  struct compat_sigcontext sc;
  uint8_t unused_fpstate[624];
  uint32_t extramask;
  uint8_t retcode[8];
};
struct compat_rt_frame {
  uint32_t restorer, sig, pinfo, puc;
  uint32_t info[32];
  struct compat_signal_context uc;
  uint8_t retcode[8];
};
_Static_assert(sizeof(struct compat_sigcontext) == 88, "i386 sigcontext");
_Static_assert(sizeof(struct compat_signal_context) == 116, "i386 ucontext");
_Static_assert(offsetof(struct compat_legacy_frame, extramask) == 720,
               "i386 legacy extra signal mask");
_Static_assert(offsetof(struct compat_rt_frame, uc) == 144, "i386 rt ucontext");

void signal_compat_deliver(struct registers *regs, int sig,
                                  struct thread *t, struct k_sigaction *sa,
                                  const struct kernel_siginfo *queued);

#endif
