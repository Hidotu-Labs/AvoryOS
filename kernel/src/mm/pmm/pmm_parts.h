/* Shared by pmm.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_MM_PMM_PMM_PARTS_H
#define SRC_MM_PMM_PMM_PARTS_H

#include <ascension/mm/pmm.h>
#include "mm/pmm/pmm_internal.h"
#include <ascension/mm/numa.h>
#include "console/klog.h"
#include "hal/hal.h"
#include "lib/string.h"
#include <ascension/sched/sched.h>
#include "smp/smp.h"

void pmm_zone_lock(spinlock_t *lock);
void pmm_zone_unlock(spinlock_t *lock);
extern bool pmm_sites_enabled;
void pmm_site_record_free(size_t pages, void *caller);
bool pmm_is_managed(uint64_t phys);
bool pmm_put_ref(uint64_t phys, void *caller);
extern uint64_t pmm_anon_frames;
void pmm_anon_clear(uint64_t phys, size_t count);
void pmm_incref(void *ptr);
__attribute__((optimize("O3"))) void pmm_decref(void *ptr);
__attribute__((optimize("O3"))) void pmm_free_pages(void *ptr, size_t count);

#endif
