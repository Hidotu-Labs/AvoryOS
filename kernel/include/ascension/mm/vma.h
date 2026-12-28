#ifndef VMA_H
#define VMA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PROT_NONE  0x00
#define PROT_READ  0x01
#define PROT_WRITE 0x02
#define PROT_EXEC  0x04

// Linux mmap flags (must match sys_mm.c)
#define MAP_SHARED 0x01
#define MAP_PRIVATE 0x02
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
/* Linux mmap hint; its lock is not inherited by a fork child. */
#define MAP_LOCKED 0x2000
#define MAP_NORESERVE 0x4000
#define MAP_GROWSDOWN 0x0100
/* Linux user-space flag: pthread stacks are created with this.  The kernel
 * stores it verbatim in vma.flags (it is not stripped on mmap) so the fault
 * report can tell a fixed-size thread stack from a GROWSDOWN main stack. */
#define MAP_STACK 0x20000
#define MAP_HUGETLB 0x40000  /* Linux user-space flag: request huge pages */
/* Kernel-internal flags — stored in vma.flags, never exposed to user space */
/* vma->offset is the segment ID << 32 plus the byte offset into the segment. */
#define MAP_SYSV_SHM 0x100000000ULL
/* Kernel-internal: use 2 MB huge pages for this anonymous VMA.
 * Set automatically when madvise(MADV_HUGEPAGE) or MAP_HUGETLB is used. */
#define MAP_HUGEPAGE 0x200000000ULL
/* Kernel-internal: VMA created by the generic file-mmap path, so its PTEs hold
 * a PMM reference to page-cache frames that teardown must drop.  System V shm
 * and driver mmaps (DRM, fb, tmpfs) own their frames and must not set it. */
#define MAP_PAGECACHE 0x400000000ULL
#define MAP_DENY_SHARED_WRITE 0x800000000ULL
#define MAP_DENY_EXEC 0x1000000000ULL
/* file_size is an ELF segment's initialized byte count, including zero.
 * Bytes beyond that count are BSS even if the underlying file has more data. */
#define MAP_ELF_LOAD 0x2000000000ULL
/* Kernel-internal: madvise(MADV_NOHUGEPAGE) - never use automatic 2 MB pages
 * (thp_mode "always") for this anonymous VMA. */
#define MAP_NOHUGEPAGE 0x4000000000ULL

// VMA structure - internally represents an AVL Interval Tree Node
struct vma {
  uint64_t start;     // Start virtual address (page-aligned)
  uint64_t end;       // End virtual address (page-aligned, exclusive)
  uint64_t min_start; // Subtree minimum start for O(log N) gap queries
  uint64_t max_end;   // Subtree Tracking for Interval overlap queries
  uint64_t max_gap;   // Maximum internal gap between adjacent VMAs in subtree
  uint64_t prot;    // Protection flags (PROT_READ, PROT_WRITE, PROT_EXEC)
  uint64_t flags;   // Mapping flags (MAP_SHARED, MAP_PRIVATE, MAP_ANONYMOUS)
  uint64_t offset;    // File offset (for file-backed mappings)
  uint64_t file_size; // File size in bytes (for demand paging ELF segments)
  int fd; // File descriptor (for file-backed mappings, -1 if anonymous)
  void *file_node; // VFS node pointer (for demand paging)
  /* Linux-facing vm_area_struct owned by the LinuxKPI mmap bridge, when this
   * mapping came from a Linux f_op->mmap().  The bridge holds one reference
   * per native node referencing the wrapper and calls vm_ops->close() when
   * the last one drops (kernel/linuxkpi/src/mmap.c). */
  void *linux_vma;

  // NUMA Memory Policy
  int numa_policy;
  uint64_t numa_nodemask;
  int numa_preferred_node;
  uint8_t pkey;

  int height; // AVL Balance Height Tracker
  struct vma *left;
  struct vma *right;
};

#define VMA_CACHE_SIZE 4

// VMA list for a process (Tree Root with MRU locality cache)
struct vma_list {
  struct vma *root;
  int count; // Number of active dynamically allocated regions
  struct vma *cache[VMA_CACHE_SIZE]; // MRU cached VMAs for O(1) locality lookups
};

// Initialize a VMA list
void vma_list_init(struct vma_list *list);

// Destroy a VMA list, freeing all AVL tree nodes
void vma_list_destroy(struct vma_list *list);

// Add a new VMA region, returns 0 on success or -1 on overlap/OOM
int vma_add(struct vma_list *list, uint64_t start, uint64_t end, uint64_t prot,
            uint64_t flags, int fd, uint64_t offset, void *file_node,
            uint64_t file_size);

// Attach a Linux vm_area_struct wrapper (owned by the LinuxKPI bridge) to the
// VMA starting at `start`.  Takes a reference on the wrapper.  A missing VMA
// at `start` is ignored (best effort for the mmap path).
void vma_attach_linux(struct vma_list *list, uint64_t start, void *linux_vma);

// Take/drop a bare reference on a Linux wrapper without touching a native
// node.  Callers that must keep the wrapper alive across a remove/re-add
// (mprotect, mremap, stack growth) hold one across the operation.
void vma_linux_get(void *linux_vma);
void vma_linux_put(void *linux_vma);

// Collect the VA ranges of Linux-bridged VMAs (`v->linux_vma` set) whose
// address_space is `mapping` and whose file range overlaps
// [file_begin, file_end).  `from_start` resumes after a fixed-size batch
// (nodes with start <= from_start are skipped).  Appends at most `cap`
// [starts[i], ends[i]) pairs and returns how many were appended.
int vma_collect_mapping(struct vma_list *list, void *mapping,
                        uint64_t file_begin, uint64_t file_end,
                        bool even_cows, uint64_t from_start,
                        uint64_t starts[], uint64_t ends[], int cap);

// Remove a VMA region by address range (auto-splits and auto-unmaps Native
// structures) Returns true if any region was removed/split
bool vma_remove(struct vma_list *list, uint64_t start, uint64_t end);

#define VMA_DROP_BATCH 16
struct vma_drop_entry {
  void *file_node;
  void *linux_vma;
};
struct vma_drop_list {
  struct vma_drop_entry entries[VMA_DROP_BATCH];
  uint32_t count;
  bool more;
};

/* Remove VMAs under mm->lock while deferring final vfs_close() /
 * vma_linux_put() calls until after mm->lock is released. */
bool vma_remove_collect(struct vma_list *list, uint64_t start, uint64_t end,
                        struct vma_drop_list *drops);
void vma_drop_list_release(struct vma_drop_list *drops);

// Update protection bits for a range, splitting VMAs if necessary.
int vma_mprotect(struct vma_list *list, uint64_t start, uint64_t end,
                 uint64_t new_prot);
int vma_mprotect_pkey(struct vma_list *list, uint64_t start, uint64_t end,
                      uint64_t new_prot, int pkey);

// Find VMA containing a given address (O(log n))
struct vma *vma_find(struct vma_list *list, uint64_t addr);

// Find VMA that overlaps with given range (O(log n) Interval lookup)
struct vma *vma_find_overlap(struct vma_list *list, uint64_t start,
                             uint64_t end);

// Find nearest GROWSDOWN VMA below cr2 within max_limit
struct vma *vma_find_growdown(struct vma_list *list, uint64_t cr2,
                              uint64_t max_limit);

/* Fault-report snapshot.  Copied out under mm->lock so the reporter can print
 * without holding the lock (klog can take console locks). */
struct vma_snapshot {
  uint64_t start;
  uint64_t end;
  uint64_t prot;
  uint64_t flags;
  uint64_t offset;
  int fd;
  bool valid;
};

/* Fill prev/hit/next around addr: hit is the VMA containing addr (if any),
 * prev is the closest VMA ending at or below addr, next is the closest VMA
 * starting above addr.  Caller must hold mm->lock; performs no allocation. */
void vma_snapshot_neighbors(struct vma_list *list, uint64_t addr,
                            struct vma_snapshot *prev,
                            struct vma_snapshot *hit,
                            struct vma_snapshot *next);

/* Snapshot up to cap MAP_STACK VMAs (pthread thread stacks) into out.
 * Returns the total number of MAP_STACK VMAs (may exceed cap; only the first
 * cap are stored).  Caller must hold mm->lock; performs no allocation. */
int vma_snapshot_stacks(struct vma_list *list, struct vma_snapshot *out,
                        int cap);

// Scan tree to find the first linearly unmapped gap capable of fitting 'length'
// cleanly.
uint64_t vma_find_gap(struct vma_list *list, uint64_t length,
                      uint64_t base_addr, uint64_t limit_addr);

// Dynamically condense adjacent matching boundary limits sequentially into
// monolithic mappings natively.
void vma_merge_adjacent(struct vma_list *list);

// Merge adjacent compatible VMAs touching [start, end) without flattening the
// entire AVL tree.
void vma_merge_range(struct vma_list *list, uint64_t start, uint64_t end);

// Clone VMA list for fork (shared mappings stay shared, private get copied).
// Returns false and destroys any partial destination on allocation failure.
bool vma_list_clone(struct vma_list *dst, struct vma_list *src);

// Sum of every VMA's [start, end) length, in bytes: the address space a
// process has actually declared, which is what Linux reports as VmSize.
// Callers must hold mm->lock (the tree is mutated in place by brk/mmap/munmap).
uint64_t vma_total_bytes(struct vma_list *list);

// Dump VMA list to klog for debugging
void vma_dump(struct vma_list *list);

#endif // VMA_H
