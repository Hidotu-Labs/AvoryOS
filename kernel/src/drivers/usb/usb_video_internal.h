/* Shared by usb_video.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_USB_USB_VIDEO_INTERNAL_H
#define SRC_DRIVERS_USB_USB_VIDEO_INTERNAL_H

#include "usb_video.h"
#include "usb.h"
#include "uvc.h"
#include "v4l2_abi.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include "../../fb/framebuffer.h"
#include "../../lib/string.h"
#include "../../lock/spinlock.h"
#include "../../smp/smp.h"
#include "arch/uaccess.h"
#include <ascension/fs/sysfs.h>
#include <ascension/fs/vfs.h>
#include <ascension/mm/dma_alloc.h>
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <ascension/socket/epoll.h>
#include <ascension/syscalls/sys_io_shared.h>

#define MAX_CAMERAS 4
#define MAX_BUFFERS 32

/* High speed delivers 8000 packets a second, so this is 30 ms of slack for an
 * interrupt that comes late. xHCI rings hold 255. */
#define ISOCH_PACKETS 256U

#define UVC_SET_CUR 0x01
#define UVC_GET_CUR 0x81
#define EIO_ (-5)
#define ENOMEM_ (-12)
#define ENODEV_ (-19)
#define EINVAL_ (-22)

enum buffer_state { BUFFER_USER, BUFFER_QUEUED, BUFFER_ACTIVE, BUFFER_DONE };

struct camera_buffer {
  uint64_t *pages; /* Physical addresses; user mappings hold references */
  enum buffer_state state;
  bool mapped;
  uint32_t bytes;
  uint32_t sequence;
  uint64_t timestamp_ns;
};

/* Buffer numbers in order; protected by cam->lock. */
struct index_queue {
  uint8_t slots[MAX_BUFFERS];
  uint32_t head, count;
};

struct camera;
struct camera_file {
  struct camera *cam;
  vfs_node_t *node;
  struct camera_file *next_closing;
};

struct camera {
  uint32_t refs; /* The table, the device node and every open file */
  struct usb_device *dev;
  spinlock_t lock;
  uint8_t busy;
  int index; /* N in /dev/videoN */
  bool detach_pending;
  bool gone; /* Unplugged */
  vfs_node_t *node;
  wait_queue_t wait;
  char card[32];
  char bus_info[32];
  struct uvc_config config;

  uint8_t format, frame;
  uint32_t interval;

  struct camera_file *owner; /* The file that allocated the buffers */
  uint32_t buffer_count;
  uint32_t buffer_bytes; /* Page aligned */
  uint32_t image_bytes;
  struct camera_buffer buffers[MAX_BUFFERS];
  struct index_queue queued, done;
  int active;
  bool notify;

  bool streaming;
  struct uvc_assembler assembler;

  struct usb_isoch_stream *stream;
  struct usb_isoch_packet *packets;
  uint32_t packet_count, packet_head, packet_tail, inflight, max_inflight;
  dma_buffer_t *chunks[ISOCH_PACKETS];
  uint32_t chunk_count;

  struct usb_bulk_pipe *pipe;
  bool pipe_busy;
  dma_buffer_t *bulk_buffer;
  uint32_t payload_bytes; /* dwMaxPayloadTransferSize */
  uint32_t payload_done;
  bool payload_skip;
  uint8_t payload_info;

  uint64_t packets_ok, packets_empty, packets_bad;
  uint8_t last_bad_code;
  uint8_t alternate;
};

extern struct camera *usb_video_cameras[MAX_CAMERAS];
extern spinlock_t cameras_lock;
extern struct thread *worker_thread;
int camera_request(struct camera *cam, uint8_t request, uint8_t selector,
                          uint8_t unit, uint8_t interface, void *data,
                          uint16_t length);
bool camera_configure(struct camera *cam);
void usb_video_poll(void);
void camera_service_bulk(struct camera *cam);
int camera_start(struct camera *cam);
void camera_stop(struct camera *cam);
void camera_free_buffers(struct camera *cam);
int camera_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg);

static inline void sleep_ms(uint32_t ms) {
  struct thread *self = sched_get_current();
  sched_prepare_sleep(self, lapic_timer_get_ticks() + ms);
  sched_yield();
  self->wakeup_ticks = 0;
}

/* The hold keeps a killed thread alive until it has released the camera. */
static inline void camera_lock(struct camera *cam) {
  sched_hold_enter();
  while (__atomic_test_and_set(&cam->busy, __ATOMIC_ACQUIRE))
    sleep_ms(1);
}

static inline void camera_unlock(struct camera *cam) {
  __atomic_clear(&cam->busy, __ATOMIC_RELEASE);
  sched_hold_exit();
}

static inline void wake_worker(void) {
  struct thread *worker = __atomic_load_n(&worker_thread, __ATOMIC_ACQUIRE);
  if (worker && sched_get_current() != worker)
    sched_wakeup(worker);
}

static inline void queue_push(struct index_queue *q, uint8_t index) {
  q->slots[(q->head + q->count) % MAX_BUFFERS] = index;
  q->count++;
}

static inline int queue_pop(struct index_queue *q) {
  if (!q->count)
    return -1;
  int index = q->slots[q->head];
  q->head = (q->head + 1U) % MAX_BUFFERS;
  q->count--;
  return index;
}

/* ---- control requests ---- */

static inline bool camera_alive(const struct camera *cam) {
  return !__atomic_load_n(&cam->gone, __ATOMIC_ACQUIRE) && cam->dev &&
         cam->dev->connected;
}

#endif
