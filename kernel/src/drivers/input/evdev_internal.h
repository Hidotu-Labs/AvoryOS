/* Shared by evdev.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_INPUT_EVDEV_INTERNAL_H
#define SRC_DRIVERS_INPUT_EVDEV_INTERNAL_H

#include "drivers/input/evdev.h"
#include "drivers/input/mouse.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include "../../drivers/timer/rtc.h"
#include "../../fb/framebuffer.h"
#include <ascension/fs/ramfs.h>
#include "../../lock/lockdiag.h"
#include <ascension/fs/sysfs.h>
#include <ascension/fs/vfs.h>
#include "../../lib/string.h"
#include "../../lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <ascension/socket/epoll.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct evdev_client {
  vfs_node_t node; // First member: VFS frees the complete per-open allocation.
  uint32_t tail;
  bool dropped;
  struct evdev_client *next;
} evdev_client_t;

// Timestamp helper
extern uint64_t lapic_timer_get_ns(void);

extern evdev_device_t kbd_evdev;
extern evdev_device_t mouse_evdev;
extern evdev_device_t lid_evdev;
extern bool evdev_ready;
extern bool lid_ready;
evdev_client_t *evdev_client(vfs_node_t *node);
vfs_node_t *evdev_open_instance(vfs_node_t *metadata);
uint32_t evdev_vfs_read(struct vfs_node *node, uint32_t offset,
                               uint32_t size, uint8_t *buffer);
int evdev_vfs_poll(struct vfs_node *node, int events);

#endif
