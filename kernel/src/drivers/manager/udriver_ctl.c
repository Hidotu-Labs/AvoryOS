#include "udriver_internal.h"
#define UDRIVER_RDEV ((240U << 8) | 0U)
#define UDRIVER_DMA_MAX_ALLOCATION (16ULL * 1024 * 1024)
#define UDRIVER_DMA_MAX_TOTAL (64ULL * 1024 * 1024)

static vfs_node_t driverctl_metadata;
static int claimed_index(struct udriver_session *session,
                         struct device *device) {
  if (!session || !device)
    return -1;
  for (size_t i = 0; i < session->claim_count; i++)
    if (session->claims[i] == device)
      return (int)i;
  return -1;
}

struct pci_device *pci_for_device(struct device *device) {
  if (!device || device->bus != asc_pci_bus_type())
    return NULL;
  for (uint32_t i = 0; i < pci_get_device_count(); i++) {
    struct pci_device *pci = asc_pci_get_device(i);
    if (pci && pci->kernel_device == device)
      return pci;
  }
  return NULL;
}

static int get_device_info(struct udriver_session *session,
                           struct udrv_device_info *info) {
  struct device *dev = claimed_device(session, info->device_name, NULL);
  if (!dev)
    return -1;
  info->resource_count = (uint32_t)dev->resource_count;
  info->vendor = dev->vendor_id;
  info->device = dev->device_id;
  info->class_code = dev->pci_class;
  info->subclass = dev->pci_subclass;
  info->prog_if = dev->pci_prog_if;
  return 0;
}

static int get_resource_info(struct udriver_session *session,
                             struct udrv_resource_info *info) {
  uint16_t token = 0;
  struct device *dev = claimed_device(session, info->device_name, &token);
  if (!dev || info->index >= dev->resource_count)
    return -1;
  struct resource *resource = &dev->resources[info->index];
  info->type = resource->type == RES_MEM ? UDRV_RESOURCE_MEM :
               resource->type == RES_IO ? UDRV_RESOURCE_IO :
               resource->type == RES_IRQ ? UDRV_RESOURCE_IRQ :
               UDRV_RESOURCE_NONE;
  info->flags = resource->type == RES_MEM ? UDRV_RESOURCE_F_MMAP :
                resource->type == RES_IO ? UDRV_RESOURCE_F_PORT_IO :
                resource->type == RES_IRQ ? UDRV_RESOURCE_F_IRQ : 0;
  info->start = resource->start;
  info->length = resource_length(resource);
  info->mmap_offset =
      resource->type == RES_MEM
          ? ((uint64_t)token << UDRV_MMAP_TOKEN_SHIFT) |
                ((uint64_t)info->index << UDRV_MMAP_RESOURCE_SHIFT)
          : 0;
  return 0;
}

static int net_receive_frame(struct udriver_session *session,
                             const struct udrv_net_frame *frame) {
  if (!session || !frame || !session->net.active ||
      !bounded_name(frame->device_name, sizeof(frame->device_name)) ||
      session->net.device !=
          claimed_device(session, frame->device_name, NULL) ||
      frame->length < 14 || frame->length > UDRV_NET_FRAME_MAX)
    return -22;
  return net_rx_submit_irq(&session->net.netdev, frame->data, frame->length)
             ? 0
             : -11;
}

static int net_dequeue_frame(struct udriver_session *session,
                             struct udrv_net_frame *frame) {
  if (!session || !frame || !session->net.active ||
      !bounded_name(frame->device_name, sizeof(frame->device_name)) ||
      session->net.device !=
          claimed_device(session, frame->device_name, NULL))
    return -22;
  spinlock_acquire(&session->lock);
  if (session->net.tx_tail == session->net.tx_head) {
    spinlock_release(&session->lock);
    return -11;
  }
  memcpy(frame, &session->net.tx[session->net.tx_tail], sizeof(*frame));
  session->net.tx_tail =
      (session->net.tx_tail + 1U) % UDRIVER_NET_TX_DEPTH;
  spinlock_release(&session->lock);
  return 0;
}

static int net_get_state(struct udriver_session *session,
                         struct udrv_net_state *state) {
  if (!session || !state || !session->net.active ||
      !bounded_name(state->device_name, sizeof(state->device_name)) ||
      session->net.device !=
          claimed_device(session, state->device_name, NULL) ||
      (state->flags & ~UDRV_NET_F_LINK_UP))
    return -22;
  session->net.link_up = (state->flags & UDRV_NET_F_LINK_UP) != 0;
  spinlock_acquire(&session->lock);
  state->tx_queued =
      (session->net.tx_head + UDRIVER_NET_TX_DEPTH - session->net.tx_tail) %
      UDRIVER_NET_TX_DEPTH;
  spinlock_release(&session->lock);
  state->flags = session->net.link_up ? UDRV_NET_F_LINK_UP : 0;
  state->rx_packets = session->net.netdev.stats.rx_packets;
  state->tx_packets = session->net.netdev.stats.tx_packets;
  state->rx_dropped = session->net.netdev.stats.rx_dropped;
  state->tx_dropped = session->net.netdev.stats.tx_dropped;
  return 0;
}

static int driverctl_poll(vfs_node_t *node, int events) {
  struct udriver_session *session = node ? node->device : NULL;
  if (!session)
    return POLLNVAL;
  for (size_t i = 0; i < UDRIVER_MAX_CLAIMS; i++)
    if (__atomic_load_n(&session->irqs[i].active, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&session->irqs[i].pending, __ATOMIC_ACQUIRE))
      return events & POLLIN;
  if (__atomic_load_n(&session->net.active, __ATOMIC_ACQUIRE) &&
      __atomic_load_n(&session->net.tx_head, __ATOMIC_ACQUIRE) !=
          __atomic_load_n(&session->net.tx_tail, __ATOMIC_ACQUIRE))
    return events & POLLIN;
  return 0;
}

static bool config_request_valid(const struct udrv_pci_config *request) {
  if (!request || (request->width != 1 && request->width != 2 &&
                   request->width != 4) ||
      request->offset + request->width > 256 ||
      (request->offset & (request->width - 1)))
    return false;
  if (!request->write)
    return true;
  return request->offset == 4 && request->width == 2 &&
         (request->value & ~3U) == 0;
}

static int pci_config_access(struct udriver_session *session,
                             struct udrv_pci_config *request) {
  if (!config_request_valid(request))
    return -22;
  struct pci_device *pci = claimed_pci(session, request->device_name);
  if (!pci)
    return -19;
  uint16_t aligned = request->offset & ~3U;
  uint32_t value =
      pci_config_read32(pci->bus, pci->slot, pci->func, aligned);
  unsigned shift = (request->offset & 3U) * 8U;
  uint32_t mask = request->width == 4 ? 0xffffffffU :
                  request->width == 2 ? 0xffffU : 0xffU;
  if (!request->write) {
    request->value = (value >> shift) & mask;
    return 0;
  }
  value = (value & ~(mask << shift)) | ((request->value & mask) << shift);
  pci_config_write32(pci->bus, pci->slot, pci->func, aligned, value);
  return 0;
}

static int port_io_access(struct udriver_session *session,
                          struct udrv_port_io *request, bool execute) {
  struct device *dev = claimed_device(session, request->device_name, NULL);
  if (!dev || request->resource_index >= dev->resource_count ||
      (request->width != 1 && request->width != 2 && request->width != 4))
    return -22;
  struct resource *resource = &dev->resources[request->resource_index];
  uint64_t length = resource_length(resource);
  if (resource->type != RES_IO || request->offset > length ||
      request->width > length - request->offset ||
      (request->offset & (request->width - 1)) ||
      resource->start > 0x10000ULL - request->width - request->offset)
    return -1;
  if (!execute)
    return 0;
  uint16_t port = (uint16_t)(resource->start + request->offset);
  if (request->write) {
    if (request->width == 1) outb(port, (uint8_t)request->value);
    else if (request->width == 2) outw(port, (uint16_t)request->value);
    else outl(port, request->value);
  } else {
    request->value = request->width == 1 ? inb(port) :
                     request->width == 2 ? inw(port) : inl(port);
  }
  return 0;
}

static bool device_bus_master_enabled(struct udriver_session *session,
                                      struct device *device) {
  int index = claimed_index(session, device);
  return index >= 0 && session->claim_bus_master[index];
}

static struct udriver_dma_buffer *
find_dma_buffer(struct udriver_session *session, struct device *device,
                uint16_t handle) {
  for (size_t i = 0; i < UDRIVER_MAX_DMA_BUFFERS; i++)
    if (session->dma[i].buffer && session->dma[i].device == device &&
        session->dma[i].handle == handle)
      return &session->dma[i];
  return NULL;
}

void revoke_dma_mappings(struct udriver_session *session,
                                uint16_t handle) {
  for (size_t i = 0; i < UDRIVER_MAX_MAPPINGS; i++) {
    if (session->mappings[i].dma_handle != handle)
      continue;
    for (uint64_t off = 0; off < session->mappings[i].length; off += 4096)
      vmm_unmap_page(session->mappings[i].pml4,
                     session->mappings[i].address + off);
    memset(&session->mappings[i], 0, sizeof(session->mappings[i]));
  }
}

static int fill_dma_info(struct udriver_session *session,
                         struct device *device, struct udrv_dma_info *info) {
  if (!session || !device || !info)
    return -22;
  uint64_t allocated = 0;
  uint32_t count = 0;
  spinlock_acquire(&session->lock);
  for (size_t i = 0; i < UDRIVER_MAX_DMA_BUFFERS; i++)
    if (session->dma[i].buffer && session->dma[i].device == device) {
      allocated += session->dma[i].buffer->size;
      count++;
    }
  info->capabilities =
      UDRV_DMA_CAP_COHERENT | UDRV_DMA_CAP_TRUSTED_ONLY;
  info->max_buffers = UDRIVER_MAX_DMA_BUFFERS;
  info->max_allocation = UDRIVER_DMA_MAX_ALLOCATION;
  info->max_total = UDRIVER_DMA_MAX_TOTAL;
  info->allocated = allocated;
  info->buffer_count = count;
  info->bus_master_enabled =
      device_bus_master_enabled(session, device) ? 1U : 0U;
  spinlock_release(&session->lock);
  return 0;
}

static int dma_info(struct udriver_session *session,
                    struct udrv_dma_info *info) {
  if (!session || !info ||
      !bounded_name(info->device_name, sizeof(info->device_name)))
    return -22;
  struct device *device =
      claimed_device(session, info->device_name, NULL);
  if (!device || !pci_for_device(device))
    return -19;
  return fill_dma_info(session, device, info);
}

static int dma_allocate_for_device(struct udriver_session *session,
                                   struct device *device,
                                   struct udrv_dma_alloc *request) {
  uint32_t known = UDRV_DMA_F_32BIT | UDRV_DMA_F_64BIT |
                   UDRV_DMA_F_REQUIRE_IOMMU | UDRV_DMA_F_TRUSTED;
  uint32_t address_mode =
      request ? request->flags & (UDRV_DMA_F_32BIT | UDRV_DMA_F_64BIT) : 0;
  if (!session || !device || !request || !request->size ||
      request->size > UDRIVER_DMA_MAX_ALLOCATION ||
      (request->flags & ~known) ||
      (address_mode != UDRV_DMA_F_32BIT &&
       address_mode != UDRV_DMA_F_64BIT))
    return -22;
  if (request->flags & UDRV_DMA_F_REQUIRE_IOMMU)
    return -95;
  if (!(request->flags & UDRV_DMA_F_TRUSTED))
    return -1;
  if (request->size > ~0ULL - 4095)
    return -22;
  uint64_t length = (request->size + 4095) & ~4095ULL;

  spinlock_acquire(&session->lock);
  if (length > UDRIVER_DMA_MAX_TOTAL - session->dma_total) {
    spinlock_release(&session->lock);
    return -28;
  }
  struct udriver_dma_buffer *slot = NULL;
  for (size_t i = 0; i < UDRIVER_MAX_DMA_BUFFERS; i++)
    if (!session->dma[i].buffer) {
      slot = &session->dma[i];
      break;
    }
  if (!slot) {
    spinlock_release(&session->lock);
    return -28;
  }

  uint16_t handle = 0;
  for (size_t attempt = 0; attempt < UDRIVER_MAX_DMA_BUFFERS + 1; attempt++) {
    session->next_dma_handle++;
    if (!session->next_dma_handle ||
        session->next_dma_handle > UDRV_MMAP_DMA_HANDLE_MASK)
      session->next_dma_handle = 1;
    bool used = false;
    for (size_t i = 0; i < UDRIVER_MAX_DMA_BUFFERS; i++)
      if (session->dma[i].buffer &&
          session->dma[i].handle == session->next_dma_handle)
        used = true;
    if (!used) {
      handle = session->next_dma_handle;
      break;
    }
  }
  if (!handle) {
    spinlock_release(&session->lock);
    return -28;
  }

  uint32_t dma_flags = address_mode == UDRV_DMA_F_32BIT
                           ? DMA_FLAG_32BIT
                           : DMA_FLAG_ANYWHERE;
  dma_buffer_t *buffer = dma_alloc((size_t)length, dma_flags);
  if (!buffer) {
    spinlock_release(&session->lock);
    return -12;
  }
  slot->device = device;
  slot->buffer = buffer;
  slot->flags = request->flags;
  slot->handle = handle;
  session->dma_total += length;
  request->handle = handle;
  request->dma_address = buffer->phys;
  request->length = length;
  request->mmap_offset =
      UDRV_MMAP_DMA_TAG |
      ((uint64_t)handle << UDRV_MMAP_TOKEN_SHIFT);
  spinlock_release(&session->lock);
  return 0;
}

static int dma_allocate(struct udriver_session *session,
                        struct udrv_dma_alloc *request) {
  if (!session || !request ||
      !bounded_name(request->device_name, sizeof(request->device_name)))
    return -22;
  struct device *device =
      claimed_device(session, request->device_name, NULL);
  if (!device || !pci_for_device(device))
    return -19;
  return dma_allocate_for_device(session, device, request);
}

static int dma_free_buffer(struct udriver_session *session,
                           struct udrv_dma_free *request) {
  if (!session || !request || !request->handle ||
      !bounded_name(request->device_name, sizeof(request->device_name)))
    return -22;
  struct device *device =
      claimed_device(session, request->device_name, NULL);
  if (!device)
    return -1;
  spinlock_acquire(&session->lock);
  if (device_bus_master_enabled(session, device)) {
    spinlock_release(&session->lock);
    return -16;
  }
  struct udriver_dma_buffer *slot =
      find_dma_buffer(session, device, (uint16_t)request->handle);
  if (!slot) {
    spinlock_release(&session->lock);
    return -2;
  }
  dma_buffer_t *buffer = slot->buffer;
  uint16_t handle = slot->handle;
  session->dma_total -= buffer->size;
  memset(slot, 0, sizeof(*slot));
  spinlock_release(&session->lock);

  revoke_dma_mappings(session, handle);
  memset(buffer->virt, 0, buffer->pages * PAGE_SIZE);
  dma_free(buffer);
  return 0;
}

int bus_master_control_for_device(
    struct udriver_session *session, struct device *device,
    struct pci_device *pci, struct udrv_bus_master *request, bool execute) {
  if (!session || !device || !request || request->enable > 1)
    return -22;
  spinlock_acquire(&session->lock);
  int index = claimed_index(session, device);
  if (index < 0) {
    spinlock_release(&session->lock);
    return -1;
  }
  if (request->enable) {
    bool has_dma = false;
    for (size_t i = 0; i < UDRIVER_MAX_DMA_BUFFERS; i++)
      if (session->dma[i].buffer && session->dma[i].device == device)
        has_dma = true;
    if (!has_dma) {
      spinlock_release(&session->lock);
      return -1;
    }
  }
  if (execute) {
    if (!pci) {
      spinlock_release(&session->lock);
      return -19;
    }
    pci_set_bus_mastering(pci, request->enable != 0);
  }
  session->claim_bus_master[index] = request->enable != 0;
  request->enabled = session->claim_bus_master[index] ? 1U : 0U;
  spinlock_release(&session->lock);
  return 0;
}

static int bus_master_control(struct udriver_session *session,
                              struct udrv_bus_master *request) {
  if (!session || !request ||
      !bounded_name(request->device_name, sizeof(request->device_name)))
    return -22;
  struct device *device =
      claimed_device(session, request->device_name, NULL);
  struct pci_device *pci = pci_for_device(device);
  if (!device || !pci)
    return -19;
  return bus_master_control_for_device(session, device, pci, request, true);
}

static uint64_t driverctl_mmap(vfs_node_t *node, uint64_t address,
                               uint64_t length, uint64_t prot, uint64_t flags,
                               uint64_t offset) {
  struct udriver_session *session = node ? node->device : NULL;
  if (!session || !session_is_owner(session) || !length ||
      !(flags & 1U) || (prot & 4U) || (address & 0xfffU))
    return (uint64_t)-1;
  uint16_t token = (uint16_t)(offset >> UDRV_MMAP_TOKEN_SHIFT);
  if ((token & 0xc000U) == 0x4000U) {
    uint16_t handle = token & UDRV_MMAP_DMA_HANDLE_MASK;
    uint64_t dma_inner = offset & UDRV_MMAP_DMA_INNER_MASK;
    struct udriver_dma_buffer *allocation = NULL;
    for (size_t i = 0; i < UDRIVER_MAX_DMA_BUFFERS; i++)
      if (session->dma[i].buffer && session->dma[i].handle == handle)
        allocation = &session->dma[i];
    if (!allocation || (dma_inner & 0xfffU) ||
        length + 4095 < length)
      return (uint64_t)-1;
    uint64_t aligned_length = (length + 4095) & ~4095ULL;
    uint64_t available = allocation->buffer->size;
    if (dma_inner > available || aligned_length > available - dma_inner)
      return (uint64_t)-1;
    uint64_t page_flags = PAGE_FLAG_PRESENT | PAGE_FLAG_USER |
                          PAGE_FLAG_NX;
    if (prot & 2U)
      page_flags |= PAGE_FLAG_RW;
    uint64_t mapped = 0;
    for (; mapped < aligned_length; mapped += 4096)
      if (!vmm_map_page(vmm_get_active_pml4(), address + mapped,
                        allocation->buffer->phys + dma_inner + mapped,
                        page_flags)) {
        while (mapped) {
          mapped -= 4096;
          vmm_unmap_page(vmm_get_active_pml4(), address + mapped);
        }
        return (uint64_t)-1;
      }
    for (size_t i = 0; i < UDRIVER_MAX_MAPPINGS; i++)
      if (!session->mappings[i].device) {
        session->mappings[i].device = allocation->device;
        session->mappings[i].address = address;
        session->mappings[i].length = aligned_length;
        session->mappings[i].pml4 = vmm_get_active_pml4();
        session->mappings[i].dma_handle = handle;
        return address;
      }
    for (uint64_t off = 0; off < aligned_length; off += 4096)
      vmm_unmap_page(vmm_get_active_pml4(), address + off);
    return (uint64_t)-1;
  }
  uint8_t index = (uint8_t)(offset >> UDRV_MMAP_RESOURCE_SHIFT);
  uint64_t inner = offset & UDRV_MMAP_INNER_MASK;
  struct device *dev = NULL;
  for (size_t i = 0; i < session->claim_count; i++)
    if (session->claim_tokens[i] == token)
      dev = session->claims[i];
  if (!dev || index >= dev->resource_count || (inner & 0xfffU))
    return (uint64_t)-1;
  struct resource *resource = &dev->resources[index];
  if (length + 4095 < length)
    return (uint64_t)-1;
  uint64_t aligned_length = (length + 4095) & ~4095ULL;
  uint64_t resource_size = resource_length(resource);
  if (resource->type != RES_MEM || (resource->start & 0xfffU) ||
      inner > resource_size || aligned_length > resource_size - inner)
    return (uint64_t)-1;
  uint64_t page_flags = PAGE_FLAG_PRESENT | PAGE_FLAG_USER |
                        PAGE_FLAG_PWT | PAGE_FLAG_PCD | PAGE_FLAG_NX;
  if (prot & 2U)
    page_flags |= PAGE_FLAG_RW;
  uint64_t mapped = 0;
  for (; mapped < aligned_length; mapped += 4096)
    if (!vmm_map_page(vmm_get_active_pml4(), address + mapped,
                      resource->start + inner + mapped, page_flags)) {
      while (mapped) {
        mapped -= 4096;
        vmm_unmap_page(vmm_get_active_pml4(), address + mapped);
      }
      return (uint64_t)-1;
    }
  for (size_t i = 0; i < UDRIVER_MAX_MAPPINGS; i++)
    if (!session->mappings[i].device) {
      session->mappings[i].device = dev;
      session->mappings[i].address = address;
      session->mappings[i].length = aligned_length;
      session->mappings[i].pml4 = vmm_get_active_pml4();
      session->mappings[i].dma_handle = 0;
      return address;
    }
  for (uint64_t off = 0; off < aligned_length; off += 4096)
    vmm_unmap_page(vmm_get_active_pml4(), address + off);
  return (uint64_t)-1;
}

static int driverctl_ioctl(vfs_node_t *node, uint32_t request, uint64_t arg) {
  struct udriver_session *session = node ? node->device : NULL;
  if (!session_is_owner(session) ||
      !capability_has_init_ns(sched_get_current(), CAP_SYS_ADMIN))
    return -1;
  if (!arg)
    return -14;

  switch (request) {
  case UDRV_IOCTL_REGISTER: {
    struct udrv_register copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    return udriver_session_register(session, &copy);
  }
  case UDRV_IOCTL_CLAIM: {
    struct udrv_claim copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    return udriver_session_claim(session, copy.device_name);
  }
  case UDRV_IOCTL_RELEASE: {
    struct udrv_claim copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    return udriver_session_release(session, copy.device_name);
  }
  case UDRV_IOCTL_GET_STATUS: {
    struct udrv_status copy;
    int result = udriver_session_status(session, &copy);
    if (!result && copy_to_user((void *)(uintptr_t)arg, &copy, sizeof(copy)))
      return -14;
    return result;
  }
  case UDRV_IOCTL_GET_DEVICE: {
    struct udrv_device_info copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    int result = get_device_info(session, &copy);
    if (!result && copy_to_user((void *)(uintptr_t)arg, &copy, sizeof(copy)))
      return -14;
    return result;
  }
  case UDRV_IOCTL_GET_RESOURCE: {
    struct udrv_resource_info copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    int result = get_resource_info(session, &copy);
    if (!result && copy_to_user((void *)(uintptr_t)arg, &copy, sizeof(copy)))
      return -14;
    return result;
  }
  case UDRV_IOCTL_PCI_CONFIG: {
    struct udrv_pci_config copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    int result = pci_config_access(session, &copy);
    if (!result && copy_to_user((void *)(uintptr_t)arg, &copy, sizeof(copy)))
      return -14;
    return result;
  }
  case UDRV_IOCTL_PORT_IO: {
    struct udrv_port_io copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    int result = port_io_access(session, &copy, true);
    if (!result && copy_to_user((void *)(uintptr_t)arg, &copy, sizeof(copy)))
      return -14;
    return result;
  }
  case UDRV_IOCTL_IRQ_SETUP: {
    struct udrv_irq_setup copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    int result = irq_setup(session, &copy);
    if (!result && copy_to_user((void *)(uintptr_t)arg, &copy, sizeof(copy)))
      return -14;
    return result;
  }
  case UDRV_IOCTL_IRQ_CONTROL: {
    struct udrv_irq_control copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    int result = irq_control(session, &copy);
    if (!result && copy_to_user((void *)(uintptr_t)arg, &copy, sizeof(copy)))
      return -14;
    return result;
  }
  case UDRV_IOCTL_DMA_INFO: {
    struct udrv_dma_info copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    int result = dma_info(session, &copy);
    if (!result && copy_to_user((void *)(uintptr_t)arg, &copy, sizeof(copy)))
      return -14;
    return result;
  }
  case UDRV_IOCTL_DMA_ALLOC: {
    struct udrv_dma_alloc copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    int result = dma_allocate(session, &copy);
    if (!result && copy_to_user((void *)(uintptr_t)arg, &copy, sizeof(copy)))
      return -14;
    return result;
  }
  case UDRV_IOCTL_DMA_FREE: {
    struct udrv_dma_free copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    return dma_free_buffer(session, &copy);
  }
  case UDRV_IOCTL_BUS_MASTER: {
    struct udrv_bus_master copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    int result = bus_master_control(session, &copy);
    if (!result && copy_to_user((void *)(uintptr_t)arg, &copy, sizeof(copy)))
      return -14;
    return result;
  }
  case UDRV_IOCTL_NET_REGISTER: {
    struct udrv_net_register copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    return net_register_endpoint(session, &copy);
  }
  case UDRV_IOCTL_NET_RX: {
    struct udrv_net_frame copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    return net_receive_frame(session, &copy);
  }
  case UDRV_IOCTL_NET_TX: {
    struct udrv_net_frame copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    int result = net_dequeue_frame(session, &copy);
    if (!result && copy_to_user((void *)(uintptr_t)arg, &copy, sizeof(copy)))
      return -14;
    return result;
  }
  case UDRV_IOCTL_NET_STATE: {
    struct udrv_net_state copy;
    if (copy_from_user(&copy, (const void *)(uintptr_t)arg, sizeof(copy)))
      return -14;
    int result = net_get_state(session, &copy);
    if (!result && copy_to_user((void *)(uintptr_t)arg, &copy, sizeof(copy)))
      return -14;
    return result;
  }
  default:
    return -25;
  }
}

static void driverctl_close(vfs_node_t *node) {
  if (!node)
    return;
  udriver_session_destroy(node->device);
  node->device = NULL;
}

static vfs_node_t *driverctl_open_instance(vfs_node_t *metadata) {
  (void)metadata;
  struct thread *current = sched_get_current();
  if (!current || !capability_has_init_ns(current, CAP_SYS_ADMIN))
    return NULL;
  struct udriver_session *session =
      udriver_session_create(current->tgid);
  if (!session)
    return NULL;
  vfs_node_t *node = kmalloc(sizeof(*node));
  if (!node) {
    udriver_session_destroy(session);
    return NULL;
  }
  vfs_node_init(node);
  strcpy(node->name, "driverctl");
  node->flags = FS_CHARDEV;
  node->mask = 0600;
  node->inode = UDRIVER_RDEV;
  node->device = session;
  node->ioctl = driverctl_ioctl;
  node->read = driverctl_read;
  node->poll = driverctl_poll;
  node->mmap = driverctl_mmap;
  node->close = driverctl_close;
  node->wait_queue = &session->irq_waitq;
  session->control_node = node;
  node->refcount = 0;
  return node;
}

void udriver_init(void) {
  vfs_node_init(&driverctl_metadata);
  strcpy(driverctl_metadata.name, "driverctl");
  driverctl_metadata.flags = FS_CHARDEV | FS_PERSISTENT;
  driverctl_metadata.mask = 0600;
  driverctl_metadata.inode = UDRIVER_RDEV;
  driverctl_metadata.open_instance = driverctl_open_instance;
  devfs_register_node("driverctl", &driverctl_metadata);
  kprintf("%s", ("[UDRIVER] /dev/driverctl ABI v1 ready\n"));
}
