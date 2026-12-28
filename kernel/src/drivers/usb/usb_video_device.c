#include "usb_video_internal.h"
#define VIDEO_MAJOR 81U
/* Both host controllers answer at most this much per control transfer. */
#define MAX_CONFIG_BYTES 4032U
/* Files the worker has to close; protected by cameras_lock. */
static struct camera_file *closing_files;

/* ---- lifetime and locks ---- */

static void camera_put(struct camera *cam) {
  if (__atomic_sub_fetch(&cam->refs, 1, __ATOMIC_ACQ_REL) == 0)
    kfree(cam);
}

static void camera_get(struct camera *cam) {
  __atomic_add_fetch(&cam->refs, 1, __ATOMIC_ACQ_REL);
}

static int camera_poll(struct vfs_node *node, int events) {
  struct camera_file *file = node->device;
  struct camera *cam = file->cam;
  int ready = 0;
  spinlock_acquire(&cam->lock);
  if (cam->gone)
    ready = POLLERR | POLLHUP;
  else if (cam->owner != file || !cam->streaming)
    ready = POLLERR;
  else if (cam->done.count)
    ready = events & (POLLIN | POLLRDNORM);
  spinlock_release(&cam->lock);
  return ready;
}

/* Each page table entry holds a page reference (mmap_shared_pmm_refs), so a
 * mapping outlives REQBUFS(0), the file and the camera. */
static uint64_t camera_mmap(struct vfs_node *node, uint64_t addr,
                            uint64_t length, uint64_t prot, uint64_t flags,
                            uint64_t offset) {
  (void)flags;
  struct camera_file *file = node->device;
  struct camera *cam = file->cam;
  uint64_t *pml4 = vmm_get_active_pml4();
  uint64_t result = (uint64_t)EINVAL_;
  uint64_t page_flags = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_NX;
  if (prot & 2U)
    page_flags |= PAGE_FLAG_RW;

  camera_lock(cam);
  if (pml4 && cam->buffer_count && offset % cam->buffer_bytes == 0 &&
      offset / cam->buffer_bytes < cam->buffer_count && length &&
      length <= cam->buffer_bytes) {
    struct camera_buffer *buffer = &cam->buffers[offset / cam->buffer_bytes];
    uint64_t pages = (length + PAGE_SIZE - 1U) / PAGE_SIZE;
    uint64_t done = 0;
    for (; done < pages; done++) {
      pmm_incref((void *)buffer->pages[done]);
      if (!vmm_map_page(pml4, addr + done * PAGE_SIZE, buffer->pages[done],
                        page_flags)) {
        pmm_decref((void *)buffer->pages[done]);
        break;
      }
    }
    if (done == pages) {
      buffer->mapped = true;
      result = addr;
    } else {
      for (uint64_t i = 0; i < done; i++) {
        vmm_unmap_page(pml4, addr + i * PAGE_SIZE);
        pmm_decref((void *)buffer->pages[i]);
      }
      result = (uint64_t)ENOMEM_;
    }
  }
  camera_unlock(cam);
  return result;
}

static void camera_file_release(struct camera_file *file) {
  struct camera *cam = file->cam;
  camera_lock(cam);
  if (cam->owner == file) {
    camera_stop(cam);
    camera_free_buffers(cam);
  }
  camera_unlock(cam);
  kfree(file);
  camera_put(cam);
}

/* The last reference can be a mapping's, dropped with mm->lock held. Stopping
 * the camera sleeps, so the worker does it then. */
static void camera_close(struct vfs_node *node) {
  struct camera_file *file = node->device;
  if (!file)
    return;
  node->device = NULL;
  hal_irq_state_t flags = hal_irq_save();
  hal_irq_restore(flags);
  if (flags & SPINLOCK_RFLAGS_IF) {
    camera_file_release(file);
    return;
  }
  spinlock_acquire(&file->cam->lock);
  file->node = NULL; /* The caller frees it */
  spinlock_release(&file->cam->lock);
  spinlock_acquire(&cameras_lock);
  file->next_closing = closing_files;
  closing_files = file;
  spinlock_release(&cameras_lock);
  wake_worker();
}

static vfs_node_t *camera_open(vfs_node_t *metadata) {
  struct camera *cam = metadata->device;
  struct camera_file *file = kmalloc(sizeof(*file));
  vfs_node_t *node = kmalloc(sizeof(*node));
  if (!file || !node) {
    kfree(file);
    kfree(node);
    return NULL;
  }
  vfs_node_init(node);
  strcpy(node->name, metadata->name);
  node->flags = FS_CHARDEV;
  node->mask = metadata->mask;
  node->uid = metadata->uid;
  node->gid = metadata->gid;
  node->inode = metadata->inode;
  node->ioctl = camera_ioctl;
  node->poll = camera_poll;
  node->mmap = camera_mmap;
  node->mmap_shared_only = true;
  node->mmap_shared_pmm_refs = true;
  node->close = camera_close;
  node->wait_queue = &cam->wait;
  node->device = file;
  node->refcount = 0; /* The descriptor takes the first reference */
  file->cam = cam;
  file->node = node;
  file->next_closing = NULL;
  camera_get(cam);
  return node;
}

static void camera_node_destroy(struct vfs_node *node) {
  if (node->device)
    camera_put(node->device);
  node->device = NULL;
}

/* ---- discovery ---- */

static int read_descriptor(struct usb_device *dev, uint8_t type, uint8_t index,
                           uint16_t language, void *data, uint16_t length) {
  struct usb_control_request req = {
      .request_type = 0x80,
      .request = USB_REQ_GET_DESCRIPTOR,
      .value = (uint16_t)((type << 8) | index),
      .index = language,
      .length = length,
  };
  return usb_control_transfer(dev, &req, data, length);
}

static void read_card_name(struct camera *cam) {
  struct usb_device *dev = cam->dev;
  uint8_t text[64];
  uint32_t used = 0;
  uint8_t index = dev->desc.product_string_idx;
  memset(text, 0, sizeof(text));
  if (index && read_descriptor(dev, 3, index, 0x0409, text, sizeof(text)) > 2 &&
      text[1] == 3) {
    uint32_t length = text[0] < sizeof(text) ? text[0] : sizeof(text);
    for (uint32_t i = 2; i + 1 < length && used < sizeof(cam->card) - 1; i += 2)
      cam->card[used++] =
          (!text[i + 1] && text[i] >= 0x20 && text[i] < 0x7F) ? (char)text[i]
                                                              : '?';
  }
  cam->card[used] = 0;
  if (!used)
    snprintf(cam->card, sizeof(cam->card), "USB Camera (%04x:%04x)",
             dev->desc.vendor_id, dev->desc.product_id);
}

bool usb_video_discover(struct usb_device *dev) {
  /* Cameras identify themselves per interface, or as a composite device. */
  if (!dev || !dev->connected || dev->speed == USB_SPEED_LOW ||
      (dev->desc.device_class != 0x00 && dev->desc.device_class != 0x0E &&
       dev->desc.device_class != 0xEF))
    return false;
  uint8_t head[9];
  if (read_descriptor(dev, USB_DESC_CONFIGURATION, 0, 0, head, sizeof(head)) <
      (int)sizeof(head))
    return false;
  uint32_t total = head[2] | (uint32_t)head[3] << 8;
  if (total < sizeof(head))
    return false;
  if (total > MAX_CONFIG_BYTES)
    total = MAX_CONFIG_BYTES;
  uint8_t *bytes = kmalloc(total);
  struct camera *cam = kmalloc(sizeof(*cam));
  if (!bytes || !cam) {
    kfree(bytes);
    kfree(cam);
    return false;
  }
  memset(cam, 0, sizeof(*cam));
  int got = read_descriptor(dev, USB_DESC_CONFIGURATION, 0, 0, bytes,
                            (uint16_t)total);
  bool usable =
      got > 0 && uvc_parse_config(bytes, (uint32_t)got,
                                  dev->speed == USB_SPEED_HIGH,
                                  dev->speed == USB_SPEED_SUPER ||
                                      dev->speed == USB_SPEED_SUPER_PLUS,
                                  &cam->config);
  kfree(bytes);
  if (!usable) {
    kfree(cam);
    return false;
  }

  cam->refs = 1;
  cam->dev = dev;
  cam->index = -1;
  cam->active = -1;
  spinlock_init(&cam->lock);
  wait_queue_init(&cam->wait);
  read_card_name(cam);
  snprintf(cam->bus_info, sizeof(cam->bus_info), "usb-%s-%u.%x",
           dev->hcd->name ? dev->hcd->name : "hcd", dev->root_port,
           (unsigned)dev->route);
  const struct uvc_format *format = &cam->config.formats[0];
  for (uint8_t i = 0; i < format->frame_count; i++)
    if (format->frames[i].index == format->default_frame)
      cam->frame = i;
  cam->interval = format->frames[cam->frame].default_interval;

  bool stored = false;
  spinlock_acquire(&cameras_lock);
  for (uint32_t i = 0; i < MAX_CAMERAS && !stored; i++) {
    if (usb_video_cameras[i])
      continue;
    usb_video_cameras[i] = cam;
    stored = true;
  }
  spinlock_release(&cameras_lock);
  if (!stored) {
    kprintf("[USB-VIDEO] more than %u cameras; %s ignored\n", MAX_CAMERAS,
            cam->card);
    kfree(cam);
    return false;
  }
  wake_worker();
  return true;
}

/* May run in interrupt context. */
void usb_video_device_removed(struct usb_device *dev) {
  bool found = false;
  spinlock_acquire(&cameras_lock);
  for (uint32_t i = 0; i < MAX_CAMERAS; i++) {
    struct camera *cam = usb_video_cameras[i];
    if (!cam || cam->dev != dev)
      continue;
    spinlock_acquire(&cam->lock);
    cam->detach_pending = true;
    __atomic_store_n(&cam->gone, true, __ATOMIC_RELEASE);
    wait_queue_wake_all(&cam->wait);
    if (cam->owner && cam->owner->node)
      epoll_notify_event(cam->owner->node, POLLERR | POLLHUP);
    spinlock_release(&cam->lock);
    found = true;
  }
  spinlock_release(&cameras_lock);
  if (found)
    wake_worker();
}

/* The table entry goes only after the worker is done with the device. */
bool usb_video_device_reusable(struct usb_device *dev) {
  bool reusable = true;
  spinlock_acquire(&cameras_lock);
  for (uint32_t i = 0; i < MAX_CAMERAS; i++)
    if (usb_video_cameras[i] && usb_video_cameras[i]->dev == dev)
      reusable = false;
  spinlock_release(&cameras_lock);
  return reusable;
}

/* ---- worker ---- */

static bool camera_publish(struct camera *cam, uint32_t index) {
  char name[16];
  snprintf(name, sizeof(name), "video%u", index);
  vfs_node_t *dev_dir = vfs_resolve_path("/dev");
  if (!dev_dir)
    return false;
  vfs_close(dev_dir);
  vfs_node_t *node = kmalloc(sizeof(*node));
  if (!node)
    return false;
  vfs_node_init(node);
  strcpy(node->name, name);
  node->flags = FS_CHARDEV;
  node->mask = 0666; /* udev narrows this to the seat's user */
  node->inode = VIDEO_MAJOR << 8 | index;
  node->open_instance = camera_open;
  node->destroy = camera_node_destroy;
  node->device = cam;
  camera_get(cam);
  cam->index = (int)index;
  cam->node = node;
  fb_register_device_node(name, node);
  sysfs_video_register(index, cam->card);
  kprintf("[USB-VIDEO] /dev/%s: %s, %u formats, %s endpoint 0x%02X\n", name,
          cam->card, cam->config.format_count,
          cam->config.bulk ? "bulk" : "isochronous", cam->config.endpoint);
  return true;
}

static void camera_retire(struct camera *cam, uint32_t slot) {
  camera_lock(cam);
  camera_stop(cam);
  spinlock_acquire(&cameras_lock);
  usb_video_cameras[slot] = NULL;
  spinlock_release(&cameras_lock);
  cam->dev = NULL;
  camera_unlock(cam);
  if (cam->node) {
    char name[16];
    snprintf(name, sizeof(name), "video%d", cam->index);
    sysfs_video_unregister((uint32_t)cam->index);
    vfs_node_t *node = cam->node;
    cam->node = NULL;
    fb_unregister_device_node(name, node);
    kprintf("[USB-VIDEO] /dev/%s removed\n", name);
  }
  camera_put(cam);
}

/* Returns how long the worker may sleep, in milliseconds. */
static uint32_t worker_pass(void) {
  uint32_t delay = 1000;
  spinlock_acquire(&cameras_lock);
  struct camera_file *closing = closing_files;
  closing_files = NULL;
  spinlock_release(&cameras_lock);
  while (closing) {
    struct camera_file *next = closing->next_closing;
    camera_file_release(closing);
    closing = next;
  }
  for (uint32_t i = 0; i < MAX_CAMERAS; i++) {
    /* Only the worker clears an entry, so `cam` stays valid. */
    spinlock_acquire(&cameras_lock);
    struct camera *cam = usb_video_cameras[i];
    spinlock_release(&cameras_lock);
    if (!cam)
      continue;
    if (__atomic_load_n(&cam->detach_pending, __ATOMIC_ACQUIRE)) {
      camera_retire(cam, i);
      continue;
    }
    if (!cam->node && !camera_publish(cam, i))
      delay = delay < 50 ? delay : 50;
    if (cam->streaming) {
      delay = 1;
      if (cam->pipe)
        camera_service_bulk(cam);
    }
  }
  usb_video_poll();
  return delay;
}

static void usb_video_worker(void) {
  for (;;)
    sleep_ms(worker_pass());
}

void usb_video_start_worker(void) {
  if (worker_thread)
    return;
  struct thread *worker =
      sched_create_kernel_thread(usb_video_worker, cpu_get_current(), false);
  if (!worker) {
    kprintf("%s", "[USB-VIDEO] failed to start the worker\n");
    return;
  }
  strcpy(worker->comm, "usb-video");
  sched_set_priority(worker, 0, -5);
  __atomic_store_n(&worker_thread, worker, __ATOMIC_RELEASE);
  sched_enqueue_thread(worker, cpu_get_current());
}

void usb_video_diag(struct usb_diag *d) {
  usb_diag_printf(d, "USB cameras:\n");
  spinlock_acquire(&cameras_lock);
  for (uint32_t i = 0; i < MAX_CAMERAS; i++) {
    struct camera *cam = usb_video_cameras[i];
    if (!cam)
      continue;
    spinlock_acquire(&cam->lock);
    const struct uvc_format *format = &cam->config.formats[cam->format];
    const struct uvc_frame *frame = &format->frames[cam->frame];
    const struct uvc_assembler *a = &cam->assembler;
    usb_diag_printf(
        d,
        "  video%d: %s uvc=%x.%02x %s %c%c%c%c %ux%u interval=%u streaming=%u "
        "buffers=%u\n"
        "    payload=%u alt=%u packets=%llu empty=%llu bad=%llu "
        "last_bad_code=%u inflight=%u\n"
        "    frames=%u dropped=%u no_buffer=%u bad_headers=%u\n",
        cam->index, cam->card, cam->config.uvc_version >> 8,
        cam->config.uvc_version & 0xFFU, cam->config.bulk ? "bulk" : "isoch",
        (char)format->fourcc, (char)(format->fourcc >> 8),
        (char)(format->fourcc >> 16), (char)(format->fourcc >> 24),
        frame->width, frame->height, cam->interval, cam->streaming ? 1 : 0,
        cam->buffer_count, cam->payload_bytes, cam->alternate,
        (unsigned long long)cam->packets_ok,
        (unsigned long long)cam->packets_empty,
        (unsigned long long)cam->packets_bad, cam->last_bad_code, cam->inflight,
        a->frames, a->dropped, a->starved, a->bad_headers);
    spinlock_release(&cam->lock);
  }
  spinlock_release(&cameras_lock);
}
