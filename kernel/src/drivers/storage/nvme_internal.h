/* Shared by nvme.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_STORAGE_NVME_INTERNAL_H
#define SRC_DRIVERS_STORAGE_NVME_INTERNAL_H

#include "drivers/storage/nvme.h"
#include "apic/lapic_timer.h"
#include "arch/uaccess.h"
#include "console/console.h"
#include "console/klog.h"
#include <ascension/cpu/irq.h>
#include "drivers/manager/device.h"
#include "drivers/pci/pci.h"
#include "drivers/pci/pci_irq.h"
#include "drivers/storage/block.h"
#include "hal/hal.h"
#include "lib/string.h"
#include "lib/tsc.h"
#include "lock/spinlock.h"
#include <ascension/mm/dma_alloc.h>
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <ascension/fs/vfs.h>
#include "smp/smp.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NVME_MAX_CONTROLLERS 8
#define NVME_TIMEOUT_MS 5000u

#define NVME_CID_MAX 64u
/* lba * 512 (the virtual byte offset in nvme_io) must not wrap, so a namespace
 * whose virtual sector count exceeds this is rejected at Identify time. */
#define NVME_MAX_SECTORS (UINT64_MAX / 512u)
/* PRP list pages handed out lazily per CID, up to the chain limit. */
#define NVME_PRP_PAGES NVME_PRP_LIST_PAGES

struct nvme_prp_pool {
  uint64_t *page[NVME_PRP_PAGES];
  uint64_t phys[NVME_PRP_PAGES];
};

struct nvme_queue {
  uint16_t qid;
  uint16_t depth; /* number of entries */
  uint16_t tail;  /* SQ producer index */
  uint16_t head;  /* CQ consumer index */
  uint8_t phase;  /* expected CQ phase bit */
  bool valid;
  nvme_command_t *sq;
  volatile nvme_completion_t *cq;
  uint64_t sq_phys;
  uint64_t cq_phys;
  uint32_t sq_db_off;
  uint32_t cq_db_off;
  /* Shadow doorbells (Doorbell Buffer Config), I/O queues only; NULL when the
   * controller does not use them and the MMIO doorbell is written directly. */
  volatile uint32_t *sq_shadow_db;
  volatile uint32_t *sq_shadow_ei;
  volatile uint32_t *cq_shadow_db;
  volatile uint32_t *cq_shadow_ei;
};

/*
 * One I/O queue pair plus everything that used to be controller-wide: the CID
 * bitmap/verdicts/SQ tail and the PRP list pages.  Submissions from one CPU
 * only touch its own queue's fields, so scaling never contends on a shared
 * lock.  A controller reset still tears all queues down together.
 */
struct __attribute__((aligned(64))) nvme_iovq {
  struct nvme_queue q;
  spinlock_t lock;    /* CID bitmap, verdicts, SQ tail */
  spinlock_t cq_lock; /* single CQ consumer */
  uint64_t cid_in_use;
  volatile int cid_result[NVME_CID_MAX];
  wait_queue_t cid_wq[NVME_CID_MAX];
  /* Pipelined submitters park here; a drain wakes every batch waiter when any
   * completion landed, and each reaps its own CID set. */
  wait_queue_t batch_wq;
  wait_queue_t cid_free_wq;
  struct nvme_prp_pool prp[NVME_CID_MAX];
  uint16_t vector;      /* MSI-X table index feeding this queue */
  uint16_t queue_index; /* 0-based position in ctrl->io[] */
  uint64_t submitted;   /* commands submitted (Phase 6 diagnostics) */
};

struct nvme_namespace {
  struct nvme_controller *ctrl;
  uint32_t nsid;
  bool present;
  uint64_t nsze; /* logical blocks */
  uint8_t lba_shift;
  uint32_t lba_size;
  uint64_t total_sectors; /* virtual 512-byte sectors */
  char name[16];
  struct block_device blkdev;

  /*
   * Sub-LBA (read-modify-write) support for namespaces whose logical block is
   * larger than a virtual sector.  A single DMA page holds any accepted LBA,
   * rmw_lock serializes the partial path and rmw_wq parks waiters on it.
   */
  void *rmw_buf;
  uint64_t rmw_phys;
  spinlock_t rmw_state;
  wait_queue_t rmw_wq;
  bool rmw_held;
};

struct nvme_controller {
  struct pci_device *pdev;
  volatile nvme_regs_t *regs;
  uint64_t bar_phys;
  uint64_t bar_size;
  uint64_t cap;
  uint32_t vs;
  uint8_t dstrd;
  uint8_t index;
  char name[16];

  bool started;
  volatile bool failed;
  bool io_ready;
  bool logged; /* Identify details already printed once */
  bool logged_dbbuf;
  volatile bool pm_quiescing;
  volatile uint32_t pm_activity;
  bool pm_suspended;
  bool pm_was_started;
  uint16_t pm_saved_pci_command;

  /*
   * True only while CC.EN=0 and CSTS.RDY=0 have been observed (or the
   * controller was never enabled).  It gates freeing DMA pages: a controller
   * that ignored CC.EN=0 could still be writing to a queue or bounce buffer,
   * so those pages stay allocated rather than becoming a use-after-free.
   * Set false when CC.EN=1 is acknowledged, true by nvme_controller_disable.
   */
  volatile bool dma_quiesced;

  uint8_t mdts;
  uint16_t nn;
  uint32_t max_transfer;
  char sn[21];
  char mn[41];
  char fr[9];

  /* Completion interrupt (MSI-X, MSI or INTx).  When unavailable the driver
   * polls and never asks the controller to raise anything. */
  struct pci_irq irq;
  bool irq_active;

  struct nvme_queue admin;
  spinlock_t admin_lock;
  uint32_t admin_cid;

  struct nvme_iovq io[NVME_MAX_QUEUES];
  unsigned io_queue_count;  /* successfully created queue pairs (>= 1) */
  unsigned wanted_queues;   /* min(ncpus, NVME_MAX_QUEUES) */

  /* Incremented on every enable.  A waiter that sees a different generation
   * knows its command was discarded by a reset and reports a transport error;
   * the recovery path also uses it to wait for an in-flight recovery. */
  volatile uint32_t generation;
  volatile int recovering;
  wait_queue_t recover_wq;
  volatile uint64_t cpu_seen;  /* CPUs observed by the I/O path (debug) */
  volatile uint64_t apic_seen; /* LAPIC IDs observed by the I/O path */
  volatile uint64_t hint_hits; /* times the affinity hint picked a queue */
  volatile uint64_t hint_cpu[NVME_MAX_QUEUES]; /* histogram of hint CPUs */
  volatile uint64_t nohint_multi; /* calls without a single-CPU mask */
  volatile uint64_t nohint_none;  /* calls with no current thread */
  volatile uint64_t wait_blocks;  /* I/O waiters that slept */
  volatile uint64_t vector_irqs[PCI_IRQ_MAX_VECTORS]; /* IRQs per vector */

  void *id_virt;
  uint64_t id_phys;

  /* Shadow doorbell + EventIdx pages (OACS.DBBUF). Kept across resets; the
   * command is re-issued on every enable because CC.EN=0 forgets it. */
  uint16_t oacs;
  bool dbbuf_enabled;
  volatile uint32_t *dbbuf_dbs;
  uint64_t dbbuf_dbs_phys;
  volatile uint32_t *dbbuf_eis;
  uint64_t dbbuf_eis_phys;

  struct nvme_namespace namespaces[NVME_MAX_NAMESPACES];
  unsigned ns_count;
};

/*
 * MSI-X vector -> queue dispatcher.  A vector feeds one queue when there are
 * enough vectors, or a range of queues when the MSI-X table (msix_qsize) is
 * smaller than the queue count.  INTx has no stable CPU vector here, so its
 * handler drains every queue of the controller directly.
 */
struct nvme_vector_entry {
  struct nvme_controller *ctrl;
  uint16_t queue_mask;
};
#ifdef NVME_BATCH_IO
static inline int nvme_ns_read_batch(struct block_device *dev,
                              struct block_io_req *reqs, unsigned n);
static inline int nvme_ns_write_batch(struct block_device *dev,
                               struct block_io_req *reqs, unsigned n);
#endif

#ifdef NVME_FUA
#define NVME_FUA_DEFAULT true
#else
#define NVME_FUA_DEFAULT false
#endif

extern struct nvme_controller *nvme_controllers[NVME_MAX_CONTROLLERS];
extern unsigned nvme_count;
extern bool nvme_runtime;
bool nvme_pm_io_enter(struct nvme_controller *ctrl);
extern volatile int nvme_fault_wedge;
extern struct nvme_vector_entry nvme_vector_map[256];
struct nvme_iovq *nvme_current_vq(struct nvme_controller *ctrl);
bool nvme_wait_csts(struct nvme_controller *ctrl, uint32_t mask,
                           uint32_t expected, uint32_t timeout_ms);
bool nvme_controller_disable(struct nvme_controller *ctrl);
void nvme_fail_stop(struct nvme_controller *ctrl, const char *reason);
void nvme_queue_reset(struct nvme_queue *q);
bool nvme_queue_alloc(struct nvme_queue *q, uint16_t qid, uint16_t depth,
                             uint8_t dstrd);
int nvme_identify(struct nvme_controller *ctrl, uint32_t nsid,
                         uint32_t cns, uint16_t *status);
void nvme_ring_doorbell(struct nvme_controller *ctrl, uint32_t db_off,
                               volatile uint32_t *shadow,
                               volatile uint32_t *event_idx, uint16_t value);
void nvme_dbbuf_setup(struct nvme_controller *ctrl);
unsigned nvme_negotiate_io_queues(struct nvme_controller *ctrl);
int nvme_create_io_queues(struct nvme_controller *ctrl,
                                 unsigned queue_limit);
void nvme_irq_map_queues(struct nvme_controller *ctrl);
uint32_t nvme_max_transfer_for(uint8_t mdts);
bool nvme_ns_geometry(uint64_t nsze, uint8_t lbads, uint16_t ms,
                             uint64_t *total_sectors);
bool nvme_parse_namespace(struct nvme_controller *ctrl, uint32_t nsid);
bool nvme_scan_active_namespaces(struct nvme_controller *ctrl);
void nvme_register_namespaces(struct nvme_controller *ctrl);
int nvme_controller_start(struct nvme_controller *ctrl);
void __attribute__((unused))
nvme_controller_stop(struct nvme_controller *ctrl);
bool nvme_controller_shutdown(struct nvme_controller *ctrl);
int nvme_pm_suspend(struct device *dev);
int nvme_pm_resume(struct device *dev);
void nvme_controller_release(struct nvme_controller *ctrl);
void nvme_drain_cq(struct nvme_controller *ctrl, struct nvme_iovq *vq,
                          bool wake);
bool nvme_irq_setup(struct nvme_controller *ctrl);
bool nvme_may_block(void);
int nvme_io_wait(struct nvme_controller *ctrl, struct nvme_iovq *vq,
                        uint32_t cid, uint32_t generation);
int nvme_io_wait_many(struct nvme_controller *ctrl, struct nvme_iovq *vq,
                             const uint32_t *cids, int *verdicts, unsigned n,
                             uint32_t generation);
bool nvme_build_prp(struct nvme_iovq *vq, uint32_t cid, uint64_t va,
                           uint32_t bytes, uint64_t *prp1_out,
                           uint64_t *prp2_out);
int nvme_cid_claim_locked(struct nvme_iovq *vq);
int nvme_alloc_cid(struct nvme_controller *ctrl, struct nvme_iovq *vq);
void nvme_free_cid(struct nvme_iovq *vq, uint32_t cid);
int nvme_sq_submit(struct nvme_controller *ctrl, struct nvme_iovq *vq,
                          uint16_t cid, const nvme_command_t *cmd,
                          uint32_t generation);
void nvme_account_read_latency(struct block_device *dev, uint64_t dt,
                                      unsigned n);
int nvme_io_direct(struct nvme_controller *ctrl,
                          struct nvme_namespace *ns, uint64_t slba,
                          uint32_t nlb, uint64_t va, bool write, bool fua);
int nvme_io_bounce(struct nvme_controller *ctrl,
                          struct nvme_namespace *ns, uint64_t slba,
                          uint32_t nlb, uint8_t *buf, bool write,
                          bool user_ptr, uint32_t chunk_bytes, bool fua);
int nvme_io(struct nvme_namespace *ns, uint64_t lba, uint32_t count,
                   uint8_t *buf, bool write, bool fua);

/* Pipelined submit/wait core; defined after nvme_io() because its fallback
 * path reuses the full single-request translation. */
int nvme_io_batch(struct nvme_controller *ctrl, struct nvme_namespace *ns,
                         struct block_io_req *reqs, unsigned n, bool write,
                         bool fua);
int nvme_ns_read(struct block_device *dev, uint64_t lba, uint32_t count,
                        void *buf);
int nvme_ns_write(struct block_device *dev, uint64_t lba,
                         uint32_t count, const void *buf);
int nvme_ns_write_fua(struct block_device *dev, uint64_t lba,
                             uint32_t count, const void *buf);
int nvme_ns_flush(struct block_device *dev);

static inline void nvme_pm_io_exit(struct nvme_controller *ctrl) {
  __atomic_sub_fetch(&ctrl->pm_activity, 1, __ATOMIC_ACQ_REL);
  sched_hold_exit();
}

/* MMIO helpers ------------------------------------------------------------ */

static inline uint32_t nvme_read32(const struct nvme_controller *ctrl,
                                   uint32_t offset) {
  return *(volatile uint32_t *)((volatile uint8_t *)ctrl->regs + offset);
}

static inline void nvme_write32(const struct nvme_controller *ctrl,
                                uint32_t offset, uint32_t value) {
  *(volatile uint32_t *)((volatile uint8_t *)ctrl->regs + offset) = value;
}

static inline void nvme_queue_depth_for(uint64_t cap, uint16_t *out) {
  uint32_t depth = (uint32_t)NVME_CAP_MQES(cap) + 1u;
  if (depth > NVME_ADMIN_QUEUE_DEPTH)
    depth = NVME_ADMIN_QUEUE_DEPTH;
  if (depth < 2)
    depth = 2; /* the spec minimum */
  *out = (uint16_t)depth;
}

/* Block device registration ------------------------------------------------- */

static inline struct nvme_namespace *nvme_ns_from_block(struct block_device *dev) {
  return (struct nvme_namespace *)dev->driver_data;
}

#ifdef NVME_RESET_RECOVERY
/*
 * Bring a fail-stopped controller back by resetting it.  Only one recovery
 * runs at a time; a thread that arrives while one is in flight waits for it
 * (observable through the generation change) instead of racing CC.EN.
 */
static inline bool nvme_recover(struct nvme_controller *ctrl) {
  if (!ctrl)
    return false;
  if (__atomic_exchange_n(&ctrl->recovering, 1, __ATOMIC_ACQ_REL)) {
    uint32_t generation = ctrl->generation;
    uint64_t deadline = lapic_timer_get_ms() + NVME_TIMEOUT_MS;
    while (__atomic_load_n(&ctrl->recovering, __ATOMIC_ACQUIRE) &&
           ctrl->generation == generation &&
           lapic_timer_get_ms() < deadline) {
      if (nvme_may_block()) {
        struct thread *self = sched_get_current();
        wait_queue_entry_t wqe = {.thread = self};
        hal_irq_state_t irq_flags = hal_irq_save();
        self->wakeup_ticks = lapic_timer_get_ticks() + 10;
        self->state = THREAD_BLOCKED;
        wait_queue_add_tail(&ctrl->recover_wq, &wqe);
        if (!__atomic_load_n(&ctrl->recovering, __ATOMIC_ACQUIRE) ||
            ctrl->generation != generation) {
          self->state = THREAD_RUNNING;
          self->wakeup_ticks = 0;
          hal_irq_restore(irq_flags);
          wait_queue_remove(&ctrl->recover_wq, &wqe);
          break;
        }
        hal_irq_restore(irq_flags);
        sched_yield();
        self->wakeup_ticks = 0;
        self->state = THREAD_RUNNING;
        wait_queue_remove(&ctrl->recover_wq, &wqe);
      } else {
        hal_cpu_relax();
      }
    }
    return !ctrl->failed && ctrl->started && ctrl->io_ready;
  }

  kprintf("[NVMe] %s reset recovery after I/O transport failure\n", ctrl->name);
  nvme_controller_stop(ctrl);
  bool ok = nvme_controller_start(ctrl) == 0;
  if (!ok)
    nvme_fail_stop(ctrl, "reset recovery failed");
  __atomic_store_n(&ctrl->recovering, 0, __ATOMIC_RELEASE);
  wait_queue_wake_all(&ctrl->recover_wq);
  return ok;
}
#endif

#ifdef NVME_BATCH_IO
static inline int nvme_ns_read_batch(struct block_device *dev,
                              struct block_io_req *reqs, unsigned n) {
  struct nvme_namespace *ns = nvme_ns_from_block(dev);
  if (!ns || !reqs || n == 0)
    return -1;
  struct nvme_controller *ctrl = ns->ctrl;
  if (!nvme_pm_io_enter(ctrl))
    return -16;
  int rc = nvme_io_batch(ns->ctrl, ns, reqs, n, false, false);
  for (unsigned i = 0; i < n; i++)
    if (reqs[i].result == 0)
      block_stat_read(dev, reqs[i].count);
  nvme_pm_io_exit(ctrl);
  return rc;
}

static inline int nvme_ns_write_batch(struct block_device *dev,
                               struct block_io_req *reqs, unsigned n) {
  struct nvme_namespace *ns = nvme_ns_from_block(dev);
  if (!ns || !reqs || n == 0)
    return -1;
  struct nvme_controller *ctrl = ns->ctrl;
  if (!nvme_pm_io_enter(ctrl))
    return -16;
  int rc = nvme_io_batch(ns->ctrl, ns, reqs, n, true, NVME_FUA_DEFAULT);
  for (unsigned i = 0; i < n; i++)
    if (reqs[i].result == 0)
      block_stat_write(dev, reqs[i].count);
  nvme_pm_io_exit(ctrl);
  return rc;
}
#endif /* NVME_BATCH_IO */

#endif
