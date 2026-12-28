#include "sys_process_internal.h"

#define PR_SET_NAME 15
#define PR_GET_NAME 16

// sys_uname
struct utsname {
  char sysname[65];
  char nodename[65];
  char release[65];
  char version[65];
  char machine[65];
  char domainname[65];
};

uint64_t sys_uname(uint64_t buf_ptr, uint64_t a1, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  struct utsname result = {0};
  struct utsname *buf = &result;
  if (!buf_ptr)
    return (uint64_t)-14; // EFAULT

  strcpy(buf->sysname, uname_policy_sysname(sched_get_current()));
  uts_namespace_read(sched_get_current(), buf->nodename, buf->domainname);
  strcpy(buf->release, AVORY_BUILD_VERSION);

  // uname -v: "#1 SMP <tag> <git hash>[-dirty] <UTC build time>". The build
  // ID is fixed per link, so this identifies exactly which kernel is running.
  snprintf(buf->version, sizeof(buf->version), "#1 SMP %s %s",
           AVORY_BUILD_TAG, avory_build_id);

  strcpy(buf->machine, "x86_64");
  return copy_to_user((void *)buf_ptr, &result, sizeof(result)) ? (uint64_t)-14 : 0;
}

// sys_getcpu(unsigned *cpu, unsigned *node, struct getcpu_cache *tcache)
// Returns the calling thread's current CPU index and NUMA node.
// AvoryOS has a single NUMA node (0); tcache is ignored.
uint64_t sys_getcpu(uint64_t cpu_ptr, uint64_t node_ptr, uint64_t tcache,
                            uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)tcache;
  (void)a3;
  (void)a4;
  (void)a5;

  struct cpu_info *ci = cpu_get_current();
  uint32_t cpu_id = ci ? ci->cpu_id : 0;
  uint32_t node = (uint32_t)numa_cpu_to_node(cpu_id);

  /* SMAP-safe copies (the old direct stores faulted under SMAP). */
  if (cpu_ptr &&
      copy_to_user((void *)cpu_ptr, &cpu_id, sizeof(cpu_id)) != 0)
    return (uint64_t)-14;
  if (node_ptr &&
      copy_to_user((void *)node_ptr, &node, sizeof(node)) != 0)
    return (uint64_t)-14;
  return 0;
}

uint64_t sys_uptime(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5) {
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return lapic_timer_get_ms();
}

#define PR_SPEC_INDIRECT_BRANCH 1
#define PR_SPEC_PRCTL 1
#define PR_SPEC_ENABLE 2
#define PR_SPEC_DISABLE 4
#define PR_SPEC_FORCE_DISABLE 8

uint64_t sys_prctl(uint64_t option, uint64_t arg2, uint64_t arg3,
                          uint64_t arg4, uint64_t arg5, uint64_t a5) {
  (void)arg3;
  (void)arg4;
  (void)arg5;
  (void)a5;

  struct thread *current = sched_get_current();
  if (!current)
    return (uint64_t)-1;

  switch (option) {
  case 59: // PR_SET_SYSCALL_USER_DISPATCH
    return (uint64_t)syscall_user_dispatch_configure(current, arg2, arg3,
                                                    arg4, arg5);
  case 1: // PR_SET_PDEATHSIG
    if (arg2 == 0 || (arg2 > 0 && arg2 <= 64)) {
      current->pdeath_signal = (int)arg2;
      return 0;
    }
    return (uint64_t)-22;
  case 2: // PR_GET_PDEATHSIG
    if (arg2 && vmm_is_user_addr_range_writable(arg2, sizeof(int))) {
      int sig = current->pdeath_signal;
      return copy_to_user((void *)arg2, &sig, sizeof(sig)) ? (uint64_t)-14 : 0;
    }
    return (uint64_t)-14;
  case 3: // PR_GET_DUMPABLE
    return current->mm && current->mm->nondumpable ? 0 : 1;
  case 4: // PR_SET_DUMPABLE: only 0 and 1 are valid, and reads must see the value
    if (arg2 > 1) return (uint64_t)-22; // EINVAL
    if (current->mm) current->mm->nondumpable = arg2 == 0;
    return 0;
  case PR_SET_NAME: {
    if (!arg2 || !is_user_range((const void *)arg2, 1))
      return (uint64_t)-14; // EFAULT

    char name[16];
    long copied = strncpy_from_user(name, (const char *)arg2, sizeof(name));
    if (copied < 0)
      return (uint64_t)-14; // EFAULT
    name[15] = '\0';
    memcpy(current->comm, name, 16);
    return 0;
  }
  case PR_GET_NAME: {
    if (!arg2 || !is_user_range((const void *)arg2, 16))
      return (uint64_t)-14; // EFAULT

    char out[16];
    strncpy(out, current->comm, 16);
    out[15] = '\0';
    return copy_to_user((void *)arg2, out, 16) ? (uint64_t)-14 : 0;
  }
  case 7: case 8: case 23: case 24: case 27: case 28:
    return capability_prctl(current, option, arg2, arg3, arg4, arg5);
  case 13: // PR_GET_TIMING
    return 0;
  case 14: // PR_SET_TIMING
    return 0;
  case 19: // PR_GET_ENDIAN
    if (arg2 && is_user_range((const void *)arg2, sizeof(int))) {
      int endian = 1; // PR_ENDIAN_LITTLE
      return copy_to_user((void *)arg2, &endian, sizeof(endian)) ? (uint64_t)-14 : 0;
    }
    return (uint64_t)-14;
  case 20: // PR_SET_ENDIAN
    return (arg2 == 1) ? 0 : (uint64_t)-22;
  case 21: // PR_GET_SECCOMP
    return seccomp_mode(current);
  case 22: // PR_SET_SECCOMP
    if (arg2 != 2) return (uint64_t)-22;
    return (uint64_t)seccomp_control(1, 0, arg3);
  case 25: // PR_GET_TSC
    if (arg2 && is_user_range((const void *)arg2, sizeof(int))) {
      int tsc = 1; // PR_TSC_ENABLE
      return copy_to_user((void *)arg2, &tsc, sizeof(tsc)) ? (uint64_t)-14 : 0;
    }
    return (uint64_t)-14;
  case 26: // PR_SET_TSC
    return 0;
  case 29: // PR_SET_TIMERSLACK
    return 0;
  case 30: // PR_GET_TIMERSLACK
    return 50000; // 50 microseconds
  case 35: { // PR_SET_MM (0x23)
    if (!current->mm)
      return 0;
    if (arg2 == 8 /* PR_SET_MM_ARG_START */) {
      current->mm->arg_start = arg3;
    } else if (arg2 == 9 /* PR_SET_MM_ARG_END */) {
      current->mm->arg_end = arg3;
    }
    return 0;
  }
  case 36: // PR_SET_CHILD_SUBREAPER
    return 0;
  case 37: // PR_GET_CHILD_SUBREAPER
    if (arg2 && vmm_is_user_addr_range_writable(arg2, sizeof(int))) {
      int subreaper = 0;
      return copy_to_user((void *)arg2, &subreaper, sizeof(subreaper)) ? (uint64_t)-14 : 0;
    }
    return (uint64_t)-14;
  case 38: // PR_SET_NO_NEW_PRIVS
    if (arg2 != 1 || arg3 || arg4 || arg5) return (uint64_t)-22;
    __atomic_store_n(&current->no_new_privs, true, __ATOMIC_RELEASE);
    return 0;
  case 39: // PR_GET_NO_NEW_PRIVS
    if (arg2 || arg3 || arg4 || arg5) return (uint64_t)-22;
    return __atomic_load_n(&current->no_new_privs, __ATOMIC_ACQUIRE);
  case 41: // PR_SET_THP_DISABLE
    return 0;
  case 42: // PR_GET_THP_DISABLE
    return 0;
  case 47:
    return capability_prctl(current, option, arg2, arg3, arg4, arg5);
  case 40: { // PR_GET_TID_ADDRESS: pointer width follows the caller ABI.
    uint64_t value = (uint64_t)current->tid_address;
    if (current->seccomp_compat_dispatch) {
      uint32_t narrow = (uint32_t)value;
      return copy_to_user((void *)arg2, &narrow, sizeof(narrow)) ? (uint64_t)-14 : 0;
    }
    return copy_to_user((void *)arg2, &value, sizeof(value)) ? (uint64_t)-14 : 0;
  }
  case 52: // PR_GET_SPECULATION_CTRL
    if (arg2 != PR_SPEC_INDIRECT_BRANCH || !cpu_has_ibpb_flag)
      return 0; // PR_SPEC_NOT_AFFECTED
    if (cpu_ibpb_always)
      return PR_SPEC_DISABLE;
    return PR_SPEC_PRCTL | (current->spec_indirect_branch
                                ? current->spec_indirect_branch
                                : PR_SPEC_ENABLE);
  case 53: // PR_SET_SPECULATION_CTRL
    if (arg2 != PR_SPEC_INDIRECT_BRANCH || !cpu_has_ibpb_flag)
      return 0;
    if (arg3 == PR_SPEC_ENABLE) {
      if (cpu_ibpb_always ||
          current->spec_indirect_branch == PR_SPEC_FORCE_DISABLE)
        return (uint64_t)-1; // EPERM
      current->spec_indirect_branch = 0;
      return 0;
    }
    if (arg3 != PR_SPEC_DISABLE && arg3 != PR_SPEC_FORCE_DISABLE)
      return (uint64_t)-34; // ERANGE
    if (current->spec_indirect_branch != PR_SPEC_FORCE_DISABLE)
      current->spec_indirect_branch = (uint8_t)arg3;
    return 0;
  case 55: // PR_SET_TAGGED_ADDR_CTRL
    return 0;
  case 56: // PR_GET_TAGGED_ADDR_CTRL
    return 0;
  case 0x59616d61: // PR_SET_PTRACER
    return 0;
  case 0x53564d41: // PR_SET_VMA
    return 0;
  case 0x41555856: { // PR_GET_AUXV (Linux 6.4+)
    if (!arg2 || !arg3)
      return (uint64_t)-14; // EFAULT
    if (!current->mm)
      return 0;

    static const uint64_t fallback_auxv[] = {
        6 /* AT_PAGESZ */, 4096,
        17 /* AT_CLKTCK */, 100,
        33 /* AT_SYSINFO_EHDR */, 0x700000000000ULL,
        0 /* AT_NULL */, 0
    };

    const void *src = (current->mm->auxv_count > 0)
                          ? (const void *)current->mm->saved_auxv
                          : (const void *)fallback_auxv;
    size_t aux_bytes = (current->mm->auxv_count > 0)
                           ? (current->mm->auxv_count * sizeof(uint64_t))
                           : sizeof(fallback_auxv);

    size_t to_copy = (arg3 < aux_bytes) ? (size_t)arg3 : aux_bytes;
    if (!vmm_is_user_addr_range_writable(arg2, to_copy))
      return (uint64_t)-14; // EFAULT
    if (copy_to_user((void *)arg2, src, to_copy))
      return (uint64_t)-14; // EFAULT
    return (uint64_t)to_copy;
  }
  case 0x50544344: { // TEMPORARY "PTCD": dump TSC probe stats (syscall profiler)
    tsc_probe_dump();
    return 0;
  }
  case 0x50544352: { // TEMPORARY "PTCR": reset TSC probe stats before a launch
    tsc_probe_reset();
    return 0;
  }
  default: {
    char opt_str[32];
    snprintf(opt_str, sizeof(opt_str), "option=0x%llx", (unsigned long long)option);
    sysdiag_record_unimplemented_feature("prctl", opt_str, current, -22);
    return (uint64_t)-22; // EINVAL
  }
  }
}

// sys_umask
uint64_t sys_umask(struct syscall_regs *regs) {
  uint32_t mask = (uint32_t)regs->rdi;
  struct thread *t = sched_get_current();
  if (!t)
    return 0;

  uint32_t old_mask = t->umask;
  t->umask = mask & 0777;
  return old_mask;
}

// sys_getuid
uint64_t sys_getuid(struct syscall_regs *regs) {
  (void)regs;
  struct thread *t = sched_get_current();
  if (!t)
    return 0;
  return t->uid;
}

// sys_getgid
uint64_t sys_getgid(struct syscall_regs *regs) {
  (void)regs;
  struct thread *t = sched_get_current();
  if (!t)
    return 0;
  return t->gid;
}

// sys_geteuid
uint64_t sys_geteuid(struct syscall_regs *regs) {
  (void)regs;
  struct thread *t = sched_get_current();
  if (!t)
    return 0;
  return t->euid;
}

// sys_getegid
uint64_t sys_getegid(struct syscall_regs *regs) {
  (void)regs;
  struct thread *t = sched_get_current();
  if (!t)
    return 0;
  return t->egid;
}

// sys_getresuid
uint64_t sys_getresuid(struct syscall_regs *regs) {
  uint32_t *ruid_ptr = (uint32_t *)regs->rdi;
  uint32_t *euid_ptr = (uint32_t *)regs->rsi;
  uint32_t *suid_ptr = (uint32_t *)regs->rdx;

  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;

  if (ruid_ptr) {
    if (!is_user_range(ruid_ptr, sizeof(uint32_t)) ||
        copy_to_user(ruid_ptr, &t->uid, sizeof(uint32_t)) != 0)
      return (uint64_t)-14;
  }
  if (euid_ptr) {
    if (!is_user_range(euid_ptr, sizeof(uint32_t)) ||
        copy_to_user(euid_ptr, &t->euid, sizeof(uint32_t)) != 0)
      return (uint64_t)-14;
  }
  if (suid_ptr) {
    if (!is_user_range(suid_ptr, sizeof(uint32_t)) ||
        copy_to_user(suid_ptr, &t->suid, sizeof(uint32_t)) != 0)
      return (uint64_t)-14;
  }

  return 0;
}

// sys_getresgid
uint64_t sys_getresgid(struct syscall_regs *regs) {
  uint32_t *rgid_ptr = (uint32_t *)regs->rdi;
  uint32_t *egid_ptr = (uint32_t *)regs->rsi;
  uint32_t *sgid_ptr = (uint32_t *)regs->rdx;

  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;

  if (rgid_ptr) {
    if (!is_user_range(rgid_ptr, sizeof(uint32_t)) ||
        copy_to_user(rgid_ptr, &t->gid, sizeof(uint32_t)) != 0)
      return (uint64_t)-14;
  }
  if (egid_ptr) {
    if (!is_user_range(egid_ptr, sizeof(uint32_t)) ||
        copy_to_user(egid_ptr, &t->egid, sizeof(uint32_t)) != 0)
      return (uint64_t)-14;
  }
  if (sgid_ptr) {
    if (!is_user_range(sgid_ptr, sizeof(uint32_t)) ||
        copy_to_user(sgid_ptr, &t->sgid, sizeof(uint32_t)) != 0)
      return (uint64_t)-14;
  }

  return 0;
}

// sys_setresuid
uint64_t sys_setresuid(struct syscall_regs *regs) {
  uint32_t ruid = (uint32_t)regs->rdi, euid = (uint32_t)regs->rsi;
  uint32_t suid = (uint32_t)regs->rdx;
  struct thread *t = sched_get_current();
  if (!t) return (uint64_t)-1;
  uint32_t old_uid = t->uid, old_euid = t->euid, old_suid = t->suid;
  if (!capability_has(t, CAP_SETUID)) {
    if (ruid != UINT32_MAX && ruid != t->uid && ruid != t->euid && ruid != t->suid) return (uint64_t)-1;
    if (euid != UINT32_MAX && euid != t->uid && euid != t->euid && euid != t->suid) return (uint64_t)-1;
    if (suid != UINT32_MAX && suid != t->uid && suid != t->euid && suid != t->suid) return (uint64_t)-1;
  }
  if (ruid != UINT32_MAX) t->uid = ruid;
  if (euid != UINT32_MAX) t->euid = euid;
  if (suid != UINT32_MAX) t->suid = suid;
  t->fsuid = t->euid;
  capability_uid_changed(t, old_uid, old_euid, old_suid);
  return 0;
}

// sys_setresgid
uint64_t sys_setresgid(struct syscall_regs *regs) {
  uint32_t rgid = (uint32_t)regs->rdi, egid = (uint32_t)regs->rsi;
  uint32_t sgid = (uint32_t)regs->rdx;
  struct thread *t = sched_get_current();
  if (!t) return (uint64_t)-1;
  if (!capability_has(t, CAP_SETGID)) {
    if (rgid != UINT32_MAX && rgid != t->gid && rgid != t->egid && rgid != t->sgid) return (uint64_t)-1;
    if (egid != UINT32_MAX && egid != t->gid && egid != t->egid && egid != t->sgid) return (uint64_t)-1;
    if (sgid != UINT32_MAX && sgid != t->gid && sgid != t->egid && sgid != t->sgid) return (uint64_t)-1;
  }
  if (rgid != UINT32_MAX) t->gid = rgid;
  if (egid != UINT32_MAX) t->egid = egid;
  if (sgid != UINT32_MAX) t->sgid = sgid;
  t->fsgid = t->egid;
  return 0;
}

// sys_setuid (syscall 105)
uint64_t sys_setuid(struct syscall_regs *regs) {
  uint32_t uid = (uint32_t)regs->rdi;
  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;
  uint32_t old_uid = t->uid, old_euid = t->euid, old_suid = t->suid;
  if (capability_has(t, CAP_SETUID)) {
    t->uid = t->euid = t->suid = t->fsuid = uid;
  } else if (uid == t->uid || uid == t->suid) {
    t->euid = t->fsuid = uid;
  } else {
    return (uint64_t)-1;
  }
  capability_uid_changed(t, old_uid, old_euid, old_suid);
  thread_update_fastpath_state(t);
  return 0;
}

// sys_setgid (syscall 106)
uint64_t sys_setgid(struct syscall_regs *regs) {
  uint32_t gid = (uint32_t)regs->rdi;
  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;
  if (capability_has(t, CAP_SETGID)) {
    t->gid = t->egid = t->sgid = t->fsgid = gid;
  } else if (gid == t->gid || gid == t->sgid) {
    t->egid = t->fsgid = gid;
  } else {
    return (uint64_t)-1;
  }
  thread_update_fastpath_state(t);
  return 0;
}

// sys_setreuid (syscall 113)
uint64_t sys_setreuid(struct syscall_regs *regs) {
  uint32_t ruid = (uint32_t)regs->rdi;
  uint32_t euid = (uint32_t)regs->rsi;
  struct thread *t = sched_get_current();
  if (!t)
    return (uint64_t)-1;
  uint32_t old_uid = t->uid, old_euid = t->euid, old_suid = t->suid;

  if (!capability_has(t, CAP_SETUID)) {
    if (ruid != UINT32_MAX && ruid != t->uid && ruid != t->euid)
      return (uint64_t)-1;
    if (euid != UINT32_MAX && euid != t->uid && euid != t->euid && euid != t->suid)
      return (uint64_t)-1;
  }

  if (ruid != UINT32_MAX) {
    t->uid = ruid;
  }
  if (euid != UINT32_MAX) {
    t->euid = euid;
  }
  if (ruid != UINT32_MAX || (euid != UINT32_MAX && euid != t->uid)) {
    t->suid = t->euid;
  }
  t->fsuid = t->euid;
  capability_uid_changed(t, old_uid, old_euid, old_suid);
  thread_update_fastpath_state(t);
  return 0;
}
