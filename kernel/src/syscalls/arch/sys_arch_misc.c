#include "sys_arch_internal.h"

// personality(persona) - syscall 135
// Only the PER_LINUX execution domain exists, with no personality flags.
// 0xffffffff queries it (systemd's LockPersonality= does this in every
// sandboxed service before installing its seccomp filter); setting PER_LINUX
// is a no-op that returns the previous value, anything else is EINVAL rather
// than silently ignored (e.g. ADDR_NO_RANDOMIZE would not take effect).
static uint64_t sys_personality(uint64_t persona, uint64_t a1, uint64_t a2,
                                uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  uint32_t p = (uint32_t)persona;
  if (p == 0xffffffffU || p == 0 /* PER_LINUX */)
    return 0;
  return (uint64_t)-22; // EINVAL
}

// time(tloc) - syscall 201
// Returns seconds since the Epoch (1970-01-01 00:00:00 UTC).
// If tloc is non-NULL, also stores the value at *tloc.
static uint64_t sys_time(uint64_t tloc_ptr, uint64_t a1, uint64_t a2,
                         uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  uint64_t ns = lapic_timer_get_ns();
  uint64_t sec = rtc_get_boot_timestamp() + (ns / 1000000000ULL);

  if (tloc_ptr) {
    if (!is_user_range((const void *)tloc_ptr, sizeof(uint64_t)) ||
        copy_to_user((void *)tloc_ptr, &sec, sizeof(sec)) != 0) {
      return (uint64_t)-14; // EFAULT
    }
  }

  return sec;
}

#define MCL_CURRENT 1
#define MCL_FUTURE 2
#define MLOCK_ONFAULT 1
#define MLOCK_UNPRIV_LIMIT (8ULL * 1024ULL * 1024ULL) /* Linux >= 5.16 default */

struct mlock_vma_range {
  uint64_t start;
  uint64_t end;
  uint64_t prot;
};

static bool mlock_snapshot_vmas(struct vma *v, struct mlock_vma_range *ranges,
                                size_t capacity, size_t *count) {
  if (!v)
    return true;
  if (!mlock_snapshot_vmas(v->left, ranges, capacity, count))
    return false;
  if (*count == capacity)
    return false;
  ranges[*count].start = v->start;
  ranges[*count].end = v->end;
  ranges[*count].prot = v->prot;
  (*count)++;
  return mlock_snapshot_vmas(v->right, ranges, capacity, count);
}

/* Validate coverage before touching any pages. Linux reports ENOMEM when an
 * mlock range contains an unmapped hole. */
static bool mlock_range_mapped(struct mm_struct *mm, uint64_t start,
                               uint64_t end) {
  uint64_t cursor = start;
  while (cursor < end) {
    struct vma *v = vma_find(&mm->vmas, cursor);
    if (!v || v->end <= cursor)
      return false;
    cursor = v->end < end ? v->end : end;
  }
  return true;
}

static uint64_t mlock_apply_range(struct thread *thread, uint64_t start,
                                  uint64_t end, bool lock_pages) {
  if (!thread || !thread->mm)
    return (uint64_t)-12; // ENOMEM
  struct mm_struct *mm = thread->mm;
  uint64_t *pml4 = thread->cr3 ? (uint64_t *)thread->cr3
                               : vmm_get_active_pml4();
  if (!mm || !pml4)
    return (uint64_t)-12; // ENOMEM

  spinlock_acquire(&mm->lock);
  bool mapped = mlock_range_mapped(mm, start, end);
  spinlock_release(&mm->lock);
  if (!mapped)
    return (uint64_t)-12; // ENOMEM

  if (lock_pages) {
    uint64_t bytes = end - start;
    if (!capability_has_init_ns(thread, CAP_IPC_LOCK)) {
      spinlock_acquire(&mm->lock);
      bool over = bytes > MLOCK_UNPRIV_LIMIT ||
                  mm->mlocked_bytes > MLOCK_UNPRIV_LIMIT - bytes;
      spinlock_release(&mm->lock);
      if (over)
        return (uint64_t)-12; // ENOMEM
    }
    struct registers synthetic_regs = {0};
    /* mlock makes the covered pages resident. Use the ordinary fault path so
     * demand-zero, file-backed, and compressed pages follow their normal
     * allocation and swap-in rules. PROT_NONE and LinuxKPI VMAs have no
     * generic fault path here; their pages are not candidates for zram. */
    for (uint64_t va = start; va < end; va += PAGE_SIZE) {
      spinlock_acquire(&mm->lock);
      struct vma *v = vma_find(&mm->vmas, va);
      bool covered = v != NULL;
      bool faultable = v && v->prot && !v->linux_vma;
      uint64_t prot = v ? v->prot : 0;
      vmm_lock_acquire_for(pml4, va);
      uint64_t *leaf = vmm_get_leaf_entry_ptr(pml4, va);
      bool resident = leaf && (*leaf & PAGE_FLAG_PRESENT);
      if (resident)
        *leaf |= PAGE_FLAG_MLOCKED;
      vmm_lock_release();
      spinlock_release(&mm->lock);
      if (!covered)
        return (uint64_t)-12;
      uint64_t fault_code = 0x4; // user read, not-present
      if (!(prot & 0x1)) {
        if (prot & 0x2)
          fault_code = 0x6; // user write, not-present
        else if (prot & 0x4)
          fault_code = 0x14; // user instruction fetch, not-present
      }
      if (faultable && !resident) {
        bool faulted = false;
        for (unsigned retry = 0; retry < 3; retry++) {
          if (vmm_handle_page_fault(va, fault_code, &synthetic_regs) != 0)
            break;
          spinlock_acquire(&mm->lock);
          vmm_lock_acquire_for(pml4, va);
          leaf = vmm_get_leaf_entry_ptr(pml4, va);
          if (leaf && (*leaf & PAGE_FLAG_PRESENT)) {
            *leaf |= PAGE_FLAG_MLOCKED;
            faulted = true;
          }
          vmm_lock_release();
          spinlock_release(&mm->lock);
          if (faulted)
            break;
        }
        if (!faulted)
          return (uint64_t)-12;
      }
    }
    spinlock_acquire(&mm->lock);
    mm->mlocked_bytes += (end - start);
    spinlock_release(&mm->lock);
  } else {
    /* Unlocking a range never faults pages in. Clear its markers under the
     * same lock order used by reclaim, so a racing compressor either sees the
     * lock or wins before munlock returns. */
    spinlock_acquire(&mm->lock);
    if (!mlock_range_mapped(mm, start, end)) {
      spinlock_release(&mm->lock);
      return (uint64_t)-12;
    }
    for (uint64_t va = start; va < end; va += PAGE_SIZE) {
      vmm_lock_acquire_for(pml4, va);
      uint64_t *leaf = vmm_get_leaf_entry_ptr(pml4, va);
      if (leaf)
        *leaf &= ~PAGE_FLAG_MLOCKED;
      vmm_lock_release();
    }
    uint64_t bytes = end - start;
    mm->mlocked_bytes = mm->mlocked_bytes > bytes ? mm->mlocked_bytes - bytes : 0;
    spinlock_release(&mm->lock);
  }
  return 0;
}

static bool mlock_bounds(uint64_t addr, uint64_t len, uint64_t *start,
                         uint64_t *end) {
  if (!len) {
    *start = *end = 0;
    return true;
  }
  if (addr > USER_SPACE_LIMIT || len > USER_SPACE_LIMIT + 1 - addr)
    return false;
  uint64_t raw_end = addr + len;
  *start = addr & ~(PAGE_SIZE - 1ULL);
  *end = (raw_end + PAGE_SIZE - 1ULL) & ~(PAGE_SIZE - 1ULL);
  return *end >= raw_end && *end <= USER_SPACE_LIMIT + 1;
}

static uint64_t sys_mlock(uint64_t addr, uint64_t len, uint64_t a2, uint64_t a3,
                          uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  struct thread *thread = sched_get_current();
  uint64_t start, end;
  if (!mlock_bounds(addr, len, &start, &end))
    return (uint64_t)-12; // ENOMEM
  return start == end ? 0 : mlock_apply_range(thread, start, end, true);
}

static uint64_t sys_munlock(uint64_t addr, uint64_t len, uint64_t a2,
                            uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  struct thread *thread = sched_get_current();
  uint64_t start, end;
  if (!mlock_bounds(addr, len, &start, &end))
    return (uint64_t)-12; // ENOMEM
  return start == end ? 0 : mlock_apply_range(thread, start, end, false);
}

static uint64_t sys_mlockall(uint64_t flags, uint64_t a1, uint64_t a2,
                             uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  struct thread *thread = sched_get_current();
  if (!thread || !thread->mm)
    return (uint64_t)-12;
  if ((flags & ~(MCL_CURRENT | MCL_FUTURE)) != 0 ||
      !(flags & (MCL_CURRENT | MCL_FUTURE)))
    return (uint64_t)-22; // EINVAL
  bool priv = capability_has_init_ns(thread, CAP_IPC_LOCK);
  if (!priv && (flags & MCL_FUTURE))
    return (uint64_t)-1; // EPERM

  struct mm_struct *mm = thread->mm;
  spinlock_acquire(&mm->lock);
  bool prior_future = mm->mlockall_future;
  /* Protect against reclaim while MCL_CURRENT pages are faulted in and
   * marked. zram checks this state under mm->lock. */
  mm->mlockall_future = true;
  size_t capacity = (size_t)mm->vmas.count;
  spinlock_release(&mm->lock);

  if (flags & MCL_CURRENT) {
    struct mlock_vma_range *ranges = NULL;
    if (capacity) {
      if (capacity > SIZE_MAX / sizeof(*ranges)) {
        spinlock_acquire(&mm->lock);
        mm->mlockall_future = prior_future;
        spinlock_release(&mm->lock);
        return (uint64_t)-12;
      }
      ranges = kmalloc(capacity * sizeof(*ranges));
      if (!ranges) {
        spinlock_acquire(&mm->lock);
        mm->mlockall_future = prior_future;
        spinlock_release(&mm->lock);
        return (uint64_t)-12;
      }
    }

    size_t count = 0;
    spinlock_acquire(&mm->lock);
    bool snapshot_ok = mlock_snapshot_vmas(mm->vmas.root, ranges, capacity,
                                           &count);
    spinlock_release(&mm->lock);
    if (!snapshot_ok) {
      kfree(ranges);
      spinlock_acquire(&mm->lock);
      mm->mlockall_future = prior_future;
      spinlock_release(&mm->lock);
      return (uint64_t)-12;
    }
    if (!priv) {
      uint64_t total_req = 0;
      for (size_t i = 0; i < count; i++) {
        if (!ranges[i].prot)
          continue;
        uint64_t seg = ranges[i].end - ranges[i].start;
        if (seg > MLOCK_UNPRIV_LIMIT - total_req) {
          kfree(ranges);
          spinlock_acquire(&mm->lock);
          mm->mlockall_future = prior_future;
          spinlock_release(&mm->lock);
          return (uint64_t)-12;
        }
        total_req += seg;
      }
    }
    for (size_t i = 0; i < count; i++) {
      if (!ranges[i].prot)
        continue;
      uint64_t ret = mlock_apply_range(thread, ranges[i].start,
                                       ranges[i].end, true);
      if (ret) {
        kfree(ranges);
        spinlock_acquire(&mm->lock);
        mm->mlockall_future = prior_future;
        spinlock_release(&mm->lock);
        return ret;
      }
    }
    kfree(ranges);
  }

  spinlock_acquire(&mm->lock);
  mm->mlockall_future = (flags & MCL_FUTURE) != 0;
  spinlock_release(&mm->lock);
  return 0;
}

static uint64_t sys_munlockall(uint64_t a0, uint64_t a1, uint64_t a2,
                               uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  struct thread *thread = sched_get_current();
  if (!thread || !thread->mm)
    return (uint64_t)-12;
  struct mm_struct *mm = thread->mm;
  uint64_t *pml4_phys = thread->cr3 ? (uint64_t *)thread->cr3
                                    : vmm_get_active_pml4();
  uint64_t *pml4 = (uint64_t *)(pmm_get_hhdm_offset() +
                                ((uint64_t)pml4_phys & PAGE_MASK));
  spinlock_acquire(&mm->lock);
  mm->mlockall_future = false;
  mm->mlocked_bytes = 0;
  vmm_lock_acquire_for(pml4_phys, 0);
  for (size_t i = 0; i < 256; i++) {
    if (!(pml4[i] & PAGE_FLAG_PRESENT))
      continue;
    uint64_t *pdpt = (uint64_t *)(pmm_get_hhdm_offset() +
                                  (pml4[i] & PAGE_MASK));
    for (size_t j = 0; j < 512; j++) {
      if (!(pdpt[j] & PAGE_FLAG_PRESENT))
        continue;
      if (pdpt[j] & PAGE_FLAG_PS) {
        pdpt[j] &= ~PAGE_FLAG_MLOCKED;
        continue;
      }
      uint64_t *pd = (uint64_t *)(pmm_get_hhdm_offset() +
                                  (pdpt[j] & PAGE_MASK));
      for (size_t k = 0; k < 512; k++) {
        if (!(pd[k] & PAGE_FLAG_PRESENT))
          continue;
        if (pd[k] & PAGE_FLAG_PS) {
          pd[k] &= ~PAGE_FLAG_MLOCKED;
          continue;
        }
        uint64_t *pt = (uint64_t *)(pmm_get_hhdm_offset() +
                                    (pd[k] & PAGE_MASK));
        for (size_t l = 0; l < 512; l++)
          pt[l] &= ~PAGE_FLAG_MLOCKED;
      }
    }
  }
  vmm_lock_release();
  spinlock_release(&mm->lock);
  return 0;
}

static uint64_t sys_mlock2(uint64_t addr, uint64_t len, uint64_t flags,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (flags & ~MLOCK_ONFAULT)
    return (uint64_t)-22; // EINVAL
  if (flags & MLOCK_ONFAULT)
    return (uint64_t)-95; // EOPNOTSUPP until nonresident range metadata exists
  struct thread *thread = sched_get_current();
  uint64_t start, end;
  if (!mlock_bounds(addr, len, &start, &end))
    return (uint64_t)-12; // ENOMEM
  return start == end ? 0 : mlock_apply_range(thread, start, end, true);
}

/* syslog(type, bufp, len) - syscall 103.
 *
 * Actions 0/1/5/6/7/8 are console-level controls (no-ops) so busybox
 * `dmesg -n <level>` (the OpenRC dmesg service) succeeds.  Actions
 * 2/3/4/9/10 are served from the klog ring buffer so `dmesg` can actually
 * read the boot log: 9/10 report the buffered size, 2/3 copy it out,
 * 4 copies it out (clear is a no-op: the ring is also exposed at
 * /proc/klog and /dev/klog, so dropping it would break those readers). */
static uint64_t sys_syslog(uint64_t type, uint64_t bufp, uint64_t len,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (!capability_has_init_ns(sched_get_current(), CAP_SYSLOG))
    return (uint64_t)-1; // EPERM
  switch (type) {
  case 0: /* SYSLOG_ACTION_CLOSE */
  case 1: /* SYSLOG_ACTION_OPEN */
  case 5: /* SYSLOG_ACTION_CLEAR */
  case 6: /* SYSLOG_ACTION_CONSOLE_OFF */
  case 7: /* SYSLOG_ACTION_CONSOLE_ON */
    return 0;
  case 8: /* SYSLOG_ACTION_CONSOLE_LEVEL */
    return len <= 8 ? 0 : (uint64_t)-22;
  case 9:  /* SYSLOG_ACTION_SIZE_UNREAD */
  case 10: /* SYSLOG_ACTION_SIZE_BUFFER */
    return (uint64_t)klog_ring_length();
  case 2: /* SYSLOG_ACTION_READ */
  case 3: /* SYSLOG_ACTION_READ_ALL */
  case 4: /* SYSLOG_ACTION_READ_CLEAR */
    if (len == 0)
      return 0;
    if (!bufp || !is_user_range((const void *)bufp, (size_t)len))
      return (uint64_t)-14; // EFAULT
    {
      size_t want = (size_t)len;
      if (want > 65536)
        want = 65536;
      uint8_t *kbuf = (uint8_t *)kmalloc(want);
      if (!kbuf)
        return (uint64_t)-12; // ENOMEM
      uint32_t got = klog_ring_read(0, (uint32_t)want, kbuf);
      int rc = got ? (copy_to_user((void *)bufp, kbuf, got) != 0 ? -14 : (int)got) : 0;
      kfree(kbuf);
      return (uint64_t)(int64_t)rc;
    }
  default:
    return (uint64_t)-38; /* ENOSYS: unknown syslog action */
  }
}

/* Minimal clock_adjtime(2) / adjtimex(2) for chronyd and NTP probes. */
static uint64_t sys_clock_adjtime(uint64_t clk_id, uint64_t tx_ptr, uint64_t a2,
                                  uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)clk_id;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  if (!tx_ptr || !vmm_is_user_addr_range_valid(tx_ptr, 208))
    return (uint64_t)-14; /* EFAULT */
  uint32_t modes = 0;
  if (copy_from_user(&modes, (const void *)tx_ptr, sizeof(modes)) != 0)
    return (uint64_t)-14;
  if (modes != 0 && modes != 0x8001 /* ADJ_OFFSET_SS_READ */) {
    struct thread *cur = sched_get_current();
    if (!cur || cur->euid != 0)
      return (uint64_t)-1; /* EPERM */
  }
  uint8_t zero[208] = {0};
  /* Keep modes cleared and return TIME_OK (0). */
  if (copy_to_user((void *)tx_ptr, zero, sizeof(zero)) != 0)
    return (uint64_t)-14;
  return 0; /* TIME_OK */
}

static uint64_t sys_adjtimex(uint64_t tx_ptr, uint64_t a1, uint64_t a2,
                             uint64_t a3, uint64_t a4, uint64_t a5) {
  return sys_clock_adjtime(0 /* CLOCK_REALTIME */, tx_ptr, a1, a2, a3, a4);
}

/* ioperm(2): direct x86 port I/O is not exposed to userspace (and /proc/ioports
 * is absent, which causes Xorg's xf86EnableIO to SIGSEGV on NULL if ioperm
 * succeeds). Returning -EPERM tells Xorg to stay on DRM/modesetting cleanly. */
static uint64_t sys_ioperm(uint64_t from, uint64_t num, uint64_t turn_on,
                           uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)from;
  (void)num;
  (void)turn_on;
  (void)a3;
  (void)a4;
  (void)a5;
  return (uint64_t)-1; /* EPERM */
}

void syscall_register_arch(void) {
  syscall_register(SYS_ARCH_PRCTL, sys_arch_prctl);
  syscall_register(SYS_SYSLOG, sys_syslog);
  syscall_register(SYS_CLOCK_GETTIME, sys_clock_gettime);
  syscall_register(SYS_CLOCK_GETRES, sys_clock_getres);
  syscall_register(SYS_CLOCK_NANOSLEEP, sys_clock_nanosleep);
  syscall_register(SYS_NANOSLEEP, sys_nanosleep);
  syscall_register(SYS_GETTIMEOFDAY, sys_gettimeofday);
  syscall_register(SYS_SETTIMEOFDAY, sys_settimeofday);
  syscall_register(159, sys_adjtimex);      /* adjtimex */
  syscall_register(173, sys_ioperm);        /* ioperm */
  syscall_register(305, sys_clock_adjtime); /* clock_adjtime */
  syscall_register(SYS_PERSONALITY, sys_personality);
  syscall_register(SYS_TIME, sys_time);
  syscall_register(SYS_MLOCK, sys_mlock);
  syscall_register(SYS_MUNLOCK, sys_munlock);
  syscall_register(SYS_MLOCKALL, sys_mlockall);
  syscall_register(SYS_MUNLOCKALL, sys_munlockall);
  syscall_register(SYS_MLOCK2, sys_mlock2);
}
