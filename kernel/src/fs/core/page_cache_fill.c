#include "page_cache_internal.h"

#define MAX_READAHEAD_PAGES 128u
#define READAHEAD_SCRATCH_CHUNK 128u

/*
 * Fill `count` consecutive cache frames starting at file offset `offset`.
 *
 * The fast path reads the whole run through one physically contiguous scratch
 * block so the filesystem/block layer issues a single large transfer.  When
 * the PMM cannot supply that block (fragmentation), fall back to smaller
 * scratch chunks before resorting to one page per call; a huge window must
 * never degrade into hundreds of tiny commands.
 *
 * The VFS read ABI carries negative errno values in uint32_t. Require an
 * exact byte count: an unsigned error is greater than the request and must
 * never be clamped to a successful count or published as an uptodate page.
 * Returns the number of pages that were completely filled.  On a short read
 * the caller must drop the remaining pages: caching zeros for a failed
 * transfer would let a process execute garbage.
 */
static void vfs_readahead_warn_short(uint32_t off, uint32_t got,
                                     uint32_t want) {
  static uint32_t warned;
  if (__atomic_add_fetch(&warned, 1, __ATOMIC_RELAXED) <= 4)
    kprintf("[VFS] readahead short read: off=%u got=%u want=%u (pages dropped)\n",
          off, got, want);
}

/* Retry a failed clustered transfer page by page before dropping the cache
 * entries. Some filesystem/device paths reject large requests but can read
 * the same bytes through smaller requests. */
static uint32_t vfs_cache_fill_pages_individually(vfs_node_t *node,
                                                   uint32_t offset,
                                                   vfs_page_t **pages,
                                                   uint32_t first,
                                                   uint32_t count) {
  uint32_t done = 0;
  while (done < count) {
    uint32_t page_off = offset + (first + done) * PAGE_SIZE;
    uint32_t available = node->length > page_off ? node->length - page_off : 0;
    uint32_t to_read = available > PAGE_SIZE ? PAGE_SIZE : available;
    void *frame_virt = PHYS_TO_VIRT(pages[first + done]->frame_phys);
    uint32_t got = to_read ? node->read(node, page_off, to_read, frame_virt) : 0;
    if (got != to_read) {
      vfs_readahead_warn_short(page_off, got, to_read);
      return done;
    }
    if (got < PAGE_SIZE)
      memset((uint8_t *)frame_virt + got, 0, PAGE_SIZE - got);
    done++;
  }
  return done;
}

/* True when pages[first..first+count-1] name one physically contiguous run.
 * Readahead takes frames as contiguous PMM blocks whenever it can, so this is
 * the common case and lets the device fill the cache pages directly. */
static bool vfs_cache_frames_contiguous(vfs_page_t **pages, uint32_t first,
                                        uint32_t count) {
  uint64_t base = pages[first]->frame_phys;
  for (uint32_t i = 1; i < count; i++) {
    if (pages[first + i]->frame_phys != base + (uint64_t)i * PAGE_SIZE)
      return false;
  }
  return true;
}

static uint32_t vfs_cache_fill_pages(vfs_node_t *node, uint32_t offset,
                                     vfs_page_t **pages, uint32_t count) {
  if (!node || !node->read || !count)
    return 0;

  uint32_t done = 0;
  while (done < count) {
    uint32_t chunk = count - done;
    if (chunk > READAHEAD_SCRATCH_CHUNK)
      chunk = READAHEAD_SCRATCH_CHUNK;

    uint32_t chunk_off = offset + done * PAGE_SIZE;
    uint32_t want = chunk * PAGE_SIZE;
    uint32_t valid = node->length > chunk_off ? node->length - chunk_off : 0;
    uint32_t ask = want < valid ? want : valid;

    /* Preferred: the frames are one contiguous run, so the device reads
     * straight into the page-cache memory - one transfer, no bounce copy.
     * The benchmark can force the staging path to price the old form. */
    if (!vfs_readahead_force_scratch && chunk > 1 &&
        vfs_cache_frames_contiguous(pages, done, chunk)) {
      uint8_t *dest = (uint8_t *)PHYS_TO_VIRT(pages[done]->frame_phys);
      uint32_t got = ask ? node->read(node, chunk_off, ask, dest) : 0;
      if (got != ask) {
        vfs_readahead_warn_short(chunk_off, got, ask);
        return done + vfs_cache_fill_pages_individually(
                          node, offset, pages, done, chunk);
      }
      if (got < want)
        memset(dest + got, 0, want - got);
      done += chunk;
      continue;
    }

    /* Scattered frames: stage the run through a contiguous scratch block so
     * the filesystem/block layer still issues one transfer. */
    uint8_t *scratch = chunk > 1 ? pmm_alloc_pages(chunk) : NULL;

    if (scratch) {
      uint8_t *scratch_virt = (uint8_t *)PHYS_TO_VIRT((uint64_t)scratch);
      uint32_t got = ask ? node->read(node, chunk_off, ask, scratch_virt) : 0;
      if (got != ask) {
        vfs_readahead_warn_short(chunk_off, got, ask);
        pmm_free_pages(scratch, chunk);
        return done + vfs_cache_fill_pages_individually(
                          node, offset, pages, done, chunk);
      }
      if (got < want)
        memset(scratch_virt + got, 0, want - got);

      for (uint32_t i = 0; i < chunk; i++) {
        page_copy(PHYS_TO_VIRT(pages[done + i]->frame_phys),
                  scratch_virt + (size_t)i * PAGE_SIZE);
      }
      pmm_free_pages(scratch, chunk);
      done += chunk;
      continue;
    }

    /* One page (or an exhausted PMM): read directly into the frame. */
    uint32_t page_off = offset + done * PAGE_SIZE;
    uint32_t avail = node->length > page_off ? node->length - page_off : 0;
    uint32_t to_read = avail > PAGE_SIZE ? PAGE_SIZE : avail;
    void *frame_virt = PHYS_TO_VIRT(pages[done]->frame_phys);
    uint32_t read = to_read ? node->read(node, page_off, to_read, frame_virt) : 0;
    if (read != to_read) {
      vfs_readahead_warn_short(page_off, read, to_read);
      return done;
    }
    if (read < PAGE_SIZE)
      memset((uint8_t *)frame_virt + read, 0, PAGE_SIZE - read);
    done++;
  }
  return done;
}

uint32_t vfs_cache_readahead(vfs_node_t *node, uint32_t offset, uint32_t max_bytes) {
  if (!node || !node->read || !max_bytes || offset >= node->length)
    return 0;
  /* Leave the last 8 MiB in the buddy allocator for demand reads, page tables
   * and writeback (ignore pages pinned in remote CPUs' PCPs). */
  if (pmm_get_free_pages() < 2048)
    return 0;
  cache_touch(node);

  offset &= ~(PAGE_SIZE - 1);
  if (offset >= node->length)
    return 0;

  uint32_t available = node->length - offset;
  if (max_bytes > available)
    max_bytes = available;

  uint32_t max_pages = max_bytes / PAGE_SIZE;
  if (max_bytes % PAGE_SIZE)
    max_pages++;
  if (max_pages > MAX_READAHEAD_PAGES)
    max_pages = MAX_READAHEAD_PAGES;
  if (max_pages == 0)
    return 0;

  /* Skip any already-cached leading pages, then prefetch the first run of
   * missing pages.  This matters for the async exec worker: the ELF header
   * read leaves page 0 cached, and bailing on that alone would make the whole
   * first window a no-op. */
  uint32_t start_index = 0;
  uint32_t missing_count = 0;
  spinlock_acquire(&node->pages_lock);
  for (uint32_t i = 0; i < max_pages; i++) {
    uint32_t page_off = offset + i * PAGE_SIZE;
    if (page_off >= node->length)
      break;
    vfs_page_t *existing = vfs_pc_tree_lookup(&node->pages, cache_key(page_off));
    if (existing && !page_value_valid(existing)) {
      cache_drop_invalid_locked(node, page_off, existing);
      existing = NULL;
    }
    if (existing) {
      if (missing_count == 0) {
        start_index = i + 1; /* leading present page: keep looking */
        continue;
      }
      break; /* end of the first missing run */
    }
    missing_count++;
  }
  spinlock_release(&node->pages_lock);

  if (missing_count == 0)
    return 0;

  uint32_t first_off = offset + start_index * PAGE_SIZE;

  void *frames[MAX_READAHEAD_PAGES] = {0};
  vfs_page_t *candidates[MAX_READAHEAD_PAGES] = {0};
  uint32_t allocated = 0;
  const struct thread *loader = sched_get_current();
  uint32_t fill_tid = loader ? loader->tid : 0;

  /* Take frames as contiguous PMM runs whenever possible so the fill below
   * can DMA/read straight into them; fall back to single pages when the
   * buddy allocator cannot supply a block. */
  while (allocated < missing_count) {
    uint32_t chunk = missing_count - allocated;
    if (chunk > READAHEAD_SCRATCH_CHUNK)
      chunk = READAHEAD_SCRATCH_CHUNK;

    void *run = chunk > 1 ? pmm_alloc_pages(chunk) : NULL;
    if (run) {
      /* pmm_alloc_pages rounds up to a power of two; hand the unused tail
       * pages straight back so only the frames stay allocated. */
      uint32_t run_pages = 1;
      while (run_pages < chunk)
        run_pages <<= 1;
      for (uint32_t k = chunk; k < run_pages; k++)
        pmm_free_page((void *)((uint64_t)run + (uint64_t)k * PAGE_SIZE));
    }

    uint32_t got = 0;
    for (uint32_t j = 0; j < chunk; j++) {
      void *frame = run ? (void *)((uint64_t)run + (uint64_t)j * PAGE_SIZE)
                        : pmm_alloc_page();
      if (!frame)
        break;
      vfs_page_t *candidate = kmalloc(sizeof(vfs_page_t));
      if (!candidate) {
        if (run) {
          for (uint32_t k = j; k < chunk; k++)
            pmm_free_page((void *)((uint64_t)run + (uint64_t)k * PAGE_SIZE));
        } else {
          pmm_free_page(frame);
        }
        break;
      }
      memset(candidate, 0, sizeof(vfs_page_t));
      candidate->magic = VFS_PAGE_MAGIC;
      candidate->offset = first_off + (allocated + j) * PAGE_SIZE;
      candidate->frame_phys = (uint64_t)frame;
      candidate->loading = true;
      candidate->refs = 1;
      candidate->fill_tid = fill_tid;
      frames[allocated + j] = frame;
      candidates[allocated + j] = candidate;
      got++;
    }
    allocated += got;
    if (got < chunk)
      break;
  }

  if (allocated == 0)
    return 0;

  uint32_t inserted = 0;
  spinlock_acquire(&node->pages_lock);
  for (uint32_t i = 0; i < allocated; i++) {
    uint32_t page_off = first_off + i * PAGE_SIZE;
    vfs_page_t *existing = vfs_pc_tree_lookup(&node->pages, cache_key(page_off));
    if (existing && !page_value_valid(existing)) {
      cache_drop_invalid_locked(node, page_off, existing);
      existing = NULL;
    }
    if (existing || vfs_pc_tree_insert(&node->pages, cache_key(page_off), candidates[i])) {
      break;
    }
    __atomic_add_fetch(&vfs_cached_pages, 1, __ATOMIC_RELAXED);
    cache_register_locked(node);
    inserted++;
  }
  spinlock_release(&node->pages_lock);

  for (uint32_t i = inserted; i < allocated; i++) {
    pmm_free_page(frames[i]);
    kfree(candidates[i]);
  }

  if (inserted == 0)
    return 0;

  /* Bulk-read the missing window into the candidate frames. */
  uint32_t filled = vfs_cache_fill_pages(node, first_off, candidates, inserted);

  spinlock_acquire(&node->pages_lock);
  for (uint32_t i = 0; i < inserted; i++) {
    candidates[i]->uptodate = (i < filled);
    candidates[i]->loading = false;
  }
  spinlock_release(&node->pages_lock);
  for (uint32_t i = 0; i < inserted; i++)
    vfs_page_load_wake(candidates[i]);

  /* Pages that could not be read must not stay in the tree as valid zeros;
   * drop them so a later attempt can retry instead of poisoning the file. */
  for (uint32_t i = filled; i < inserted; i++) {
    vfs_cache_invalidate_fill(node, candidates[i], candidates[i]->offset);
  }

  for (uint32_t i = 0; i < inserted; i++) {
    vfs_cache_put(node, candidates[i]);
  }

  return filled * PAGE_SIZE;
}

/* ── Asynchronous prefetch queue ──────────────────────────────────────────
 * execve() queues the file-backed parts of a new program here instead of
 * blocking until every window has been read.  A kernel thread runs the
 * existing synchronous vfs_cache_readahead() while the process is already
 * starting: pages are inserted with loading=true, so a demand fault on a page
 * the worker is filling waits for it instead of issuing a second read.
 */
#define VFS_PREFETCH_QUEUE_MAX 64u

struct vfs_prefetch_job {
  vfs_node_t *node;
  uint32_t offset;
  uint32_t length;
  struct vfs_prefetch_job *next;
};

static spinlock_t vfs_prefetch_lock = SPINLOCK_INIT;
static struct vfs_prefetch_job *vfs_prefetch_head;
static struct vfs_prefetch_job *vfs_prefetch_tail;
static uint32_t vfs_prefetch_depth;
static wait_queue_t vfs_prefetch_wait;
static volatile int vfs_prefetch_up;
static volatile int vfs_prefetch_starting;

static void vfs_prefetch_worker(void) {
  struct thread *self = sched_get_current();
  for (;;) {
    struct vfs_prefetch_job *job = NULL;

    spinlock_acquire(&vfs_prefetch_lock);
    if (vfs_prefetch_head) {
      job = vfs_prefetch_head;
      vfs_prefetch_head = job->next;
      if (!vfs_prefetch_head)
        vfs_prefetch_tail = NULL;
      vfs_prefetch_depth--;
    }
    spinlock_release(&vfs_prefetch_lock);

    if (!job) {
      if (!self)
        return;
      wait_queue_entry_t entry = { .thread = self, .next = NULL };

      /* Mask local ticks while publishing the wait entry, then recheck the
       * queue. That closes both the timer-before-registration and
       * enqueue-before-park races without periodic idle wakeups. */
      hal_irq_state_t flags = hal_irq_save();
      self->wakeup_ticks = 0;
      self->state = THREAD_BLOCKED;
      wait_queue_add(&vfs_prefetch_wait, &entry);

      spinlock_acquire(&vfs_prefetch_lock);
      bool have_work = vfs_prefetch_head != NULL;
      spinlock_release(&vfs_prefetch_lock);
      if (have_work) {
        self->state = THREAD_RUNNING;
        wait_queue_remove(&vfs_prefetch_wait, &entry);
        hal_irq_restore(flags);
        continue;
      }

      hal_irq_restore(flags);
      sched_yield();
      flags = hal_irq_save();
      self->wakeup_ticks = 0;
      if (self->state == THREAD_BLOCKED)
        self->state = THREAD_RUNNING;
      wait_queue_remove(&vfs_prefetch_wait, &entry);
      hal_irq_restore(flags);
      continue;
    }

    /* vfs_cache_readahead() stops after one MAX_READAHEAD_PAGES run, so walk
     * a large job in chunks; each chunk skips pages that are already cached. */
    for (uint32_t done = 0; done < job->length;) {
      uint32_t chunk = job->length - done;
      if (chunk > MAX_READAHEAD_PAGES * PAGE_SIZE)
        chunk = MAX_READAHEAD_PAGES * PAGE_SIZE;
      if (job->offset + done >= job->node->length)
        break;
      vfs_cache_readahead(job->node, job->offset + done, chunk);
      done += chunk;
    }
    vfs_close(job->node);
    kfree(job);
  }
}

static void vfs_prefetch_start(void) {
  if (__atomic_load_n(&vfs_prefetch_up, __ATOMIC_ACQUIRE))
    return;

  int expected = 0;
  if (!__atomic_compare_exchange_n(&vfs_prefetch_starting, &expected, 1, false,
                                   __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    return;

  wait_queue_init(&vfs_prefetch_wait);
  /* One worker kept the device at queue depth one: every async window
   * waited behind the previous one while demand faults queued behind both.
   * A second worker overlaps two windows; pages are inserted as loading, so
   * workers and demand readers never fill the same page twice. */
  struct thread *worker =
      sched_create_kernel_thread(vfs_prefetch_worker, NULL, true);
  if (worker) {
    strcpy(worker->comm, "vfs-prefetch");
    struct thread *second =
        sched_create_kernel_thread(vfs_prefetch_worker, NULL, true);
    if (second)
      strcpy(second->comm, "vfs-prefetch");
    __atomic_store_n(&vfs_prefetch_up, 1, __ATOMIC_RELEASE);
  } else {
    __atomic_store_n(&vfs_prefetch_starting, 0, __ATOMIC_RELEASE);
  }
}

void vfs_cache_prefetch_async(vfs_node_t *node, uint32_t offset,
                              uint32_t length) {
  if (!node || !length)
    return;

  vfs_prefetch_start();
  if (!__atomic_load_n(&vfs_prefetch_up, __ATOMIC_ACQUIRE)) {
    /* No worker (early boot or OOM): keep the caller synchronous. */
    vfs_cache_readahead(node, offset, length);
    return;
  }

  struct vfs_prefetch_job *job = kmalloc(sizeof(*job));
  if (!job) {
    vfs_cache_readahead(node, offset, length);
    return;
  }

  vfs_open(node);
  job->node = node;
  job->offset = offset;
  job->length = length;
  job->next = NULL;

  bool queued = false;
  bool merged = false;
  uint32_t new_end = offset + length;
  if (new_end < offset)
    new_end = UINT32_MAX;
  spinlock_acquire(&vfs_prefetch_lock);
  for (struct vfs_prefetch_job *it = vfs_prefetch_head; it; it = it->next) {
    if (it->node != node)
      continue;
    uint32_t it_end = it->offset + it->length;
    if (it_end < it->offset)
      it_end = UINT32_MAX;
    if (offset >= it->offset && new_end <= it_end) {
      merged = true;
      break;
    }
    if (offset <= it_end && new_end >= it->offset) {
      uint32_t lo = offset < it->offset ? offset : it->offset;
      uint32_t hi = new_end > it_end ? new_end : it_end;
      if (hi - lo <= 1024u * 1024u) {
        it->offset = lo;
        it->length = hi - lo;
        merged = true;
        break;
      }
    }
  }
  if (!merged && vfs_prefetch_depth < VFS_PREFETCH_QUEUE_MAX) {
    if (vfs_prefetch_tail)
      vfs_prefetch_tail->next = job;
    else
      vfs_prefetch_head = job;
    vfs_prefetch_tail = job;
    vfs_prefetch_depth++;
    queued = true;
  }
  spinlock_release(&vfs_prefetch_lock);

  if (!queued) {
    /* Merged into an existing job, or queue full: release our extra ref. */
    vfs_close(node);
    kfree(job);
    return;
  }

  wait_queue_wake_one(&vfs_prefetch_wait);
}

/*
 * Readahead for a cold page fault on a file mapping (ELF text/data, mmap).
 * The faulting process waits only for a 128 KB synchronous window; the next
 * window goes to the vfs-prefetch worker so the disk stays busy while the
 * process runs.  Each further cold fault on the same file doubles that async
 * window (256 KB .. 1 MB), so a large library is read
 * in a handful of big requests instead of one blocking 128 KB read per fault.
 *
 * That pays off where a seek costs more than the transfer. Without seek time it
 * reads whole libraries of which a program needs a few pages (four times the
 * data Linux reads for the same boot), and the needed reads queue behind the
 * rest. There, only faults that continue the previous window read ahead.
 */
#define FAULT_RA_SYNC_BYTES (128u * 1024u)
#define FAULT_RA_ASYNC_MIN (256u * 1024u)
/* Bound one speculative job to four 256 KiB runs so sparse library
 * faults do not monopolize the prefetch worker. */
#define FAULT_RA_ASYNC_MAX (1024u * 1024u)
#define FAULT_RA_ASYNC_FILE_MAX (256u * 1024u * 1024u)

size_t kswapd_low_pages;

void vfs_cache_fault_readahead(vfs_node_t *node, uint32_t offset) {
  if (!node || !node->read || (node->flags & FS_TYPE_MASK) != FS_FILE)
    return;
  offset &= ~(PAGE_SIZE - 1);
  uint32_t win_off = offset & ~(FAULT_RA_SYNC_BYTES - 1);
  (void)vfs_cache_readahead(node, win_off, FAULT_RA_SYNC_BYTES);
  if (win_off < offset) {
    vfs_page_t *p = vfs_cache_lookup(node, offset);
    if (p)
      vfs_cache_put(node, p);
    else
      (void)vfs_cache_readahead(node, offset, FAULT_RA_SYNC_BYTES);
  }

  /* Huge mappings (databases, VM images) are usually accessed randomly; a
   * 1 MB read per fault there would waste I/O and memory.  Binaries and
   * shared libraries are well below this. */
  if (node->length > FAULT_RA_ASYNC_FILE_MAX)
    return;
  uint32_t async_off = win_off + FAULT_RA_SYNC_BYTES;
  if (async_off <= offset)
    async_off = offset + FAULT_RA_SYNC_BYTES;
  if (async_off <= offset || async_off >= node->length)
    return;

  spinlock_acquire(&node->pages_lock);
  /* With a hard disk, guessing ahead is cheaper than a seek, unless memory is
   * short: the guess then evicts pages that programs need. */
  if (node->nonrotational ||
      pmm_get_free_pages_including_pcp() < 2 * kswapd_low_pages) {
    bool sequential = win_off && win_off == node->fault_ra_next;
    if (!sequential) {
      node->fault_ra_window = 0;
      node->fault_ra_next = async_off;
      spinlock_release(&node->pages_lock);
      return;
    }
  }
  uint32_t win = node->fault_ra_window;
  win = win ? win * 2 : FAULT_RA_ASYNC_MIN;
  if (win > FAULT_RA_ASYNC_MAX)
    win = FAULT_RA_ASYNC_MAX;
  node->fault_ra_window = win;
  node->fault_ra_next = async_off + win;
  spinlock_release(&node->pages_lock);

  vfs_cache_prefetch_async(node, async_off, win);
}

/* ── Demand-based exec prefetch ──────────────────────────────────────────────
 * The first EXEC_PROFILE_WINDOW cold file-backed faults of a process are
 * recorded against its executable (current->exe_path), one 128 KB window per
 * fault.  The next exec of that executable queues the same windows as
 * background readahead, so a repeat launch finds its startup pages cached.
 * Profiles last for the current boot.  Each recorded node holds a reference,
 * so it stays valid while its profile exists.  Nothing is evicted: once the
 * table is full, new executables are not recorded. */
#define EXEC_PROFILE_SLOTS 64
#define EXEC_PROFILE_ENTRIES 32
#define EXEC_PROFILE_WINDOW 64
#define EXEC_PROFILE_RA_BYTES FAULT_RA_SYNC_BYTES

struct exec_profile_entry {
  vfs_node_t *node;
  uint32_t offset;
};

struct exec_profile {
  bool used;
  uint32_t count;
  char exe[256];
  struct exec_profile_entry ent[EXEC_PROFILE_ENTRIES];
};

static struct exec_profile exec_profiles[EXEC_PROFILE_SLOTS];
static spinlock_t exec_profile_lock = SPINLOCK_INIT;

void vfs_exec_profile_note_cold(vfs_node_t *node, uint32_t offset,
                                const char *exe, uint64_t cold_index) {
  if (!node || !exe || !exe[0] || cold_index > EXEC_PROFILE_WINDOW)
    return;
  offset &= ~(uint32_t)(EXEC_PROFILE_RA_BYTES - 1);

  spinlock_acquire(&exec_profile_lock);
  struct exec_profile *prof = NULL;
  struct exec_profile *spare = NULL;
  for (int i = 0; i < EXEC_PROFILE_SLOTS; i++) {
    struct exec_profile *p = &exec_profiles[i];
    if (!p->used) {
      if (!spare)
        spare = p;
    } else if (strcmp(p->exe, exe) == 0) {
      prof = p;
      break;
    }
  }
  if (!prof && spare) {
    prof = spare;
    prof->used = true;
    prof->count = 0;
    strncpy(prof->exe, exe, sizeof(prof->exe) - 1);
    prof->exe[sizeof(prof->exe) - 1] = '\0';
  }
  if (prof && prof->count < EXEC_PROFILE_ENTRIES) {
    bool seen = false;
    for (uint32_t j = 0; j < prof->count && !seen; j++)
      seen = prof->ent[j].node == node && prof->ent[j].offset == offset;
    if (!seen) {
      vfs_node_ref(node);
      prof->ent[prof->count].node = node;
      prof->ent[prof->count].offset = offset;
      prof->count++;
    }
  }
  spinlock_release(&exec_profile_lock);
}

void vfs_exec_profile_prefetch(const char *exe) {
  struct exec_profile_entry todo[EXEC_PROFILE_ENTRIES];
  uint32_t n = 0;
  if (!exe || !exe[0])
    return;

  spinlock_acquire(&exec_profile_lock);
  for (int i = 0; i < EXEC_PROFILE_SLOTS; i++) {
    struct exec_profile *p = &exec_profiles[i];
    if (p->used && strcmp(p->exe, exe) == 0) {
      n = p->count;
      for (uint32_t j = 0; j < n; j++) {
        todo[j] = p->ent[j];
        vfs_node_ref(todo[j].node); /* keeps the node alive after unlock */
      }
      break;
    }
  }
  spinlock_release(&exec_profile_lock);

  for (uint32_t j = 0; j < n; j++) {
    /* The async queue takes its own reference.  If the queue is full the
     * window is left to demand paging rather than blocking the exec. */
    vfs_cache_prefetch_async(todo[j].node, todo[j].offset,
                             EXEC_PROFILE_RA_BYTES);
    vfs_close(todo[j].node);
  }
}

void vfs_exec_profile_invalidate(void) {
  for (int i = 0; i < EXEC_PROFILE_SLOTS; i++) {
    vfs_node_t *nodes[EXEC_PROFILE_ENTRIES];
    uint32_t n = 0;
    spinlock_acquire(&exec_profile_lock);
    struct exec_profile *p = &exec_profiles[i];
    if (p->used) {
      n = p->count;
      for (uint32_t j = 0; j < n; j++)
        nodes[j] = p->ent[j].node;
      p->count = 0;
      p->used = false;
      p->exe[0] = '\0';
    }
    spinlock_release(&exec_profile_lock);

    for (uint32_t j = 0; j < n; j++)
      vfs_close(nodes[j]);
  }
}

void vfs_exec_profile_drop_node(vfs_node_t *node) {
  if (!node)
    return;
  uint32_t dropped = 0;
  spinlock_acquire(&exec_profile_lock);
  for (int i = 0; i < EXEC_PROFILE_SLOTS; i++) {
    struct exec_profile *p = &exec_profiles[i];
    if (!p->used)
      continue;
    for (uint32_t j = 0; j < p->count;) {
      if (p->ent[j].node == node) {
        p->ent[j] = p->ent[--p->count];
        dropped++;
      } else {
        j++;
      }
    }
  }
  spinlock_release(&exec_profile_lock);

  for (uint32_t i = 0; i < dropped; i++)
    vfs_close(node);
}
