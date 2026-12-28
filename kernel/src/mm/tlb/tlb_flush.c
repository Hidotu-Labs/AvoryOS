#include "tlb_shootdown_internal.h"

/* -------------------------------------------------------------------------
 * Acknowledgement watchdog
 *
 * The ack wait below is correct only while every target can actually take the
 * IPI.  A target with IF=0 - inside a critical section, or in a non-maskable
 * window - never runs the handler, and the old code spun forever: the machine
 * appeared to freeze with a completely idle serial line and no hint of which
 * CPU was holding everyone up.  Ten seconds is orders of magnitude beyond the
 * few microseconds a healthy CPU needs to acknowledge, so exceeding it means
 * the protocol is broken.  Naming the stuck CPU (and the thread it is sitting
 * in) is worth far more than an unexplained hang.
 * ------------------------------------------------------------------------- */
#define SHOOTDOWN_TIMEOUT_MS 10000ULL

/* How many LOCKDEP notes to print before going quiet about a repeated
 * violation.  See the note in do_shootdown() for why each one is not free. */
#define LOCKDEP_NOTE_LIMIT 6

static void local_flush_for(uint64_t addr, uint16_t pcid,
                            uint64_t pml4_base);

/*
 * Global lock for shootdown serialization.
 *
 * This used to be a rawspinlock, on the theory that a holder waiting for
 * acknowledgements must stay interruptible.  That is backwards for the
 * *holder*: since C6 made syscall dispatch interruptible (syscall_entry.asm
 * runs sti), a timer tick can preempt a thread inside the ack wait, leave
 * shootdown_lock held behind a thread that is no longer running, and the
 * next CoW fault on that same CPU then spins here with interrupts masked
 * from the exception gate - the holder can never be rescheduled on the only
 * core that can run it.  Exactly that produced
 * "cpu 0 stopped taking timer ticks ... WAITING-ON lock=shootdown_lock"
 * with every other core idle.
 *
 * A spinlock_t masks interrupts from before the lock is won until release,
 * so the holder cannot be preempted.  Waiters that arrive with interrupts
 * enabled still open them while spinning (see spinlock_acquire), so a CPU
 * that becomes a target of the current holder's IPI can still answer it
 * while it waits for the lock.  The holder itself needs no interrupts - it
 * is the initiator, and cpu_needs_shootdown() never targets self.
 */
static spinlock_t shootdown_lock = SPINLOCK_INIT;
static volatile uint32_t slow_ack_log_count;

static void tlb_stat_max(uint64_t *field, uint64_t v) {
    uint64_t cur = __atomic_load_n(field, __ATOMIC_RELAXED);
    while (v > cur &&
           !__atomic_compare_exchange_n(field, &cur, v, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        /* cur reloaded by the CAS */
    }
}

/* A caller may know the global PCID for an address space that is inactive on
 * its CPU (zram reclaim is the common case). In that case INVLPG would affect
 * the caller's current PCID, not the target's cached translation. Use
 * INVPCID when available; otherwise invalidate this CPU's cache bit so the
 * scheduler forces a flushing CR3 load before that PCID runs again. */
static void local_flush_for(uint64_t addr, uint16_t pcid,
                            uint64_t pml4_base) {
    if (!cpu_has_pcid() || pcid == PCID_KERNEL || addr > USER_SPACE_LIMIT) {
        local_flush(addr, pcid);
        return;
    }

    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    bool active = (cr3 & CR3_ADDR_MASK) == (pml4_base & CR3_ADDR_MASK) &&
                  (cr3 & CR3_PCID_MASK) == pcid;
    if (active) {
        local_flush(addr, pcid);
    } else if (!pcid_flush_addr(pcid, addr)) {
        cpu_pcid_invalidate(cpu_get_current(), pcid);
    }
}

static void sd_note_caller(uint64_t ip, bool under_lock) {
    if (!ip)
        return;
    sd_caller_t *free_slot = NULL;
    for (int i = 0; i < SHOOTDOWN_CALLER_SLOTS; i++) {
        if (sd_callers[i].ip == ip) {
            __atomic_add_fetch(&sd_callers[i].total, 1, __ATOMIC_RELAXED);
            if (under_lock)
                __atomic_add_fetch(&sd_callers[i].under_vmm_lock, 1,
                                   __ATOMIC_RELAXED);
            return;
        }
        if (!free_slot && sd_callers[i].ip == 0)
            free_slot = &sd_callers[i];
    }
    if (free_slot) {
        free_slot->ip = ip;
        free_slot->total = 1;
        free_slot->under_vmm_lock = under_lock ? 1 : 0;
    }
}

static tlb_pending_t tlb_pending[TLB_MAX_CPUS][TLB_DEFER_SLOTS];
static volatile uint32_t tlb_pending_count[TLB_MAX_CPUS];
static volatile uint8_t tlb_pending_all[TLB_MAX_CPUS];
/* Drains that took requests off this CPU's list and still wait for acks. */
static volatile uint32_t tlb_inflight[TLB_MAX_CPUS];

static int tlb_self_slot(void) {
  struct cpu_info *c = cpu_get_current();
  if (!c || c->cpu_id >= TLB_MAX_CPUS)
    return -1;
  return (int)c->cpu_id;
}

/* Remember where the running thread's requests are: it can be preempted and
 * moved before it drains them. IRQs masked. */
static void tlb_note_queued(int slot) {
  struct cpu_info *c = cpu_get_current();
  if (c && c->current_thread)
    c->current_thread->tlb_defer_cpu = (uint32_t)slot + 1;
}

bool tlb_flush_deferred_idle(void) {
  int slot = tlb_self_slot();
  return slot < 0 ||
         (!__atomic_load_n(&tlb_pending_all[slot], __ATOMIC_ACQUIRE) &&
          !__atomic_load_n(&tlb_pending_count[slot], __ATOMIC_ACQUIRE) &&
          !__atomic_load_n(&tlb_inflight[slot], __ATOMIC_ACQUIRE));
}

void tlb_flush_deferred(uint64_t addr, uint64_t pml4) {
  int slot = tlb_self_slot();
  if (slot < 0) {
    /* No per-CPU area yet (early boot): a synchronous flush is safe here
     * because nothing else is running to fault against us. */
    tlb_shootdown_page_for(addr, pml4);
    return;
  }

  hal_irq_state_t flags = hal_irq_save();
  slot = tlb_self_slot(); /* the thread may have moved until here */
  tlb_note_queued(slot);
  if (__atomic_load_n(&tlb_pending_all[slot], __ATOMIC_RELAXED)) {
    hal_irq_restore(flags);
    return; /* already collapsed */
  }
  uint32_t n = __atomic_load_n(&tlb_pending_count[slot], __ATOMIC_RELAXED);

  /* A context invalidation subsumes every user-page invalidation for that
   * same page-table root. Coalesce it before the bounded queue can overflow. */
  uint64_t root = pml4 & CR3_ADDR_MASK;
  bool user_scoped = addr == TLB_SHOOTDOWN_CONTEXT ||
                     (addr != 0 && addr <= USER_SPACE_LIMIT);
  if (root && user_scoped) {
    for (uint32_t i = 0; i < n; i++) {
      uint64_t queued_addr = tlb_pending[slot][i].addr;
      uint64_t queued_root = tlb_pending[slot][i].pml4 & CR3_ADDR_MASK;
      if (queued_root == root && queued_addr == TLB_SHOOTDOWN_CONTEXT) {
        hal_irq_restore(flags);
        return;
      }
    }

    if (addr == TLB_SHOOTDOWN_CONTEXT) {
      uint32_t out = 0;
      for (uint32_t i = 0; i < n; i++) {
        uint64_t queued_addr = tlb_pending[slot][i].addr;
        uint64_t queued_root = tlb_pending[slot][i].pml4 & CR3_ADDR_MASK;
        bool same_user_root = queued_root == root && queued_addr != 0 &&
                              queued_addr <= USER_SPACE_LIMIT;
        if (!same_user_root)
          tlb_pending[slot][out++] = tlb_pending[slot][i];
      }
      n = out;
      __atomic_store_n(&tlb_pending_count[slot], n, __ATOMIC_RELAXED);
    }
  }

  if (n >= TLB_DEFER_SLOTS) {
    /* A burst of unmaps from one process needs one context flush, not a
     * machine-wide broadcast. Retain the global fallback only for mixed roots
     * or kernel mappings, where the affected translations cannot be scoped. */
    bool collapse_context = root && user_scoped;
    for (uint32_t i = 0; collapse_context && i < n; i++) {
      uint64_t queued_addr = tlb_pending[slot][i].addr;
      uint64_t queued_root = tlb_pending[slot][i].pml4 & CR3_ADDR_MASK;
      bool queued_user = queued_addr == TLB_SHOOTDOWN_CONTEXT ||
                         (queued_addr != 0 &&
                          queued_addr <= USER_SPACE_LIMIT);
      if (queued_root != root || !queued_user)
        collapse_context = false;
    }
    if (collapse_context) {
      tlb_pending[slot][0].addr = TLB_SHOOTDOWN_CONTEXT;
      tlb_pending[slot][0].pml4 = root;
      __atomic_store_n(&tlb_pending_count[slot], 1, __ATOMIC_RELAXED);
    } else {
      __atomic_store_n(&tlb_pending_all[slot], 1, __ATOMIC_RELAXED);
      __atomic_store_n(&tlb_pending_count[slot], 0, __ATOMIC_RELAXED);
    }
    hal_irq_restore(flags);
    return;
  }
  tlb_pending[slot][n].addr = addr;
  tlb_pending[slot][n].pml4 = pml4;
  __atomic_store_n(&tlb_pending_count[slot], n + 1, __ATOMIC_RELAXED);
  hal_irq_restore(flags);
}

void tlb_flush_deferred_context(uint64_t pml4) {
  tlb_flush_deferred(TLB_SHOOTDOWN_CONTEXT, pml4);
}

void tlb_flush_deferred_all(void) {
  int slot = tlb_self_slot();
  if (slot < 0) {
    tlb_shootdown_all();
    return;
  }
  hal_irq_state_t flags = hal_irq_save();
  slot = tlb_self_slot();
  tlb_note_queued(slot);
  __atomic_store_n(&tlb_pending_all[slot], 1, __ATOMIC_RELAXED);
  __atomic_store_n(&tlb_pending_count[slot], 0, __ATOMIC_RELAXED);
  hal_irq_restore(flags);
}

static void tlb_drain_done(struct thread *t, int slot) {
  hal_irq_state_t flags = hal_irq_save();
  __atomic_sub_fetch(&tlb_inflight[slot], 1, __ATOMIC_RELEASE);
  if (t)
    t->tlb_drain_cpu = 0;
  hal_irq_restore(flags);
}

/* A killed thread stops at its next preemption, even in the middle of a drain.
 * Its requests went with it, so flush everything in their place. */
void tlb_flush_deferred_abandoned(struct thread *t) {
  if (!t->tlb_drain_cpu)
    return;
  tlb_shootdown_all();
  tlb_drain_done(t, (int)t->tlb_drain_cpu - 1);
}

bool tlb_flush_deferred_drain(void) {
  int slot = tlb_self_slot();
  if (slot < 0)
    return true;

  hal_irq_state_t flags = hal_irq_save();
  slot = tlb_self_slot();
  uint8_t all = __atomic_load_n(&tlb_pending_all[slot], __ATOMIC_RELAXED);
  uint32_t n = __atomic_load_n(&tlb_pending_count[slot], __ATOMIC_RELAXED);
  /* The caller frees pages once this returns true, so its own requests must be
   * finished, not merely gone from this list. They are elsewhere if it changed
   * CPUs since queueing them, or if another thread took them and is still
   * waiting for acknowledgements. Neither can be waited for; flush again. */
  struct thread *self = cpu_get_current()->current_thread;
  uint32_t queued_on = self ? self->tlb_defer_cpu : 0;
  bool elsewhere = queued_on &&
                   (queued_on != (uint32_t)slot + 1 ||
                    __atomic_load_n(&tlb_inflight[slot], __ATOMIC_ACQUIRE));
  if (!all && n == 0 && !elsewhere) {
    if (self && (flags & SPINLOCK_RFLAGS_IF))
      self->tlb_defer_cpu = 0;
    hal_irq_restore(flags);
    return true;
  }

  if (!(flags & SPINLOCK_RFLAGS_IF)) {
    /* Interrupts are masked: waiting for remote acknowledgements here would
     * deadlock against a target sitting in another masked section (a page
     * fault handler, for instance), because such a target can never run the
     * IPI handler.  Do what this CPU needs immediately - the local
     * invalidations - and leave the remote part queued for a drain that can
     * wait.  Returning false tells the caller that page-table frames must
     * stay parked: a remote CPU may still be walking them. */
    hal_irq_restore(flags);
    if (all) {
      local_flush(TLB_SHOOTDOWN_ALL, PCID_KERNEL);
    } else {
      for (uint32_t i = 0; i < n; i++)
        local_flush(tlb_pending[slot][i].addr,
                    pcid_for_pml4(tlb_pending[slot][i].pml4));
    }
    return false;
  }

  /* Take a stable snapshot before reopening interrupts. New invalidations
   * queued while this batch waits for remote CPUs belong to the next drain;
   * they must not overwrite entries this drain is still reading. */
  tlb_pending_t requests[TLB_DEFER_SLOTS];
  for (uint32_t i = 0; i < n; i++)
    requests[i] = tlb_pending[slot][i];
  __atomic_add_fetch(&tlb_inflight[slot], 1, __ATOMIC_ACQ_REL);
  __atomic_store_n(&tlb_pending_all[slot], 0, __ATOMIC_RELAXED);
  __atomic_store_n(&tlb_pending_count[slot], 0, __ATOMIC_RELAXED);
  if (self) {
    self->tlb_defer_cpu = 0;
    self->tlb_drain_cpu = (uint32_t)slot + 1;
  }
  hal_irq_restore(flags);

  /* A context flush subsumes every page flush for that user address space.
   * Grouping a burst of unmaps this way avoids serially taking shootdown_lock
   * and waiting for the same CPUs once per page. */
  if (all || elsewhere) {
    tlb_shootdown_all();
    tlb_drain_done(self, slot);
    return true;
  }
  bool processed[TLB_DEFER_SLOTS] = {false};
  for (uint32_t i = 0; i < n; i++)
    if (!processed[i]) {
      uint64_t addr = requests[i].addr;
      uint64_t root = requests[i].pml4 & CR3_ADDR_MASK;
      bool user_page = addr != 0 && addr <= USER_SPACE_LIMIT;
      if (root && (addr == TLB_SHOOTDOWN_CONTEXT || user_page)) {
        uint32_t same_root_pages = 0;
        bool has_context = addr == TLB_SHOOTDOWN_CONTEXT;
        for (uint32_t j = i; j < n; j++) {
          uint64_t other_root = requests[j].pml4 & CR3_ADDR_MASK;
          uint64_t other_addr = requests[j].addr;
          if (other_root != root)
            continue;
          if (other_addr == TLB_SHOOTDOWN_CONTEXT) {
            has_context = true;
          } else if (other_addr != 0 && other_addr <= USER_SPACE_LIMIT) {
            same_root_pages++;
          }
        }
        if (has_context || same_root_pages > 1) {
          for (uint32_t j = i; j < n; j++) {
            uint64_t other_root = requests[j].pml4 & CR3_ADDR_MASK;
            uint64_t other_addr = requests[j].addr;
            bool other_user = other_addr == TLB_SHOOTDOWN_CONTEXT ||
                              (other_addr != 0 &&
                               other_addr <= USER_SPACE_LIMIT);
            if (other_root == root && other_user)
              processed[j] = true;
          }
          tlb_shootdown_context_for(root);
        } else {
          processed[i] = true;
          tlb_shootdown_page_for(addr, requests[i].pml4);
        }
      } else if (addr == TLB_SHOOTDOWN_CONTEXT) {
        tlb_shootdown_context_for(requests[i].pml4);
      } else {
        tlb_shootdown_page_for(addr, requests[i].pml4);
      }
    }
  tlb_drain_done(self, slot);
  return true;
}

void do_shootdown(uint64_t addr, uint16_t pcid, uint64_t pml4_base,
                        uint64_t caller_ip) {
    uint32_t cpu_count = cpu_get_count();
    if (cpu_count <= 1) {
        local_flush_for(addr, pcid, pml4_base);
        return;
    }
    /* A caller with interrupts masked cannot wait for acknowledgements.  A
     * target that is itself in an interrupt-masked section (the page-fault
     * gate enters with IF=0 and its handler runs under it) cannot receive the
     * shootdown IPI until it unmasks IRQs. Lock waiters poll requests, but
     * arbitrary critical sections need not poll: the initiator could
     * spin here forever while the target spins behind a lock this path never
     * releases.  Invalidate locally - which is what this CPU needs before it
     * re-executes the faulting access - and record the remote part for the
     * next drain that can wait (see tlb_flush_deferred_drain()). */
    if (!hal_irq_enabled()) {
        local_flush_for(addr, pcid, pml4_base);
        if (tlb_self_slot() >= 0) {
            if (addr == TLB_SHOOTDOWN_ALL)
                tlb_flush_deferred_all();
            else
                tlb_flush_deferred(addr, pml4_base);
        }
        return;
    }

    /* Parallel loaders break private library CoW pages in independent
     * address spaces. No shared IPI slots are needed for a local flush.
     * Pin self and order PTE stores before sampling scheduler state, as
     * the lock below would. The predicate also retires inactive PCIDs.
     * On any possible target, rescan under the normal sender lock. */
    bool user_scoped = (addr <= USER_SPACE_LIMIT && addr != 0) ||
                       addr == TLB_SHOOTDOWN_CONTEXT;
    if (user_scoped) {
        hal_irq_state_t flags = hal_irq_save();
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        struct cpu_info *here = cpu_get_current();
        uint64_t root = pml4_base & CR3_ADDR_MASK;
        bool is_user_root = here && root != 0 &&
                            (!here->kernel_cr3 ||
                             root != (here->kernel_cr3 & CR3_ADDR_MASK));
        if (is_user_root) {
            struct thread *cur = here->current_thread;
            if (cur && !cur->is_idle && cur->mm &&
                (cur->cr3 & CR3_ADDR_MASK) == root &&
                __atomic_load_n(&cur->mm->ref_count, __ATOMIC_ACQUIRE) == 1) {
                if (cpu_has_pcid()) {
                    for (uint32_t i = 0; i < cpu_count && i < MAX_CPUS; i++) {
                        struct cpu_info *c = cpu_get_info(i);
                        if (!c || c == here)
                            continue;
                        if (c->status != CPU_STATUS_ONLINE &&
                            c->status != CPU_STATUS_BSP)
                            continue;
                        if (pcid != PCID_KERNEL && pcid <= PCID_MAX)
                            cpu_pcid_invalidate(c, pcid);
                        else
                            cpu_pcid_invalidate_all(c);
                    }
                }
                local_flush_for(addr, pcid, pml4_base);
                hal_irq_restore(flags);
                return;
            }
        }
        bool remote = false;
        for (uint32_t i = 0; i < cpu_count && i < MAX_CPUS; i++) {
            if (cpu_needs_shootdown(cpu_get_info(i), here, addr, pcid, pml4_base)) {
                remote = true;
                break;
            }
        }
        if (!remote)
            local_flush_for(addr, pcid, pml4_base);
        hal_irq_restore(flags);
        if (!remote)
            return;
    }

    spinlock_acquire(&shootdown_lock);
    lockdiag_spot_take(LOCKDIAG_SPOT_SHOOTDOWN, 0, caller_ip);

    /* Lock contention can open interrupts and reschedule the initiator.
     * Select self and targets only once the winning acquire has masked IRQs;
     * do not carry CPU-local identity or remote CR3 observations across it. */
    struct cpu_info *self = cpu_get_current();

    /* Freeze the target set before anything is published: the predicate reads
     * live per-CPU state, and the publish/send/wait phases must all agree on
     * exactly which CPUs were told to invalidate. */
    uint64_t target_mask = 0;
    uint32_t targets = 0;
    for (uint32_t i = 0; i < cpu_count && i < MAX_CPUS; i++) {
        struct cpu_info *c = cpu_get_info(i);
        if (!c || c->cpu_id >= MAX_CPUS)
            continue;
        if (!cpu_needs_shootdown(c, self, addr, pcid, pml4_base))
            continue;
        target_mask |= 1ULL << c->cpu_id;
        targets++;
    }

    if (targets == 0) {
        local_flush_for(addr, pcid, pml4_base);
        lockdiag_spot_drop(LOCKDIAG_SPOT_SHOOTDOWN);
        spinlock_release(&shootdown_lock);
        return;
    }

    LOCKDIAG_STAT(shootdowns, 1);
    tlb_stat_add(&tlb_stats.shootdowns, 1);
    tlb_stat_add(&tlb_stats.ipis_sent, targets);
    if (addr == TLB_SHOOTDOWN_ALL)
        tlb_stat_add(&tlb_stats.broadcast_all, 1);

    /* Publish address to all target CPUs. */
    for (uint32_t i = 0; i < cpu_count && i < MAX_CPUS; i++) {
        struct cpu_info *c = cpu_get_info(i);
        if (!c || c->cpu_id >= MAX_CPUS ||
            !(target_mask & (1ULL << c->cpu_id)))
            continue;
        __atomic_store_n(&cpu_shootdown_pcid[c->cpu_id], pcid, __ATOMIC_RELEASE);
        __atomic_store_n(&cpu_shootdown_addr[c->cpu_id], addr, __ATOMIC_RELEASE);
        __atomic_store_n(&cpu_shootdown_sent_tsc[c->cpu_id], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu_shootdown_issued_tsc[c->cpu_id], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu_shootdown_entry_tsc[c->cpu_id], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu_shootdown_ack_tsc[c->cpu_id], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu_shootdown_seen_cr3[c->cpu_id], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu_shootdown_seen_tid[c->cpu_id], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu_shootdown_ack[c->cpu_id], 1, __ATOMIC_RELEASE);
    }

    /* Local flush first - overlaps with IPI delivery latency. */
    local_flush_for(addr, pcid, pml4_base);

    /* Send all IPIs in one burst. */
    for (uint32_t i = 0; i < cpu_count && i < MAX_CPUS; i++) {
        struct cpu_info *c = cpu_get_info(i);
        if (!c || c->cpu_id >= MAX_CPUS ||
            !(target_mask & (1ULL << c->cpu_id)))
            continue;
        uint64_t send_start = rdtsc();
        __atomic_store_n(&cpu_shootdown_sent_tsc[c->cpu_id], send_start,
                         __ATOMIC_RELAXED);
        lapic_send_ipi(c->apic_id, IPI_VECTOR_TLB_SHOOTDOWN);
        /* lapic_send_ipi() returns after the ICR command is written.  Record
         * this separately: in xAPIC mode it can first wait for a previous ICR
         * delivery to finish, which is sender-side time rather than target
         * interrupt latency. */
        __atomic_store_n(&cpu_shootdown_issued_tsc[c->cpu_id], rdtsc(),
                         __ATOMIC_RELAXED);
    }

    /* Rule check, deliberately printed BEFORE the wait instead of only after it
     * times out: when this is the real deadlock the machine may never print
     * again, and "CPU N started a shootdown while holding vmm_lock" is the
     * entire answer.  Every target reaches its page fault handler through
     * vmm_lock, and a fault handler cannot take an IPI (the IDT uses interrupt
     * gates), so a target that faults while we wait can never acknowledge.
     *
     * Rate limited: each note is ~150 bytes written straight to the UART, which
     * is ~13 ms at 115200 baud spent inside vmm_lock, and drivers that re-map
     * whole BARs hit this once per page.  The counter keeps counting whatever
     * the log stops showing, and it is printed by the hang report. */
    bool under_vmm_lock = self && lockdiag_self_holds_vmm_lock(self->cpu_id);
    sd_note_caller(caller_ip, under_vmm_lock);
    if (under_vmm_lock) {
        LOCKDIAG_STAT(shootdown_under_vmm_lock, 1);
        static volatile uint32_t lockdep_notes;
        uint32_t seen =
            __atomic_add_fetch(&lockdep_notes, 1, __ATOMIC_RELAXED);
        if (seen <= LOCKDEP_NOTE_LIMIT) {
            sd_note("\n[TLB] LOCKDEP: shootdown started while holding vmm_lock"
                    " initiator_cpu=");
            sd_dec(self->cpu_id);
            sd_note(" addr=");
            sd_hex(addr);
            sd_note(" targets=");
            sd_dec(targets);
            sd_note(" — a target that faults on vmm_lock cannot acknowledge"
                    " this IPI. See mm/vmm_map.c and mm/vmm_clone.c.\n");
        }
        if (seen == LOCKDEP_NOTE_LIMIT)
            sd_note("[TLB] LOCKDEP: further notes suppressed (still counted as"
                    " 'shot-down-under-vmm_lock' in the hang report).\n");
    }

    /* Wait for all acks, with a watchdog (see shootdown_stuck).  rdtsc() is
     * only meaningful once the TSC is calibrated; early boot falls back to a
     * plain iteration bound so this cannot false-positive at startup. */
    uint64_t mhz = tsc_get_mhz();
    /* mhz is TSC ticks per MICROSECOND, so a millisecond is mhz*1000 ticks.
     * Multiplying by mhz alone (as this used to) turned this "10 s" watchdog
     * into a 10 ms one, which under load can fire on a merely slow - not stuck -
     * core and halt every CPU in the machine over nothing. */
    uint64_t deadline =
        mhz ? rdtsc() + mhz * 1000ULL * SHOOTDOWN_TIMEOUT_MS : 0;
    uint64_t fallback_spins = 400000000ULL;
    uint64_t wait_start = rdtsc();
    uint64_t ack_observed_tsc[MAX_CPUS] = {0};
    uint64_t pending_mask = target_mask;
    while (pending_mask) {
        bool progress = false;
        for (uint32_t i = 0; i < cpu_count && i < MAX_CPUS; i++) {
            struct cpu_info *c = cpu_get_info(i);
            if (!c || c->cpu_id >= MAX_CPUS ||
                !(pending_mask & (1ULL << c->cpu_id)))
                continue;
            if (__atomic_load_n(&cpu_shootdown_ack[c->cpu_id],
                                __ATOMIC_ACQUIRE) == 0) {
                /* This timestamp shares the initiator's TSC with sent_tsc, so
                 * ack_us below does not depend on cross-core TSC alignment. */
                ack_observed_tsc[c->cpu_id] = rdtsc();
                pending_mask &= ~(1ULL << c->cpu_id);
                progress = true;
            }
        }
        if (!pending_mask)
            break;

        if (deadline) {
            if (rdtsc() > deadline) {
                for (uint32_t i = 0; i < cpu_count && i < MAX_CPUS; i++) {
                    struct cpu_info *c = cpu_get_info(i);
                    if (c && c->cpu_id < MAX_CPUS &&
                        (pending_mask & (1ULL << c->cpu_id)))
                        shootdown_stuck(self, c, addr);
                }
            }
        } else if (--fallback_spins == 0) {
            for (uint32_t i = 0; i < cpu_count && i < MAX_CPUS; i++) {
                struct cpu_info *c = cpu_get_info(i);
                if (c && c->cpu_id < MAX_CPUS &&
                    (pending_mask & (1ULL << c->cpu_id)))
                    shootdown_stuck(self, c, addr);
            }
        }
        if (!progress) {
            vfs_rcu_poll();
            hal_cpu_relax();
        }
    }

    uint64_t waited = rdtsc() - wait_start;
    if (mhz) {
        uint64_t waited_ns = tsc_cycles_to_ns(waited);
        tlb_stat_add(&tlb_stats.ack_wait_ns, waited_ns);
        tlb_stat_max(&tlb_stats.max_ack_wait_ns, waited_ns);

        /* mhz is TSC ticks per microsecond. */
        uint64_t waited_ms = waited / (mhz * 1000ULL);
        LOCKDIAG_STAT_MAX(shootdown_max_ack_ns, waited_ns);
        if (waited_ms > LOCKDIAG_SLOW_ACK_MS) {
            LOCKDIAG_STAT(shootdown_slow_acks, 1);
            uint32_t slow_seen = __atomic_add_fetch(&slow_ack_log_count, 1,
                                                    __ATOMIC_RELAXED);
            /* A single busy process can generate thousands of page shootdowns.
             * Keep the initial breakdown, then sample periodically; the full
             * count and worst latency remain available in lockdiag stats. */
            bool emit_detail = slow_seen <= 32 || (slow_seen & 0x1Fu) == 0;
            if (slow_seen == 33) {
                sd_note("[TLB] further SLOW ack breakdowns suppressed; "
                        "sampling every 32nd event (counter remains in stats)\n");
            }
            if (emit_detail) {
            sd_note("\n[TLB] SLOW ack wait=");
            sd_dec(waited_ms);
            sd_note("ms/");
            sd_dec(waited / mhz);
            sd_note("us kind=");
            sd_note(addr == TLB_SHOOTDOWN_ALL ? "all" :
                    addr == TLB_SHOOTDOWN_CONTEXT ? "context" : "page");
            sd_note(" addr=");
            sd_hex(addr);
            sd_note(" pml4=");
            sd_hex(pml4_base);
            sd_note(" pcid=");
            sd_hex(pcid);
            sd_note(" targets=");
            sd_dec(targets);
            sd_note(" mask=");
            sd_hex(target_mask);
            sd_note(" initiator_cpu=");
            sd_dec(self ? self->cpu_id : 0xFFFFFFFFFFFFFFFFULL);
            sd_note(" caller=");
            sd_hex(caller_ip);
            sd_note("\n");

            /* The aggregate only says that at least one target was late.
             * Break it down per core so an IPI delivery delay can be separated
             * from time spent executing the invalidation handler. */
            for (uint32_t i = 0; i < cpu_count && i < MAX_CPUS; i++) {
                struct cpu_info *c = cpu_get_info(i);
                if (!c || c->cpu_id >= MAX_CPUS ||
                    !(target_mask & (1ULL << c->cpu_id)))
                    continue;

                uint32_t id = c->cpu_id;
                uint64_t sent = __atomic_load_n(&cpu_shootdown_sent_tsc[id],
                                                __ATOMIC_RELAXED);
                uint64_t issued = __atomic_load_n(&cpu_shootdown_issued_tsc[id],
                                                  __ATOMIC_RELAXED);
                uint64_t entry = __atomic_load_n(&cpu_shootdown_entry_tsc[id],
                                                 __ATOMIC_RELAXED);
                uint64_t ack = __atomic_load_n(&cpu_shootdown_ack_tsc[id],
                                               __ATOMIC_RELAXED);
                uint64_t seen_cr3 = __atomic_load_n(&cpu_shootdown_seen_cr3[id],
                                                    __ATOMIC_RELAXED);
                uint64_t seen_tid = __atomic_load_n(&cpu_shootdown_seen_tid[id],
                                                    __ATOMIC_RELAXED);
                uint64_t seen_tgid = __atomic_load_n(&cpu_shootdown_seen_tgid[id],
                                                     __ATOMIC_RELAXED);
                uint64_t ack_seen = ack_observed_tsc[id];
                uint64_t ack_us = sent && ack_seen >= sent
                                      ? (ack_seen - sent) / mhz : 0;
                uint64_t send_us = sent && issued >= sent
                                       ? (issued - sent) / mhz : 0;
                uint64_t delivery_us = issued && entry >= issued
                                           ? (entry - issued) / mhz : 0;
                uint64_t handler_us = entry && ack >= entry ? (ack - entry) / mhz : 0;
                uint64_t rtt_us = ack && ack_seen >= ack ? (ack_seen - ack) / mhz : 0;

                uint64_t rip = __atomic_load_n(&cpu_shootdown_interrupted_rip[id], __ATOMIC_RELAXED);
                uint64_t cs = __atomic_load_n(&cpu_shootdown_interrupted_cs[id], __ATOMIC_RELAXED);
                uint64_t rflags = __atomic_load_n(&cpu_shootdown_interrupted_rflags[id], __ATOMIC_RELAXED);
                uint64_t rsp = __atomic_load_n(&cpu_shootdown_interrupted_rsp[id], __ATOMIC_RELAXED);

                sd_note("[TLB]   cpu=");
                sd_dec(id);
                sd_note(" apic=");
                sd_dec(c->apic_id);
                sd_note(" ack_us=");
                sd_dec(ack_us);
                sd_note(" (send=");
                sd_dec(send_us);
                sd_note("us delivery=");
                sd_dec(delivery_us);
                sd_note("us handler=");
                sd_dec(handler_us);
                sd_note("us rtt=");
                sd_dec(rtt_us);
                sd_note("us) cr3=");
                sd_hex(seen_cr3);
                sd_note(" tid=");
                sd_dec(seen_tid);
                sd_note(" tgid=");
                sd_dec(seen_tgid);
                if (cpu_shootdown_seen_comm[id][0]) {
                    sd_note(" comm='");
                    sd_note(cpu_shootdown_seen_comm[id]);
                    sd_note("'");
                }
                sd_note("\n");

                sd_note("[TLB]     interrupted mode=");
                if ((cs & 3) == 3) {
                    sd_note("USER");
                } else if (cs != 0) {
                    sd_note("KERNEL");
                } else {
                    sd_note("UNKNOWN");
                }
                sd_note(" rip=");
                sd_hex(rip);
                sd_note(" cs=");
                sd_hex(cs);
                sd_note(" rflags=");
                sd_hex(rflags);
                sd_note(" rsp=");
                sd_hex(rsp);
                sd_note("\n");

                if ((cs & 3) == 0 && rip != 0) {
                    bool has_stack = false;
                    for (int k = 0; k < 4; k++) {
                        if (cpu_shootdown_kernel_stack[id][k]) {
                            has_stack = true;
                            break;
                        }
                    }
                    if (has_stack) {
                        sd_note("[TLB]     stack:");
                        for (int k = 0; k < 4; k++) {
                            if (cpu_shootdown_kernel_stack[id][k]) {
                                sd_note(" ");
                                sd_hex(cpu_shootdown_kernel_stack[id][k]);
                            }
                        }
                        sd_note("\n");
                    }
                }

                uint64_t w_lock = 0, w_ip = 0, w_since = 0;
                if (lockdiag_get_spin_wait(id, &w_lock, &w_ip, &w_since)) {
                    sd_note("[TLB]     WAITING-ON lock=");
                    sd_hex(w_lock);
                    sd_note(" at=");
                    sd_hex(w_ip);
                    if (w_since && mhz && rdtsc() > w_since) {
                        sd_note(" for=");
                        sd_dec((rdtsc() - w_since) / (mhz * 1000ULL));
                        sd_note("ms");
                    }
                    sd_note("\n");
                }

                for (int s = 0; s < LOCKDIAG_SPOT_COUNT; s++) {
                    lockdiag_spot_t *sp = lockdiag_spot(s);
                    if (sp && sp->depth && sp->owner_cpu == id) {
                        sd_note("[TLB]     HOLDS ");
                        sd_note(lockdiag_spot_name(s));
                        sd_note(" taken_at=");
                        sd_hex(sp->taken_ip);
                        sd_note("\n");
                    }
                }
            }
            }
        }
    }

    lockdiag_spot_drop(LOCKDIAG_SPOT_SHOOTDOWN);
    spinlock_release(&shootdown_lock);
}
