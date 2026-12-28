#include "nvme_internal.h"

/* Heap-allocated on probe: one controller is ~97 KiB (64 CIDs x queues of
 * wait queues and PRP pools), so a static array of 8 cost ~780 KiB of .bss on
 * machines with one NVMe drive or none.  Slots are kept once allocated and
 * reused by a later probe. */
struct nvme_controller *nvme_controllers[NVME_MAX_CONTROLLERS];
unsigned nvme_count;
/* Set once nvme_init() completes.  Before that the driver is used from the
 * boot thread while storage is still being brought up, where blocking on a
 * wait queue (and a scheduler tick) is unnecessary; poll instead. */
bool nvme_runtime;
/* Test hook: while positive, submission doorbell writes are suppressed and
 * the count is decremented, so a command never reaches the controller and the
 * timeout/fail-stop (and, with recovery enabled, reset) path is exercised.
 * Only used by the NVME_SELFTEST fault-injection build. */
volatile int nvme_fault_wedge;
struct nvme_vector_entry nvme_vector_map[256];

/* The calling CPU's I/O queue; CPUs beyond the queue count share modulo. */
struct nvme_iovq *nvme_current_vq(struct nvme_controller *ctrl) {
  if (!ctrl->io_queue_count)
    return NULL;
  uint32_t cpu = 0;
  struct cpu_info *ci = cpu_get_current();
  if (ci)
    cpu = ci->cpu_id;

  /* User I/O syscalls run with IF masked (IA32_FMASK) and busy-poll the CQ,
   * so the scheduler cannot migrate the thread mid-request and every request
   * would otherwise land on the CPU that entered the syscall.  When the thread
   * is restricted to exactly one CPU, treat that as its queue affinity: a
   * caller that pins one worker per CPU then really drives one queue per CPU.
   * Unpinned threads keep using the current CPU. */
  struct thread *self = sched_get_current();
  if (self && self->cpu_affinity) {
    uint64_t mask = self->cpu_affinity;
    if ((mask & (mask - 1)) == 0) {
      uint32_t pinned = (uint32_t)__builtin_ctzll(mask);
      if (pinned < ctrl->io_queue_count) {
        cpu = pinned;
      }
    }
  }

  return &ctrl->io[cpu % ctrl->io_queue_count];
}

/* Controller state -------------------------------------------------------- */

bool nvme_wait_csts(struct nvme_controller *ctrl, uint32_t mask,
                           uint32_t expected, uint32_t timeout_ms) {
  uint64_t deadline = lapic_timer_get_ms() + timeout_ms;
  for (;;) {
    if ((nvme_read32(ctrl, NVME_REG_CSTS) & mask) == expected)
      return true;
    if (lapic_timer_get_ms() >= deadline)
      return false;
    hal_cpu_relax();
  }
}

/* Disable the controller and wait for CSTS.RDY to clear.  Idempotent.
 *
 * This is the DMA lifetime barrier: only after CSTS.RDY reads 0 has the
 * controller promised to stop issuing memory accesses, so callers may free
 * queue/bounce pages once ctrl->dma_quiesced is set.  A controller that never
 * clears RDY leaves the flag false and its DMA memory allocated. */
bool nvme_controller_disable(struct nvme_controller *ctrl) {
  uint32_t cc = nvme_read32(ctrl, NVME_REG_CC);
  if (!(cc & NVME_CC_EN)) {
    ctrl->dma_quiesced = true;
    return true;
  }
  nvme_write32(ctrl, NVME_REG_CC, cc & ~NVME_CC_EN);
  bool stopped = nvme_wait_csts(ctrl, NVME_CSTS_RDY, 0, NVME_TIMEOUT_MS);
  if (stopped)
    ctrl->dma_quiesced = true;
  return stopped;
}

void nvme_fail_stop(struct nvme_controller *ctrl, const char *reason) {
  if (ctrl->failed) {
    ctrl->io_ready = false;
    return;
  }
  ctrl->failed = true;
  ctrl->io_ready = false;
  ctrl->started = false;
  kprintf("[NVMe] %s fail-stop: %s\n", ctrl->name, reason);
  /* Clearing CC.EN stops the controller from touching DMA buffers.  Waiting
   * for RDY=0 before returning is what lets a timed-out I/O free its bounce
   * buffer: the device has acknowledged that no transfer is in flight. */
  if (!nvme_controller_disable(ctrl))
    kprintf("[NVMe] %s did not quiesce after fail-stop; DMA pages retained\n",
          ctrl->name);
}

/* Queues ------------------------------------------------------------------ */

void nvme_queue_reset(struct nvme_queue *q) {
  q->tail = 0;
  q->head = 0;
  q->phase = 1;
  if (q->sq)
    memset(q->sq, 0, NVME_PAGE_SIZE);
  if (q->cq)
    memset((void *)q->cq, 0, NVME_PAGE_SIZE);
}

bool nvme_queue_alloc(struct nvme_queue *q, uint16_t qid, uint16_t depth,
                             uint8_t dstrd) {
  memset(q, 0, sizeof(*q));
  q->qid = qid;
  q->depth = depth;
  q->phase = 1;

  q->sq = (nvme_command_t *)dma_alloc_page_flags(DMA_FLAG_ANYWHERE, &q->sq_phys);
  q->cq = (volatile nvme_completion_t *)dma_alloc_page_flags(DMA_FLAG_ANYWHERE,
                                                             &q->cq_phys);
  if (!q->sq || !q->cq) {
    if (q->sq) {
      dma_free_page(q->sq);
      q->sq = NULL;
    }
    if (q->cq) {
      dma_free_page((void *)q->cq);
      q->cq = NULL;
    }
    return false;
  }

  q->sq_db_off = nvme_sq_doorbell_offset(qid, dstrd);
  q->cq_db_off = nvme_cq_doorbell_offset(qid, dstrd);
  q->valid = true;
  nvme_queue_reset(q);
  return true;
}
