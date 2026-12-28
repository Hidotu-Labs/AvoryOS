/* Shared by sys_ptrace.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_PROCESS_SYS_PTRACE_INTERNAL_H
#define SRC_SYSCALLS_PROCESS_SYS_PTRACE_INTERNAL_H

#include <ascension/syscalls/sys_ptrace.h>
#include <ascension/syscalls/syscall.h>
#include <ascension/cpu/features.h>
#include <ascension/cpu/fpu.h>
#include "../../include/arch/uaccess.h"
#include "../../include/linux/errno.h"
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>
#include <ascension/mm/zram.h>
#include <ascension/mm/tlb_shootdown.h>
#include <ascension/sched/capability.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/sched_internal.h>
#include "../../smp/smp.h"
#define PTRACE_O_TRACEFORK (1ULL << 1)
#define PTRACE_O_TRACEVFORK (1ULL << 2)
#define PTRACE_O_TRACECLONE (1ULL << 3)
#define PTRACE_O_TRACEEXEC (1ULL << 4)
#define PTRACE_O_TRACEVFORKDONE (1ULL << 5)
#define PTRACE_O_TRACEEXIT (1ULL << 6)
#define PTRACE_EVENT_STOP 128
#define SIGKILL_NUM 9
#define SIGSTOP_NUM 19
#define SI_USER_CODE 0
#define USER_REG_COUNT 27
#define USER_REG_BYTES (USER_REG_COUNT * sizeof(uint64_t))

struct ptrace_syscall_info {
  uint8_t op;
  uint8_t reserved;
  uint16_t flags;
  uint32_t arch;
  uint64_t instruction_pointer;
  uint64_t stack_pointer;
  union {
    struct {
      uint64_t nr;
      uint64_t args[6];
    } entry;
    struct {
      int64_t rval;
      uint8_t is_error;
    } exit;
    struct {
      uint64_t nr;
      uint64_t args[6];
      uint32_t ret_data;
      uint32_t reserved2;
    } seccomp;
  } data;
};

extern spinlock_t tid_lock;
extern struct thread *global_thread_list;

extern bool ptrace_ever_used;
void user_regs_to_syscall(const uint64_t in[USER_REG_COUNT],
                                 struct syscall_regs *r,
                                 struct thread *t);
void user_regs_to_isr(const uint64_t in[USER_REG_COUNT],
                             struct registers *r, struct thread *t);
uint64_t sys_ptrace(uint64_t request, uint64_t pid, uint64_t addr,
                           uint64_t data, uint64_t a4, uint64_t a5);

#endif
