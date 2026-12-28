/* Shared by pty.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_PTY_INTERNAL_H
#define SRC_DRIVERS_PTY_INTERNAL_H

#include "pty.h"
#include "../apic/lapic_timer.h"
#include "../console/klog.h"
#include "../fb/framebuffer.h"
#include <ascension/fs/vfs.h>
#include "../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/jobctl.h>
#include <ascension/sched/pid_namespace.h>
#include <ascension/sched/wait.h>
#include <ascension/socket/epoll.h>
#include <ascension/syscalls/syscall.h>
#include "arch/uaccess.h"

// Ring buffer helpers

/* A slave write of '\n' becomes "\r\n", so one free byte is not enough to
 * promise that a write makes progress. */
#define PTY_SLAVE_WRITE_ROOM 2

uint32_t ring_write(uint8_t *buffer, uint32_t *head, uint32_t tail,
                           const uint8_t *data, uint32_t len);
uint32_t ring_read(uint8_t *buffer, uint32_t head, uint32_t *tail,
                          uint8_t *data, uint32_t len);
void pty_init(void);
void pty_destroy_locked(pty_pair_t *pty);
uint32_t ptmx_read(struct vfs_node *node, uint32_t offset, uint32_t size,
                   uint8_t *buffer);
uint32_t ptmx_write(struct vfs_node *node, uint32_t offset, uint32_t size,
                    uint8_t *buffer);
uint32_t pty_bytes_pending(pty_pair_t *pty, bool to_master);
int pty_get_termios(pty_pair_t *pty, uint32_t request, uint64_t arg);
int pty_set_termios(pty_pair_t *pty, uint32_t request, uint64_t arg);
int ptmx_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg);
int ptmx_poll(struct vfs_node *node, int events);
uint32_t pty_slave_write(struct vfs_node *node, uint32_t offset, uint32_t size,
                         uint8_t *buffer);

static inline bool pty_ensure_s2m_buffer(pty_pair_t *pty) {
  if (pty->slave_to_master)
    return true;
  pty->slave_to_master = kmalloc_fallback(PTY_BUFFER_SIZE);
  if (!pty->slave_to_master)
    return false;
  pty->s2m_head = 0;
  pty->s2m_tail = 0;
  return true;
}

/* Announce a change of readiness to epoll. The caller holds pty->lock, which
 * keeps the nodes alive: their close callbacks take it before they go away. */
static inline void pty_notify_master_locked(pty_pair_t *pty, uint32_t events) {
  if (pty->master_node)
    epoll_notify_event(pty->master_node, events);
}

static inline void pty_notify_slaves_locked(pty_pair_t *pty, uint32_t events) {
  for (struct pty_slave_watch *w = pty->slaves; w; w = w->next)
    epoll_notify_event(w->node, events);
}

static inline uint32_t ring_used(uint32_t head, uint32_t tail) {
  return (head >= tail) ? (head - tail) : (PTY_BUFFER_SIZE - tail + head);
}

static inline uint32_t ring_free(uint32_t head, uint32_t tail) {
  return PTY_BUFFER_SIZE - ring_used(head, tail) - 1;
}

static inline bool ring_empty(uint32_t head, uint32_t tail) {
  return head == tail;
}

// Write to ring buffer, returns bytes written
static inline bool ring_full(uint32_t head, uint32_t tail) {
  return ((head + 1) % PTY_BUFFER_SIZE) == tail;
}

#endif
