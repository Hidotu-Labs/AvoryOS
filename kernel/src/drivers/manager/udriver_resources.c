#include "udriver_internal.h"
#define PCI_COMMAND_INTX_DISABLE (1U << 10)
static spinlock_t irq_dispatch_lock = SPINLOCK_INIT;

static struct udriver_irq_binding *irq_dispatch[UDRIVER_MAX_IRQ_DISPATCH];
static bool legacy_irq_installed[224];

struct device *claimed_device(struct udriver_session *session,
                                     const char *name, uint16_t *token) {
  if (!session || !name)
    return NULL;
  for (size_t i = 0; i < session->claim_count; i++)
    if (session->claims[i] && strcmp(session->claims[i]->name, name) == 0) {
      if (token)
        *token = session->claim_tokens[i];
      return session->claims[i];
    }
  return NULL;
}

struct pci_device *claimed_pci(struct udriver_session *session,
                                      const char *name) {
  struct device *dev = claimed_device(session, name, NULL);
  if (!dev || dev->bus != asc_pci_bus_type())
    return NULL;
  for (uint32_t i = 0; i < pci_get_device_count(); i++) {
    struct pci_device *pci = asc_pci_get_device(i);
    if (pci && pci->kernel_device == dev)
      return pci;
  }
  return NULL;
}

static struct udriver_irq_binding *
find_irq_binding_locked(struct udriver_session *session, struct device *device) {
  for (size_t i = 0; i < UDRIVER_MAX_CLAIMS; i++)
    if (session->irqs[i].active && session->irqs[i].device == device)
      return &session->irqs[i];
  return NULL;
}

static bool irq_mask_locked(struct udriver_irq_binding *binding, bool masked) {
  if (!binding || !binding->active)
    return false;
  bool ok = true;
  if (binding->hardware_backed) {
    if (binding->legacy) {
      uint16_t command =
          pci_config_read16(binding->pci->bus, binding->pci->slot,
                            binding->pci->func, 0x04);
      if (masked)
        command |= PCI_COMMAND_INTX_DISABLE;
      else
        command &= ~PCI_COMMAND_INTX_DISABLE;
      pci_config_write16(binding->pci->bus, binding->pci->slot,
                         binding->pci->func, 0x04, command);
    } else {
      ok = pci_irq_mask(&binding->irq, 0, masked);
    }
  }
  if (ok)
    binding->masked = masked;
  return ok;
}

static void udriver_irq_handler(struct registers *regs) {
  if (!regs || regs->int_no >= 256)
    return;
  spinlock_acquire(&irq_dispatch_lock);
  for (size_t i = 0; i < UDRIVER_MAX_IRQ_DISPATCH; i++) {
    struct udriver_irq_binding *binding = irq_dispatch[i];
    if (!binding || !binding->active || binding->vector != regs->int_no)
      continue;
    if (!binding->masked)
      irq_mask_locked(binding, true);
    if (binding->pending == ~0ULL || binding->total == ~0ULL) {
      binding->overflow = true;
    } else {
      binding->pending++;
      binding->total++;
    }
    wait_queue_wake_all(&binding->session->irq_waitq);
    epoll_notify_event(binding->session->control_node, POLLIN);
  }
  spinlock_release(&irq_dispatch_lock);
}

static bool register_irq_dispatch_locked(struct udriver_irq_binding *binding) {
  for (size_t i = 0; i < UDRIVER_MAX_IRQ_DISPATCH; i++) {
    if (irq_dispatch[i])
      continue;
    irq_dispatch[i] = binding;
    binding->active = true;
    return true;
  }
  return false;
}

static void unregister_irq_dispatch_locked(
    struct udriver_irq_binding *binding) {
  for (size_t i = 0; i < UDRIVER_MAX_IRQ_DISPATCH; i++)
    if (irq_dispatch[i] == binding)
      irq_dispatch[i] = NULL;
  binding->active = false;
}

void release_irq_binding(struct udriver_irq_binding *binding) {
  if (!binding)
    return;
  struct udriver_session *session = binding->session;
  bool release_pci_irq = false;
  spinlock_acquire(&irq_dispatch_lock);
  if (binding->active) {
    irq_mask_locked(binding, true);
    unregister_irq_dispatch_locked(binding);
    release_pci_irq = binding->hardware_backed && !binding->legacy;
  }
  spinlock_release(&irq_dispatch_lock);
  if (release_pci_irq)
    pci_irq_release(&binding->irq);
  memset(binding, 0, sizeof(*binding));
  if (session)
    wait_queue_wake_all(&session->irq_waitq);
}

int irq_setup(struct udriver_session *session,
                     struct udrv_irq_setup *request) {
  if (!session || !request ||
      !bounded_name(request->device_name, sizeof(request->device_name)) ||
      request->vector_count != 1 ||
      request->flags != UDRV_IRQ_F_MASK_ON_EVENT)
    return -22;
  struct device *device =
      claimed_device(session, request->device_name, NULL);
  if (!device || request->resource_index >= device->resource_count)
    return -1;
  struct resource *resource = &device->resources[request->resource_index];
  struct pci_device *pci = claimed_pci(session, request->device_name);
  if (!pci || resource->type != RES_IRQ || resource_length(resource) != 1)
    return -19;

  spinlock_acquire(&irq_dispatch_lock);
  if (find_irq_binding_locked(session, device)) {
    spinlock_release(&irq_dispatch_lock);
    return -16;
  }
  struct udriver_irq_binding *binding = NULL;
  for (size_t i = 0; i < UDRIVER_MAX_CLAIMS; i++)
    if (!session->irqs[i].active && !session->irqs[i].device) {
      binding = &session->irqs[i];
      break;
    }
  if (!binding) {
    spinlock_release(&irq_dispatch_lock);
    return -28;
  }

  memset(binding, 0, sizeof(*binding));
  binding->session = session;
  binding->device = device;
  binding->pci = pci;
  binding->hardware_backed = true;
  isr_t handler = udriver_irq_handler;
  if (pci_irq_request(pci, &binding->irq, &handler, 1,
                      (uint8_t)lapic_get_id())) {
    binding->mode = binding->irq.mode == PCI_IRQ_MSIX
                        ? UDRV_IRQ_MODE_MSIX
                        : UDRV_IRQ_MODE_MSI;
    binding->vector = pci_irq_vector(&binding->irq, 0);
    binding->active = true;
    irq_mask_locked(binding, true);
  } else {
    if (pci->irq_line >= 224 || resource->start != pci->irq_line) {
      memset(binding, 0, sizeof(*binding));
      spinlock_release(&irq_dispatch_lock);
      return -19;
    }
    binding->legacy = true;
    binding->mode = UDRV_IRQ_MODE_INTX;
    binding->vector = (uint8_t)(32 + pci->irq_line);
    binding->active = true;
    irq_mask_locked(binding, true);
    if (!legacy_irq_installed[pci->irq_line]) {
      if (!irq_install_handler(pci->irq_line, udriver_irq_handler, 0x000f)) {
        memset(binding, 0, sizeof(*binding));
        spinlock_release(&irq_dispatch_lock);
        return -16;
      }
      legacy_irq_installed[pci->irq_line] = true;
    }
  }

  binding->active = false;
  if (!register_irq_dispatch_locked(binding)) {
    bool release_pci_irq = !binding->legacy;
    binding->active = true;
    irq_mask_locked(binding, true);
    binding->active = false;
    spinlock_release(&irq_dispatch_lock);
    if (release_pci_irq)
      pci_irq_release(&binding->irq);
    memset(binding, 0, sizeof(*binding));
    return -28;
  }
  if (!irq_mask_locked(binding, false)) {
    unregister_irq_dispatch_locked(binding);
    bool release_pci_irq = !binding->legacy;
    spinlock_release(&irq_dispatch_lock);
    if (release_pci_irq)
      pci_irq_release(&binding->irq);
    memset(binding, 0, sizeof(*binding));
    return -5;
  }

  request->mode = binding->mode;
  request->vector = binding->vector;
  request->reserved = 0;
  spinlock_release(&irq_dispatch_lock);
  return 0;
}

int irq_control(struct udriver_session *session,
                       struct udrv_irq_control *request) {
  if (!session || !request ||
      !bounded_name(request->device_name, sizeof(request->device_name)))
    return -22;
  struct device *device =
      claimed_device(session, request->device_name, NULL);
  if (!device)
    return -1;
  if (request->action == UDRV_IRQ_ACTION_RELEASE) {
    spinlock_acquire(&irq_dispatch_lock);
    struct udriver_irq_binding *binding =
        find_irq_binding_locked(session, device);
    spinlock_release(&irq_dispatch_lock);
    if (!binding)
      return -19;
    release_irq_binding(binding);
    memset(request, 0, sizeof(*request));
    strncpy(request->device_name, device->name,
            sizeof(request->device_name) - 1);
    return 0;
  }

  spinlock_acquire(&irq_dispatch_lock);
  struct udriver_irq_binding *binding =
      find_irq_binding_locked(session, device);
  if (!binding) {
    spinlock_release(&irq_dispatch_lock);
    return -19;
  }
  int result = 0;
  if (request->action == UDRV_IRQ_ACTION_MASK) {
    if (!irq_mask_locked(binding, true))
      result = -5;
  } else if (request->action == UDRV_IRQ_ACTION_ACK ||
             request->action == UDRV_IRQ_ACTION_UNMASK) {
    if (binding->pending)
      result = -16;
    else if (!irq_mask_locked(binding, false))
      result = -5;
  } else if (request->action != UDRV_IRQ_ACTION_STATUS) {
    result = -22;
  }
  request->mode = binding->mode;
  request->pending = binding->pending;
  request->total = binding->total;
  request->masked = binding->masked ? 1U : 0U;
  request->reserved = 0;
  spinlock_release(&irq_dispatch_lock);
  return result;
}

static bool udriver_net_link_up(struct net_device *netdev) {
  struct udriver_net_endpoint *endpoint =
      netdev ? netdev->driver_private : NULL;
  return endpoint && endpoint->active && endpoint->link_up;
}

static void udriver_net_stop(struct net_device *netdev) {
  struct udriver_net_endpoint *endpoint =
      netdev ? netdev->driver_private : NULL;
  if (endpoint)
    endpoint->link_up = false;
}

static int udriver_net_transmit(struct net_device *netdev, const void *frame,
                                size_t length) {
  struct udriver_net_endpoint *endpoint =
      netdev ? netdev->driver_private : NULL;
  if (!endpoint || !endpoint->active || !endpoint->session || !frame ||
      length < 14 || length > UDRV_NET_FRAME_MAX)
    return -1;
  struct udriver_session *session = endpoint->session;
  spinlock_acquire(&session->lock);
  uint32_t next = (endpoint->tx_head + 1U) % UDRIVER_NET_TX_DEPTH;
  if (next == endpoint->tx_tail) {
    netdev->stats.tx_dropped++;
    netdev->stats.queue_full++;
    spinlock_release(&session->lock);
    return -1;
  }
  struct udrv_net_frame *queued = &endpoint->tx[endpoint->tx_head];
  memset(queued, 0, sizeof(*queued));
  strncpy(queued->device_name, endpoint->device->name,
          sizeof(queued->device_name) - 1);
  queued->length = (uint16_t)length;
  memcpy(queued->data, frame, length);
  endpoint->tx_head = next;
  netdev->stats.tx_packets++;
  netdev->stats.tx_bytes += length;
  spinlock_release(&session->lock);
  wait_queue_wake_all(&session->irq_waitq);
  if (session->control_node)
    epoll_notify_event(session->control_node, POLLIN);
  return 0;
}

static const struct net_device_ops udriver_net_ops = {
    .transmit = udriver_net_transmit,
    .link_up = udriver_net_link_up,
    .stop = udriver_net_stop,
};

static bool valid_net_mac(const uint8_t mac[6]) {
  bool zero = true;
  bool broadcast = true;
  for (int i = 0; i < 6; i++) {
    zero = zero && mac[i] == 0;
    broadcast = broadcast && mac[i] == 0xff;
  }
  return !zero && !broadcast && !(mac[0] & 1U);
}

int net_register_endpoint(struct udriver_session *session,
                                 const struct udrv_net_register *request) {
  if (!session || !request ||
      !bounded_name(request->device_name, sizeof(request->device_name)) ||
      !bounded_name(request->interface_name, sizeof(request->interface_name)) ||
      request->mtu == 0 || request->mtu > NET_MTU_ETHERNET ||
      (request->flags & ~UDRV_NET_F_LINK_UP) ||
      !valid_net_mac(request->mac))
    return -22;
  struct device *device =
      claimed_device(session, request->device_name, NULL);
  if (!device)
    return -1;
  if (session->net.active || net_device_find(request->interface_name))
    return -16;

  struct udriver_net_endpoint *endpoint = &session->net;
  memset(endpoint, 0, sizeof(*endpoint));
  endpoint->session = session;
  endpoint->device = device;
  endpoint->link_up = (request->flags & UDRV_NET_F_LINK_UP) != 0;
  endpoint->active = true;
  strncpy(endpoint->netdev.name, request->interface_name,
          sizeof(endpoint->netdev.name) - 1);
  memcpy(endpoint->netdev.mac, request->mac, sizeof(endpoint->netdev.mac));
  endpoint->netdev.mtu = request->mtu;
  endpoint->netdev.ops = &udriver_net_ops;
  endpoint->netdev.driver_private = endpoint;
  if (net_device_register(&endpoint->netdev) != 0) {
    memset(endpoint, 0, sizeof(*endpoint));
    return -16;
  }
  return 0;
}

static bool driverctl_is_nonblocking(vfs_node_t *node) {
  struct thread *current = sched_get_current();
  if (!current || !current->files)
    return false;
  for (uint32_t fd = 0; fd < thread_fd_capacity(current); fd++)
    if (current->files->fds[fd] == node)
      return (current->files->fd_flags[fd] & 0x800U) != 0;
  return false;
}

uint32_t driverctl_read(vfs_node_t *node, uint32_t offset,
                               uint32_t size, uint8_t *buffer) {
  (void)offset;
  struct udriver_session *session = node ? node->device : NULL;
  if (!session_is_owner(session) || !buffer ||
      size < sizeof(struct udrv_irq_event))
    return (uint32_t)-22;
  struct thread *current = sched_get_current();
  if (!current)
    return (uint32_t)-1;

  for (;;) {
    spinlock_acquire(&irq_dispatch_lock);
    bool active = false;
    for (size_t i = 0; i < UDRIVER_MAX_CLAIMS; i++) {
      struct udriver_irq_binding *binding = &session->irqs[i];
      if (!binding->active)
        continue;
      active = true;
      if (!binding->pending)
        continue;
      struct udrv_irq_event event;
      memset(&event, 0, sizeof(event));
      strncpy(event.device_name, binding->device->name,
              sizeof(event.device_name) - 1);
      event.count = binding->pending;
      event.total = binding->total;
      event.mode = binding->mode;
      event.vector = binding->vector;
      event.flags = UDRV_IRQ_EVENT_F_NEEDS_ACK;
      if (binding->overflow)
        event.flags |= UDRV_IRQ_EVENT_F_OVERFLOW;
      binding->pending = 0;
      binding->overflow = false;
      spinlock_release(&irq_dispatch_lock);
      memcpy(buffer, &event, sizeof(event));
      return sizeof(event);
    }
    if (!active) {
      spinlock_release(&irq_dispatch_lock);
      return (uint32_t)-19;
    }
    if (driverctl_is_nonblocking(node)) {
      spinlock_release(&irq_dispatch_lock);
      return (uint32_t)-11;
    }
    wait_queue_entry_t entry = {.thread = current, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
    current->state = THREAD_BLOCKED;
    wait_queue_add(&session->irq_waitq, &entry);
    /* Recheck pending under irq_dispatch_lock before parking. */
    {
      bool rep = false;
      for (size_t i = 0; i < UDRIVER_MAX_CLAIMS; i++) {
        if (session->irqs[i].active && session->irqs[i].pending) { rep = true; break; }
      }
      if (rep) {
        current->state = THREAD_RUNNING;
        spinlock_release(&irq_dispatch_lock);
        wait_queue_remove(&session->irq_waitq, &entry);
        current->state = THREAD_RUNNING;
        continue;
      }
    }
    spinlock_release(&irq_dispatch_lock);
    sched_yield();
    current->state = THREAD_RUNNING;
    wait_queue_remove(&session->irq_waitq, &entry);
  }
}
