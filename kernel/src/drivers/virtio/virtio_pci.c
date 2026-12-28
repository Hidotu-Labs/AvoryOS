#include "drivers/virtio/virtio_pci.h"
#include "hal/hal.h"
#include <ascension/drivers/virtio/virtio.h>
#include "drivers/pci/pci.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/mm/heap.h>
#include "console/klog.h"
#include "lib/string.h"
#include <stdint.h>
#include <stdbool.h>

// Helpers



// BAR Mapping

// Decode a BAR with PCI memory and I/O decoding disabled. A 64-bit BAR
// must be probed as one value; probing its halves separately can manufacture a
// near-2^64 size and make the mapper loop forever.
static uint64_t pci_bar_size(struct pci_device *pci, int bar_idx) {
  if (!pci || bar_idx < 0 || bar_idx >= 6)
    return 0;

  uint16_t reg = (uint16_t)(0x10 + bar_idx * 4);
  uint16_t command = pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
  uint32_t orig_lo = pci_config_read32(pci->bus, pci->slot, pci->func, reg);
  bool is_io = (orig_lo & 1U) != 0;
  bool is_64 = !is_io && (((orig_lo >> 1) & 3U) == 2U) && bar_idx < 5;
  uint32_t orig_hi = is_64 ? pci_config_read32(
      pci->bus, pci->slot, pci->func, (uint16_t)(reg + 4)) : 0;

  // Stop the function from decoding the temporary all-ones BAR address.
  pci_config_write16(pci->bus, pci->slot, pci->func, 0x04,
                     (uint16_t)(command & ~3U));
  pci_config_write32(pci->bus, pci->slot, pci->func, reg, 0xFFFFFFFFU);
  if (is_64)
    pci_config_write32(pci->bus, pci->slot, pci->func,
                       (uint16_t)(reg + 4), 0xFFFFFFFFU);

  uint32_t sized_lo = pci_config_read32(pci->bus, pci->slot, pci->func, reg);
  uint32_t sized_hi = is_64 ? pci_config_read32(
      pci->bus, pci->slot, pci->func, (uint16_t)(reg + 4)) : 0;

  // Restore the complete BAR before re-enabling decoding.
  pci_config_write32(pci->bus, pci->slot, pci->func, reg, orig_lo);
  if (is_64)
    pci_config_write32(pci->bus, pci->slot, pci->func,
                       (uint16_t)(reg + 4), orig_hi);
  pci_config_write16(pci->bus, pci->slot, pci->func, 0x04, command);

  if (is_io) {
    uint32_t mask = sized_lo & ~3U;
    return mask ? (uint64_t)((~mask) + 1U) : 0;
  }

  uint64_t mask = is_64 ? ((uint64_t)sized_hi << 32) |
                              (uint64_t)(sized_lo & ~0xFU)
                        : (uint64_t)(sized_lo & ~0xFU);
  if (!mask)
    return 0;
  if (is_64)
    return (~mask) + 1ULL;
  return (uint64_t)((~(uint32_t)mask) + 1U);
}

// Map a PCI BAR into kernel virtual address space.
// MMIO BARs are NOT part of Limine's HHDM — we must explicitly create
// page table entries.  We place them at phys + hhdm_offset so the rest
// of the driver code can use a uniform translation.
// Returns kernel virtual address, or 0 on failure.
static uint64_t map_bar(struct pci_device *pci, int bar_idx, uint64_t *out_size) {
  void *mapped = pci_map_bar(pci, bar_idx, out_size);
  if (!mapped)
    return 0;

  kprintf("%s", ("[VIRTIO-PCI] BAR"));
  kprintf("%c", ('0' + bar_idx));
  kprintf("%s", (" mapped at virt="));
  kprintf("0x%016llX", (unsigned long long)((uint64_t)mapped));
  kprintf("%s", ("\n"));

  return (uint64_t)mapped;
}

// PCI Capability Walking

// Read a VirtIO PCI capability at 'cap_off' in config space.
static void read_pci_cap(struct pci_device *pci, uint8_t cap_off,
                         struct virtio_pci_cap *out) {
  uint32_t dw0 = pci_config_read32(pci->bus, pci->slot, pci->func, cap_off);
  uint32_t dw1 = pci_config_read32(pci->bus, pci->slot, pci->func,
                                   cap_off + 4);
  uint32_t dw2 = pci_config_read32(pci->bus, pci->slot, pci->func,
                                   cap_off + 8);
  uint32_t dw3 = pci_config_read32(pci->bus, pci->slot, pci->func,
                                   cap_off + 12);

  out->cap_vndr  = dw0 & 0xFF;
  out->cap_next  = (dw0 >> 8) & 0xFF;
  out->cap_len   = (dw0 >> 16) & 0xFF;
  out->cfg_type  = (dw0 >> 24) & 0xFF;
  out->bar       = dw1 & 0xFF;
  out->id        = (dw1 >> 8) & 0xFF;
  out->padding[0] = (dw1 >> 16) & 0xFF;
  out->padding[1] = (dw1 >> 24) & 0xFF;
  out->offset    = dw2;
  out->length    = dw3;
}

// Public API

bool virtio_pci_init(struct virtio_pci_device *vdev, struct pci_device *pci) {
  memset(vdev, 0, sizeof(*vdev));
  vdev->pci = pci;

  // Enable bus mastering and memory space
  pci_enable_bus_mastering(pci);
  uint32_t cmd = pci_config_read32(pci->bus, pci->slot, pci->func, 0x04);
  cmd |= (1 << 1); // Memory Space Enable
  pci_config_write32(pci->bus, pci->slot, pci->func, 0x04, cmd);

  // Walk PCI capabilities
  uint32_t status = pci_config_read32(pci->bus, pci->slot, pci->func, 0x04);
  if (!((status >> 16) & (1 << 4))) {
    kprintf("%s", ("[VIRTIO-PCI] No capabilities list\n"));
    return false;
  }

  uint8_t cap_off = pci_config_read32(pci->bus, pci->slot, pci->func, 0x34) &
                    0xFF;

  bool found_common = false, found_notify = false;
  bool found_isr = false;

  /* Bounded walk (cf. asc_pci_find_capability's 48 iterations): a
   * cyclic cap_next chain must not hang boot. cap_off is capped so
   * every dword this driver reads from a cap (max at cap_off+20)
   * stays inside the 256-byte PCI config space. */
  for (int cap_iter = 0;
       cap_off != 0 && cap_off != 0xFF && cap_off <= 0xE8 && cap_iter < 48;
       cap_iter++) {
    uint32_t cap_header = pci_config_read32(pci->bus, pci->slot, pci->func,
                                            cap_off);
    uint8_t cap_id = cap_header & 0xFF;

    if (cap_id == 0x09) {
      // Vendor-specific = VirtIO
      struct virtio_pci_cap cap;
      read_pci_cap(pci, cap_off, &cap);

      if (cap.cfg_type == VIRTIO_PCI_CAP_SHARED_MEMORY_CFG) {
        uint32_t offset_hi = 0, length_hi = 0;
        if (cap.cap_len >= 24) {
          offset_hi = pci_config_read32(pci->bus, pci->slot, pci->func,
                                        cap_off + 16);
          length_hi = pci_config_read32(pci->bus, pci->slot, pci->func,
                                        cap_off + 20);
        }
        uint64_t shm_offset = ((uint64_t)offset_hi << 32) | cap.offset;
        uint64_t shm_length = ((uint64_t)length_hi << 32) | cap.length;
        uint64_t bar_phys = (cap.bar < 6) ? pci_bar_phys(pci, cap.bar) : 0;

        kprintf("[VIRTIO-PCI] Found SHARED_MEMORY_CFG id=%u BAR%u+0x%llx "
              "size=0x%llx bar_phys=0x%llx\n",
              cap.id, cap.bar, (unsigned long long)shm_offset,
              (unsigned long long)shm_length, (unsigned long long)bar_phys);

        if (cap.id == 1 && bar_phys != 0 && shm_length > 0 &&
            !vdev->shm_present) {
          /* The whole window must lie inside its BAR (and the BAR
           * itself must not wrap phys space): device-supplied
           * offset/length were previously trusted unchecked. */
          uint64_t bar_size = 0;
          bool in_bar = false;
          if (cap.bar < 6) {
            if (vdev->bar_size[cap.bar] == 0)
              vdev->bar_size[cap.bar] = pci_bar_size(pci, cap.bar);
            bar_size = vdev->bar_size[cap.bar];
            in_bar = bar_size != 0 && bar_phys <= UINT64_MAX - bar_size &&
                     shm_offset <= bar_size &&
                     shm_length <= bar_size - shm_offset;
          }
          if (!in_bar) {
            kprintf("[VIRTIO-PCI] Invalid shm window id=%u BAR%u+0x%llx "
                    "size=0x%llx outside BAR size=0x%llx\n",
                    cap.id, cap.bar, (unsigned long long)shm_offset,
                    (unsigned long long)shm_length,
                    (unsigned long long)bar_size);
            cap_off = (cap_header >> 8) & 0xFF;
            continue;
          }
          uint64_t shm_phys = bar_phys + shm_offset;
          void *mapped = vdev->bar_virt[cap.bar] != 0
                             ? (void *)(uintptr_t)(vdev->bar_virt[cap.bar] +
                                                   shm_offset)
                             : pci_map_mmio(shm_phys, shm_length);
          if (mapped) {
            vdev->shm_phys = shm_phys;
            vdev->shm_size = shm_length;
            vdev->shm_virt = mapped;
            vdev->shm_bar = cap.bar;
            vdev->shm_id = cap.id;
            vdev->shm_present = true;
            kprintf("[VIRTIO-PCI] Mapped shm window id=%u phys=0x%llx "
                  "size=0x%llx virt=%p\n",
                  cap.id, (unsigned long long)shm_phys,
                  (unsigned long long)shm_length, mapped);
          } else {
            kprintf("[VIRTIO-PCI] Failed to map shm window id=%u phys=0x%llx "
                  "size=0x%llx\n",
                  cap.id, (unsigned long long)shm_phys,
                  (unsigned long long)shm_length);
          }
        }
        cap_off = (cap_header >> 8) & 0xFF;
        continue;
      }

      // cap.bar is a device-supplied byte: it must name one of the
      // six BARs before it is used as an index into bar_virt[].
      if (cap.bar >= 6) {
        kprintf("[VIRTIO-PCI] Invalid BAR%u in cap type=%u\n", cap.bar,
                cap.cfg_type);
        cap_off = (cap_header >> 8) & 0xFF;
        continue;
      }
      // Map the BAR if not yet mapped
      if (vdev->bar_virt[cap.bar] == 0) {
        vdev->bar_virt[cap.bar] = map_bar(pci, cap.bar, &vdev->bar_size[cap.bar]);
      }

      uint64_t base = vdev->bar_virt[cap.bar];
      if (base == 0) {
        cap_off = (cap_header >> 8) & 0xFF;
        continue;
      }
      // The whole cfg region must lie inside the BAR: cap.offset and
      // cap.length are device-supplied and were previously trusted.
      if (cap.offset > vdev->bar_size[cap.bar] ||
          cap.length > vdev->bar_size[cap.bar] - cap.offset) {
        kprintf("[VIRTIO-PCI] Cap type=%u at BAR%u+0x%x len=0x%x exceeds "
                "BAR size=0x%llx\n",
                cap.cfg_type, cap.bar, cap.offset, cap.length,
                (unsigned long long)vdev->bar_size[cap.bar]);
        cap_off = (cap_header >> 8) & 0xFF;
        continue;
      }

      switch (cap.cfg_type) {
      case VIRTIO_PCI_CAP_COMMON_CFG:
        vdev->common = (volatile struct virtio_pci_common_cfg *)(base +
                                                                  cap.offset);
        found_common = true;
        kprintf("%s", ("[VIRTIO-PCI] Found COMMON_CFG at BAR"));
        kprintf("%c", ('0' + cap.bar));
        kprintf("%s", ("+"));
        kprintf("0x%08X", (unsigned)(cap.offset));
        kprintf("%s", ("\n"));
        break;

      case VIRTIO_PCI_CAP_NOTIFY_CFG:
        vdev->notify_base = (volatile uint16_t *)(base + cap.offset);
        vdev->notify_offset = cap.offset;
        vdev->notify_size = cap.length;
        vdev->notify_bar_size = vdev->bar_size[cap.bar];
        // The multiplier is at cap_off + 16 (after the standard 16-byte cap)
        vdev->notify_off_multiplier = pci_config_read32(
            pci->bus, pci->slot, pci->func, cap_off + 16);
        found_notify = true;
        kprintf("%s", ("[VIRTIO-PCI] Found NOTIFY_CFG at BAR"));
        kprintf("%c", ('0' + cap.bar));
        kprintf("%s", ("+"));
        kprintf("0x%08X", (unsigned)(cap.offset));
        kprintf("%s", (" mult="));
        kprintf("0x%08X", (unsigned)(vdev->notify_off_multiplier));
        kprintf("%s", ("\n"));
        break;

      case VIRTIO_PCI_CAP_ISR_CFG:
        vdev->isr = (volatile uint8_t *)(base + cap.offset);
        found_isr = true;
        kprintf("%s", ("[VIRTIO-PCI] Found ISR_CFG\n"));
        break;

      case VIRTIO_PCI_CAP_DEVICE_CFG:
        vdev->device_cfg = (volatile uint8_t *)(base + cap.offset);
        kprintf("%s", ("[VIRTIO-PCI] Found DEVICE_CFG at BAR"));
        kprintf("%c", ('0' + cap.bar));
        kprintf("%s", ("+"));
        kprintf("0x%08X", (unsigned)(cap.offset));
        kprintf("%s", ("\n"));
        break;

      default:
        break;
      }
    }

    cap_off = (cap_header >> 8) & 0xFF;
  }

  if (!found_common || !found_notify || !found_isr) {
    kprintf("%s", ("[VIRTIO-PCI] Missing required capabilities (common="));
    kprintf("%c", (found_common ? '1' : '0'));
    kprintf("%s", (" notify="));
    kprintf("%c", (found_notify ? '1' : '0'));
    kprintf("%s", (" isr="));
    kprintf("%c", (found_isr ? '1' : '0'));
    kprintf("%s", (")\n"));
    return false;
  }

  return true;
}

uint64_t virtio_pci_read_features(struct virtio_pci_device *vdev) {
  volatile struct virtio_pci_common_cfg *cfg = vdev->common;

  cfg->device_feature_select = 0;
  __asm__ volatile("" ::: "memory");
  uint32_t lo = cfg->device_feature;

  cfg->device_feature_select = 1;
  __asm__ volatile("" ::: "memory");
  uint32_t hi = cfg->device_feature;

  return ((uint64_t)hi << 32) | lo;
}

void virtio_pci_write_features(struct virtio_pci_device *vdev,
                               uint64_t features) {
  volatile struct virtio_pci_common_cfg *cfg = vdev->common;

  cfg->driver_feature_select = 0;
  __asm__ volatile("" ::: "memory");
  cfg->driver_feature = (uint32_t)(features & 0xFFFFFFFF);

  cfg->driver_feature_select = 1;
  __asm__ volatile("" ::: "memory");
  cfg->driver_feature = (uint32_t)(features >> 32);
}

void virtio_pci_set_status(struct virtio_pci_device *vdev, uint8_t status) {
  vdev->common->device_status = status;
  __asm__ volatile("" ::: "memory");
}

uint8_t virtio_pci_get_status(struct virtio_pci_device *vdev) {
  return vdev->common->device_status;
}

bool virtio_pci_reset(struct virtio_pci_device *vdev) {
  if (!vdev || !vdev->common)
    return false;
  vdev->common->device_status = 0;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  for (uint32_t spins = 0; spins < 1000000; spins++) {
    if (vdev->common->device_status == 0)
      return true;
    hal_cpu_relax();
  }
  return false;
}

bool virtio_pci_negotiate(struct virtio_pci_device *vdev,
                          uint64_t wanted, uint64_t required,
                          uint64_t *negotiated) {
  if (!vdev || !vdev->common || (required & ~wanted))
    return false;

  if (!virtio_pci_reset(vdev))
    return false;
  virtio_pci_set_status(vdev, VIRTIO_STATUS_ACKNOWLEDGE);
  virtio_pci_set_status(vdev, VIRTIO_STATUS_ACKNOWLEDGE |
                              VIRTIO_STATUS_DRIVER);

  uint64_t offered = virtio_pci_read_features(vdev);
  if ((offered & required) != required) {
    virtio_pci_set_failed(vdev);
    return false;
  }

  uint64_t accepted = offered & wanted;
  virtio_pci_write_features(vdev, accepted);
  uint8_t status = virtio_pci_get_status(vdev);
  virtio_pci_set_status(vdev, status | VIRTIO_STATUS_FEATURES_OK);
  status = virtio_pci_get_status(vdev);
  if (!(status & VIRTIO_STATUS_FEATURES_OK)) {
    virtio_pci_set_failed(vdev);
    return false;
  }
  if (negotiated)
    *negotiated = accepted;
  return true;
}

bool virtio_pci_set_driver_ok(struct virtio_pci_device *vdev) {
  if (!vdev || !vdev->common)
    return false;
  uint8_t status = virtio_pci_get_status(vdev);
  if (!(status & VIRTIO_STATUS_FEATURES_OK) ||
      (status & (VIRTIO_STATUS_FAILED | VIRTIO_STATUS_DEVICE_NEEDS_RESET)))
    return false;
  virtio_pci_set_status(vdev, status | VIRTIO_STATUS_DRIVER_OK);
  return (virtio_pci_get_status(vdev) & VIRTIO_STATUS_DRIVER_OK) != 0;
}

void virtio_pci_set_failed(struct virtio_pci_device *vdev) {
  if (vdev && vdev->common)
    virtio_pci_set_status(vdev, virtio_pci_get_status(vdev) |
                                VIRTIO_STATUS_FAILED);
}

bool virtio_pci_setup_queue(struct virtio_pci_device *vdev,
                            uint16_t queue_index,
                            struct virtqueue *vq) {
  volatile struct virtio_pci_common_cfg *cfg = vdev->common;

  // Select the queue
  cfg->queue_select = queue_index;
  __asm__ volatile("" ::: "memory");

  // Read the maximum queue size
  uint16_t max_size = cfg->queue_size;
  if (max_size == 0) {
    kprintf("%s", ("[VIRTIO-PCI] Queue "));
    kprintf("%llu", (unsigned long long)(queue_index));
    kprintf("%s", (" not available (size=0)\n"));
    return false;
  }

  // Validate the notify address before programming any queue
  // registers: notify_off (device) * notify_off_multiplier (device)
  // must land inside the notify region, not at an arbitrary HHDM
  // offset. Compute in u64 (u16 * u32 cannot wrap u64).
  uint16_t notify_off = cfg->queue_notify_off;
  uint64_t notify_delta = (uint64_t)notify_off * vdev->notify_off_multiplier;
  uint64_t notify_limit = vdev->notify_size;
  if (notify_limit == 0 && vdev->notify_bar_size >= vdev->notify_offset)
    notify_limit = vdev->notify_bar_size - vdev->notify_offset;
  if (!notify_limit || notify_delta > notify_limit ||
      notify_delta + 2 > notify_limit) {
    kprintf("[VIRTIO-PCI] Queue %llu notify offset out of range "
            "(off=0x%llx limit=0x%llx)\n",
          (unsigned long long)queue_index,
          (unsigned long long)notify_delta,
          (unsigned long long)notify_limit);
    return false;
  }

  // Cap to our maximum
  uint16_t qsz = max_size;
  if (qsz > VIRTQ_MAX_SIZE)
    qsz = VIRTQ_MAX_SIZE;

  // Initialize the virtqueue memory
  if (!virtq_init(vq, qsz)) {
    kprintf("%s", ("[VIRTIO-PCI] Failed to allocate virtqueue memory\n"));
    return false;
  }

  vq->queue_index = queue_index;

  // Write the queue size back (we may have reduced it)
  cfg->queue_size = qsz;
  __asm__ volatile("" ::: "memory");

  // Tell the device where the descriptor table, available ring,
  // and used ring are located
  cfg->queue_desc  = vq->desc_phys;
  cfg->queue_avail = vq->avail_phys;
  cfg->queue_used  = vq->used_phys;
  __asm__ volatile("" ::: "memory");

  // Notify address (validated above against the notify region).
  vq->notify_addr =
      (volatile uint16_t *)((uint8_t *)vdev->notify_base + notify_delta);

  // Disable MSI-X for this queue (use ISR polling)
  cfg->queue_msix_vector = 0xFFFF;
  __asm__ volatile("" ::: "memory");

  // Enable the queue
  cfg->queue_enable = 1;
  __asm__ volatile("" ::: "memory");

  kprintf("%s", ("[VIRTIO-PCI] Queue "));
  kprintf("%llu", (unsigned long long)(queue_index));
  kprintf("%s", (" initialized: size="));
  kprintf("%llu", (unsigned long long)(qsz));
  kprintf("%s", (" desc="));
  kprintf("0x%016llX", (unsigned long long)(vq->desc_phys));
  kprintf("%s", ("\n"));

  return true;
}

bool virtio_pci_msix_init(struct virtio_pci_device *vdev) {
  return vdev && vdev->pci && pci_msix_init(vdev->pci, &vdev->msix);
}

bool virtio_pci_msix_route(struct virtio_pci_device *vdev, uint16_t entry,
                           uint8_t vector, uint8_t destination_apic) {
  return vdev && pci_msix_program(&vdev->msix, entry, vector, destination_apic);
}

bool virtio_pci_msix_assign_queue(struct virtio_pci_device *vdev,
                                  uint16_t queue, uint16_t entry) {
  if (!vdev || !vdev->common || entry >= vdev->msix.table_size) return false;
  vdev->common->queue_select = queue;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  vdev->common->queue_msix_vector = entry;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  return vdev->common->queue_msix_vector != 0xFFFF;
}

bool virtio_pci_msix_assign_config(struct virtio_pci_device *vdev,
                                   uint16_t entry) {
  if (!vdev || !vdev->common || entry >= vdev->msix.table_size) return false;
  vdev->common->msix_config = entry;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  return vdev->common->msix_config != 0xFFFF;
}

bool virtio_pci_msix_enable(struct virtio_pci_device *vdev) {
  return vdev && pci_msix_enable(&vdev->msix);
}

void virtio_pci_msix_disable(struct virtio_pci_device *vdev) {
  if (vdev) pci_msix_disable(&vdev->msix);
}

void virtio_pci_notify(struct virtio_pci_device *vdev, uint16_t queue_index,
                       struct virtqueue *vq) {
  (void)vdev;
  (void)queue_index;
  __asm__ volatile("" ::: "memory"); // Ensure all writes are visible
  *vq->notify_addr = queue_index;
}
