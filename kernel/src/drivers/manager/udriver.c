#include "udriver_internal.h"

static void revoke_device_mappings(struct udriver_session *session, struct device *device);
static void release_device_irqs(struct udriver_session *session,
                                struct device *device);
static void disable_device_bus_master(struct udriver_session *session,
                                      struct device *device, bool execute);
static void free_device_dma(struct udriver_session *session,
                            struct device *device);
static void release_device_net(struct udriver_session *session,
                               struct device *device);

static struct device *find_bus_device(struct bus_type *bus, const char *name) {
  if (!bus || !name)
    return NULL;
  for (struct device *dev = bus->devices; dev; dev = dev->next_bus_device)
    if (strcmp(dev->name, name) == 0)
      return dev;
  return NULL;
}

static int udriver_probe(struct device *dev) {
  if (!dev || !dev->driver || dev->driver->kind != DRIVER_USER)
    return -1;
  struct udriver_session *session = dev->driver->private_data;
  if (!session || !session->registered)
    return -1;

  spinlock_acquire(&session->lock);
  if (session->claim_count >= UDRIVER_MAX_CLAIMS) {
    spinlock_release(&session->lock);
    return -1;
  }
  for (size_t i = 0; i < session->claim_count; i++) {
    if (session->claims[i] == dev) {
      spinlock_release(&session->lock);
      return -1;
    }
  }
  uint16_t token = 0;
  for (size_t attempt = 0; attempt < UDRIVER_MAX_CLAIMS + 1; attempt++) {
    session->next_token++;
    if (!session->next_token || session->next_token > UDRV_MMAP_TOKEN_MAX)
      session->next_token = 1;
    bool used = false;
    for (size_t i = 0; i < session->claim_count; i++)
      if (session->claim_tokens[i] == session->next_token)
        used = true;
    if (!used) {
      token = session->next_token;
      break;
    }
  }
  if (!token) {
    spinlock_release(&session->lock);
    return -1;
  }
  session->claim_tokens[session->claim_count] = token;
  session->claim_bus_master[session->claim_count] = false;
  session->claims[session->claim_count] = dev;
  session->claim_count++;
  dev->driver_data = session;
  spinlock_release(&session->lock);
  return 0;
}

static void udriver_remove(struct device *dev) {
  struct udriver_session *session = dev ? dev->driver_data : NULL;
  if (!session)
    return;
  release_device_net(session, dev);
  disable_device_bus_master(session, dev, true);
  release_device_irqs(session, dev);
  revoke_device_mappings(session, dev);
  free_device_dma(session, dev);
  spinlock_acquire(&session->lock);
  for (size_t i = 0; i < session->claim_count; i++) {
    if (session->claims[i] != dev)
      continue;
    session->claims[i] = session->claims[session->claim_count - 1];
    session->claim_tokens[i] = session->claim_tokens[session->claim_count - 1];
    session->claim_bus_master[i] =
        session->claim_bus_master[session->claim_count - 1];
    session->claims[session->claim_count - 1] = NULL;
    session->claim_tokens[session->claim_count - 1] = 0;
    session->claim_bus_master[session->claim_count - 1] = false;
    session->claim_count--;
    break;
  }
  spinlock_release(&session->lock);
}

struct udriver_session *udriver_session_create(uint32_t owner_tgid) {
  struct udriver_session *session = kmalloc(sizeof(*session));
  if (!session)
    return NULL;
  memset(session, 0, sizeof(*session));
  session->owner_tgid = owner_tgid;
  spinlock_init(&session->lock);
  wait_queue_init(&session->irq_waitq);
  return session;
}

static int copy_matches(struct udriver_session *session,
                        const struct udrv_register *request) {
  for (uint32_t i = 0; i < request->id_count; i++) {
    const struct udrv_match *source = &request->ids[i];
    struct device_id *target = &session->ids[i];
    memset(target, 0, sizeof(*target));

    if (source->flags == UDRV_MATCH_NAME) {
      if (!bounded_name(source->name, sizeof(source->name)))
        return -22;
      strncpy(session->id_names[i], source->name,
              sizeof(session->id_names[i]) - 1);
      target->type = ID_NAME;
      target->name = session->id_names[i];
    } else if (source->flags == UDRV_MATCH_PCI_ID) {
      target->type = ID_PCI;
      target->pci.vendor = source->vendor;
      target->pci.device = source->device;
      target->pci.match_class = false;
    } else if (source->flags == UDRV_MATCH_PCI_CLASS) {
      target->type = ID_PCI;
      target->pci.class = source->class_code;
      target->pci.subclass = source->subclass;
      target->pci.prog_if = source->prog_if;
      target->pci.match_class = true;
    } else {
      return -22;
    }
  }
  return 0;
}

int udriver_session_register(struct udriver_session *session,
                             const struct udrv_register *request) {
  if (!session || !request || session->registered)
    return -22;
  if (request->abi_version != UDRV_ABI_VERSION || !request->id_count ||
      request->id_count > UDRV_MAX_IDS ||
      !bounded_name(request->driver_name, sizeof(request->driver_name)) ||
      !bounded_name(request->bus_name, sizeof(request->bus_name)))
    return -22;

  struct bus_type *bus = dm_find_bus(request->bus_name);
  if (!bus)
    return -19;
  if (dm_find_driver(bus, request->driver_name))
    return -17;

  strncpy(session->driver_name, request->driver_name,
          sizeof(session->driver_name) - 1);
  strncpy(session->bus_name, request->bus_name,
          sizeof(session->bus_name) - 1);
  int result = copy_matches(session, request);
  if (result != 0)
    return result;

  session->driver.name = session->driver_name;
  session->driver.ids = session->ids;
  session->driver.id_count = request->id_count;
  session->driver.probe = udriver_probe;
  session->driver.remove = udriver_remove;
  session->driver.bus = bus;
  session->driver.kind = DRIVER_USER;
  session->driver.private_data = session;
  session->registered = true;

  dm_register_driver(&session->driver);
  if (dm_find_driver(bus, session->driver_name) != &session->driver) {
    session->registered = false;
    return -17;
  }
  sysfs_pci_driver_registered(&session->driver);
  return 0;
}

int udriver_session_claim(struct udriver_session *session,
                          const char *device_name) {
  if (!session || !session->registered ||
      !bounded_name(device_name, UDRV_DEVICE_LEN))
    return -22;
  struct device *dev = find_bus_device(session->driver.bus, device_name);
  if (!dev)
    return -2;
  if (dev->driver || dev->state != DEVICE_UNBOUND)
    return -16;
  if (dm_bind_device(dev, &session->driver) != 0)
    return -19;
  sysfs_pci_device_bound(dev);
  return 0;
}

int udriver_session_release(struct udriver_session *session,
                            const char *device_name) {
  if (!session || !session->registered ||
      !bounded_name(device_name, UDRV_DEVICE_LEN))
    return -22;
  struct device *dev = find_bus_device(session->driver.bus, device_name);
  if (!dev)
    return -2;
  if (dev->driver != &session->driver)
    return -1;
  sysfs_pci_device_unbinding(dev);
  return dm_unbind_device(dev) == 0 ? 0 : -16;
}

int udriver_session_status(struct udriver_session *session,
                           struct udrv_status *status) {
  if (!session || !status)
    return -22;
  memset(status, 0, sizeof(*status));
  status->abi_version = UDRV_ABI_VERSION;
  status->owner_tgid = session->owner_tgid;
  status->registered = session->registered ? 1U : 0U;
  spinlock_acquire(&session->lock);
  status->claim_count = (uint32_t)session->claim_count;
  spinlock_release(&session->lock);
  strncpy(status->driver_name, session->driver_name,
          sizeof(status->driver_name) - 1);
  strncpy(status->bus_name, session->bus_name, sizeof(status->bus_name) - 1);
  return 0;
}

void udriver_session_destroy(struct udriver_session *session) {
  if (!session)
    return;
  while (session->claim_count) {
    spinlock_acquire(&session->lock);
    struct device *dev = session->claims[session->claim_count - 1];
    spinlock_release(&session->lock);
    if (!dev)
      break;
    sysfs_pci_device_unbinding(dev);
    if (dm_unbind_device(dev) != 0)
      break;
  }
  for (size_t i = 0; i < UDRIVER_MAX_CLAIMS; i++)
    if (session->irqs[i].active)
      release_irq_binding(&session->irqs[i]);
  if (session->registered) {
    dm_unregister_driver(&session->driver);
    session->registered = false;
  }
  kfree(session);
}

static void release_device_irqs(struct udriver_session *session,
                                struct device *device) {
  if (!session || !device)
    return;
  for (size_t i = 0; i < UDRIVER_MAX_CLAIMS; i++)
    if (session->irqs[i].active && session->irqs[i].device == device)
      release_irq_binding(&session->irqs[i]);
}

static void release_device_net(struct udriver_session *session,
                               struct device *device) {
  if (!session || !device || !session->net.active ||
      session->net.device != device)
    return;
  session->net.link_up = false;
  session->net.active = false;
  if (session->net.netdev.registered)
    net_device_unregister(&session->net.netdev);
  memset(&session->net, 0, sizeof(session->net));
  wait_queue_wake_all(&session->irq_waitq);
}

static void disable_device_bus_master(struct udriver_session *session,
                                      struct device *device, bool execute) {
  if (!session || !device)
    return;
  struct udrv_bus_master request;
  memset(&request, 0, sizeof(request));
  request.enable = 0;
  (void)bus_master_control_for_device(
      session, device, pci_for_device(device), &request, execute);
}

static void free_device_dma(struct udriver_session *session,
                            struct device *device) {
  if (!session || !device)
    return;
  for (size_t i = 0; i < UDRIVER_MAX_DMA_BUFFERS; i++) {
    struct udriver_dma_buffer *slot = &session->dma[i];
    if (!slot->buffer || slot->device != device)
      continue;
    dma_buffer_t *buffer = slot->buffer;
    uint16_t handle = slot->handle;
    if (session->dma_total >= buffer->size)
      session->dma_total -= buffer->size;
    memset(slot, 0, sizeof(*slot));
    revoke_dma_mappings(session, handle);
    memset(buffer->virt, 0, buffer->pages * PAGE_SIZE);
    dma_free(buffer);
  }
}

static void revoke_device_mappings(struct udriver_session *session,
                                   struct device *device) {
  for (size_t i = 0; i < UDRIVER_MAX_MAPPINGS; i++) {
    if (session->mappings[i].device != device)
      continue;
    for (uint64_t off = 0; off < session->mappings[i].length; off += 4096)
      vmm_unmap_page(session->mappings[i].pml4, session->mappings[i].address + off);
    memset(&session->mappings[i], 0, sizeof(session->mappings[i]));
  }
}
