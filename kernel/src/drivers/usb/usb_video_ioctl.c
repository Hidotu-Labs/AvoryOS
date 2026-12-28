#include "usb_video_internal.h"
#define MAX_BUFFER_BYTES (256ULL << 20)
#define UVC_GET_MIN 0x82
#define UVC_GET_MAX 0x83
#define UVC_GET_RES 0x84
#define UVC_GET_DEF 0x87

#define EINTR_RESTART (-512)
#define EAGAIN_ (-11)
#define EFAULT_ (-14)
#define EBUSY_ (-16)
#define ENOTTY_ (-25)
#define ERANGE_ (-34)

/* ---- buffers ---- */

static void buffer_free(struct camera_buffer *buffer, uint32_t pages) {
  if (!buffer->pages)
    return;
  for (uint32_t i = 0; i < pages; i++)
    if (buffer->pages[i])
      pmm_decref((void *)buffer->pages[i]);
  kfree(buffer->pages);
  buffer->pages = NULL;
}

static bool buffer_alloc(struct camera_buffer *buffer, uint32_t pages) {
  memset(buffer, 0, sizeof(*buffer));
  buffer->pages = kmalloc(pages * sizeof(uint64_t));
  if (!buffer->pages)
    return false;
  memset(buffer->pages, 0, pages * sizeof(uint64_t));
  for (uint32_t i = 0; i < pages; i++) {
    void *page = pmm_alloc_page();
    if (!page) {
      buffer_free(buffer, pages);
      return false;
    }
    buffer->pages[i] = (uint64_t)page;
    memset((void *)((uint64_t)page + pmm_get_hhdm_offset()), 0, PAGE_SIZE);
  }
  return true;
}

/* Caller holds `busy`, and the stream is stopped. */
void camera_free_buffers(struct camera *cam) {
  for (uint32_t i = 0; i < cam->buffer_count; i++)
    buffer_free(&cam->buffers[i], cam->buffer_bytes / PAGE_SIZE);
  spinlock_acquire(&cam->lock);
  cam->buffer_count = 0;
  cam->owner = NULL;
  spinlock_release(&cam->lock);
}

static uint32_t current_image_bytes(const struct camera *cam) {
  const struct uvc_format *format = &cam->config.formats[cam->format];
  return uvc_image_size(format, &format->frames[cam->frame]);
}

/* Add up to `count` buffers; the number added, or an error for none. */
static int camera_add_buffers(struct camera *cam, struct camera_file *file,
                              uint32_t count) {
  if (!cam->buffer_count) {
    cam->image_bytes = current_image_bytes(cam);
    cam->buffer_bytes = (cam->image_bytes + PAGE_SIZE - 1U) & ~(PAGE_SIZE - 1U);
  }
  uint32_t added = 0;
  while (added < count && cam->buffer_count < MAX_BUFFERS &&
         (uint64_t)(cam->buffer_count + 1U) * cam->buffer_bytes <=
             MAX_BUFFER_BYTES) {
    if (!buffer_alloc(&cam->buffers[cam->buffer_count],
                      cam->buffer_bytes / PAGE_SIZE))
      break;
    spinlock_acquire(&cam->lock);
    cam->buffer_count++;
    cam->owner = file;
    spinlock_release(&cam->lock);
    added++;
  }
  return added ? (int)added : ENOMEM_;
}

static void describe_buffer(struct camera *cam, uint32_t index,
                            struct vl_buffer *b) {
  const struct camera_buffer *buffer = &cam->buffers[index];
  uint32_t flags =
      VL_BUF_FLAG_TIMESTAMP_MONOTONIC | VL_BUF_FLAG_TSTAMP_SRC_SOE;
  if (buffer->mapped)
    flags |= VL_BUF_FLAG_MAPPED;
  if (buffer->state == BUFFER_QUEUED || buffer->state == BUFFER_ACTIVE)
    flags |= VL_BUF_FLAG_QUEUED;
  else if (buffer->state == BUFFER_DONE)
    flags |= VL_BUF_FLAG_DONE;
  memset(b, 0, sizeof(*b));
  b->index = index;
  b->type = VL_BUF_TYPE_CAPTURE;
  b->memory = VL_MEMORY_MMAP;
  b->flags = flags;
  b->field = VL_FIELD_NONE;
  b->bytesused = buffer->bytes;
  b->sequence = buffer->sequence;
  b->tv_sec = (int64_t)(buffer->timestamp_ns / 1000000000ULL);
  b->tv_usec = (int64_t)(buffer->timestamp_ns % 1000000000ULL / 1000ULL);
  b->offset = (uint64_t)index * cam->buffer_bytes;
  b->length = cam->image_bytes;
}

/* ---- picture controls ---- */

struct camera_control {
  uint32_t id;
  const char *name;
  uint8_t selector;
  uint8_t bit; /* In the processing unit's bmControls */
  uint8_t size;
  bool is_signed;
  uint8_t type;
};

/* Ordered by id, as QUERYCTRL enumerates them. */
static const struct camera_control camera_controls[] = {
    {0x980900, "Brightness", 0x02, 0, 2, true, VL_CTRL_TYPE_INTEGER},
    {0x980901, "Contrast", 0x03, 1, 2, false, VL_CTRL_TYPE_INTEGER},
    {0x980902, "Saturation", 0x07, 3, 2, false, VL_CTRL_TYPE_INTEGER},
    {0x980903, "Hue", 0x06, 2, 2, true, VL_CTRL_TYPE_INTEGER},
    {0x98090c, "White Balance, Automatic", 0x0B, 12, 1, false,
     VL_CTRL_TYPE_BOOLEAN},
    {0x980910, "Gamma", 0x09, 5, 2, false, VL_CTRL_TYPE_INTEGER},
    {0x980913, "Gain", 0x04, 9, 2, false, VL_CTRL_TYPE_INTEGER},
    {0x980918, "Power Line Frequency", 0x05, 10, 1, false, VL_CTRL_TYPE_MENU},
    {0x98091a, "White Balance Temperature", 0x0A, 6, 2, false,
     VL_CTRL_TYPE_INTEGER},
    {0x98091b, "Sharpness", 0x08, 4, 2, false, VL_CTRL_TYPE_INTEGER},
    {0x98091c, "Backlight Compensation", 0x01, 8, 2, false,
     VL_CTRL_TYPE_INTEGER},
};
#define CONTROL_COUNT (sizeof(camera_controls) / sizeof(camera_controls[0]))
static const char *const power_line_names[] = {"Disabled", "50 Hz", "60 Hz"};

static bool control_present(const struct camera *cam,
                            const struct camera_control *control) {
  return cam->config.processing_unit &&
         (cam->config.processing_controls & (1U << control->bit));
}

static const struct camera_control *control_find(const struct camera *cam,
                                                 uint32_t id) {
  for (uint32_t i = 0; i < CONTROL_COUNT; i++)
    if (camera_controls[i].id == id &&
        control_present(cam, &camera_controls[i]))
      return &camera_controls[i];
  return NULL;
}

static bool control_get(struct camera *cam, const struct camera_control *control,
                        uint8_t request, int32_t *value) {
  uint8_t data[2] = {0, 0};
  if (camera_request(cam, request, control->selector,
                     cam->config.processing_unit, cam->config.control_interface,
                     data, control->size) < control->size)
    return false;
  uint16_t raw = (uint16_t)(data[0] | (uint16_t)data[1] << 8);
  *value = control->is_signed ? (int16_t)raw : raw;
  return true;
}

static void control_range(struct camera *cam,
                          const struct camera_control *control,
                          struct vl_queryctrl *q) {
  q->minimum = 0;
  q->maximum = control->type == VL_CTRL_TYPE_MENU ? 2 : 1;
  q->step = 1;
  q->default_value = 0;
  (void)control_get(cam, control, UVC_GET_DEF, &q->default_value);
  if (control->type != VL_CTRL_TYPE_INTEGER)
    return;
  if (!control_get(cam, control, UVC_GET_MIN, &q->minimum) ||
      !control_get(cam, control, UVC_GET_MAX, &q->maximum)) {
    q->flags |= VL_CTRL_FLAG_DISABLED;
    return;
  }
  if (!control_get(cam, control, UVC_GET_RES, &q->step) || q->step <= 0)
    q->step = 1;
}

static int ioctl_queryctrl(struct camera *cam, struct vl_queryctrl *q) {
  uint32_t id = q->id;
  const struct camera_control *control = NULL;
  if (id & VL_CTRL_FLAG_NEXT_CTRL) {
    id &= ~(VL_CTRL_FLAG_NEXT_CTRL | VL_CTRL_FLAG_NEXT_COMPOUND);
    for (uint32_t i = 0; i < CONTROL_COUNT && !control; i++)
      if (camera_controls[i].id > id &&
          control_present(cam, &camera_controls[i]))
        control = &camera_controls[i];
  } else {
    control = control_find(cam, id);
  }
  if (!control)
    return EINVAL_;
  if (!camera_alive(cam))
    return ENODEV_;
  if (!camera_configure(cam))
    return EIO_;
  memset(q, 0, sizeof(*q));
  q->id = control->id;
  q->type = control->type;
  strncpy((char *)q->name, control->name, sizeof(q->name) - 1);
  control_range(cam, control, q);
  return 0;
}

static int ioctl_control(struct camera *cam, struct vl_control *c, bool set) {
  const struct camera_control *control = control_find(cam, c->id);
  if (!control)
    return EINVAL_;
  if (!camera_alive(cam))
    return ENODEV_;
  if (!camera_configure(cam))
    return EIO_;
  if (!set)
    return control_get(cam, control, UVC_GET_CUR, &c->value) ? 0 : EIO_;
  struct vl_queryctrl range;
  memset(&range, 0, sizeof(range));
  control_range(cam, control, &range);
  if (range.flags & VL_CTRL_FLAG_DISABLED)
    return EIO_;
  if (control->type == VL_CTRL_TYPE_MENU &&
      (c->value < range.minimum || c->value > range.maximum))
    return ERANGE_;
  if (c->value < range.minimum)
    c->value = range.minimum;
  if (c->value > range.maximum)
    c->value = range.maximum;
  c->value = range.minimum + (int32_t)((int64_t)(c->value - range.minimum) /
                                       range.step * range.step);
  uint8_t data[2] = {(uint8_t)c->value, (uint8_t)((uint32_t)c->value >> 8)};
  return camera_request(cam, UVC_SET_CUR, control->selector,
                        cam->config.processing_unit,
                        cam->config.control_interface, data,
                        control->size) < 0
             ? EIO_
             : 0;
}

/* ---- formats ---- */

static const char *format_name(uint32_t fourcc) {
  switch (fourcc) {
  case UVC_FOURCC('Y', 'U', 'Y', 'V'): return "YUYV 4:2:2";
  case UVC_FOURCC('U', 'Y', 'V', 'Y'): return "UYVY 4:2:2";
  case UVC_FOURCC('N', 'V', '1', '2'): return "Y/UV 4:2:0";
  case UVC_FOURCC('Y', 'U', '1', '2'): return "Planar YUV 4:2:0";
  case UVC_FOURCC('Y', 'V', '1', '2'): return "Planar YVU 4:2:0";
  case UVC_FOURCC('G', 'R', 'E', 'Y'): return "8-bit Greyscale";
  case UVC_FOURCC('M', 'J', 'P', 'G'): return "Motion-JPEG";
  case UVC_FOURCC('H', '2', '6', '4'): return "H.264";
  default: return "HEVC";
  }
}

static const struct uvc_format *format_find(const struct camera *cam,
                                            uint32_t fourcc) {
  for (uint8_t i = 0; i < cam->config.format_count; i++)
    if (cam->config.formats[i].fourcc == fourcc)
      return &cam->config.formats[i];
  return NULL;
}

static void describe_format(const struct uvc_format *format,
                            const struct uvc_frame *frame,
                            struct vl_format *f) {
  memset(f, 0, sizeof(*f));
  f->type = VL_BUF_TYPE_CAPTURE;
  f->pix.width = frame->width;
  f->pix.height = frame->height;
  f->pix.pixelformat = format->fourcc;
  f->pix.field = VL_FIELD_NONE;
  f->pix.bytesperline = uvc_bytes_per_line(format, frame->width);
  f->pix.sizeimage = uvc_image_size(format, frame);
  f->pix.colorspace = VL_COLORSPACE_SRGB;
  f->pix.priv = VL_PIX_PRIV_MAGIC;
}

/* The supported format closest to the one asked for. */
static void format_match(const struct camera *cam, struct vl_format *f,
                         uint8_t *format_out, uint8_t *frame_out) {
  const struct uvc_format *format = format_find(cam, f->pix.pixelformat);
  if (!format)
    format = &cam->config.formats[cam->format];
  uint8_t best = 0;
  uint64_t best_distance = UINT64_MAX;
  for (uint8_t i = 0; i < format->frame_count; i++) {
    int64_t w = (int64_t)format->frames[i].width - f->pix.width;
    int64_t h = (int64_t)format->frames[i].height - f->pix.height;
    uint64_t distance = (uint64_t)(w < 0 ? -w : w) + (uint64_t)(h < 0 ? -h : h);
    if (distance < best_distance) {
      best_distance = distance;
      best = i;
    }
  }
  describe_format(format, &format->frames[best], f);
  *format_out = (uint8_t)(format - cam->config.formats);
  *frame_out = best;
}

/* 100 ns units as a fraction of a second; whole frame rates become 1/n. */
static struct vl_fract interval_fraction(uint32_t interval) {
  struct vl_fract f = {interval, 10000000U};
  if (!interval) {
    f.denominator = 1;
    return f;
  }
  uint32_t rate = (10000000U + interval / 2U) / interval;
  uint64_t product = (uint64_t)rate * interval;
  uint64_t error = product > 10000000U ? product - 10000000U
                                       : 10000000U - product;
  if (rate && error <= rate) {
    f.numerator = 1;
    f.denominator = rate;
    return f;
  }
  uint32_t a = f.numerator, b = f.denominator;
  while (b) {
    uint32_t t = a % b;
    a = b;
    b = t;
  }
  f.numerator /= a;
  f.denominator /= a;
  return f;
}

static uint32_t interval_match(const struct uvc_frame *frame, uint32_t wanted) {
  if (frame->continuous) {
    uint32_t low = frame->intervals[0], high = frame->intervals[1];
    uint32_t step = frame->intervals[2];
    if (wanted <= low || high <= low)
      return low;
    if (wanted >= high)
      return high;
    return step ? low + (wanted - low + step / 2U) / step * step : wanted;
  }
  uint32_t best = frame->intervals[0];
  for (uint8_t i = 1; i < frame->interval_count; i++) {
    uint32_t have = frame->intervals[i];
    uint32_t d = have > wanted ? have - wanted : wanted - have;
    uint32_t b = best > wanted ? best - wanted : wanted - best;
    if (d < b)
      best = have;
  }
  return best;
}

static int ioctl_enum_frameintervals(struct camera *cam,
                                     struct vl_frmivalenum *e) {
  const struct uvc_format *format = format_find(cam, e->pixel_format);
  if (!format)
    return EINVAL_;
  for (uint8_t i = 0; i < format->frame_count; i++) {
    const struct uvc_frame *frame = &format->frames[i];
    if (frame->width != e->width || frame->height != e->height)
      continue;
    if (e->index >= (frame->continuous ? 1U : frame->interval_count))
      return EINVAL_;
    memset(&e->min, 0, sizeof(*e) - ((uint8_t *)&e->min - (uint8_t *)e));
    if (frame->continuous) {
      e->type = frame->intervals[2] > 1 ? VL_FRM_STEPWISE : VL_FRM_CONTINUOUS;
      e->min = interval_fraction(frame->intervals[0]);
      e->max = interval_fraction(frame->intervals[1]);
      e->step.numerator = frame->intervals[2] ? frame->intervals[2] : 1;
      e->step.denominator = 10000000U;
    } else {
      e->type = VL_FRM_DISCRETE;
      e->min = interval_fraction(frame->intervals[e->index]);
    }
    return 0;
  }
  return EINVAL_;
}

static void describe_parm(struct camera *cam, struct vl_streamparm *p) {
  memset(p, 0, sizeof(*p));
  p->type = VL_BUF_TYPE_CAPTURE;
  p->capability = VL_CAP_TIMEPERFRAME;
  p->timeperframe = interval_fraction(cam->interval);
}

/* ---- file operations ---- */

static bool file_blocks(struct camera_file *file) {
  (void)file;
  struct thread *t = sched_get_current();
  return !(t->current_io_flags & O_NONBLOCK);
}

static int ioctl_dqbuf(struct camera_file *file, struct vl_buffer *b) {
  struct camera *cam = file->cam;
  if (b->type != VL_BUF_TYPE_CAPTURE || b->memory != VL_MEMORY_MMAP)
    return EINVAL_;
  struct thread *t = sched_get_current();
  for (;;) {
    int result = 0;
    spinlock_acquire(&cam->lock);
    if (cam->owner != file)
      result = cam->owner ? EBUSY_ : EINVAL_;
    else if (cam->gone)
      result = ENODEV_;
    else if (!cam->streaming)
      result = EINVAL_;
    if (!result) {
      int index = queue_pop(&cam->done);
      if (index >= 0) {
        cam->buffers[index].state = BUFFER_USER;
        describe_buffer(cam, (uint32_t)index, b);
        spinlock_release(&cam->lock);
        return 0;
      }
      if (!file_blocks(file))
        result = EAGAIN_;
      else if (thread_has_pending_signal(t))
        result = EINTR_RESTART;
    }
    if (result) {
      spinlock_release(&cam->lock);
      return result;
    }
    /* Every change that ends the wait happens under cam->lock, so none can
     * slip in before the entry is on the queue. */
    wait_queue_entry_t entry = {.thread = t};
    t->state = THREAD_BLOCKED;
    wait_queue_add(&cam->wait, &entry);
    bool signalled = thread_has_pending_signal(t);
    if (signalled)
      t->state = THREAD_RUNNING;
    spinlock_release(&cam->lock);
    if (!signalled)
      sched_yield();
    t->state = THREAD_RUNNING;
    wait_queue_remove(&cam->wait, &entry);
  }
}

static int ioctl_qbuf(struct camera_file *file, struct vl_buffer *b) {
  struct camera *cam = file->cam;
  int result = EINVAL_;
  spinlock_acquire(&cam->lock);
  if (cam->owner != file) {
    result = cam->owner ? EBUSY_ : EINVAL_;
  } else if (cam->gone) {
    result = ENODEV_;
  } else if (b->type == VL_BUF_TYPE_CAPTURE && b->memory == VL_MEMORY_MMAP &&
             b->index < cam->buffer_count &&
             cam->buffers[b->index].state == BUFFER_USER) {
    cam->buffers[b->index].state = BUFFER_QUEUED;
    queue_push(&cam->queued, (uint8_t)b->index);
    describe_buffer(cam, b->index, b);
    result = 0;
  }
  spinlock_release(&cam->lock);
  return result;
}

/* Requests that need `busy`. `arg` is already in kernel memory. */
static int camera_ioctl_locked(struct camera_file *file, uint32_t request,
                               void *arg) {
  struct camera *cam = file->cam;
  switch (request) {
  case VL_G_FMT:
  case VL_TRY_FMT:
  case VL_S_FMT: {
    struct vl_format *f = arg;
    if (f->type != VL_BUF_TYPE_CAPTURE)
      return EINVAL_;
    const struct uvc_format *format = &cam->config.formats[cam->format];
    if (request == VL_G_FMT) {
      describe_format(format, &format->frames[cam->frame], f);
      return 0;
    }
    uint8_t new_format, new_frame;
    format_match(cam, f, &new_format, &new_frame);
    if (request == VL_TRY_FMT)
      return 0;
    if (cam->buffer_count)
      return EBUSY_;
    cam->format = new_format;
    cam->frame = new_frame;
    cam->interval =
        cam->config.formats[new_format].frames[new_frame].default_interval;
    return 0;
  }
  case VL_G_PARM:
  case VL_S_PARM: {
    struct vl_streamparm *p = arg;
    if (p->type != VL_BUF_TYPE_CAPTURE)
      return EINVAL_;
    if (request == VL_S_PARM) {
      if (cam->streaming)
        return EBUSY_;
      const struct uvc_frame *frame =
          &cam->config.formats[cam->format].frames[cam->frame];
      uint32_t wanted = frame->default_interval;
      if (p->timeperframe.numerator && p->timeperframe.denominator) {
        uint64_t units = (uint64_t)p->timeperframe.numerator * 10000000ULL /
                         p->timeperframe.denominator;
        wanted = units > UINT32_MAX ? UINT32_MAX : (uint32_t)units;
      }
      cam->interval = interval_match(frame, wanted);
    }
    describe_parm(cam, p);
    return 0;
  }
  case VL_REQBUFS: {
    struct vl_requestbuffers *r = arg;
    r->capabilities = VL_BUF_CAP_SUPPORTS_MMAP | VL_BUF_CAP_SUPPORTS_ORPHANED;
    r->flags = 0;
    if (r->type != VL_BUF_TYPE_CAPTURE || r->memory != VL_MEMORY_MMAP)
      return EINVAL_;
    if (cam->owner && cam->owner != file)
      return EBUSY_;
    if (cam->streaming && r->count)
      return EBUSY_;
    camera_stop(cam);
    camera_free_buffers(cam);
    if (!r->count)
      return 0;
    if (!camera_alive(cam))
      return ENODEV_;
    int added = camera_add_buffers(cam, file, r->count);
    if (added < 0)
      return added;
    r->count = (uint32_t)added;
    return 0;
  }
  case VL_CREATE_BUFS: {
    struct vl_create_buffers *c = arg;
    if (c->memory != VL_MEMORY_MMAP || c->format.type != VL_BUF_TYPE_CAPTURE)
      return EINVAL_;
    if (cam->owner && cam->owner != file)
      return EBUSY_;
    c->capabilities = VL_BUF_CAP_SUPPORTS_MMAP | VL_BUF_CAP_SUPPORTS_ORPHANED;
    c->index = cam->buffer_count;
    if (!c->count)
      return 0;
    if (c->format.pix.sizeimage < current_image_bytes(cam))
      return EINVAL_;
    int added = camera_add_buffers(cam, file, c->count);
    if (added < 0)
      return added;
    c->count = (uint32_t)added;
    return 0;
  }
  case VL_QUERYBUF: {
    struct vl_buffer *b = arg;
    if (b->type != VL_BUF_TYPE_CAPTURE || b->index >= cam->buffer_count)
      return EINVAL_;
    spinlock_acquire(&cam->lock);
    describe_buffer(cam, b->index, b);
    spinlock_release(&cam->lock);
    return 0;
  }
  case VL_STREAMON:
  case VL_STREAMOFF:
    if (*(uint32_t *)arg != VL_BUF_TYPE_CAPTURE)
      return EINVAL_;
    if (cam->owner != file)
      return cam->owner ? EBUSY_ : EINVAL_;
    if (request == VL_STREAMON)
      return cam->streaming ? 0 : camera_start(cam);
    camera_stop(cam);
    return 0;
  case VL_QUERYCTRL:
    return ioctl_queryctrl(cam, arg);
  case VL_G_CTRL:
    return ioctl_control(cam, arg, false);
  case VL_S_CTRL:
    return ioctl_control(cam, arg, true);
  }
  return ENOTTY_;
}

/* Requests that only read what discovery stored, or take cam->lock. */
static int camera_ioctl_quick(struct camera_file *file, uint32_t request,
                              void *arg) {
  struct camera *cam = file->cam;
  switch (request) {
  case VL_QUERYCAP: {
    struct vl_capability *c = arg;
    memset(c, 0, sizeof(*c));
    strcpy((char *)c->driver, "uvcvideo");
    memcpy(c->card, cam->card, sizeof(c->card));
    memcpy(c->bus_info, cam->bus_info, sizeof(c->bus_info));
    c->version = 6U << 16 | 1U << 8;
    c->device_caps =
        VL_CAP_VIDEO_CAPTURE | VL_CAP_EXT_PIX_FORMAT | VL_CAP_STREAMING;
    c->capabilities = c->device_caps | VL_CAP_DEVICE_CAPS;
    return 0;
  }
  case VL_ENUM_FMT: {
    struct vl_fmtdesc *d = arg;
    uint32_t index = d->index;
    if (d->type != VL_BUF_TYPE_CAPTURE || index >= cam->config.format_count)
      return EINVAL_;
    const struct uvc_format *format = &cam->config.formats[index];
    memset(d, 0, sizeof(*d));
    d->index = index;
    d->type = VL_BUF_TYPE_CAPTURE;
    d->flags = format->compressed ? VL_FMT_FLAG_COMPRESSED : 0;
    d->pixelformat = format->fourcc;
    strncpy((char *)d->description, format_name(format->fourcc),
            sizeof(d->description) - 1);
    return 0;
  }
  case VL_ENUM_FRAMESIZES: {
    struct vl_frmsizeenum *e = arg;
    const struct uvc_format *format = format_find(cam, e->pixel_format);
    if (!format || e->index >= format->frame_count)
      return EINVAL_;
    e->type = VL_FRM_DISCRETE;
    e->width = format->frames[e->index].width;
    e->height = format->frames[e->index].height;
    memset(e->rest, 0, sizeof(e->rest));
    memset(e->reserved, 0, sizeof(e->reserved));
    return 0;
  }
  case VL_ENUM_FRAMEINTERVALS:
    return ioctl_enum_frameintervals(cam, arg);
  case VL_ENUMINPUT: {
    struct vl_input *in = arg;
    if (in->index)
      return EINVAL_;
    memset(in, 0, sizeof(*in));
    strcpy((char *)in->name, "Camera 1");
    in->type = VL_INPUT_TYPE_CAMERA;
    return 0;
  }
  case VL_G_INPUT:
    *(uint32_t *)arg = 0;
    return 0;
  case VL_S_INPUT:
    return *(uint32_t *)arg ? EINVAL_ : 0;
  case VL_G_PRIORITY:
    *(uint32_t *)arg = VL_PRIORITY_INTERACTIVE;
    return 0;
  case VL_S_PRIORITY:
    return 0;
  case VL_QUERYMENU: {
    struct vl_querymenu *m = arg;
    const struct camera_control *control = control_find(cam, m->id);
    if (!control || control->type != VL_CTRL_TYPE_MENU || m->index > 2)
      return EINVAL_;
    memset(m->name, 0, sizeof(m->name));
    strcpy((char *)m->name, power_line_names[m->index]);
    m->reserved = 0;
    return 0;
  }
  case VL_QBUF:
    return ioctl_qbuf(file, arg);
  case VL_DQBUF:
    return ioctl_dqbuf(file, arg);
  }
  return 1; /* Not one of these */
}

int camera_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg) {
  struct camera_file *file = node->device;
  union {
    uint64_t align;
    uint8_t bytes[sizeof(struct vl_create_buffers)];
  } data;
  uint32_t size = (request >> 16) & 0x3FFFU;
  uint32_t direction = request >> 30;
  if (((request >> 8) & 0xFFU) != 'V' || !direction || !size ||
      size > sizeof(data))
    return ENOTTY_;
  memset(&data, 0, sizeof(data));
  if ((direction & 1U) && copy_from_user(&data, (const void *)arg, size))
    return EFAULT_;
  int result = camera_ioctl_quick(file, request, &data);
  if (result == 1) {
    camera_lock(file->cam);
    result = camera_ioctl_locked(file, request, &data);
    camera_unlock(file->cam);
  }
  /* REQBUFS reports its capabilities even when it fails. */
  if ((direction & 2U) && (!result || request == VL_REQBUFS) &&
      copy_to_user((void *)arg, &data, size))
    return EFAULT_;
  return result;
}
