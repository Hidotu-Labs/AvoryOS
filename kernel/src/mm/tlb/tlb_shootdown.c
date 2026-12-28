#include "tlb_shootdown_internal.h"
volatile uint64_t cpu_shootdown_addr[MAX_CPUS];
volatile uint8_t  cpu_shootdown_ack[MAX_CPUS];
/* PCID the stale translations are tagged with, or PCID_KERNEL when the
 * initiator could not tell us (it was modifying an address space other than
 * the one loaded on its own CPU). */
volatile uint16_t cpu_shootdown_pcid[MAX_CPUS];
/* Timing and execution-context snapshots for the current serialized request.
 * The initiator records both the start and return from the LAPIC send call;
 * the target records handler entry/ack on its own CPU.  This separates time
 * spent waiting to reuse the sender's ICR from time waiting for the target to
 * enter the handler.  These are diagnostic only. */
volatile uint64_t cpu_shootdown_sent_tsc[MAX_CPUS];
volatile uint64_t cpu_shootdown_issued_tsc[MAX_CPUS];
volatile uint64_t cpu_shootdown_entry_tsc[MAX_CPUS];
volatile uint64_t cpu_shootdown_ack_tsc[MAX_CPUS];
volatile uint64_t cpu_shootdown_seen_cr3[MAX_CPUS];
volatile uint64_t cpu_shootdown_seen_tid[MAX_CPUS];
volatile uint64_t cpu_shootdown_seen_tgid[MAX_CPUS];
volatile uint64_t cpu_shootdown_interrupted_rip[MAX_CPUS];
volatile uint64_t cpu_shootdown_interrupted_cs[MAX_CPUS];
volatile uint64_t cpu_shootdown_interrupted_rflags[MAX_CPUS];
volatile uint64_t cpu_shootdown_interrupted_rsp[MAX_CPUS];
volatile uint64_t cpu_shootdown_kernel_stack[MAX_CPUS][4];
char cpu_shootdown_seen_comm[MAX_CPUS][16];

/* Cost counters for /proc/tlb_stats.  Relaxed atomics: these are allowed to be
 * a few increments behind, they only need to be close enough to compare two
 * runs of the same workload. */
tlb_shootdown_stats_t tlb_stats;

void tlb_shootdown_get_stats(tlb_shootdown_stats_t *out) {
    if (!out)
        return;
    out->shootdowns = __atomic_load_n(&tlb_stats.shootdowns, __ATOMIC_RELAXED);
    out->ipis_sent = __atomic_load_n(&tlb_stats.ipis_sent, __ATOMIC_RELAXED);
    out->broadcast_all =
        __atomic_load_n(&tlb_stats.broadcast_all, __ATOMIC_RELAXED);
    out->handler_full_flushes =
        __atomic_load_n(&tlb_stats.handler_full_flushes, __ATOMIC_RELAXED);
    out->ack_wait_ns =
        __atomic_load_n(&tlb_stats.ack_wait_ns, __ATOMIC_RELAXED);
    out->max_ack_wait_ns =
        __atomic_load_n(&tlb_stats.max_ack_wait_ns, __ATOMIC_RELAXED);
}

void tlb_shootdown_reset_stats(void) {
    tlb_stats = (tlb_shootdown_stats_t){0};
}

bool cpu_needs_shootdown(struct cpu_info *cpu, struct cpu_info *self,
                                uint64_t addr, uint64_t pcid,
                                uint64_t pml4_base) {
    if (!cpu || cpu == self)
        return false;
    if (cpu->status != CPU_STATUS_ONLINE && cpu->status != CPU_STATUS_BSP)
        return false;

    /* A full invalidation, and every kernel-space mapping, can be cached by
     * any CPU whatever address space it has loaded - kernel page tables are
     * shared by all of them. */
    if (addr == TLB_SHOOTDOWN_ALL ||
        (addr > USER_SPACE_LIMIT && addr != TLB_SHOOTDOWN_CONTEXT))
        return true;

    /* A kernel page-table context is shared by every CPU, so it still needs
     * the conservative broadcast even when the target is currently idle. */
    uint64_t root = pml4_base & CR3_ADDR_MASK;
    if (cpu->kernel_cr3 &&
        root == (cpu->kernel_cr3 & CR3_ADDR_MASK))
        return true;

    /* The permanent idle thread cannot be executing a user address space.
     * The scheduler flushes PCID 0 when it loads the kernel CR3 and clears a
     * known user's cached-PCID bit here, so its next user CR3 load will flush.
     * Check this before trying queue_lock: an idle CPU can be inside scheduler
     * code with interrupts masked, and waiting for its IPI would stall every
     * synchronous shootdown even though that CPU cannot use this user mapping. */
    struct thread *published =
        __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE);
    if (published && published == cpu->idle_thread) {
      if (cpu_has_pcid()) {
        if (pcid != PCID_KERNEL && pcid <= PCID_MAX)
          cpu_pcid_invalidate(cpu, (uint16_t)pcid);
        else
          cpu_pcid_invalidate_all(cpu);
        /* Dekker check against sched_schedule()'s SEQ_CST current_thread
         * publish so an idle->user transition cannot read a stale cached bit
         * and load CR3_NOFLUSH after we skipped the IPI. */
        published = __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE);
        if (published == cpu->idle_thread)
          return false;
      } else {
        return false;
      }
    }

    /* queue_lock pairs the full current_thread/CR3 check with scheduler
     * publication for non-idle threads. If it is busy, target conservatively. */
    if (!spinlock_try_acquire(&cpu->queue_lock))
        return true;

    struct thread *running = cpu->current_thread;
    if (!running) {
        uint64_t loaded = __atomic_load_n(&cpu->active_cr3, __ATOMIC_ACQUIRE);
        spinlock_release(&cpu->queue_lock);
        if (cpu_has_pcid())
            return true; /* CPU state is not published yet: stay conservative */
        return loaded == 0 || ((loaded & CR3_ADDR_MASK) == root);
    }

    bool has_user_mm = running && !running->is_idle && running->cr3 != 0;
    bool running_target = has_user_mm &&
                          ((running->cr3 & CR3_ADDR_MASK) == root);

    if (cpu_has_pcid()) {
        if (!has_user_mm) {
            /* PCID 0 is loaded with flushing semantics on every CR3 switch;
             * other tags need their cached bit cleared before they run again.
             * When pcid == PCID_KERNEL (unknown tag), invalidate all cached
             * user PCIDs so any subsequent user CR3 load flushes. */
            if (pcid != PCID_KERNEL && pcid <= PCID_MAX)
                cpu_pcid_invalidate(cpu, (uint16_t)pcid);
            else
                cpu_pcid_invalidate_all(cpu);
            spinlock_release(&cpu->queue_lock);
            return false;
        }

        if (pcid == PCID_KERNEL) {
            /* Another user task is running, so it could retain this address
             * space under an unknown tag.  Keep the safe broadcast. */
            spinlock_release(&cpu->queue_lock);
            return true;
        }

        if (!running_target)
            cpu_pcid_invalidate(cpu, (uint16_t)pcid);
        spinlock_release(&cpu->queue_lock);
        return running_target;
    }

    /* Without PCID, switching away from a user CR3 flushes its non-global
     * translations, so inactive kernel/idle or other-process CPUs need no IPI. */
    spinlock_release(&cpu->queue_lock);
    return running_target;
}

#define KERNEL_IMAGE_BASE 0xFFFFFFFF80000000ULL

static uint64_t shootdown_stack_end(uint64_t rsp, const struct thread *thread) {
    if (!thread || !thread->stack_base || !thread->stack_size ||
        thread->stack_base > UINT64_MAX - thread->stack_size)
        return 0;

    uint64_t end = thread->stack_base + thread->stack_size;
    return rsp >= thread->stack_base && rsp < end ? end : 0;
}

void tlb_shootdown_handle_ipi_regs(struct registers *regs) {
    struct cpu_info *self = cpu_get_current();
    if (!self)
        return;

    uint32_t id = self->cpu_id;
    if (id >= MAX_CPUS)
        return;

    /* A lock waiter may already have serviced this request with IRQs masked.
     * A delayed IPI must not flush or acknowledge an unpublished next request.
     * Both paths execute with IRQs masked on this CPU. */
    if (!__atomic_load_n(&cpu_shootdown_ack[id], __ATOMIC_ACQUIRE))
        return;

    uint64_t entry_tsc = rdtsc();
    uint64_t active_cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(active_cr3));
    struct thread *current = self->current_thread;
    uint64_t current_tid = current ? current->tid : 0;
    uint64_t current_tgid = current ? current->tgid : 0;
    __atomic_store_n(&cpu_shootdown_entry_tsc[id], entry_tsc,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&cpu_shootdown_seen_cr3[id], active_cr3,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&cpu_shootdown_seen_tid[id], current_tid,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&cpu_shootdown_seen_tgid[id], current_tgid,
                     __ATOMIC_RELAXED);

    if (current && current->comm[0]) {
        for (int c = 0; c < 15; c++) {
            cpu_shootdown_seen_comm[id][c] = current->comm[c];
            if (!current->comm[c]) break;
        }
        cpu_shootdown_seen_comm[id][15] = '\0';
    } else {
        cpu_shootdown_seen_comm[id][0] = '\0';
    }

    if (regs) {
        __atomic_store_n(&cpu_shootdown_interrupted_rip[id], regs->rip, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu_shootdown_interrupted_cs[id], regs->cs, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu_shootdown_interrupted_rflags[id], regs->rflags, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu_shootdown_interrupted_rsp[id], regs->rsp, __ATOMIC_RELAXED);

        /* Kernel stacks may live in the HHDM or VMAP, below the linked image
         * base. Limit sampling to the allocated stack: regs->rsp may be close
         * to its top, and scanning a fixed 16 words can cross into unmapped
         * memory. During a context switch, the old stack remains live until
         * switch_context clears switching_from. */
        uint64_t stack_end = 0;
        if ((regs->cs & 3) == 0 && regs->rsp >= KERNEL_SPACE_BASE &&
            regs->rsp < 0xFFFFFFFFFF000000ULL) {
            stack_end = shootdown_stack_end(regs->rsp, current);
            if (!stack_end) {
                struct thread *switching_from =
                    __atomic_load_n(&self->switching_from, __ATOMIC_ACQUIRE);
                stack_end = shootdown_stack_end(regs->rsp, switching_from);
            }
        }

        if (stack_end) {
            uint64_t *sp = (uint64_t *)regs->rsp;
            int found = 0;
            uint64_t available = (stack_end - regs->rsp) / sizeof(*sp);
            if (available > 16)
                available = 16;
            for (uint64_t i = 0; i < available && found < 4; i++) {
                uint64_t val = sp[i];
                if (val >= KERNEL_IMAGE_BASE && val < 0xFFFFFFFFFF000000ULL) {
                    cpu_shootdown_kernel_stack[id][found++] = val;
                }
            }
            while (found < 4) {
                cpu_shootdown_kernel_stack[id][found++] = 0;
            }
        } else {
            for (int i = 0; i < 4; i++)
                cpu_shootdown_kernel_stack[id][i] = 0;
        }
    } else {
        __atomic_store_n(&cpu_shootdown_interrupted_rip[id], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu_shootdown_interrupted_cs[id], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu_shootdown_interrupted_rflags[id], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu_shootdown_interrupted_rsp[id], 0, __ATOMIC_RELAXED);
        for (int i = 0; i < 4; i++)
            cpu_shootdown_kernel_stack[id][i] = 0;
    }

    uint64_t addr = __atomic_load_n(&cpu_shootdown_addr[id], __ATOMIC_ACQUIRE);

    if (addr == TLB_SHOOTDOWN_ALL) {
        if (cpu_has_pcid()) {
            cpu_pcid_invalidate_all(self);
            pcid_flush_all();
        } else {
            uint64_t cr3;
            __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
            cr3 &= ~CR3_NOFLUSH;
            __asm__ volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
        }
    } else if (addr == TLB_SHOOTDOWN_CONTEXT) {
        uint16_t pcid = __atomic_load_n(&cpu_shootdown_pcid[id], __ATOMIC_ACQUIRE);
        if (!cpu_has_pcid() || pcid == PCID_KERNEL) {
            if (cpu_has_pcid()) {
                cpu_pcid_invalidate_all(self);
                pcid_flush_all();
            } else {
                uint64_t cr3;
                __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
                cr3 &= ~CR3_NOFLUSH;
                __asm__ volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
            }
            tlb_stat_add(&tlb_stats.handler_full_flushes, 1);
        } else {
            uint64_t cr3;
            __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
            uint16_t loaded = (uint16_t)(cr3 & CR3_PCID_MASK);
            if (loaded == pcid) {
                if (invpcid_usable()) {
                    pcid_flush_context(pcid);
                } else {
                    cr3 &= ~CR3_NOFLUSH;
                    __asm__ volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
                }
            } else {
                cpu_pcid_invalidate(self, pcid);
            }
        }
    } else if (addr != 0) {
        /*
         * One page changed.  All we may throw away is the translation for that
         * page in the address space that owns it - which, without a PCID, means
         * we have to guess and nuke everything.  With a PCID we can be exact:
         *
         *   - The affected address space is the one loaded on *this* CPU: evict
         *     the single address.  invlpg/INVPCID are local and scoped to the
         *     current PCID, so nothing else is disturbed.
         *   - The affected address space is NOT loaded here: there is no way to
         *     reach its cached entries from this CPU, and there is no need.
         *     Clearing that PCID's bookkeeping bit makes the next switch into
         *     it reload CR3 with the flush bit set - which is exactly what the
         *     scheduler's CR3_NOFLUSH choice in sched/sched.c already asks for.
         *     The cost is deferred to the one core that actually goes back to
         *     that address space, instead of being charged to all of them now.
         *   - We were not told which address space (PCID_KERNEL): fall back to
         *     the old conservative full flush.
         */
        uint16_t pcid = __atomic_load_n(&cpu_shootdown_pcid[id], __ATOMIC_ACQUIRE);

        if (!cpu_has_pcid()) {
            tlb_stat_add(&tlb_stats.handler_full_flushes, 1);
            __asm__ volatile("invlpg (%0)" ::"r"(addr) : "memory");
        } else {
            uint64_t cr3;
            __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
            uint16_t loaded = (uint16_t)(cr3 & CR3_PCID_MASK);

            if (pcid == PCID_KERNEL) {
                tlb_stat_add(&tlb_stats.handler_full_flushes, 1);
                cpu_pcid_invalidate_all(self);
                if (invpcid_usable()) {
                    pcid_flush_all();
                } else {
                    cr3 &= ~CR3_NOFLUSH;
                    __asm__ volatile("mov %0, %%cr3" ::"r"(cr3) : "memory");
                }
            } else {
                if (pcid == loaded) {
                    if (!pcid_flush_addr(loaded, addr)) {
                        __asm__ volatile("invlpg (%0)" ::"r"(addr) : "memory");
                    }
                }
                /* Covers the "not loaded here" case, and is harmless (and
                 * redundant) in the loaded case only if entries for other
                 * addresses were touched - they were not, so this stays a
                 * single-bit clear when pcid == loaded is already handled. */
                if (pcid != loaded)
                    cpu_pcid_invalidate(self, pcid);
            }
        }
    }

    /* Ack: publish the completion snapshot before signaling the initiator. */
    __atomic_store_n(&cpu_shootdown_ack_tsc[id], rdtsc(), __ATOMIC_RELAXED);
    __atomic_store_n(&cpu_shootdown_ack[id], 0, __ATOMIC_RELEASE);
}

void tlb_shootdown_handle_ipi(void) {
    tlb_shootdown_handle_ipi_regs(NULL);
}

void tlb_shootdown_poll(void) {
    /* An IRQ-masked lock waiter cannot receive its shootdown IPI. The sender
     * can hold an outer lock that this waiter needs, so waiting for that lock
     * without first acknowledging creates a cycle. Only service the local
     * published request: no locks, allocation, scheduling or IRQ enable here.
     * The normal handler performs the invalidation before its release ack. */
    if (hal_irq_enabled())
        return;
    struct cpu_info *self = cpu_get_current();
    if (self && self->cpu_id < MAX_CPUS &&
        __atomic_load_n(&cpu_shootdown_ack[self->cpu_id], __ATOMIC_ACQUIRE))
        tlb_shootdown_handle_ipi_regs(NULL);
}

static void tlb_shootdown_isr(struct registers *regs) {
    tlb_shootdown_handle_ipi_regs(regs);
}

/* Everything below goes out through serial_write_sync(), which writes straight
 * to the UART with no lock. kprintf() would take the logging lock and then
 * serial_lock - and a CPU sitting in a critical section that is part of the
 * very deadlock being reported may be holding exactly those, which would turn
 * "here is the stuck CPU" into "the log stops here". */
void sd_note(const char *s) {
  size_t n = 0;
  while (s[n])
    n++;
  serial_write_sync(s, n);
}

void sd_dec(uint64_t v) {
  char buf[24];
  int i = (int)sizeof(buf);
  do {
    buf[--i] = (char)('0' + (v % 10));
    v /= 10;
  } while (v != 0 && i > 0);
  serial_write_sync(&buf[i], (size_t)(sizeof(buf) - (size_t)i));
}

void sd_hex(uint64_t v) {
  static const char hex[] = "0123456789ABCDEF";
  char buf[19];
  buf[0] = '0';
  buf[1] = 'x';
  for (unsigned i = 0; i < 16; i++)
    buf[2 + i] = hex[(v >> (((15 - i) * 4))) & 0xF];
  buf[18] = '\0';
  serial_write_sync(buf, 18);
}

void shootdown_stuck(struct cpu_info *self, struct cpu_info *victim,
                            uint64_t addr) {
    kpf_dump_panic_entry("TLB shootdown acknowledgement timeout", NULL);

    sd_note("\n[TLB] FATAL: shootdown timeout addr=");
    sd_hex(addr);
    sd_note(" initiator_cpu=");
    sd_dec(self ? self->cpu_id : 0xFFFFFFFFFFFFFFFFULL);
    sd_note(" waiting_on_cpu=");
    sd_dec(victim ? victim->cpu_id : 0xFFFFFFFFFFFFFFFFULL);
    sd_note(" status=");
    sd_dec(victim ? victim->status : 0xFFFFFFFFFFFFFFFFULL);
    sd_note(" apic=");
    sd_dec(victim ? victim->apic_id : 0xFFFFFFFFFFFFFFFFULL);
    sd_note("\n[TLB]   stuck thread tid=");
    if (victim && victim->current_thread) {
        sd_dec(victim->current_thread->tid);
        sd_note(" comm='");
        if (victim->current_thread->comm[0])
            sd_note(victim->current_thread->comm);
        sd_note("'\n");
    } else {
        sd_note(" (no thread on that CPU)\n");
    }
    sd_note("[TLB]   Someone holds a lock across a shootdown, or a CPU was left"
            " with interrupts disabled so it cannot answer the IPI."
            " See mm/tlb_shootdown.c and lock/spinlock.h.\n");

    if (self && lockdiag_self_holds_vmm_lock(self->cpu_id))
        sd_note("[TLB]   NOTE: the initiator itself holds vmm_lock right now."
                " A target takes its page fault handler through vmm_lock, and a"
                " fault handler cannot take an IPI, so that acknowledgement can"
                " never arrive: this is a deadlock, not a slow CPU.\n");

    /* Which cores can still take interrupts, and what every core is executing,
     * is what identifies the culprit; the narrow report above only names the
     * core we happened to be waiting for. */
    lockdiag_dump_all("TLB shootdown acknowledgement timeout");

    for (;;)
        __asm__ volatile("cli; hlt");
}

void tlb_shootdown_init(void) {
    for (int i = 0; i < MAX_CPUS; i++) {
        cpu_shootdown_addr[i] = 0;
        cpu_shootdown_pcid[i] = PCID_KERNEL;
        cpu_shootdown_ack[i]  = 0;
        cpu_shootdown_sent_tsc[i] = 0;
        cpu_shootdown_issued_tsc[i] = 0;
        cpu_shootdown_entry_tsc[i] = 0;
        cpu_shootdown_ack_tsc[i] = 0;
        cpu_shootdown_seen_cr3[i] = 0;
        cpu_shootdown_seen_tid[i] = 0;
    }
    register_interrupt_handler(IPI_VECTOR_TLB_SHOOTDOWN, tlb_shootdown_isr);
    kprintf("%s", ("[TLB] Shootdown IPI handler registered on vector "));
    kprintf("0x%08X", (unsigned)(IPI_VECTOR_TLB_SHOOTDOWN));
    kprintf("%s", ("\n"));
}

/* Which PCID's cached translations cover @pml4, as seen from this CPU: the
 * loaded PCID when that address space is the active one, else the
 * conservative PCID_KERNEL (every target flushes everything rather than
 * risking a stale entry under the wrong tag). */
uint16_t pcid_for_pml4(uint64_t pml4) {
    if (!cpu_has_pcid())
        return PCID_KERNEL;
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    if ((cr3 & CR3_ADDR_MASK) == (pml4 & CR3_ADDR_MASK))
        return (uint16_t)(cr3 & CR3_PCID_MASK);
    return PCID_KERNEL;
}

/*
 * Invalidate on this CPU.  With a known PCID the affected address space is the
 * one loaded here (see tlb_shootdown_page_for), so a single-address
 * invalidation suffices - INVPCID type 0 when usable, INVLPG otherwise.
 * Without one we cannot tell which of this core's PCID-tagged entries are
 * stale, so fall back to a full flush rather than risk keeping one alive.
 */
void local_flush(uint64_t addr, uint16_t pcid) {
    if (addr == TLB_SHOOTDOWN_ALL) {
        if (cpu_has_pcid()) {
            cpu_pcid_invalidate_all(cpu_get_current());
            pcid_flush_all();
        } else {
            uint64_t cr3;
            __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
            cr3 &= ~CR3_NOFLUSH;
            __asm__ volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
        }
        return;
    }

    if (addr == TLB_SHOOTDOWN_CONTEXT) {
        if (!cpu_has_pcid() || pcid == PCID_KERNEL) {
            if (cpu_has_pcid()) {
                cpu_pcid_invalidate_all(cpu_get_current());
                pcid_flush_all();
            } else {
                uint64_t cr3;
                __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
                cr3 &= ~CR3_NOFLUSH;
                __asm__ volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
            }
        } else if (invpcid_usable()) {
            pcid_flush_context(pcid);
        } else {
            uint64_t cr3;
            __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
            if ((cr3 & CR3_PCID_MASK) == pcid) {
                cr3 &= ~CR3_NOFLUSH;
                __asm__ volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
            } else
                cpu_pcid_invalidate(cpu_get_current(), pcid);
        }
        return;
    }

    if (pcid == PCID_KERNEL && cpu_has_pcid()) {
        tlb_stat_add(&tlb_stats.handler_full_flushes, 1);
        cpu_pcid_invalidate_all(cpu_get_current());
        pcid_flush_all();
        return;
    }

    if (pcid == PCID_KERNEL || !pcid_flush_addr(pcid, addr)) {
        __asm__ volatile("invlpg (%0)" :: "r"(addr) : "memory");
    }
}

sd_caller_t sd_callers[SHOOTDOWN_CALLER_SLOTS];

/* Read side for the lockdiag report: slot i, or 0 when past the end. */
uint64_t tlb_shootdown_caller_info(int slot, uint64_t *ip, uint64_t *total,
                                   uint64_t *under_vmm_lock) {
    if (slot < 0 || slot >= SHOOTDOWN_CALLER_SLOTS)
        return 0;
    if (sd_callers[slot].ip == 0)
        return 0;
    if (ip)
        *ip = sd_callers[slot].ip;
    if (total)
        *total = __atomic_load_n(&sd_callers[slot].total, __ATOMIC_RELAXED);
    if (under_vmm_lock)
        *under_vmm_lock =
            __atomic_load_n(&sd_callers[slot].under_vmm_lock, __ATOMIC_RELAXED);
    return 1;
}
