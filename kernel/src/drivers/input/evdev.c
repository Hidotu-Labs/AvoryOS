// evdev.c — Linux-compatible evdev input subsystem for X11
//
// Provides /dev/input/event0 (keyboard), /dev/input/event1 (mouse) and, on
// machines with an ACPI lid, /dev/input/event2 (lid switch) device nodes that speak the standard Linux evdev protocol. This allows unmodified
// Xorg/kdrive to discover and read input devices.
//
// Events are pushed from the PS/2 keyboard and mouse IRQ handlers into
// per-device ring buffers, then delivered to userspace via read() as
// struct input_event packets (24 bytes each on x86_64).
//
// The ioctl() interface implements the EVIOC* commands that Xorg's evdev
// driver uses during device probing (EVIOCGVERSION, EVIOCGID, EVIOCGNAME,
// EVIOCGBIT, EVIOCGABS).

#include "evdev_internal.h"

// The global evdev devices
evdev_device_t kbd_evdev;
evdev_device_t mouse_evdev;
evdev_device_t lid_evdev;
bool evdev_ready;
bool lid_ready;

static void evdev_client_close(vfs_node_t *node) {
  evdev_device_t *dev = node->device;
  evdev_client_t *client = (evdev_client_t *)node;
  uint64_t flags;
  spinlock_acquire_save(&dev->lock, &flags);
  evdev_client_t **link = &dev->clients;
  while (*link && *link != client)
    link = &(*link)->next;
  if (*link)
    *link = client->next;
  spinlock_release_restore(&dev->lock, flags);
}

evdev_client_t *evdev_client(vfs_node_t *node) {
  return node->close == evdev_client_close ? (evdev_client_t *)node : NULL;
}

vfs_node_t *evdev_open_instance(vfs_node_t *metadata) {
  evdev_device_t *dev = metadata->device;
  evdev_client_t *client = kmalloc(sizeof(*client));
  if (!client)
    return NULL;
  memset(client, 0, sizeof(*client));
  vfs_node_init(&client->node);
  vfs_node_t *node = &client->node;
  strcpy(node->name, metadata->name);
  node->flags = FS_CHARDEV | FS_POLL_NOTIFIES;
  node->mask = metadata->mask;
  node->uid = metadata->uid;
  node->gid = metadata->gid;
  node->inode = metadata->inode;
  node->device = dev;
  node->read = metadata->read;
  node->write = metadata->write;
  node->poll = metadata->poll;
  node->ioctl = metadata->ioctl;
  node->close = evdev_client_close;
  node->wait_queue = &dev->wait;
  node->refcount = 0; // sys_openat acquires the descriptor's first reference.
  uint64_t flags;
  spinlock_acquire_save(&dev->lock, &flags);
  client->tail = dev->head; // An open starts with new events, not stale input.
  client->next = dev->clients;
  dev->clients = client;
  spinlock_release_restore(&dev->lock, flags);
  return node;
}

evdev_device_t *evdev_get_keyboard(void) {
  return evdev_ready ? &kbd_evdev : NULL;
}
evdev_device_t *evdev_get_mouse(void) {
  return evdev_ready ? &mouse_evdev : NULL;
}
evdev_device_t *evdev_get_lid(void) {
  return __atomic_load_n(&lid_ready, __ATOMIC_ACQUIRE) ? &lid_evdev : NULL;
}

/* CLOCK_MONOTONIC, the clock libinput selects with EVIOCSCLOCKID and compares
 * against clock_gettime() for pointer acceleration and its timers. The old
 * 100 Hz PIT count had 10 ms steps (many motion events shared a timestamp, so
 * libinput saw zero time between them) and a different base from every other
 * monotonic timestamp. */
static void evdev_timestamp(uint64_t *sec, uint64_t *usec) {
  uint64_t ns = lapic_timer_get_ns();
  *sec = ns / 1000000000ULL;
  *usec = (ns % 1000000000ULL) / 1000ULL;
}

/* Input delivery counters for the frame-stall watcher (/proc/drmstalls):
 * whether input kept arriving while the compositor slept through a hitch. */
uint64_t evdev_input_events;
uint64_t evdev_last_input_ns;

// Push an event into the ring buffer
void evdev_push_event(evdev_device_t *dev, uint16_t type, uint16_t code,
                      int32_t value) {
  if (type != EV_SYN) {
    __atomic_add_fetch(&evdev_input_events, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&evdev_last_input_ns, lapic_timer_get_ns(), __ATOMIC_RELAXED);
  }
  uint64_t flags;
  spinlock_acquire_save(&dev->lock, &flags);
  uint32_t next = (dev->head + 1) % EVDEV_RING_SIZE;
  if (next == dev->tail) {
    // Ring full — drop oldest event
    dev->tail = (dev->tail + 1) % EVDEV_RING_SIZE;
  }

  struct input_event *ev = &dev->ring[dev->head];
  evdev_timestamp(&ev->time_sec, &ev->time_usec);
  ev->type = type;
  ev->code = code;
  ev->value = value;
  if (type == EV_ABS && code <= ABS_Y)
    dev->abs_value[code] = value;
  dev->head = next;
  for (evdev_client_t *client = dev->clients; client; client = client->next) {
    if (next == client->tail) {
      client->tail = (client->tail + 1) % EVDEV_RING_SIZE;
      client->dropped = true;
    }
    /* The device lock pins the client against final close. epoll only
     * queues readiness here; it polls the fd after releasing its locks. */
    epoll_notify_event(&client->node, POLLIN);
  }
  spinlock_release_restore(&dev->lock, flags);

  // Wake any threads blocked on read() or poll()
  wait_queue_wake_all(&dev->wait);

  // Notify epoll
  if (dev->vfs_node) {
    epoll_notify_event(dev->vfs_node, POLLIN);
  }
}

bool evdev_report_key(evdev_device_t *dev, uint16_t code, bool pressed) {
  if (!dev || code > KEY_MAX_EV)
    return false;

  uint64_t flags;
  spinlock_acquire_save(&dev->lock, &flags);
  uint8_t mask = (uint8_t)(1u << (code & 7));
  uint8_t *slot = &dev->key_state[code >> 3];
  bool was_pressed = (*slot & mask) != 0;

  if (!pressed && !was_pressed) {
    spinlock_release_restore(&dev->lock, flags);
    return false;
  }
  if (pressed)
    *slot |= mask;
  else
    *slot &= (uint8_t)~mask;
  spinlock_release_restore(&dev->lock, flags);

  evdev_push_event(dev, EV_KEY, code,
                   pressed ? (was_pressed ? 2 : 1) : 0);

  /* Sysrq-style hang report on demand (Right-Ctrl three times).  Called after the device
   * lock is dropped so a dump never runs holding it, and from the same path
   * both PS/2 and USB keyboards arrive through. */
  lockdiag_keyboard_event(code, pressed);
  return true;
}

bool evdev_report_switch(evdev_device_t *dev, uint16_t code, bool on) {
  if (!dev || code >= 8)
    return false;
  uint64_t flags;
  uint8_t mask = (uint8_t)(1u << code);
  spinlock_acquire_save(&dev->lock, &flags);
  bool changed = ((dev->sw_state & mask) != 0) != on;
  if (changed)
    dev->sw_state ^= mask;
  spinlock_release_restore(&dev->lock, flags);
  if (changed)
    evdev_push_event(dev, EV_SW, code, on);
  return changed;
}

void evdev_sync(evdev_device_t *dev) {
  if (dev)
    evdev_push_event(dev, EV_SYN, SYN_REPORT, 0);
}

void evdev_tap_key(evdev_device_t *dev, uint16_t code) {
  evdev_report_key(dev, code, true);
  evdev_sync(dev);
  evdev_report_key(dev, code, false);
  evdev_sync(dev);
}

// VFS read callback
// Returns one or more struct input_event records.
// If the ring is empty, blocks until events arrive.
uint32_t evdev_vfs_read(struct vfs_node *node, uint32_t offset,
                               uint32_t size, uint8_t *buffer) {
  (void)offset;
  evdev_device_t *dev = (evdev_device_t *)node->device;
  evdev_client_t *client = evdev_client(node);
  struct thread *t = sched_get_current();
  if (!dev || !t)
    return 0;

  if (size < sizeof(struct input_event))
    return 0;

  // Heap-allocate wait queue entry to persist across context switches
  wait_queue_entry_t *entry = kmalloc(sizeof(wait_queue_entry_t));
  if (!entry)
    return 0;
  entry->thread = t;
  entry->next = NULL;

  while (1) {
    spinlock_acquire(&dev->lock);
    volatile uint32_t *tail = client ? &client->tail : &dev->tail;
    if (dev->head != *tail || (client && client->dropped)) {
      // Data available
      uint32_t copied = 0;
      uint32_t max_events = size / sizeof(struct input_event);
      if (client && client->dropped) {
        struct input_event dropped = {0};
        evdev_timestamp(&dropped.time_sec, &dropped.time_usec);
        dropped.type = EV_SYN;
        dropped.code = SYN_DROPPED;
        memcpy(buffer, &dropped, sizeof(dropped));
        copied++;
        client->dropped = false;
      }
      while (copied < max_events && *tail != dev->head) {
        memcpy(buffer + copied * sizeof(struct input_event),
               &dev->ring[*tail], sizeof(struct input_event));
        *tail = (*tail + 1) % EVDEV_RING_SIZE;
        copied++;
      }
      spinlock_release(&dev->lock);
      kfree(entry);
      return copied * sizeof(struct input_event);
    }

    // No data available
    if (node->flags & FS_NONBLOCK) {
      spinlock_release(&dev->lock);
      kfree(entry);
      return (uint32_t)-11; // -EAGAIN
    }

    // No data, must block.
    t->state = THREAD_BLOCKED;
    wait_queue_add(&dev->wait, entry);

    // Check one last time while state is BLOCKED and we still hold the lock.
    // If an event comes now, it's either already here (seen by this check)
    // or it's waiting for the lock and will see us as BLOCKED.
    if (dev->head != *tail || (client && client->dropped)) {
      t->state = THREAD_RUNNING;
      spinlock_release(&dev->lock);
    } else {
      spinlock_release(&dev->lock);
      sched_yield();
    }

    // After waking up, remove from queue and try again
    wait_queue_remove(&dev->wait, entry);
    t->state = THREAD_RUNNING;
  }
}

// VFS poll callback
int evdev_vfs_poll(struct vfs_node *node, int events) {
  evdev_device_t *dev = (evdev_device_t *)node->device;
  evdev_client_t *client = evdev_client(node);
  if (!dev)
    return 0;

  spinlock_acquire(&dev->lock);
  int revents = 0;
  uint32_t tail = client ? client->tail : dev->tail;
  if ((events & (POLLIN | POLLRDNORM)) &&
      (dev->head != tail || (client && client->dropped)))
    revents |= (POLLIN | POLLRDNORM);
  spinlock_release(&dev->lock);
  return revents;
}
