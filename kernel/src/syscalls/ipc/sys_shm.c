// Shared Memory Syscalls
// Implementation of System V Shared Memory (shmget, shmat, shmdt, shmctl)
//
// Each SHM segment owns a set of physical pages that can be mapped into
// multiple process address spaces simultaneously. The physical pages are
// reference-counted (PMM refcount system).

#include "../../console/console.h"
#include "../../console/klog.h"
#include "../../lib/string.h"
#include "../../lock/spinlock.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/heap.h>
#include <ascension/fs/vfs.h>
#include <ascension/mm/shm.h>
#include <ascension/mm/vma.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/elf.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/namespace.h>
#include <ascension/syscalls/syscall.h>
#include "../../include/arch/uaccess.h"
#include "../../drivers/timer/rtc.h"
#include "../../apic/lapic_timer.h"
#define TSC_PROBES_ENABLE
#include "../../lib/tsc.h"

#define PHYS_TO_VIRT(p) ((void *)((uint64_t)(p) + pmm_get_hhdm_offset()))

#define PAGE_ALIGN_UP(x) (((x) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))
#define MAX_SHM_PAGES (SHM_MAX_SIZE / PAGE_SIZE)

// Per-segment descriptor

struct shm_segment {
  bool active;          // Slot in use
  bool marked_destroy;  // Marked for deletion (IPC_RMID)
  uint32_t namespace_id;
  uint32_t key;         // IPC key (0 = IPC_PRIVATE)
  uint32_t shmid;       // Unique segment ID
  uint64_t size;        // Segment size (bytes)
  uint32_t num_pages;   // Number of physical pages
  uint64_t *phys_pages; // Array of physical page addresses
  uint32_t nattch;      // Number of current attaches
  uint32_t perm_mode;   // Permission bits
  uint32_t creator_pid; // PID of creator
  uint32_t creator_uid;
  uint32_t creator_gid;
  uint32_t owner_uid;
  uint32_t owner_gid;
  uint32_t last_pid;    // PID of last shmat/shmdt
  uint64_t attach_time, detach_time, change_time;
};

static uint64_t shm_now(void) {
  return rtc_get_boot_timestamp() + lapic_timer_get_ms() / 1000;
}

// Global State

static spinlock_t shm_lock = SPINLOCK_INIT;
static struct shm_segment shm_table[SHM_MAX_SEGMENTS];
static uint32_t shm_next_id = 1;
static uint64_t shm_resident_pages;

/* Called with shm_lock held after the last attachment has gone away. The
 * segment owns the initial reference returned by pmm_alloc_page(); mappings
 * hold additional references of their own. */
static void shm_destroy_segment(struct shm_segment *seg) {
  if (!seg || !seg->active || seg->nattch != 0)
    return;

  for (uint32_t i = 0; i < seg->num_pages; i++) {
    if (seg->phys_pages && seg->phys_pages[i]) {
      pmm_decref((void *)seg->phys_pages[i]);
      seg->phys_pages[i] = 0;
      __atomic_sub_fetch(&shm_resident_pages, 1, __ATOMIC_RELAXED);
    }
  }
  if (seg->phys_pages) {
    kfree(seg->phys_pages);
    seg->phys_pages = NULL;
  }
  seg->active = false;
  seg->marked_destroy = false;
  seg->num_pages = 0;
  seg->size = 0;
  seg->nattch = 0;
}

/* fork() or a split copied an attached mapping. Called with mm->lock held;
 * nothing takes mm->lock under shm_lock. */
void shm_vma_open(uint32_t shmid) {
  spinlock_acquire(&shm_lock);
  for (int i = 0; i < SHM_MAX_SEGMENTS; i++) {
    if (shm_table[i].active && shm_table[i].shmid == shmid) {
      shm_table[i].nattch++;
      break;
    }
  }
  spinlock_release(&shm_lock);
}

/* An attached mapping went away without shmdt(): exit, exec or munmap. */
void shm_vma_close(uint32_t shmid) {
  spinlock_acquire(&shm_lock);
  for (int i = 0; i < SHM_MAX_SEGMENTS; i++) {
    struct shm_segment *seg = &shm_table[i];
    if (!seg->active || seg->shmid != shmid)
      continue;
    if (seg->nattch > 0)
      seg->nattch--;
    seg->detach_time = shm_now();
    if (seg->marked_destroy && seg->nattch == 0)
      shm_destroy_segment(seg);
    break;
  }
  spinlock_release(&shm_lock);
}

// Initialization

void shm_init(void) {
  memset(shm_table, 0, sizeof(shm_table));
  shm_next_id = 1;
  kprintf("%s", ("[SHM] Shared memory subsystem initialized.\n"));
}

// sys_shmget

int64_t sys_shmget(uint64_t key, uint64_t size, uint64_t shmflg, uint64_t a3,
                   uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;

  if (size > SHM_MAX_SIZE)
    return -22; // EINVAL

  spinlock_acquire(&shm_lock);

  // If key != IPC_PRIVATE, search for existing segment
  if (key != IPC_PRIVATE) {
    for (int i = 0; i < SHM_MAX_SEGMENTS; i++) {
      if (shm_table[i].active && !shm_table[i].marked_destroy &&
          shm_table[i].namespace_id == ipc_namespace_id(sched_get_current()) &&
          shm_table[i].key == (uint32_t)key) {
        if ((shmflg & IPC_CREAT) && (shmflg & IPC_EXCL)) {
          spinlock_release(&shm_lock);
          return -17; // EEXIST
        }
        // Linux compat: re-requesting an existing key with a larger size
        // must fail with EINVAL. Silently returning the smaller segment
        // makes the caller overflow it (e.g. llvmpipe writing past the
        // end of a reused MIT-SHM segment and faulting on the first
        // unmapped page after it). size==0 is allowed as a pure lookup.
        if (size != 0 && size > shm_table[i].size) {
          uint64_t want = size;
          uint64_t have = shm_table[i].size;
          uint32_t id_dbg = shm_table[i].shmid;
          spinlock_release(&shm_lock);
          kprintf("[SHM] shmget key=%u denied: want=%llu > segsz=%llu "
                "(shmid=%u)\n",
                (unsigned)key, (unsigned long long)want,
                (unsigned long long)have, id_dbg);
          return -22; // EINVAL
        }
        uint32_t id = shm_table[i].shmid;
        spinlock_release(&shm_lock);
        return (int64_t)id;
      }
    }
    // Key not found — must have IPC_CREAT to create
    if (!(shmflg & IPC_CREAT)) {
      spinlock_release(&shm_lock);
      return -2; // ENOENT
    }
    if (size == 0) {
      spinlock_release(&shm_lock);
      return -22; // EINVAL
    }
  } else if (size == 0) {
    spinlock_release(&shm_lock);
    return -22; // EINVAL
  }

  // Find a free slot
  int slot = -1;
  for (int i = 0; i < SHM_MAX_SEGMENTS; i++) {
    if (!shm_table[i].active) {
      slot = i;
      break;
    }
  }
  if (slot == -1) {
    spinlock_release(&shm_lock);
    return -28; // ENOSPC
  }

  if (shm_next_id > 0x7FFFFFFFU) { spinlock_release(&shm_lock); return -28; }

  // Allocate physical pages pointer array (demand-paged: frames allocated on fault)
  uint32_t num_pages = (uint32_t)(PAGE_ALIGN_UP(size) / PAGE_SIZE);
  if (num_pages == 0 || num_pages > (SHM_MAX_SIZE / PAGE_SIZE)) {
    spinlock_release(&shm_lock);
    return -22; // EINVAL
  }

  uint64_t *pages = kmalloc(num_pages * sizeof(uint64_t));
  if (!pages) {
    spinlock_release(&shm_lock);
    return -12; // ENOMEM
  }
  memset(pages, 0, num_pages * sizeof(uint64_t));

  // Initialize segment
  struct shm_segment *seg = &shm_table[slot];
  seg->namespace_id = ipc_namespace_id(sched_get_current());
  seg->active = true;
  seg->marked_destroy = false;
  seg->key = (uint32_t)key;
  seg->shmid = shm_next_id++;
  seg->size = size;
  seg->num_pages = num_pages;
  seg->phys_pages = pages;
  seg->nattch = 0;
  seg->perm_mode = (uint32_t)(shmflg & 0x1FF); // Low 9 bits = permissions
  seg->creator_pid = 0;
  seg->creator_uid = 0;
  seg->creator_gid = 0;
  seg->last_pid = 0;
  seg->attach_time = seg->detach_time = 0;
  seg->change_time = shm_now();

  struct thread *t = sched_get_current();
  if (t) {
    seg->creator_pid = t->tgid;
    seg->creator_uid = t->euid;
    seg->creator_gid = t->egid;
  }
  seg->owner_uid = seg->creator_uid;
  seg->owner_gid = seg->creator_gid;

  uint32_t id = seg->shmid;

  spinlock_release(&shm_lock);
  return (int64_t)id;
}

// sys_shmat

#define SHM_MMAP_REGION_BASE 0x7E0000000000ULL
#define SHM_MMAP_REGION_LIMIT 0x7F0000000000ULL

int64_t sys_shmat(uint64_t shmid, uint64_t shmaddr, uint64_t shmflg,
                  uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;

  spinlock_acquire(&shm_lock);

  // Find segment by ID
  struct shm_segment *seg = NULL;
  for (int i = 0; i < SHM_MAX_SEGMENTS; i++) {
    if (shm_table[i].active &&
        shm_table[i].namespace_id == ipc_namespace_id(sched_get_current()) &&
        shm_table[i].shmid == (uint32_t)shmid) {
      seg = &shm_table[i];
      break;
    }
  }

  if (!seg) {
    spinlock_release(&shm_lock);
    return -22; // EINVAL
  }

  struct thread *t = sched_get_current();
  if (!t) {
    spinlock_release(&shm_lock);
    return -1; // EPERM
  }

  uint32_t requested = (shmflg & SHM_RDONLY) ? 4 : 6;
  if (t->euid != 0) {
    uint32_t allowed = seg->perm_mode & 7;
    if (t->euid == seg->owner_uid || t->euid == seg->creator_uid)
      allowed = (seg->perm_mode >> 6) & 7;
    else if (vfs_in_group(seg->owner_gid) || vfs_in_group(seg->creator_gid))
      allowed = (seg->perm_mode >> 3) & 7;
    if ((allowed & requested) != requested) {
      spinlock_release(&shm_lock);
      return -13;
    }
  }

  uint64_t aligned_size = PAGE_ALIGN_UP(seg->size);

  // Determine attach address
  uint64_t vaddr = 0;
  bool find_gap = (shmaddr == 0);
  if (!find_gap) {
    // User-specified address
    if (shmaddr & (PAGE_SIZE - 1)) {
      if (shmflg & SHM_RND) {
        shmaddr &= ~(PAGE_SIZE - 1);
      } else {
        spinlock_release(&shm_lock);
        return -22; // EINVAL
      }
    }
    vaddr = shmaddr;
  }

  uint32_t seg_id = seg->shmid;
  uint32_t ns_id = seg->namespace_id;
  seg->nattch++;
  seg->attach_time = shm_now();
  seg->last_pid = t->tid;
  spinlock_release(&shm_lock);

  // Register VMA as MAP_SHARED | MAP_SYSV_SHM under t->mm->lock without
  // nesting shm_lock and mm->lock (matches vmm_fault.c lock discipline).
  // Physical pages are populated on demand in the page fault handler.
  bool vma_ok = false;
  if (t->mm) {
    uint64_t prot = 0x1; // PROT_READ
    if (!(shmflg & SHM_RDONLY))
      prot |= 0x2; // PROT_WRITE

    spinlock_acquire(&t->mm->lock);
    if (find_gap) {
      vaddr = vma_find_gap(&t->mm->vmas, aligned_size,
                           t->mm->compat32 ? ELF32_MMAP_BASE : SHM_MMAP_REGION_BASE,
                           t->mm->compat32 ? ELF32_MMAP_LIMIT : SHM_MMAP_REGION_LIMIT);
    }
    if (vaddr != 0) {
      vma_ok = (vma_add(&t->mm->vmas, vaddr, vaddr + aligned_size, prot,
                        MAP_SHARED | MAP_SYSV_SHM, -1, (uint64_t)seg_id << 32,
                        NULL, 0) == 0);
    }
    spinlock_release(&t->mm->lock);
  }

  if (!vma_ok) {
    spinlock_acquire(&shm_lock);
    struct shm_segment *revert = NULL;
    for (int i = 0; i < SHM_MAX_SEGMENTS; i++) {
      if (shm_table[i].active &&
          shm_table[i].namespace_id == ns_id &&
          shm_table[i].shmid == seg_id) {
        revert = &shm_table[i];
        break;
      }
    }
    if (revert) {
      if (revert->nattch > 0)
        revert->nattch--;
      if (revert->marked_destroy && revert->nattch == 0)
        shm_destroy_segment(revert);
    }
    spinlock_release(&shm_lock);
    return -12; // ENOMEM
  }

  return (int64_t)vaddr;
}

// Demand-paging helper for page fault handler
uint64_t shm_get_or_alloc_page(uint32_t shmid, uint32_t page_idx) {
  spinlock_acquire(&shm_lock);

  struct shm_segment *seg = NULL;
  for (int i = 0; i < SHM_MAX_SEGMENTS; i++) {
    if (shm_table[i].active && shm_table[i].shmid == shmid) {
      seg = &shm_table[i];
      break;
    }
  }

  if (!seg || page_idx >= seg->num_pages || !seg->phys_pages) {
    spinlock_release(&shm_lock);
    return 0;
  }

  uint64_t phys = seg->phys_pages[page_idx];
  if (!phys) {
    void *page = pmm_alloc_page();
    if (!page) {
      spinlock_release(&shm_lock);
      return 0;
    }
    // Zero-fill the new page via HHDM
    memset(PHYS_TO_VIRT((uint64_t)page), 0, PAGE_SIZE);
    phys = (uint64_t)page;
    seg->phys_pages[page_idx] = phys;
    __atomic_add_fetch(&shm_resident_pages, 1, __ATOMIC_RELAXED);
    // Initial refcount (1) is held by seg->phys_pages
  }

  // Increment refcount for the calling mapping's PTE
  pmm_incref((void *)phys);

  spinlock_release(&shm_lock);
  return phys;
}

// sys_shmdt
#define SHMDT_BATCH_PAGES 32

int64_t sys_shmdt(uint64_t shmaddr, uint64_t a1, uint64_t a2, uint64_t a3,
                  uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  if (shmaddr == 0 || (shmaddr & (PAGE_SIZE - 1)))
    return -22; // EINVAL

  struct thread *t = sched_get_current();
  if (!t)
    return -1;
  if (!t->mm)
    return -22;

  // Step 1: Validate and disarm the VMA under mm->lock so concurrent faults
  // cannot reinstall PTEs, concurrent shmdt cannot double-detach, and mmap/
  // shmat cannot reuse the VA range while teardown runs in bounded batches.
  spinlock_acquire(&t->mm->lock);
  struct vma *v = vma_find(&t->mm->vmas, shmaddr);

  /* An attach must be detached at its original address.  Requiring the
   * internal SHM marker also prevents shmdt from consuming an unrelated
   * MAP_SHARED mapping. */
  if (!v || v->start != shmaddr || !(v->flags & MAP_SYSV_SHM)) {
    spinlock_release(&t->mm->lock);
    return -22; // EINVAL
  }

  uint64_t size = v->end - v->start;
  uint32_t num_pages = (uint32_t)(size / PAGE_SIZE);
  uint32_t shmid = (uint32_t)(v->offset >> 32);
  v->prot = PROT_NONE;
  v->flags &= ~MAP_SYSV_SHM;
  spinlock_release(&t->mm->lock);

  // Step 2: Unmap PTEs in bounded batches and drain remote TLB shootdowns with
  // IRQs enabled before dropping PMM page references.
  TSC_BEGIN(shmdt_unmap);
  uint64_t *pml4 = vmm_get_active_pml4();
  for (uint32_t i = 0; i < num_pages; i += SHMDT_BATCH_PAGES) {
    uint64_t batch_phys[SHMDT_BATCH_PAGES];
    uint32_t batch_cnt = 0;
    uint32_t batch_end = i + SHMDT_BATCH_PAGES;
    if (batch_end > num_pages)
      batch_end = num_pages;

    spinlock_acquire(&t->mm->lock);
    for (uint32_t j = i; j < batch_end; j++) {
      uint64_t va = shmaddr + (uint64_t)j * PAGE_SIZE;
      uint64_t phys = vmm_virt_to_phys(pml4, va);
      if (phys) {
        vmm_unmap_page(pml4, va);
        batch_phys[batch_cnt++] = phys & 0x000FFFFFFFFFF000ULL;
      }
    }
    spinlock_release(&t->mm->lock);

    vmm_drain_deferred_work();
    for (uint32_t j = 0; j < batch_cnt; j++) {
      pmm_decref((void *)batch_phys[j]);
    }
  }

  // Step 3: Remove the VMA under mm->lock now that all PTEs are gone.
  spinlock_acquire(&t->mm->lock);
  vma_remove(&t->mm->vmas, shmaddr, shmaddr + size);
  spinlock_release(&t->mm->lock);
  TSC_END(shmdt_unmap);

  // Step 4: Update segment accounting and destroy if marked and unattached.
  spinlock_acquire(&shm_lock);
  struct shm_segment *seg = NULL;
  for (int i = 0; i < SHM_MAX_SEGMENTS; i++) {
    if (shm_table[i].active &&
        shm_table[i].namespace_id == ipc_namespace_id(t) &&
        shm_table[i].shmid == shmid) {
      seg = &shm_table[i];
      break;
    }
  }

  if (seg) {
    if (seg->nattch > 0)
      seg->nattch--;
    seg->detach_time = shm_now();
    seg->last_pid = t->tid;

    // If marked for destruction and no more attaches, free the segment
    if (seg->marked_destroy && seg->nattch == 0) {
      shm_destroy_segment(seg);
    }
  }

  spinlock_release(&shm_lock);
  return 0;
}

// sys_shmctl

/* Linux x86_64 IPC_INFO and SHM_INFO layouts. All pages are resident: this
 * implementation has no swapping, so the swap counters remain zero. */
struct shm_limits {
  uint64_t shmmax, shmmin, shmmni, shmseg, shmall;
  uint64_t unused[4];
};

struct shm_usage {
  int32_t used_ids;
  uint32_t pad;
  uint64_t shm_tot, shm_rss, shm_swp, swap_attempts, swap_successes;
};

/* i386 ipc64_perm (36 bytes) + shmid64_ds (84 bytes). */
struct compat_shmid64_ds {
  int32_t key; uint32_t uid, gid, cuid, cgid;
  uint16_t mode, pad1, seq, pad2;
  uint32_t unused1, unused2;
  uint32_t segsz, atime, atime_high, dtime, dtime_high, ctime, ctime_high;
  int32_t cpid, lpid;
  uint32_t nattch, unused4, unused5;
};
_Static_assert(sizeof(struct compat_shmid64_ds) == 84, "i386 shmid64_ds ABI");

static bool shm_caller_compat(void) {
  struct thread *t = sched_get_current();
  return t && t->seccomp_compat_dispatch;
}

int64_t sys_shmctl(uint64_t shmid, uint64_t cmd, uint64_t buf, uint64_t a3,
                   uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;

  cmd &= ~0x100ULL; // IPC_64: native x86_64 always uses the 64-bit layout
  struct shmid_ds input;
  bool compat = shm_caller_compat();
  if (cmd == 1 /* IPC_SET */) {
    if (compat) {
      struct compat_shmid64_ds c;
      if (copy_from_user(&c, (const void *)buf, sizeof(c)) != 0)
        return -14;
      memset(&input, 0, sizeof(input));
      input.shm_perm.uid = c.uid;
      input.shm_perm.gid = c.gid;
      input.shm_perm.mode = c.mode;
    } else if (copy_from_user(&input, (const void *)buf, sizeof(input)) != 0) {
      return -14;
    }
  }
  if (compat && (cmd == 3 || cmd == 14))
    return -22; /* i386 shminfo64/shm_info layouts not translated */

  spinlock_acquire(&shm_lock);

  if (cmd == 3 /* IPC_INFO */ || cmd == 14 /* SHM_INFO */) {
    struct shm_limits limits = {
      .shmmax = SHM_MAX_SIZE, .shmmin = 1,
      .shmmni = SHM_MAX_SEGMENTS, .shmseg = SHM_MAX_SEGMENTS,
      .shmall = (uint64_t)SHM_MAX_SEGMENTS * MAX_SHM_PAGES
    };
    struct shm_usage usage = {0};
    int highest = 0;
    for (int i = 0; i < SHM_MAX_SEGMENTS; i++) {
      if (shm_table[i].active &&
          shm_table[i].namespace_id == ipc_namespace_id(sched_get_current())) {
        highest = i;
        usage.used_ids++;
        usage.shm_tot += shm_table[i].num_pages;
        if (shm_table[i].phys_pages) {
          for (uint32_t p = 0; p < shm_table[i].num_pages; p++) {
            if (shm_table[i].phys_pages[p] != 0)
              usage.shm_rss++;
          }
        }
      }
    }
    spinlock_release(&shm_lock);
    const void *out = cmd == 3 ? (const void *)&limits : (const void *)&usage;
    size_t len = cmd == 3 ? sizeof(limits) : sizeof(usage);
    return copy_to_user((void *)buf, out, len) != 0 ? -14 : highest;
  }

  struct shm_segment *seg = NULL;
  bool by_index = cmd == 13 /* SHM_STAT */ || cmd == 15 /* SHM_STAT_ANY */;
  for (int i = 0; i < SHM_MAX_SEGMENTS; i++) {
    if (shm_table[i].active &&
        shm_table[i].namespace_id == ipc_namespace_id(sched_get_current()) &&
        (by_index ? (uint64_t)i == shmid : shm_table[i].shmid == shmid)) {
      seg = &shm_table[i];
      break;
    }
  }

  if (!seg) {
    spinlock_release(&shm_lock);
    return -22; // EINVAL
  }

  if (cmd == IPC_RMID || cmd == 1 /* IPC_SET */) {
    struct thread *caller = sched_get_current();
    if (!caller || (caller->euid != 0 && caller->euid != seg->creator_uid &&
                    caller->euid != seg->owner_uid)) {
      spinlock_release(&shm_lock);
      return -1;
    }
    if (cmd == 1) {
      seg->owner_uid = input.shm_perm.uid;
      seg->owner_gid = input.shm_perm.gid;
      seg->perm_mode = input.shm_perm.mode & 0777;
      seg->change_time = shm_now();
      spinlock_release(&shm_lock);
      return 0;
    }
    if (seg->nattch == 0) {
      // No attaches — free immediately
      shm_destroy_segment(seg);
    } else {
      // Mark for deferred destruction
      seg->marked_destroy = true;
    }
    spinlock_release(&shm_lock);
    return 0;
  }

  if (cmd == IPC_STAT || by_index) {
    struct thread *caller = sched_get_current();
    if (!caller) { spinlock_release(&shm_lock); return -1; }
    uint32_t allowed = seg->perm_mode & 7;
    if (caller->euid == seg->owner_uid || caller->euid == seg->creator_uid)
      allowed = (seg->perm_mode >> 6) & 7;
    else if (vfs_in_group(seg->owner_gid) || vfs_in_group(seg->creator_gid))
      allowed = (seg->perm_mode >> 3) & 7;
    if (cmd != 15 && caller->euid != 0 && !(allowed & 4)) {
      spinlock_release(&shm_lock);
      return -13;
    }
    struct shmid_ds ds = {0};
    ds.shm_perm.__key = seg->key;
    ds.shm_perm.uid = seg->owner_uid;
    ds.shm_perm.gid = seg->owner_gid;
    ds.shm_perm.cuid = seg->creator_uid;
    ds.shm_perm.cgid = seg->creator_gid;
    ds.shm_perm.mode = seg->perm_mode | (seg->marked_destroy ? 01000 : 0);
    ds.shm_segsz = seg->size;
    ds.shm_atime = seg->attach_time;
    ds.shm_dtime = seg->detach_time;
    ds.shm_ctime = seg->change_time;
    ds.shm_nattch = seg->nattch;
    ds.shm_cpid = seg->creator_pid;
    ds.shm_lpid = seg->last_pid;
    uint32_t id = seg->shmid;
    spinlock_release(&shm_lock);
    int64_t ok = by_index ? (int64_t)id : 0;
    if (compat) {
      struct compat_shmid64_ds c = {
        .key = (int32_t)ds.shm_perm.__key, .uid = ds.shm_perm.uid,
        .gid = ds.shm_perm.gid, .cuid = ds.shm_perm.cuid,
        .cgid = ds.shm_perm.cgid, .mode = (uint16_t)ds.shm_perm.mode,
        .segsz = (uint32_t)ds.shm_segsz,
        .atime = (uint32_t)ds.shm_atime, .atime_high = (uint32_t)(ds.shm_atime >> 32),
        .dtime = (uint32_t)ds.shm_dtime, .dtime_high = (uint32_t)(ds.shm_dtime >> 32),
        .ctime = (uint32_t)ds.shm_ctime, .ctime_high = (uint32_t)(ds.shm_ctime >> 32),
        .cpid = (int32_t)ds.shm_cpid, .lpid = (int32_t)ds.shm_lpid,
        .nattch = (uint32_t)ds.shm_nattch,
      };
      return copy_to_user((void *)buf, &c, sizeof(c)) != 0 ? -14 : ok;
    }
    return copy_to_user((void *)buf, &ds, sizeof(ds)) != 0 ? -14 : ok;
  }

  spinlock_release(&shm_lock);
  return -22; // EINVAL
}

// Shell Introspection

void shm_print_status(void) {
  spinlock_acquire(&shm_lock);

  kprintf("%s", ("\n═══ System V Shared Memory Segments ═══\n"));
  kprintf("%s", ("ID    Key       Size      Pages  Attach  Status\n"));
  kprintf("%s", ("────  ────────  ────────  ─────  ──────  ──────\n"));

  int found = 0;
  for (int i = 0; i < SHM_MAX_SEGMENTS; i++) {
    if (!shm_table[i].active)
      continue;
    found++;
    struct shm_segment *seg = &shm_table[i];

    kprintf("%llu", (unsigned long long)(seg->shmid));
    kprintf("%s", ("     "));
    kprintf("%llu", (unsigned long long)(seg->key));
    kprintf("%s", ("        "));
    kprintf("%llu", (unsigned long long)(seg->size));
    kprintf("%s", ("       "));
    kprintf("%llu", (unsigned long long)(seg->num_pages));
    kprintf("%s", ("     "));
    kprintf("%llu", (unsigned long long)(seg->nattch));
    kprintf("%s", ("      "));
    kprintf("%s", (seg->marked_destroy ? "DESTROY" : "ACTIVE"));
    kprintf("%s", ("\n"));
  }

  if (!found) {
    kprintf("%s", ("  (no segments)\n"));
  }
  kprintf("%s", ("════════════════════════════════════════\n\n"));

  spinlock_release(&shm_lock);
}

// Registration

void syscall_register_shm(void) {
  syscall_register(SYS_SHMGET, (syscall_handler_t)sys_shmget);
  syscall_register(SYS_SHMAT, (syscall_handler_t)sys_shmat);
  syscall_register(SYS_SHMDT, (syscall_handler_t)sys_shmdt);
  syscall_register(SYS_SHMCTL, (syscall_handler_t)sys_shmctl);
  kprintf("%s", ("[SHM] Syscalls registered (shmget=29, shmat=30, shmctl=31, "
            "shmdt=67).\n"));
}

/* Last task reference to this IPC namespace has gone. Unpublish IDs/keys and
 * release their ownership refs. Mappings retain independent PMM references. */
void shm_namespace_destroy(uint32_t id) {
  spinlock_acquire(&shm_lock);
  for (int i = 0; i < SHM_MAX_SEGMENTS; i++) {
    struct shm_segment *seg = &shm_table[i];
    if (seg->active && seg->namespace_id == id) {
      seg->nattch = 0;
      shm_destroy_segment(seg);
    }
  }
  spinlock_release(&shm_lock);
}

uint64_t shm_total_pages(void) {
  return __atomic_load_n(&shm_resident_pages, __ATOMIC_RELAXED);
}
