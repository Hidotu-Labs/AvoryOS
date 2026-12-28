/* Shared by zram.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_MM_ZRAM_ZRAM_INTERNAL_H
#define SRC_MM_ZRAM_ZRAM_INTERNAL_H

#include <ascension/mm/zram.h>
#include "apic/lapic_timer.h"
#include "console/klog.h"
#include "drivers/storage/block.h"
#include "lib/string.h"
#include <ascension/fs/vfs.h>
#include <ascension/mm/heap.h>
#include <ascension/mm/tlb_shootdown.h>
#include <ascension/mm/vma.h>
#include "mm/vmm/vmm_internal.h"
#include <ascension/sched/elf.h>
#include <ascension/sched/sched.h>

extern uint64_t low_pages, high_pages, zram_swapouts, zram_swapins, zram_scans, pressure_yields;
bool zram_under_pressure(void);
size_t zram_reclaim(size_t target);
extern struct thread *daemon_thread;
extern uint32_t reclaim_wanted;
extern uint64_t min_pages;
int swap_in_page(struct mm_struct *mm, uint64_t cr3, uint64_t va,
                        bool write, bool exec, bool unuse);
bool zram_is_enabled(void);

#endif
