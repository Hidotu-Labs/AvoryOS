#include "lockdiag_internal.h"

#if LOCKDIAG

static volatile uint8_t probe_seq;
static volatile uint8_t probe_ack[MAX_CPUS];
static volatile uint64_t probe_rip[MAX_CPUS];
static volatile uint64_t probe_rsp[MAX_CPUS];
static volatile uint64_t probe_rflags[MAX_CPUS];

static void ld_pad(uint64_t v, int width) {
  char buf[24];
  int i = (int)sizeof(buf);
  do {
    buf[--i] = (char)('0' + (v % 10));
    v /= 10;
  } while (v != 0 && i > 0);
  int digits = (int)sizeof(buf) - i;
  while (digits++ < width && i > 0)
    buf[--i] = ' ';
  ld_emit(&buf[i], (size_t)(sizeof(buf) - (size_t)i));
}

/* comm is 16 bytes and not guaranteed NUL terminated, and a corrupted one must
 * not take the report down with it. */
void ld_comm(const char *comm) {
  ld_str("'");
  if (comm) {
    for (int i = 0; i < 16 && comm[i]; i++) {
      char c = comm[i];
      char out = (c >= 0x20 && c < 0x7F) ? c : '?';
      ld_emit(&out, 1);
    }
  }
  ld_str("'");
}

const char *state_name(thread_state_t s) {
  switch (s) {
  case THREAD_RUNNING:
    return "RUNNING";
  case THREAD_READY:
    return "READY";
  case THREAD_BLOCKED:
    return "BLOCKED";
  case THREAD_SLEEPING:
    return "SLEEPING";
  case THREAD_DEAD:
    return "DEAD";
  case THREAD_ZOMBIE:
    return "ZOMBIE";
  default:
    return "?";
  }
}

/* --- owner shadow stacks (LOCKDIAG_OWNER) ------------------------------- */

#if LOCKDIAG_OWNER

void lockdiag_hold_note(const void *lock, uint64_t ip) {
  struct cpu_info *c = cpu_get_current();
  if (!c || c->cpu_id >= MAX_CPUS)
    return;
  holds_t *h = &g_holds[c->cpu_id];
  int d = h->depth;
  if (d >= (int)(sizeof(h->locks) / sizeof(h->locks[0])))
    return;
  h->locks[d] = lock;
  h->ips[d] = ip;
  h->depth = d + 1;
}

void lockdiag_hold_drop(const void *lock) {
  struct cpu_info *c = cpu_get_current();
  if (!c || c->cpu_id >= MAX_CPUS)
    return;
  holds_t *h = &g_holds[c->cpu_id];
  /* Normally the innermost entry is the one being released; scanning covers
   * the error paths that unwind out of order. */
  for (int i = h->depth - 1; i >= 0; i--) {
    if (h->locks[i] != lock)
      continue;
    for (int j = i; j < h->depth - 1; j++) {
      h->locks[j] = h->locks[j + 1];
      h->ips[j] = h->ips[j + 1];
    }
    h->depth--;
    return;
  }
}

static void dump_holds(uint32_t cpu) {
  const holds_t *h = &g_holds[cpu];
  if (h->depth <= 0)
    return;
  ld_str("\n[LOCKDIAG]   holds(innermost first):");
  for (int i = h->depth - 1; i >= 0; i--) {
    ld_str(" lock@");
    ld_hex((uint64_t)h->locks[i]);
    ld_str("<-");
    ld_hex(h->ips[i]);
  }
}
#else
static void dump_holds(uint32_t cpu) { (void)cpu; }
#endif /* LOCKDIAG_OWNER */

/* --- probe IPI ---------------------------------------------------------- */

void probe_isr(struct registers *regs) {
  struct cpu_info *c = cpu_get_current();
  if (!c || c->cpu_id >= MAX_CPUS)
    return;
  probe_rip[c->cpu_id] = regs->rip;
  probe_rsp[c->cpu_id] = regs->rsp;
  probe_rflags[c->cpu_id] = regs->rflags;
  /* Answering is proof of life on its own: the scheduler arms the LAPIC timer
   * one-shot per deadline, so a core that is merely idle could still be
   * between fallback ticks when its heartbeat is checked.  The idle loops
   * re-arm a 1 s fallback tick, but this stamp is what makes a quiet machine
   * distinguishable from a wedged one without waiting for that tick. */
  __atomic_store_n(&hb_tsc[c->cpu_id], rdtsc(), __ATOMIC_RELAXED);
  __atomic_store_n(&probe_ack[c->cpu_id],
                   __atomic_load_n(&probe_seq, __ATOMIC_RELAXED),
                   __ATOMIC_RELEASE);
}

/* probe_seq wraps at 256.  A core that answered a *newer* probe by the time
 * this waiter looks has still proven it can take interrupts, so an ack at or
 * after `seq` (mod 256) counts.  Comparing with == missed that ack whenever
 * two cores probed concurrently and the target stored the newer sequence,
 * which named a healthy core as hung. */
static inline bool probe_ack_reached(uint8_t ack, uint8_t seq) {
  return (int8_t)(ack - seq) >= 0;
}

uint64_t lockdiag_probe_cpus(uint32_t timeout_ms) {
  struct cpu_info *self = cpu_get_current();
  uint64_t mask = 0;
  if (!self)
    return 0;
  if (self->cpu_id < MAX_CPUS)
    mask |= 1ULL << self->cpu_id;
  if (!probe_vector_state)
    return mask;

  uint8_t seq = __atomic_add_fetch(&probe_seq, 1, __ATOMIC_RELAXED);
  uint32_t count = cpu_get_count();
  lapic_send_ipi_all_but_self(probe_vector_state);

  uint64_t mhz = tsc_get_mhz();
  uint64_t deadline = mhz ? rdtsc() + LOCKDIAG_TICKS_PER_MS(mhz) * timeout_ms : 0;
  uint64_t spins = deadline ? 0 : 200000000ULL;

  for (uint32_t i = 0; i < count && i < MAX_CPUS; i++) {
    if (i == self->cpu_id)
      continue;
    struct cpu_info *c = cpu_get_info(i);
    if (!c || (c->status != CPU_STATUS_ONLINE && c->status != CPU_STATUS_BSP))
      continue;
    while (!probe_ack_reached(
        (uint8_t)__atomic_load_n(&probe_ack[i], __ATOMIC_ACQUIRE), seq)) {
      if (deadline) {
        if (rdtsc() > deadline)
          break;
      } else if (--spins == 0) {
        break;
      }
      hal_cpu_relax();
    }
    if (probe_ack_reached(
            (uint8_t)__atomic_load_n(&probe_ack[i], __ATOMIC_ACQUIRE), seq))
      mask |= 1ULL << i;
  }
  return mask;
}

/* --- report ------------------------------------------------------------- */

/* Best-effort unwind of a CPU's kernel stack: the most recent words that look
 * like kernel return addresses.  Without frame pointers this is the only
 * unwind that does not need the target to cooperate, and the target is exactly
 * the CPU that cannot cooperate. */
static void dump_stack(uint64_t low, uint64_t high, int max_entries) {
  int shown = 0;
  uint64_t *kpml4 = vmm_get_kernel_pml4();
  uint64_t last_page = ~0ULL;
  ld_str("\n[LOCKDIAG]   stack:");
  /* stack_top is the exclusive end of the allocation. */
  for (uint64_t a = high & ~7ULL; a > low && a - low >= 8 &&
                                  shown < max_entries;) {
    a -= 8;
    uint64_t page = a & ~0xFFFULL;
    if (page != last_page) {
      if (!kpml4 || vmm_virt_to_phys(kpml4, page) == 0)
        break;
      last_page = page;
    }
    uint64_t v = *(const volatile uint64_t *)a;
    /* Below the image base is data or stale stack litter, never a frame. */
    if (v >= (uint64_t)__kernel_text_start &&
        v < (uint64_t)__kernel_text_end) {
      ld_str(" ");
      ld_hex(v);
      shown++;
    }
  }
  if (!shown)
    ld_str(" (none)");
}

/* Suspended threads have a saved RSP: start there, not at the oldest
 * syscall frames at the top of the stack. Only print actual text addresses. */
void dump_parked_stack(const struct thread *t) {
  if (!t->stack_base || t->stack_size < 8 || t->rsp < t->stack_base ||
      t->rsp >= t->stack_base + t->stack_size)
    return;
  uint64_t *kpml4 = vmm_get_kernel_pml4();
  uint64_t last_page = ~0ULL;
  ld_str("\n[LOCKDIAG]   parked-stack (newest first):");
  unsigned shown = 0;
  uint64_t high = t->stack_base + t->stack_size - 8;
  for (uint64_t a = (t->rsp + 7) & ~7ULL; a <= high && shown < 16; a += 8) {
    uint64_t page = a & ~0xFFFULL;
    if (page != last_page) {
      if (!kpml4 || vmm_virt_to_phys(kpml4, page) == 0)
        break;
      last_page = page;
    }
    uint64_t v = *(const volatile uint64_t *)a;
    if (v >= (uint64_t)__kernel_text_start && v < (uint64_t)__kernel_text_end) {
      ld_str(" "); ld_hex(v); shown++;
    }
  }
  if (!shown) ld_str(" (none)");
}

#define LOCKDIAG_USER_FRAMES 24
#define LOCKDIAG_USER_SCAN_WORDS 1024
struct lockdiag_user_frame {
  uint64_t ip, offset, slot;
  char module[48];
};
struct lockdiag_user_wait {
  uint64_t rsp;
  struct lockdiag_user_frame frames[LOCKDIAG_USER_FRAMES];
  unsigned count, word_count;
  uint32_t words[4];
};

/* Never switch CR3, fault in a page or acquire vmm_lock in the reporter.
 * mm->lock is held by the collector to stabilize VMAs; a raw, RAM-checked
 * walk reads the parked process rather than the reporting CPU's mappings.
 * A concurrent COW can still make a sample stale: this is diagnostic only. */
static bool lockdiag_user_read(const struct thread *t, uint64_t addr,
                               void *out, unsigned bytes) {
  if (!addr || addr > 0x00007FFFFFFFFFFFULL ||
      (bytes != 4 && bytes != 8) || (addr & (bytes - 1)))
    return false;
  struct vma *v = vma_find(&t->mm->vmas, addr);
  if (!v || !(v->prot & 1) || v->end - addr < bytes)
    return false;
  uint64_t entries[4] = {0};
  uint64_t phys = vmm_debug_walk(t->cr3, addr, entries);
  if (!phys || !pmm_is_managed(phys & ~0xFFFULL))
    return false;
  for (unsigned i = 0; i < 4; i++) {
    if (!(entries[i] & PAGE_FLAG_USER))
      return false;
    if ((i == 1 || i == 2) && (entries[i] & PAGE_FLAG_PS))
      break;
  }
  const void *src = (const void *)(uintptr_t)(phys + pmm_get_hhdm_offset());
  if (bytes == 4)
    *(uint32_t *)out = *(const volatile uint32_t *)src;
  else
    *(uint64_t *)out = *(const volatile uint64_t *)src;
  return true;
}

static void lockdiag_user_add_frame(const struct thread *t,
                                    struct lockdiag_user_wait *sample,
                                    uint64_t ip, uint64_t slot) {
  if (!ip || ip > 0x00007FFFFFFFFFFFULL ||
      sample->count >= LOCKDIAG_USER_FRAMES)
    return;
  struct vma *v = vma_find(&t->mm->vmas, ip);
  if (!v || !(v->prot & 4))
    return;
  for (unsigned i = 0; i < sample->count; i++)
    if (sample->frames[i].ip == ip)
      return;
  struct lockdiag_user_frame *f = &sample->frames[sample->count++];
  f->ip = ip;
  f->slot = slot;
  f->offset = ip - v->start + v->offset;
  vfs_node_t *node = v->file_node;
  const char *name = vfs_node_is_alive(node) ? node->name : "<anonymous>";
  unsigned i = 0;
  for (; i + 1 < sizeof(f->module) && name[i]; i++) {
    char c = name[i];
    f->module[i] = c >= 0x20 && c < 0x7F ? c : '?';
  }
  f->module[i] = '\0';
}

/* tid_lock pins the thread and its mm. Only try the mm lock: a hung owner
 * must never hang the reporter. Snapshot into fixed storage, then drop it
 * before slow serial output. No application state is modified. */
static bool lockdiag_collect_user_wait(const struct thread *t,
                                       struct lockdiag_user_wait *sample) {
  sample->count = sample->word_count = 0;
  sample->rsp = t->last_syscall_user_rsp;
  if (!t->mm || !t->cr3 || !t->in_syscall ||
      t->state != THREAD_BLOCKED || !spinlock_try_acquire(&t->mm->lock))
    return false;
  lockdiag_user_add_frame(t, sample, t->last_syscall_user_rip, 0);
  uint64_t sp = sample->rsp;
  if (sp && sp <= 0x00007FFFFFFFFFFFULL) {
    sp = (sp + 7) & ~7ULL;
    for (unsigned i = 0; i < LOCKDIAG_USER_SCAN_WORDS &&
                         sample->count < LOCKDIAG_USER_FRAMES; i++) {
      uint64_t ip;
      if (!lockdiag_user_read(t, sp + i * 8ULL, &ip, 8))
        break;
      lockdiag_user_add_frame(t, sample, ip, sp + i * 8ULL);
    }
  }
  if (t->in_futex_wait) {
    uint64_t addr = t->last_syscall_args[0];
    for (unsigned i = 0; i < 4; i++) {
      if (!lockdiag_user_read(t, addr + i * 4ULL, &sample->words[i], 4))
        break;
      sample->word_count++;
    }
  }
  spinlock_release(&t->mm->lock);
  return true;
}

void dump_user_wait(const struct thread *t) {
  struct lockdiag_user_wait sample;
  if (!lockdiag_collect_user_wait(t, &sample)) {
    ld_str("\n[LOCKDIAG]   user-wait: unavailable (not parked in syscall or mm busy)");
    return;
  }
  ld_str("\n[LOCKDIAG]   user-wait rsp="); ld_hex(sample.rsp);
  if (sample.word_count) {
    ld_str(" futex-words (sampled, starting at uaddr)=");
    for (unsigned i = 0; i < sample.word_count; i++) {
      if (i) ld_str(",");
      ld_hex(sample.words[i]);
    }
    /* FUTEX_WAIT / WAIT_BITSET sleep only while the word still equals the
     * expected value. If it no longer does, whoever changed it should have
     * woken us, so a changed word on a parked waiter is a lost wake-up (or a
     * waker that never ran), not an ordinary wait. */
    unsigned fop = (unsigned)(t->last_syscall_args[1] & 0x7f);
    if ((fop == 0 || fop == 9) &&
        sample.words[0] != (uint32_t)t->last_syscall_args[2]) {
      ld_str(" >>> WORD CHANGED since wait (expected ");
      ld_hex((uint32_t)t->last_syscall_args[2]);
      ld_str("): waiter was not woken <<<");
    }
  }
  ld_str("\n[LOCKDIAG]   user-code candidates (stack scan, not an unwind):");
  for (unsigned i = 0; i < sample.count; i++) {
    const struct lockdiag_user_frame *f = &sample.frames[i];
    ld_str("\n[LOCKDIAG]     "); ld_hex(f->ip);
    ld_str(" "); ld_str(f->module);
    ld_str(" file+"); ld_hex(f->offset);
    ld_str(" stack-slot="); ld_hex(f->slot);
  }
  if (!sample.count) ld_str(" (none mapped executable)");
}

/* Bounded sanitized path print for the poll snapshot (written by the owner
 * thread in its own syscall context; a concurrent update can only tear one
 * entry, so cap the scan and replace non-printables). */
static void ld_poll_path(const char *p) {
  ld_str(" path='");
  if (p) {
    for (int i = 0; i < 47 && p[i]; i++) {
      char c = p[i];
      char out = (c >= 0x20 && c < 0x7F) ? c : '?';
      ld_emit(&out, 1);
    }
  }
  ld_str("'");
}

/* Poll snapshot for a blocked poll/ppoll/epoll waiter: which fds it sleeps
 * on. Join stalls park Main in futex while workers park in poll/recv; the
 * fd + path names which peer or pipe never became ready. */
void dump_poll_wait(const struct thread *t) {
  uint64_t nfds = t->last_poll_nfds;
  if (!nfds)
    return;
  ld_str(" [poll nfds=");
  ld_dec(nfds > 64 ? 64 : nfds);
  unsigned n = nfds > 4 ? 4 : (unsigned)nfds;
  for (unsigned i = 0; i < n; i++) {
    ld_str(" fd");
    ld_dec(i);
    ld_str("=");
    if (t->last_poll_fds[i] < 0)
      ld_str("-");
    else
      ld_dec((uint64_t)(int64_t)t->last_poll_fds[i]);
    ld_str(" ev=");
    ld_hex((uint64_t)(uint16_t)t->last_poll_events[i]);
    ld_poll_path(t->last_poll_paths[i]);
  }
  if (nfds > n) {
    ld_str(" ... +");
    ld_dec(nfds - n);
    ld_str(" more");
  }
  ld_str("]");
}

/* FD + byte-count for blocked read/write-family syscalls: identifies which
 * cache/log file a join worker is stuck writing (ext4/journal/NVMe path). */
void dump_fd_wait(const struct thread *t) {
  uint64_t n = t->last_syscall_num;
  if (n != 0 && n != 1 && n != 17 && n != 18)
    return; /* read, write, pread64, pwrite64 */
  uint64_t fd = t->last_syscall_args[0] & 0xFFFFFFFFULL;
  char path[128] = {0};
  uint64_t inode = 0;
  uint64_t fd_flags = 0, node_flags = 0;
  bool sampled = false;
  if (t->files && fd < t->files->capacity && spinlock_try_acquire(&t->files->lock)) {
    vfs_node_t *node = t->files->fds[fd];
    if (vfs_node_is_alive(node)) {
      inode = node->inode;
      fd_flags = t->files->fd_flags[fd];
      node_flags = node->flags;
      const char *name = t->files->fd_paths[fd] &&
                          t->files->fd_paths[fd]->value[0] ?
                          t->files->fd_paths[fd]->value : node->name;
      unsigned i = 0;
      for (; i + 1 < sizeof(path) && name[i]; i++) {
        char c = name[i];
        path[i] = c >= 0x20 && c < 0x7F ? c : '?';
      }
      path[i] = '\0';
      sampled = true;
    }
    spinlock_release(&t->files->lock);
  }
  ld_str(" [fd=");
  ld_dec(fd);
  ld_str(" count=");
  ld_dec(t->last_syscall_args[2]);
  if (t->in_syscall) {
    uint64_t now = rdtsc(), mhz = tsc_get_mhz();
    ld_str(" syscall_ms=");
    ld_dec(mhz && now > t->last_io_started_tsc
               ? (now - t->last_io_started_tsc) / LOCKDIAG_TICKS_PER_MS(mhz)
               : 0);
  }
  if (n == 17 || n == 18) {
    ld_str(" offset="); ld_dec(t->last_syscall_args[3]);
  }
  if (sampled) {
    ld_str(" inode="); ld_dec(inode);
    ld_str(" path='"); ld_str(path); ld_str("'");
    ld_str(" fd_flags="); ld_hex(fd_flags);
    ld_str(" node_flags="); ld_hex(node_flags);
    ld_str(" (sampled)");
  }
  ld_str("]");
}

void dump_thread(const struct thread *t) {
  if (!t) {
    ld_str(" (no thread)");
    return;
  }
  ld_str("tid=");
  ld_dec(t->tid);
  ld_str(" tgid=");
  ld_dec(t->tgid);
  ld_str(" comm=");
  ld_comm(t->comm);
  ld_str(" state=");
  ld_str(state_name(t->state));
  if (t->last_kernel_func || t->last_subsystem) {
    ld_str("\n[LOCKDIAG]   ktrack=");
    ld_str(t->last_subsystem ? t->last_subsystem : "?");
    ld_str(" ");
    ld_str(t->last_kernel_file ? t->last_kernel_file : "?");
    ld_str(":");
    ld_dec(t->last_kernel_line);
    ld_str(" ");
    ld_str(t->last_kernel_func ? t->last_kernel_func : "?");
  }
  if (t->last_syscall_num) {
    ld_str(" last-syscall=");
    ld_dec(t->last_syscall_num);
    ld_str(" ret=");
    ld_dec((uint64_t)t->last_syscall_ret);
  }
}

void dump_cpu(uint32_t id, uint64_t ack_mask, uint64_t now_tsc,
                     uint64_t mhz) {
  struct cpu_info *c = cpu_get_info(id);
  struct cpu_info *self = cpu_get_current();
  if (!c)
    return;

  ld_str("\n[CPU ");
  ld_pad(id, 2);
  ld_str("] status=");
  ld_dec(c->status);
  ld_str(" ticks=");
  ld_dec(__atomic_load_n(&hb_ticks[id], __ATOMIC_RELAXED));

  uint64_t last = __atomic_load_n(&hb_tsc[id], __ATOMIC_RELAXED);
  if (last && mhz && now_tsc > last) {
    ld_str(" last-tick=");
    ld_dec(cycles_to_ms(now_tsc - last, mhz));
    ld_str("ms-ago");
  }

  bool acked = (ack_mask & (1ULL << id)) != 0;
  bool reporting = self && id == self->cpu_id;
  if (reporting)
    ld_str("\n[LOCKDIAG]   reporting core (alive by construction; its own RIP"
           " is not sampled)");
  if (acked && !reporting) {
    ld_str("\n[LOCKDIAG]   PROBE-ACK rip=");
    ld_hex(probe_rip[id]);
    ld_str(" rsp=");
    ld_hex(probe_rsp[id]);
    ld_str(" IF=");
    ld_str((probe_rflags[id] & 0x200ULL) ? "1" : "0");
  } else if (!acked) {
    ld_str("\n[LOCKDIAG]   PROBE-UNANSWERED: not executing kernel code with "
           "interrupts enabled (spinning in a critical section, or dead)");
  }

  /* What this core was waiting for when it stopped answering.  This is the one
   * datum that turns "spinning in a critical section" into a name: the call
   * site resolves to the function that took the object's lock, e.g.
   * virtq_submit_internal -> vq->lock, wait_queue_wake_all -> the queue's lock. */
  {
    const spin_wait_t *w = &g_spin_wait[id];
    if (__atomic_load_n(&w->active, __ATOMIC_ACQUIRE) && w->lock) {
      ld_str("\n[LOCKDIAG]   WAITING-ON lock=");
      ld_hex(w->lock);
      ld_str(" at=");
      ld_hex(w->ip);
      uint64_t since = w->since_tsc;
      if (since && mhz && now_tsc > since) {
        ld_str(" for=");
        ld_dec(cycles_to_ms(now_tsc - since, mhz));
        ld_str("ms");
      }
    }
  }

  ld_str("\n[LOCKDIAG]   cur ");
  dump_thread(c->current_thread);
  dump_holds(id);

  for (int s = 0; s < LOCKDIAG_SPOT_COUNT; s++) {
    if (!__atomic_load_n(&g_spots[s].depth, __ATOMIC_RELAXED))
      continue;
    if (__atomic_load_n(&g_spots[s].owner_cpu, __ATOMIC_RELAXED) != id)
      continue;
    ld_str("\n[LOCKDIAG]   HOLDS ");
    ld_str(lockdiag_spot_name(s));
    ld_str(" held=");
    {
      /* The report snapshots now_tsc first; a lock retaken after that would
       * wrap the subtraction into a ~2^64-cycle "held" time. */
      uint64_t tk = __atomic_load_n(&g_spots[s].taken_tsc, __ATOMIC_RELAXED);
      ld_dec(tk && tk < now_tsc ? cycles_to_ms(now_tsc - tk, mhz) : 0);
    }
    ld_str("ms taken-from=");
    ld_hex(__atomic_load_n(&g_spots[s].taken_ip, __ATOMIC_RELAXED));
  }

  if (c->stack_top) {
    uint64_t low = c->stack_top - CPU_STACK_SIZE;
    const struct thread *cur = c->current_thread;
    if (cur && cur->stack_base && cur->stack_size &&
        c->stack_top > cur->stack_base &&
        c->stack_top <= cur->stack_base + cur->stack_size) {
      low = cur->stack_base;
    }
    dump_stack(low, c->stack_top, 32);
  }
}

#endif /* LOCKDIAG */
