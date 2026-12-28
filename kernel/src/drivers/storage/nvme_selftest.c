#include "nvme_internal.h"

/* Self-test hooks --------------------------------------------------------- */

#ifdef NVME_SELFTEST

static int nvme_test_identify_ops_on(struct nvme_controller *ctrl,
                                     unsigned ops) {
  unsigned failures = 0;
  for (unsigned i = 0; i < ops; i++) {
    uint32_t cns;
    uint32_t nsid = 0;

    if ((i & 1u) == 0 || ctrl->ns_count == 0) {
      cns = NVME_ID_CNS_CONTROLLER;
    } else {
      cns = NVME_ID_CNS_NAMESPACE;
      nsid = ctrl->namespaces[(i / 2) % ctrl->ns_count].nsid;
    }

    uint16_t sc = 0;
    if (nvme_identify(ctrl, nsid, cns, &sc) != 0 || sc != NVME_SC_SUCCESS) {
      if (failures < 4)
        kprintf("[NVMe] %s identify stress failed op=%u cns=%u sc=%02x\n",
              ctrl->name, i, cns, sc);
      failures++;
    }
  }
  return (int)failures;
}

/*
 * Forced-timeout fault injection (NVME_SELFTEST_FAULT_TIMEOUT=1): wedge one
 * Flush command by suppressing its submission doorbell, verify the waiter
 * times out after the normal 5 s, that the controller fail-stopped with
 * CC.EN cleared, then bring it back up so the rest of the boot continues.
 * NVME_SELFTEST_FAULT_INDEX selects a single controller (default: all) so the
 * two-controller isolation test can wedge one and check the other.
 */
#ifdef NVME_SELFTEST_FAULT_TIMEOUT
#ifndef NVME_SELFTEST_FAULT_INDEX
#define NVME_SELFTEST_FAULT_INDEX (~0u)
#endif

static int nvme_test_fault_timeout_on(struct nvme_controller *ctrl) {
  struct nvme_namespace *ns = NULL;
  for (unsigned i = 0; i < NVME_MAX_NAMESPACES; i++) {
    if (ctrl->namespaces[i].present && ctrl->namespaces[i].blkdev.flush) {
      ns = &ctrl->namespaces[i];
      break;
    }
  }
  if (!ns)
    return 0; /* no namespace: nothing to flush */

  kprintf("[NVMe] %s fault-timeout test: wedging one Flush\n", ctrl->name);
#ifdef NVME_RESET_RECOVERY
  uint32_t generation = ctrl->generation;
#endif
  nvme_fault_wedge = 1;
  int rc = nvme_ns_flush(&ns->blkdev);
  nvme_fault_wedge = 0;

#ifdef NVME_RESET_RECOVERY
  /* With recovery compiled in, the timeout resets the controller and the
   * retried Flush must succeed on the fresh generation. */
  if (rc != 0) {
    kprintf("[NVMe] %s fault-timeout test: wedged Flush not recovered (rc=%d)\n",
          ctrl->name, rc);
    return 1;
  }
  if (ctrl->failed || !ctrl->io_ready ||
      ctrl->generation == generation) {
    kprintf("[NVMe] %s fault-timeout test: recovery state wrong "
          "(failed=%d started=%d gen=%u/%u)\n",
          ctrl->name, (int)ctrl->failed, (int)ctrl->started,
          ctrl->generation, generation);
    return 1;
  }
  kprintf("[  OK  ] NVMe: %s fault-timeout test: timeout recovered by reset\n",
        ctrl->name);
  return 0;
#else
  if (rc == 0) {
    kprintf("[NVMe] %s fault-timeout test: wedged command unexpectedly succeeded\n",
          ctrl->name);
    return 1;
  }
  if (!ctrl->failed) {
    kprintf("[NVMe] %s fault-timeout test: controller was not fail-stopped\n",
          ctrl->name);
    return 1;
  }
  if (nvme_read32(ctrl, NVME_REG_CSTS) & NVME_CSTS_RDY) {
    kprintf("[NVMe] %s fault-timeout test: CSTS.RDY still set after timeout\n",
          ctrl->name);
    return 1;
  }

  nvme_controller_stop(ctrl);
  if (nvme_controller_start(ctrl) != 0) {
    kprintf("[NVMe] %s fault-timeout test: restart after fail-stop failed\n",
          ctrl->name);
    return 1;
  }
  kprintf("[  OK  ] NVMe: %s fault-timeout test: clean fail-stop verified\n",
        ctrl->name);
  return 0;
#endif
}
#endif /* NVME_SELFTEST_FAULT_TIMEOUT */

int nvme_test_admin_cycles(unsigned cycles, unsigned identify_ops) {
  unsigned failures = 0;

  for (unsigned cycle = 0; cycle < cycles; cycle++) {
    for (unsigned c = 0; c < nvme_count; c++) {
      struct nvme_controller *ctrl = nvme_controllers[c];
      nvme_controller_stop(ctrl);
      if (nvme_controller_start(ctrl) != 0) {
        kprintf("[NVMe] %s restart failed at cycle %u\n", ctrl->name, cycle);
        failures++;
        continue;
      }
      if (!ctrl->started || !ctrl->io_ready || ctrl->io_queue_count == 0 ||
          ctrl->io[0].q.depth < 2) {
        kprintf("[NVMe] %s inconsistent state after cycle %u\n", ctrl->name,
              cycle);
        failures++;
      }
    }
  }

  if (identify_ops) {
    for (unsigned c = 0; c < nvme_count; c++) {
      struct nvme_controller *ctrl = nvme_controllers[c];
      if (!ctrl->started && nvme_controller_start(ctrl) != 0) {
        failures++;
        continue;
      }
      failures += nvme_test_identify_ops_on(ctrl, identify_ops);
    }
  }

#ifdef NVME_SELFTEST_FAULT_TIMEOUT
  for (unsigned c = 0; c < nvme_count; c++) {
    if (NVME_SELFTEST_FAULT_INDEX != ~0u &&
        c != (unsigned)NVME_SELFTEST_FAULT_INDEX)
      continue;
    struct nvme_controller *ctrl = nvme_controllers[c];
    if (!ctrl->started && nvme_controller_start(ctrl) != 0) {
      failures++;
      continue;
    }
    failures += nvme_test_fault_timeout_on(ctrl);

    /* Per-controller isolation: wedging one controller must not disturb any
     * other controller's queue state. */
    for (unsigned j = 0; j < nvme_count; j++) {
      if (j == c)
        continue;
      struct nvme_controller *peer = nvme_controllers[j];
      if (!peer->started || !peer->io_ready || peer->failed) {
        kprintf("[NVMe] fault isolation: %s disturbed by %s fail-stop\n",
              peer->name, ctrl->name);
        failures++;
      }
    }
  }
#endif

  /* Make sure the controllers are operational for the root mount that
   * follows the self-test. */
  for (unsigned c = 0; c < nvme_count; c++) {
    struct nvme_controller *ctrl = nvme_controllers[c];
    if (!ctrl->started && nvme_controller_start(ctrl) != 0)
      failures++;
  }
  return failures ? -1 : 0;
}

/* Phase 5 self-tests ------------------------------------------------------ */

/*
 * Pattern helpers for the destructive data tests.  Compiled only with
 * NVME_SELFTEST_DATA so a normal NVME_SELFTEST build stays warning-free under
 * -Wall -Wextra (the only callers are inside that guard).
 */
#ifdef NVME_SELFTEST_DATA
static void nvme_test_fill(uint8_t *buf, size_t bytes, uint8_t seed) {
  for (size_t i = 0; i < bytes; i++)
    buf[i] = (uint8_t)(seed + (uint8_t)(i * 7u) + (uint8_t)(i >> 8));
}

static bool nvme_test_check(const uint8_t *buf, size_t bytes, uint8_t seed,
                            const char *what, const char *name) {
  for (size_t i = 0; i < bytes; i++) {
    uint8_t expect = (uint8_t)(seed + (uint8_t)(i * 7u) + (uint8_t)(i >> 8));
    if (buf[i] != expect) {
      kprintf("[NVMe] %s %s: mismatch at byte %zu (got %02x want %02x)\n", name,
            what, i, buf[i], expect);
      return false;
    }
  }
  return true;
}
#endif /* NVME_SELFTEST_DATA */

/*
 * PRP chain builder check: a 4 MiB span is described by three chained list
 * pages (the layout a transfer above ~2 MiB produces).  Every data entry and
 * both link entries are validated against the buffer's physical pages.
 */
static int nvme_test_prp_chain_on(struct nvme_controller *ctrl) {
  const uint32_t bytes = 4u * 1024 * 1024;
  const uint32_t pages = bytes / NVME_PAGE_SIZE;
  void *buf_phys = pmm_alloc_pages(pages);
  if (!buf_phys) {
    kprintf("[NVMe] %s PRP chain test: %u-page allocation failed\n", ctrl->name,
          pages);
    return 1;
  }

  uint64_t phys = (uint64_t)buf_phys;
  /* Deliberately 512-byte aligned but page-misaligned so PRP1 carries an
   * offset and the worst-case entry count is tested. */
  uint64_t va = phys + pmm_get_hhdm_offset() + 512;
  struct nvme_iovq *vq = &ctrl->io[0];
  int failures = 0;
  uint64_t prp1 = 0, prp2 = 0;

  if (!nvme_build_prp(vq, 0, va, bytes - 512, &prp1, &prp2)) {
    kprintf("[NVMe] %s PRP chain test: build failed\n", ctrl->name);
    failures++;
  } else if (prp1 != phys + 512) {
    kprintf("[NVMe] %s PRP chain test: PRP1=%llx want %llx\n", ctrl->name,
          (unsigned long long)prp1, (unsigned long long)(phys + 512));
    failures++;
  } else {
    uint32_t first_len = NVME_PAGE_SIZE - 512;
    uint32_t entries =
        ((bytes - 512) - first_len + NVME_PAGE_SIZE - 1) / NVME_PAGE_SIZE;
    uint64_t expect = phys + 512 + first_len;
    uint64_t *list = vq->prp[0].page[0];
    unsigned page_idx = 0;
    unsigned slot = 0;
    uint32_t seen = 0;

    while (seen < entries && failures == 0) {
      if (slot == NVME_PRP_LIST_ENTRIES - 1 && seen + 1 < entries) {
        /* More entries follow: this slot must be a link to the next page. */
        uint64_t link = list[slot];
        if (!(link & 1u) || page_idx + 1 >= NVME_PRP_PAGES ||
            (link & ~1ull) != vq->prp[0].phys[page_idx + 1]) {
          kprintf("[NVMe] %s PRP chain test: bad link at page %u\n", ctrl->name,
                page_idx);
          failures++;
          break;
        }
        page_idx++;
        list = vq->prp[0].page[page_idx];
        if (!list) {
          failures++;
          break;
        }
        slot = 0;
        continue;
      }
      if (list[slot] != expect) {
        kprintf("[NVMe] %s PRP chain test: entry %u=%llx want %llx\n", ctrl->name,
              seen, (unsigned long long)list[slot],
              (unsigned long long)expect);
        failures++;
        break;
      }
      expect += NVME_PAGE_SIZE;
      seen++;
      slot++;
    }
    if (failures == 0)
      kprintf("[  OK  ] NVMe: %s PRP chain: %u entries over %u list page(s)\n",
            ctrl->name, entries, page_idx + 1);
  }

  pmm_free_pages(buf_phys, pages);
  return failures;
}

int nvme_test_prp_chain(void) {
  int failures = 0;
  unsigned ran = 0;
  for (unsigned c = 0; c < nvme_count; c++) {
    struct nvme_controller *ctrl = nvme_controllers[c];
    if (!ctrl->started && nvme_controller_start(ctrl) != 0) {
      failures++;
      continue;
    }
    failures += nvme_test_prp_chain_on(ctrl);
    ran++;
  }
  return ran ? failures : -1;
}

/*
 * Graceful shutdown test: CC.SHN must complete (CSTS.SHST=2), CC.EN clears,
 * and a re-enable must bring the controller back with a fresh generation.
 */
int nvme_test_shutdown_cycle(void) {
  if (nvme_count == 0)
    return -1;

  int failures = 0;
  for (unsigned c = 0; c < nvme_count; c++) {
    struct nvme_controller *ctrl = nvme_controllers[c];
    if (!ctrl->started && nvme_controller_start(ctrl) != 0) {
      failures++;
      continue;
    }
    if (!nvme_controller_shutdown(ctrl)) {
      kprintf("[NVMe] %s SHN test: CSTS.SHST never completed\n", ctrl->name);
      failures++;
    }
    if (nvme_read32(ctrl, NVME_REG_CSTS) & NVME_CSTS_RDY) {
      kprintf("[NVMe] %s SHN test: CSTS.RDY set after shutdown\n", ctrl->name);
      failures++;
    }
    if (nvme_controller_start(ctrl) != 0 || !ctrl->io_ready || !ctrl->started) {
      kprintf("[NVMe] %s SHN test: re-enable failed\n", ctrl->name);
      failures++;
    }
  }
  if (failures == 0)
    kprintf("[  OK  ] NVMe: graceful CC.SHN verified on %u controller(s)\n",
          nvme_count);
  return failures;
}

/* Destructive data tests (only for scratch media). */
#ifdef NVME_SELFTEST_DATA

/* 4Kn edge coverage: RMW preservation, cross-LBA requests, whole-LBA writes
 * and the namespace tail, on every namespace with a logical block > 512. */
static int nvme_test_4kn_ns(struct nvme_namespace *ns) {
  struct block_device *dev = &ns->blkdev;
  struct nvme_controller *ctrl = ns->ctrl;
  uint32_t spb = ns->lba_size / 512; /* virtual sectors per logical block */
  uint64_t total = ns->total_sectors;
  if (spb < 2 || total < (uint64_t)spb * 6)
    return 0;

  size_t save_bytes = (size_t)ns->lba_size * 2;
  size_t span = (size_t)ns->lba_size * 3 + 512;
  uint8_t *save = kmalloc(save_bytes);
  uint8_t *work = kmalloc(span);
  if (!save || !work) {
    kfree(save);
    kfree(work);
    kprintf("[NVMe] %s 4Kn test: buffer allocation failed\n", ctrl->name);
    return 1;
  }

  int failures = 0;
  if (dev->read_sectors(dev, 0, spb * 2, save) != 0) {
    failures++;
    goto out;
  }

  /* a) one partial first sector */
  nvme_test_fill(work, 512, 0xA1);
  if (dev->write_sectors(dev, 0, 1, work) != 0 ||
      dev->read_sectors(dev, 0, 1, work) != 0 ||
      !nvme_test_check(work, 512, 0xA1, "4Kn partial write", ctrl->name))
    failures++;

  /* b) the last sector of LBA 0 must not clobber the first */
  nvme_test_fill(work, 512, 0xB2);
  if (dev->write_sectors(dev, spb - 1, 1, work) != 0) {
    failures++;
  } else {
    if (dev->read_sectors(dev, 0, 1, work) != 0 ||
        !nvme_test_check(work, 512, 0xA1, "4Kn RMW head preserved",
                         ctrl->name))
      failures++;
    if (dev->read_sectors(dev, spb - 1, 1, work) != 0 ||
        !nvme_test_check(work, 512, 0xB2, "4Kn RMW tail", ctrl->name))
      failures++;
  }

  /* c) request crossing a logical-block boundary */
  nvme_test_fill(work, 1024, 0xC3);
  if (dev->write_sectors(dev, spb - 1, 2, work) != 0 ||
      dev->read_sectors(dev, spb - 1, 2, work) != 0 ||
      !nvme_test_check(work, 1024, 0xC3, "4Kn cross-LBA", ctrl->name))
    failures++;

  /* d) aligned whole-LBA write */
  nvme_test_fill(work, ns->lba_size, 0xD4);
  if (dev->write_sectors(dev, (uint64_t)2 * spb, spb, work) != 0 ||
      dev->read_sectors(dev, (uint64_t)2 * spb, spb, work) != 0 ||
      !nvme_test_check(work, ns->lba_size, 0xD4, "4Kn full LBA", ctrl->name))
    failures++;

  /* e) misaligned span: partial head + whole blocks + partial tail */
  uint64_t start = (uint64_t)3 * spb + 1;
  nvme_test_fill(work, span, 0xE5);
  if (dev->write_sectors(dev, start, (uint32_t)(span / 512), work) != 0 ||
      dev->read_sectors(dev, start, (uint32_t)(span / 512), work) != 0 ||
      !nvme_test_check(work, span, 0xE5, "4Kn RMW span", ctrl->name))
    failures++;

  /* f) final virtual sector of the namespace */
  nvme_test_fill(work, 512, 0xF6);
  if (dev->write_sectors(dev, total - 1, 1, work) != 0 ||
      dev->read_sectors(dev, total - 1, 1, work) != 0 ||
      !nvme_test_check(work, 512, 0xF6, "4Kn last sector", ctrl->name))
    failures++;

  /* Put back the two logical blocks the test borrowed. */
  if (dev->write_sectors(dev, 0, spb * 2, save) != 0)
    failures++;

out:
  kfree(work);
  kfree(save);
  return failures;
}

#endif /* NVME_SELFTEST_DATA */

int nvme_test_4kn(void) {
#ifdef NVME_SELFTEST_DATA
  int failures = 0;
  unsigned ran = 0;
  for (unsigned c = 0; c < nvme_count; c++) {
    struct nvme_controller *ctrl = nvme_controllers[c];
    if (!ctrl->started && nvme_controller_start(ctrl) != 0)
      continue;
    for (unsigned i = 0; i < NVME_MAX_NAMESPACES; i++) {
      struct nvme_namespace *ns = &ctrl->namespaces[i];
      if (!ns->present || !ns->blkdev.read_sectors || ns->lba_size <= 512)
        continue;
      ran++;
      failures += nvme_test_4kn_ns(ns);
    }
  }
  return ran ? failures : -1;
#else
  return -1; /* needs NVME_SELFTEST_DATA (destructive) */
#endif
}

/*
 * Multi-namespace isolation: give every registered namespace a unique first
 * sector and verify each one afterwards.  A command that lands on the wrong
 * namespace (queue/NSID mix-up) shows up as a mismatch.
 */
int nvme_test_multi_ns(void) {
#ifdef NVME_SELFTEST_DATA
  unsigned count = 0;
  for (unsigned c = 0; c < nvme_count; c++)
    for (unsigned i = 0; i < NVME_MAX_NAMESPACES; i++)
      if (nvme_controllers[c]->namespaces[i].present &&
          nvme_controllers[c]->namespaces[i].blkdev.read_sectors)
        count++;
  if (count < 2)
    return -1;

  int failures = 0;
  unsigned idx = 0;
  uint8_t *buf = kmalloc(512);
  if (!buf)
    return 1;
  for (unsigned c = 0; c < nvme_count; c++) {
    struct nvme_controller *ctrl = nvme_controllers[c];
    for (unsigned i = 0; i < NVME_MAX_NAMESPACES; i++) {
      struct nvme_namespace *ns = &ctrl->namespaces[i];
      if (!ns->present || !ns->blkdev.read_sectors)
        continue;
      nvme_test_fill(buf, 512, (uint8_t)(0x40 + idx));
      if (ns->blkdev.write_sectors(&ns->blkdev, 0, 1, buf) != 0) {
        kprintf("[NVMe] %s nsid=%u multi-NS write failed\n", ctrl->name, ns->nsid);
        failures++;
      }
      idx++;
    }
  }
  idx = 0;
  for (unsigned c = 0; c < nvme_count; c++) {
    struct nvme_controller *ctrl = nvme_controllers[c];
    for (unsigned i = 0; i < NVME_MAX_NAMESPACES; i++) {
      struct nvme_namespace *ns = &ctrl->namespaces[i];
      if (!ns->present || !ns->blkdev.read_sectors)
        continue;
      if (ns->blkdev.read_sectors(&ns->blkdev, 0, 1, buf) != 0 ||
          !nvme_test_check(buf, 512, (uint8_t)(0x40 + idx), "multi-NS isolation",
                           ctrl->name))
        failures++;
      idx++;
    }
  }
  kfree(buf);
  if (failures == 0)
    kprintf("[  OK  ] NVMe: multi-namespace isolation verified (%u namespaces)\n",
          count);
  return failures;
#else
  return -1; /* needs NVME_SELFTEST_DATA (destructive) */
#endif
}

/*
 * Reset recovery: wedge one data write so it times out; with recovery enabled
 * the driver must reset the controller, retry and produce the written data.
 */
int nvme_test_recovery(void) {
#if defined(NVME_SELFTEST_DATA) && defined(NVME_RESET_RECOVERY)
  int failures = 0;
  unsigned ran = 0;
  uint8_t *buf = kmalloc(512);
  if (!buf)
    return 1;

  for (unsigned c = 0; c < nvme_count; c++) {
    struct nvme_controller *ctrl = nvme_controllers[c];
    if (!ctrl->started && nvme_controller_start(ctrl) != 0)
      continue;
    struct nvme_namespace *ns = NULL;
    for (unsigned i = 0; i < NVME_MAX_NAMESPACES; i++) {
      if (ctrl->namespaces[i].present && ctrl->namespaces[i].blkdev.read_sectors &&
          ctrl->namespaces[i].total_sectors >= 4096) {
        ns = &ctrl->namespaces[i];
        break;
      }
    }
    if (!ns)
      continue;

    uint32_t spb = ns->lba_size / 512;
    uint64_t vs = (ns->total_sectors / 2) & ~((uint64_t)spb - 1);
    if (vs == 0)
      continue;

    ran++;
    int rc = ns->blkdev.read_sectors(&ns->blkdev, vs, 1, buf);
    if (rc != 0) {
      failures++;
      continue;
    }
    uint8_t original[512];
    memcpy(original, buf, sizeof(original));

    nvme_test_fill(buf, 512, 0x77);
    uint32_t generation = ctrl->generation;
    kprintf("[NVMe] %s recovery test: wedging one write at vsector %llu\n",
          ctrl->name, (unsigned long long)vs);
    nvme_fault_wedge = 1;
    rc = ns->blkdev.write_sectors(&ns->blkdev, vs, 1, buf);
    nvme_fault_wedge = 0;

    if (rc != 0 || ctrl->failed || !ctrl->io_ready ||
        ctrl->generation == generation) {
      kprintf("[NVMe] %s recovery test: write not recovered "
            "(rc=%d failed=%d gen=%u/%u)\n",
            ctrl->name, rc, (int)ctrl->failed, ctrl->generation, generation);
      failures++;
      continue;
    }
    memset(buf, 0, 512);
    if (ns->blkdev.read_sectors(&ns->blkdev, vs, 1, buf) != 0 ||
        !nvme_test_check(buf, 512, 0x77, "recovery data", ctrl->name)) {
      failures++;
      continue;
    }
    if (ns->blkdev.write_sectors(&ns->blkdev, vs, 1, original) != 0)
      failures++;
  }

  kfree(buf);
  return ran ? failures : -1;
#else
  return -1; /* needs NVME_SELFTEST_DATA + NVME_RESET_RECOVERY */
#endif
}

/* Phase 7 audit ----------------------------------------------------------- */

/*
 * Non-destructive hardening checks.  They pin the Phase 7 fixes down with
 * executable assertions:
 *
 *  - namespace geometry (NSZE * units and the UINT64_MAX/512 byte-offset cap,
 *    LBA format and metadata rejection),
 *  - MDTS clamping (0 = unlimited, small values honored, hostile values and
 *    values at/above the shift limit capped without undefined behavior),
 *  - request bounds (past-end lba, count overflow, zero count, NULL buffer),
 *  - CID bitmap exhaustion and reuse,
 *  - PRP builder limits (zero, oversized and unresolvable transfers).
 *
 * Every request that could touch media is rejected by nvme_io() before it is
 * submitted, so the audit is safe to run on a root namespace.  Returns 0 on
 * pass and a positive failure count.
 */
static int nvme_test_audit_on(struct nvme_controller *ctrl) {
  int failures = 0;

  /* a) geometry arithmetic. */
  struct {
    uint64_t nsze;
    uint8_t lbads;
    uint16_t ms;
    bool ok;
  } geometry[] = {
      {1, 9, 0, true},
      {1, 12, 0, true},
      {4096, 9, 0, true},
      {0, 9, 0, false},        /* no blocks */
      {1, 8, 0, false},        /* LBA below 512 bytes */
      {1, 13, 0, false},       /* LBA above 4096 bytes */
      {1, 9, 8, false},        /* metadata unsupported */
      {UINT64_MAX, 12, 0, false}, /* NSZE * 8 would wrap */
      {(NVME_MAX_SECTORS / 8) + 1, 12, 0, false}, /* byte-offset cap */
  };
  for (size_t i = 0; i < sizeof(geometry) / sizeof(geometry[0]); i++) {
    uint64_t sectors = 0;
    bool ok = nvme_ns_geometry(geometry[i].nsze, geometry[i].lbads,
                               geometry[i].ms, &sectors);
    if (ok != geometry[i].ok) {
      kprintf("[NVMe] %s audit: geometry case %zu ok=%d want %d\n", ctrl->name, i,
            (int)ok, (int)geometry[i].ok);
      failures++;
      continue;
    }
    if (ok && sectors != (geometry[i].nsze << (geometry[i].lbads - 9u))) {
      kprintf("[NVMe] %s audit: geometry case %zu sectors=%llu\n", ctrl->name, i,
            (unsigned long long)sectors);
      failures++;
    }
  }

  /* b) MDTS clamp: exact bytes for small values, cap for large/hostile. */
  if (nvme_max_transfer_for(0) != NVME_MAX_TRANSFER ||
      nvme_max_transfer_for(1) != 8u * 1024 ||
      nvme_max_transfer_for(7) != 512u * 1024 ||
      nvme_max_transfer_for(9) != 2u * 1024 * 1024 ||
      nvme_max_transfer_for(12) != NVME_MAX_TRANSFER ||
      nvme_max_transfer_for(64) != NVME_MAX_TRANSFER ||
      nvme_max_transfer_for(255) != NVME_MAX_TRANSFER) {
    kprintf("[NVMe] %s audit: MDTS clamp failed (0=%u 9=%u 255=%u)\n",
          ctrl->name, nvme_max_transfer_for(0), nvme_max_transfer_for(9),
          nvme_max_transfer_for(255));
    failures++;
  }

  /* c) Request bounds on every live namespace.  All four calls are decided
   * before submission, so this never reads or writes media. */
  uint8_t *probe = kmalloc(512);
  if (!probe)
    return failures + 1;
  for (unsigned i = 0; i < NVME_MAX_NAMESPACES; i++) {
    struct nvme_namespace *ns = &ctrl->namespaces[i];
    if (!ns->present || !ns->blkdev.read_sectors)
      continue;
    if (ns->total_sectors > NVME_MAX_SECTORS) {
      kprintf("[NVMe] %s nsid=%u audit: sector count above the cap\n",
            ctrl->name, ns->nsid);
      failures++;
      continue;
    }
    if (nvme_io(ns, ns->total_sectors, 1, probe, false, false) != -1) {
      kprintf("[NVMe] %s nsid=%u audit: past-end read not rejected\n",
            ctrl->name, ns->nsid);
      failures++;
    }
    if (nvme_io(ns, 0, 0, probe, false, false) != 0) {
      kprintf("[NVMe] %s nsid=%u audit: zero-count request not a no-op\n",
            ctrl->name, ns->nsid);
      failures++;
    }
    if ((uint64_t)UINT32_MAX > ns->total_sectors &&
        nvme_io(ns, 0, UINT32_MAX, probe, false, false) != -1) {
      kprintf("[NVMe] %s nsid=%u audit: count overflow not rejected\n",
            ctrl->name, ns->nsid);
      failures++;
    }
    if (nvme_io(ns, 0, 1, NULL, false, false) != -1) {
      kprintf("[NVMe] %s nsid=%u audit: NULL buffer not rejected\n", ctrl->name,
            ns->nsid);
      failures++;
    }
  }
  kfree(probe);

  /* d) CID bitmap: claim every CID, prove exhaustion is detected, then prove
   * the first CID is reusable after the bitmap is cleared. */
  struct nvme_iovq *vq = &ctrl->io[0];
  if (ctrl->io_queue_count && vq->q.valid && vq->q.depth) {
    spinlock_acquire(&vq->lock);
    uint64_t saved = vq->cid_in_use;
    vq->cid_in_use = 0;
    unsigned claimed = 0;
    while (nvme_cid_claim_locked(vq) >= 0)
      claimed++;
    bool full_detected =
        claimed >= vq->q.depth && nvme_cid_claim_locked(vq) < 0;
    vq->cid_in_use = 0;
    int reused = nvme_cid_claim_locked(vq);
    vq->cid_in_use = saved;
    spinlock_release(&vq->lock);
    if (!full_detected) {
      kprintf("[NVMe] %s audit: CID exhaustion not detected (%u/%u)\n",
            ctrl->name, claimed, vq->q.depth);
      failures++;
    }
    if (reused < 0) {
      kprintf("[NVMe] %s audit: CID reuse after free failed\n", ctrl->name);
      failures++;
    }
  }

  /* e) PRP builder limits: zero, oversized and unmapped va are rejected
   * before any list page or page table walk result is trusted. */
  if (ctrl->io_queue_count && vq->q.valid && ctrl->id_virt) {
    uint64_t prp1 = 0, prp2 = 0;
    if (nvme_build_prp(vq, 0, (uint64_t)ctrl->id_virt, 0, &prp1, &prp2) ||
        nvme_build_prp(vq, 0, (uint64_t)ctrl->id_virt,
                       NVME_MAX_TRANSFER + NVME_PAGE_SIZE, &prp1, &prp2) ||
        nvme_build_prp(vq, 0, 0, 512, &prp1, &prp2)) {
      kprintf("[NVMe] %s audit: PRP builder accepted an invalid request\n",
            ctrl->name);
      failures++;
    }
  }

  if (failures == 0)
    kprintf("[  OK  ] NVMe: %s hardening audit: geometry, MDTS, bounds, CID "
          "and PRP limits verified\n",
          ctrl->name);
  return failures;
}

int nvme_test_audit(void) {
  int failures = 0;
  unsigned ran = 0;
  for (unsigned c = 0; c < nvme_count; c++) {
    struct nvme_controller *ctrl = nvme_controllers[c];
    if (!ctrl->started && nvme_controller_start(ctrl) != 0) {
      failures++;
      continue;
    }
    failures += nvme_test_audit_on(ctrl);
    ran++;
  }
  return ran ? failures : -1;
}

#endif /* NVME_SELFTEST */
