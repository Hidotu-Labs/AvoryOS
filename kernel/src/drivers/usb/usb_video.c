/* USB cameras (USB Video Class) as V4L2 capture devices.
 *
 * uvc.c parses descriptors and rebuilds frames. This file owns the device: it
 * negotiates a format, keeps the USB transfers going, and serves /dev/videoN.
 *
 * Locks: `busy` is held across everything that talks to the camera or changes
 * the buffers, and may sleep. `cameras_lock`, then `cam->lock`, are spinlocks
 * for the streaming state, which the host controller's interrupt also uses. */

#include "usb_video_internal.h"
#define ISOCH_MAX_INFLIGHT 240U
#define ISOCH_CHUNK_PACKETS 16U
#define ISOCH_MAX_BYTES (2U << 20)
#define BULK_BYTES 65536U
#define BULK_TIMEOUT_MS 500U
#define UVC_VS_PROBE 0x01
#define UVC_VS_COMMIT 0x02
#define ENOSPC_ (-28)

struct camera *usb_video_cameras[MAX_CAMERAS];
spinlock_t cameras_lock = SPINLOCK_INIT;
static uint32_t streaming_count;
struct thread *worker_thread;

int camera_request(struct camera *cam, uint8_t request, uint8_t selector,
                          uint8_t unit, uint8_t interface, void *data,
                          uint16_t length) {
  if (!camera_alive(cam))
    return -1;
  struct usb_control_request req = {
      .request_type = (request & 0x80U) ? 0xA1 : 0x21, /* class, interface */
      .request = request,
      .value = (uint16_t)(selector << 8),
      .index = (uint16_t)((unit << 8) | interface),
      .length = length,
  };
  return usb_control_transfer(cam->dev, &req, data, length);
}

static int camera_set_interface(struct camera *cam, uint8_t alternate) {
  if (!camera_alive(cam))
    return -1;
  struct usb_control_request req = {
      .request_type = 0x01,
      .request = 0x0B, /* SET_INTERFACE */
      .value = alternate,
      .index = cam->config.stream_interface,
  };
  return usb_control_transfer(cam->dev, &req, NULL, 0);
}

bool camera_configure(struct camera *cam) {
  struct usb_device *dev = cam->dev;
  if (dev->configured)
    return dev->configuration_value == cam->config.configuration;
  struct usb_control_request req = {
      .request_type = 0x00,
      .request = USB_REQ_SET_CONFIGURATION,
      .value = cam->config.configuration,
  };
  if (usb_control_transfer(dev, &req, NULL, 0) < 0)
    return false;
  dev->configured = true;
  dev->configuration_value = cam->config.configuration;
  return true;
}

static void put32(uint8_t *p, uint32_t v) {
  for (int i = 0; i < 4; i++)
    p[i] = (uint8_t)(v >> (8 * i));
}

static uint32_t get32(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
         (uint32_t)p[3] << 24;
}

/* Agree on the format with the camera and commit to it. */
static int camera_negotiate(struct camera *cam) {
  const struct uvc_format *format = &cam->config.formats[cam->format];
  const struct uvc_frame *frame = &format->frames[cam->frame];
  uint16_t size = cam->config.uvc_version >= 0x0150   ? 48
                  : cam->config.uvc_version >= 0x0110 ? 34
                                                      : 26;
  uint8_t interface = cam->config.stream_interface;
  uint8_t probe[48], reply[48];
  memset(probe, 0, sizeof(probe));
  probe[0] = 1; /* bmHint: keep dwFrameInterval */
  probe[2] = format->index;
  probe[3] = frame->index;
  put32(probe + 4, cam->interval);

  for (int round = 0; round < 2; round++) {
    if (camera_request(cam, UVC_SET_CUR, UVC_VS_PROBE, 0, interface, probe,
                       size) < 0)
      return EIO_;
    memset(reply, 0, sizeof(reply));
    int got = camera_request(cam, UVC_GET_CUR, UVC_VS_PROBE, 0, interface,
                             reply, size);
    if (got < 26)
      return EIO_;
    /* The camera may change what it cannot do, but not to another picture. */
    if (reply[2] != format->index || reply[3] != frame->index)
      return EINVAL_;
    memcpy(probe, reply, sizeof(probe));
  }
  if (camera_request(cam, UVC_SET_CUR, UVC_VS_COMMIT, 0, interface, probe,
                     size) < 0)
    return EIO_;
  if (get32(probe + 4))
    cam->interval = get32(probe + 4);
  uint32_t payload = get32(probe + 22);
  /* Some cameras sign-extend a 16-bit value. */
  if ((payload & 0xFFFF0000U) == 0xFFFF0000U)
    payload &= 0xFFFFU;
  cam->payload_bytes = payload;
  return 0;
}

/* ---- streaming ---- */

static uint32_t frame_begin(void *ctx) {
  struct camera *cam = ctx;
  if (cam->active < 0) {
    cam->active = queue_pop(&cam->queued);
    if (cam->active < 0)
      return 0;
    cam->buffers[cam->active].state = BUFFER_ACTIVE;
  }
  cam->buffers[cam->active].timestamp_ns = lapic_timer_get_ns();
  return cam->image_bytes;
}

static void frame_append(void *ctx, uint32_t offset, const uint8_t *data,
                         uint32_t length) {
  struct camera *cam = ctx;
  const uint64_t *pages = cam->buffers[cam->active].pages;
  while (length) {
    uint32_t within = offset & (PAGE_SIZE - 1U);
    uint32_t n = PAGE_SIZE - within < length ? PAGE_SIZE - within : length;
    memcpy((uint8_t *)(pages[offset / PAGE_SIZE] + pmm_get_hhdm_offset()) +
               within,
           data, n);
    data += n;
    offset += n;
    length -= n;
  }
}

static void frame_end(void *ctx, uint32_t bytes, uint32_t sequence, bool good) {
  struct camera *cam = ctx;
  if (!good)
    return; /* `active` stays for the next frame */
  struct camera_buffer *buffer = &cam->buffers[cam->active];
  buffer->state = BUFFER_DONE;
  buffer->bytes = bytes;
  buffer->sequence = sequence;
  queue_push(&cam->done, (uint8_t)cam->active);
  cam->active = -1;
  cam->notify = true;
}

static const struct uvc_assembler_ops frame_ops = {
    .begin = frame_begin,
    .append = frame_append,
    .end = frame_end,
};

/* Tell the reader. Caller holds cam->lock, which keeps `owner` open. */
static void camera_notify_locked(struct camera *cam) {
  if (!cam->notify)
    return;
  cam->notify = false;
  wait_queue_wake_all(&cam->wait);
  if (cam->owner && cam->owner->node)
    epoll_notify_event(cam->owner->node, POLLIN | POLLRDNORM);
}

/* Caller holds cam->lock. */
static void camera_service_isoch(struct camera *cam) {
  usb_isoch_poll(cam->stream);
  bool was_queued = cam->inflight != 0;
  while (cam->inflight) {
    struct usb_isoch_packet *packet = &cam->packets[cam->packet_tail];
    if (!usb_isoch_completed(packet))
      break;
    cam->packet_tail = (cam->packet_tail + 1U) % cam->packet_count;
    cam->inflight--;
    if (packet->completion_code != 1 && packet->completion_code != 13) {
      cam->packets_bad++;
      cam->last_bad_code = packet->completion_code;
      uvc_assembler_lost(&cam->assembler);
    } else if (!packet->actual_length) {
      cam->packets_empty++;
    } else {
      cam->packets_ok++;
      uvc_assembler_payload(&cam->assembler, packet->buffer,
                            packet->actual_length);
    }
  }
  /* With nothing queued, packets go by without any error to show for it. */
  if (was_queued && !cam->inflight)
    uvc_assembler_lost(&cam->assembler);
  while (cam->inflight < cam->max_inflight &&
         usb_isoch_submit(cam->stream, &cam->packets[cam->packet_head]) == 0) {
    cam->packet_head = (cam->packet_head + 1U) % cam->packet_count;
    cam->inflight++;
  }
  camera_notify_locked(cam);
}

/* Runs from host controller interrupts and from the worker. */
void usb_video_poll(void) {
  if (!__atomic_load_n(&streaming_count, __ATOMIC_ACQUIRE))
    return;
  spinlock_acquire(&cameras_lock);
  for (uint32_t i = 0; i < MAX_CAMERAS; i++) {
    struct camera *cam = usb_video_cameras[i];
    if (!cam)
      continue;
    spinlock_acquire(&cam->lock);
    if (cam->streaming && cam->stream)
      camera_service_isoch(cam);
    spinlock_release(&cam->lock);
  }
  spinlock_release(&cameras_lock);
}

/* One bulk transfer's worth of a payload. Caller holds cam->lock. */
static void camera_bulk_data(struct camera *cam, const uint8_t *data,
                             uint32_t length, bool last) {
  if (!cam->payload_done) {
    uint32_t header = uvc_assembler_begin(&cam->assembler, data, length,
                                          &cam->payload_info);
    cam->payload_skip = header == 0;
    if (header)
      uvc_assembler_data(&cam->assembler, data + header, length - header);
  } else if (!cam->payload_skip) {
    uvc_assembler_data(&cam->assembler, data, length);
  }
  cam->payload_done += length;
  if (last || cam->payload_done >= cam->payload_bytes) {
    if (!cam->payload_skip)
      uvc_assembler_finish(&cam->assembler, cam->payload_info);
    cam->payload_done = 0;
    cam->payload_skip = false;
  }
  camera_notify_locked(cam);
}

/* Worker only: read from a bulk camera for a while. */
void camera_service_bulk(struct camera *cam) {
  for (int round = 0; round < 32; round++) {
    spinlock_acquire(&cam->lock);
    bool run = cam->streaming && cam->pipe;
    cam->pipe_busy = run;
    uint32_t left = cam->payload_bytes - cam->payload_done;
    spinlock_release(&cam->lock);
    if (!run)
      return;
    uint32_t packet = cam->config.alts[0].max_packet;
    uint32_t want = left < BULK_BYTES ? left : BULK_BYTES;
    want = (want + packet - 1U) / packet * packet;
    if (want > BULK_BYTES)
      want = BULK_BYTES;
    uint32_t actual = 0;
    int result =
        usb_bulk_transfer(cam->pipe, cam->bulk_buffer->virt,
                          cam->bulk_buffer->phys, want, &actual,
                          BULK_TIMEOUT_MS);
    if (result == USB_BULK_STALL)
      (void)usb_clear_halt(cam->pipe);
    spinlock_acquire(&cam->lock);
    cam->pipe_busy = false;
    if (result != USB_BULK_OK) {
      cam->packets_bad++;
      cam->last_bad_code = (uint8_t)-result;
      cam->payload_done = 0;
      cam->payload_skip = false;
      uvc_assembler_lost(&cam->assembler);
    } else if (cam->streaming) {
      /* An empty transfer can also be the end of a payload. */
      if (actual || cam->payload_done) {
        cam->packets_ok++;
        camera_bulk_data(cam, cam->bulk_buffer->virt, actual, actual < want);
      } else {
        cam->packets_empty++;
      }
    }
    spinlock_release(&cam->lock);
    if (result != USB_BULK_OK)
      return;
  }
}

static void camera_free_transfers(struct camera *cam) {
  for (uint32_t i = 0; i < cam->chunk_count; i++)
    dma_free(cam->chunks[i]);
  cam->chunk_count = 0;
  if (cam->packets)
    kfree(cam->packets);
  cam->packets = NULL;
  if (cam->bulk_buffer)
    dma_free(cam->bulk_buffer);
  cam->bulk_buffer = NULL;
}

/* A packet's buffer must not cross 64 KiB (xHCI), and the eight packets of a
 * frame may touch at most seven pages (EHCI). Chunks that are whole pages,
 * filled with packets of equal size, satisfy both. */
static bool camera_alloc_packets(struct camera *cam, uint32_t bytes) {
  uint32_t stride = (bytes + 255U) & ~255U;
  uint32_t per_chunk = 65536U / stride;
  if (per_chunk > ISOCH_CHUNK_PACKETS)
    per_chunk = ISOCH_CHUNK_PACKETS;
  uint32_t chunk_bytes = per_chunk * stride;
  uint32_t chunks = ISOCH_PACKETS / per_chunk;
  if (chunks > ISOCH_MAX_BYTES / chunk_bytes)
    chunks = ISOCH_MAX_BYTES / chunk_bytes;

  cam->packets = kmalloc(chunks * per_chunk * sizeof(*cam->packets));
  if (!cam->packets)
    return false;
  memset(cam->packets, 0, chunks * per_chunk * sizeof(*cam->packets));
  cam->packet_count = 0;
  for (uint32_t c = 0; c < chunks; c++) {
    dma_buffer_t *chunk = dma_alloc(chunk_bytes, DMA_FLAG_32BIT);
    if (!chunk)
      break;
    if ((chunk->phys & 0xFFFFU) + chunk_bytes > 0x10000U) {
      dma_free(chunk);
      break;
    }
    cam->chunks[cam->chunk_count++] = chunk;
    for (uint32_t i = 0; i < per_chunk; i++) {
      struct usb_isoch_packet *packet = &cam->packets[cam->packet_count++];
      packet->buffer = (uint8_t *)chunk->virt + i * stride;
      packet->buffer_phys = chunk->phys + i * stride;
      packet->length = (uint16_t)bytes;
    }
  }
  /* A stream can live with less slack, but not with almost none. */
  if (cam->packet_count < 32)
    return false;
  cam->max_inflight = cam->packet_count < ISOCH_MAX_INFLIGHT
                          ? cam->packet_count
                          : ISOCH_MAX_INFLIGHT;
  cam->packet_head = cam->packet_tail = cam->inflight = 0;
  return true;
}

static int camera_start_isoch(struct camera *cam) {
  const struct uvc_alt *alt = uvc_choose_alt(&cam->config, cam->payload_bytes);
  if (!camera_alloc_packets(cam, alt->interval_bytes)) {
    camera_free_transfers(cam);
    return ENOMEM_;
  }
  if (camera_set_interface(cam, alt->number) < 0) {
    camera_free_transfers(cam);
    return EIO_;
  }
  struct usb_isoch_endpoint endpoint = {
      .address = alt->endpoint,
      .interval = alt->interval,
      .transactions = alt->transactions,
      .max_burst = alt->max_burst,
      .max_packet = alt->max_packet,
      .interval_bytes = alt->interval_bytes,
  };
  cam->alternate = alt->number;
  cam->stream = usb_isoch_open_in(cam->dev, &endpoint);
  if (!cam->stream) {
    kprintf("[USB-VIDEO] video%d: no USB bandwidth or no support for %u bytes "
            "per interval on %s\n",
            cam->index, alt->interval_bytes, cam->dev->hcd->name);
    (void)camera_set_interface(cam, 0);
    camera_free_transfers(cam);
    return ENOSPC_;
  }
  return 0;
}

static int camera_start_bulk(struct camera *cam) {
  const struct uvc_alt *alt = &cam->config.alts[0];
  if (!cam->payload_bytes)
    cam->payload_bytes = BULK_BYTES;
  cam->bulk_buffer = dma_alloc(BULK_BYTES, DMA_FLAG_32BIT);
  if (!cam->bulk_buffer)
    return ENOMEM_;
  cam->pipe = usb_bulk_open(cam->dev, alt->endpoint, alt->max_packet,
                            alt->max_burst);
  if (!cam->pipe) {
    camera_free_transfers(cam);
    return ENOSPC_;
  }
  cam->payload_done = 0;
  cam->payload_skip = false;
  return 0;
}

/* Caller holds `busy`. */
int camera_start(struct camera *cam) {
  if (!camera_alive(cam))
    return ENODEV_;
  if (cam->stream || cam->pipe)
    return EIO_; /* The last stop could not take the endpoint back */
  if (!camera_configure(cam))
    return EIO_;
  int result = camera_negotiate(cam);
  if (result)
    return result;
  const struct uvc_format *format = &cam->config.formats[cam->format];
  uvc_assembler_init(&cam->assembler, &frame_ops, cam,
                     format->compressed ? 0 : cam->image_bytes);
  if (!cam->config.bulk) /* It starts sending before anyone listens */
    uvc_assembler_lost(&cam->assembler);
  cam->packets_ok = cam->packets_empty = cam->packets_bad = 0;
  cam->last_bad_code = 0;
  result = cam->config.bulk ? camera_start_bulk(cam) : camera_start_isoch(cam);
  if (result)
    return result;
  spinlock_acquire(&cam->lock);
  cam->streaming = true;
  spinlock_release(&cam->lock);
  __atomic_add_fetch(&streaming_count, 1, __ATOMIC_ACQ_REL);
  usb_video_poll();
  wake_worker();
  return 0;
}

/* Stop the stream and hand every buffer back. Caller holds `busy`. */
void camera_stop(struct camera *cam) {
  spinlock_acquire(&cam->lock);
  bool was_streaming = cam->streaming;
  cam->streaming = false;
  spinlock_release(&cam->lock);

  if (was_streaming) {
    __atomic_sub_fetch(&streaming_count, 1, __ATOMIC_ACQ_REL);
    bool released = true;
    if (cam->stream) {
      released = false;
      for (int i = 0; i < 400 && !released; i++) {
        released = usb_isoch_cancel(cam->stream);
        if (!released)
          sleep_ms(5);
      }
      if (released)
        cam->stream = NULL;
    }
    if (cam->pipe) {
      while (__atomic_load_n(&cam->pipe_busy, __ATOMIC_ACQUIRE))
        sleep_ms(1);
      usb_bulk_close(cam->pipe);
      cam->pipe = NULL;
    }
    if (released)
      camera_free_transfers(cam);
    else /* The controller may still write there: never reuse the memory. */
      kprintf("[USB-VIDEO] video%d: endpoint did not stop, keeping its "
              "memory\n", cam->index);
    /* For a bulk camera this is the only stop signal there is. */
    (void)camera_set_interface(cam, 0);
  }

  spinlock_acquire(&cam->lock);
  for (uint32_t i = 0; i < cam->buffer_count; i++)
    cam->buffers[i].state = BUFFER_USER;
  memset(&cam->queued, 0, sizeof(cam->queued));
  memset(&cam->done, 0, sizeof(cam->done));
  cam->active = -1;
  wait_queue_wake_all(&cam->wait);
  spinlock_release(&cam->lock);
}
