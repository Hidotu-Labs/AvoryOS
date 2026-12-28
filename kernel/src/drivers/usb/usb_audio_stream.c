#include "usb_audio_internal.h"
/* Packets carry 192 bytes; the wider stride keeps each inside one page, since
 * an xHCI buffer must not cross a 64 KiB boundary. */
#define USB_AUDIO_DMA_STRIDE 256
#define USB_AUDIO_DMA_BYTES (USB_AUDIO_DMA_SLOTS * USB_AUDIO_DMA_STRIDE)
#define USB_AUDIO_MAX_INFLIGHT 64
/* A dry stream keeps this many packets of silence ahead of the device. More
 * would delay the samples the client is about to write. */
#define USB_AUDIO_MIN_INFLIGHT 4
#define USB_AUDIO_FRAMES_PER_PACKET 48
#define USB_AUDIO_FRAME_BYTES 4
#define USB_AUDIO_SOFT_FRAMES 32768
/* How often the worker looks after a stream that interrupts keep filled. Short
 * enough to cover a lost interrupt before a low-latency stream runs dry. */
#define USB_AUDIO_CHECK_MS 5
static bool usb_audio_worker_started;

static bool usb_audio_transition_begin(struct usb_audio_state *state) {
  spinlock_acquire(&state->lock);
  bool available = !state->transitioning;
  if (available)
    state->transitioning = true;
  spinlock_release(&state->lock);
  return available;
}

static void usb_audio_transition_end(struct usb_audio_state *state) {
  spinlock_acquire(&state->lock);
  state->transitioning = false;
  spinlock_release(&state->lock);
}

static int usb_audio_backend_open(void *ctx, uint32_t rate, uint8_t channels,
                                 uint8_t bits) {
  struct usb_audio_state *state = ctx;
  if (!state || rate != 48000 || channels != 2 || bits != 16 ||
      !usb_audio_transition_begin(state))
    return -1;
  spinlock_acquire(&state->lock);
  struct usb_device *dev = state->dev;
  struct usb_audio_playback_desc desc = state->desc;
  bool already_open = state->opened;
  spinlock_release(&state->lock);
  if (already_open || !dev || !dev->connected || !dev->hcd ||
      !dev->hcd->isoch_open || !dev->hcd->isoch_submit ||
      !dev->hcd->isoch_cancel) {
    usb_audio_transition_end(state);
    return -1;
  }

  dma_buffer_t *dma_handle = dma_alloc(USB_AUDIO_DMA_BYTES, DMA_FLAG_32BIT);
  uint64_t dma_phys = dma_handle ? dma_handle->phys : 0;
  uint8_t *dma_buffer = dma_handle ? (uint8_t *)dma_handle->virt : NULL;
  struct usb_isoch_packet *packets =
      kmalloc(sizeof(*packets) * USB_AUDIO_DMA_SLOTS);
  uint8_t *software_queue = kmalloc(
      (size_t)USB_AUDIO_SOFT_FRAMES * USB_AUDIO_FRAME_BYTES);
  if (!dma_handle || !dma_buffer || !dma_phys || !packets || !software_queue) {
    if (dma_handle)
      dma_free(dma_handle);
    if (packets)
      kfree(packets);
    if (software_queue)
      kfree(software_queue);
    usb_audio_transition_end(state);
    return -1;
  }
  memset(dma_buffer, 0, USB_AUDIO_DMA_BYTES);
  memset(packets, 0, sizeof(*packets) * USB_AUDIO_DMA_SLOTS);

  struct usb_control_request req = {
      .request_type = 0x00,
      .request = USB_REQ_SET_CONFIGURATION,
      .value = desc.configuration_value,
      .index = 0,
      .length = 0,
  };
  /* Selecting the active configuration again would reset the endpoints of the
   * device's other interfaces, such as a headset's volume keys. */
  bool configured =
      (dev->configured &&
       dev->configuration_value == desc.configuration_value) ||
      usb_control_transfer(dev, &req, NULL, 0) == 0;
  if (configured) {
    dev->configured = true;
    dev->configuration_value = desc.configuration_value;
    configured = dev->connected &&
        usb_audio_set_interface(dev, desc.interface_number,
                                desc.alternate_setting) == 0;
  }
  struct usb_isoch_stream *stream = NULL;
  if (configured && dev->connected)
    stream = usb_isoch_open(dev, desc.endpoint_address, desc.max_packet_size,
                            desc.interval);
  if (!stream) {
    kprintf("[USB-AUDIO] open failed: %s\n",
            configured ? "isochronous endpoint" : "device configuration");
    if (dev->connected)
      (void)usb_audio_set_interface(dev, desc.interface_number, 0);
    dma_free(dma_handle);
    kfree(packets);
    kfree(software_queue);
    usb_audio_transition_end(state);
    return -1;
  }

  spinlock_acquire(&state->lock);
  state->dma_handle = dma_handle;
  state->dma_buffer = dma_buffer;
  state->dma_phys = dma_phys;
  state->packets = packets;
  state->software_queue = software_queue;
  state->stream = stream;
  state->opened = true;
  state->running = false;
  state->stopping = false;
  state->drain_tail = false;
  state->queue_read_frame = 0;
  state->queue_write_frame = 0;
  state->queued_frames = 0;
  state->inflight = 0;
  state->hardware_frames = 0;
  memset(state->packet_active, 0, sizeof(state->packet_active));
  memset(state->packet_real_frames, 0, sizeof(state->packet_real_frames));
  state->submitted_packets = 0;
  state->completed_packets = 0;
  state->transfer_errors = 0;
  state->underruns = 0;
  state->short_packets = 0;
  state->last_completion_code = 0;
  state->last_actual_length = 0;
  state->last_error_code = 0;
  state->last_error_actual_length = 0;
  state->transitioning = false;
  spinlock_release(&state->lock);
  kprintf("[USB-AUDIO] opened UAC1 card=%d 48000Hz stereo S16_LE ep=0x%02X\n",
        state->card_index, desc.endpoint_address);
  return 0;
}

static uint32_t usb_audio_backend_write(void *ctx, const void *samples,
                                        uint32_t frames) {
  struct usb_audio_state *state = ctx;
  if (!state || !samples || !frames)
    return 0;
  spinlock_acquire(&state->lock);
  if (!state->opened || !state->dev || !state->dev->connected ||
      !state->software_queue) {
    spinlock_release(&state->lock);
    return 0;
  }
  uint32_t capacity = USB_AUDIO_SOFT_FRAMES;
  uint32_t accepted = frames;
  if (accepted > capacity - state->queued_frames)
    accepted = capacity - state->queued_frames;
  uint32_t write_frame = state->queue_write_frame;
  uint32_t first = accepted;
  if (first > capacity - write_frame)
    first = capacity - write_frame;
  memcpy(state->software_queue + write_frame * USB_AUDIO_FRAME_BYTES,
         samples, first * USB_AUDIO_FRAME_BYTES);
  if (accepted > first)
    memcpy(state->software_queue,
           (const uint8_t *)samples + first * USB_AUDIO_FRAME_BYTES,
           (accepted - first) * USB_AUDIO_FRAME_BYTES);
  state->queue_write_frame = (write_frame + accepted) % capacity;
  state->queued_frames += accepted;
  spinlock_release(&state->lock);
  return accepted;
}

static bool usb_audio_streaming(const struct usb_audio_state *state) {
  return state->opened && state->running && !state->stopping &&
         !state->transitioning && state->stream && state->dev &&
         state->dev->connected && state->packets && state->dma_buffer &&
         state->software_queue;
}

/* Retire finished packets and advance the playback position. Caller holds
 * state->lock and has checked usb_audio_streaming(). */
static void usb_audio_reap_locked(struct usb_audio_state *state) {
  usb_isoch_poll(state->stream);
  for (uint32_t i = 0; i < USB_AUDIO_DMA_SLOTS; i++) {
    if (!state->packet_active[i] ||
        !usb_isoch_completed(&state->packets[i]))
      continue;
    state->last_completion_code = state->packets[i].completion_code;
    state->last_actual_length = state->packets[i].actual_length;
    if (state->packets[i].completion_code == 1 &&
        state->packets[i].actual_length == state->desc.max_packet_size) {
      state->completed_packets++;
    } else {
      state->transfer_errors++;
      state->last_error_code = state->packets[i].completion_code;
      state->last_error_actual_length = state->packets[i].actual_length;
      if (state->packets[i].completion_code == 13)
        state->short_packets++;
    }
    state->hardware_frames += state->packet_real_frames[i];
    state->packet_active[i] = false;
    state->packet_real_frames[i] = 0;
    if (state->inflight)
      state->inflight--;
  }
}

/* The client paces its writes by this position, so it must be current even
 * when the packet service runs late. */
static uint64_t usb_audio_backend_pointer(void *ctx) {
  struct usb_audio_state *state = ctx;
  if (!state)
    return 0;
  spinlock_acquire(&state->lock);
  if (usb_audio_streaming(state))
    usb_audio_reap_locked(state);
  uint64_t frames = state->hardware_frames;
  spinlock_release(&state->lock);
  return frames;
}

static bool usb_audio_backend_start(void *ctx) {
  struct usb_audio_state *state = ctx;
  if (!state || !usb_audio_transition_begin(state))
    return false;
  spinlock_acquire(&state->lock);
  bool can_start = state->opened && state->dev && state->dev->connected;
  struct usb_device *dev = state->dev;
  struct usb_audio_playback_desc desc = state->desc;
  bool need_open = state->stream == NULL;
  spinlock_release(&state->lock);
  struct usb_isoch_stream *stream = NULL;
  if (can_start && need_open)
    stream = usb_isoch_open(dev, desc.endpoint_address, desc.max_packet_size,
                            desc.interval);
  if (need_open && !stream)
    can_start = false;
  spinlock_acquire(&state->lock);
  if (can_start) {
    if (stream)
      state->stream = stream;
    state->refilled = false; /* the worker submits the first packets */
    state->running = true;
    state->stopping = false;
  }
  state->transitioning = false;
  spinlock_release(&state->lock);
  if (can_start)
    kprintf("[USB-AUDIO] stream started card=%d\n", state->card_index);
  if (can_start)
    usb_audio_wake_worker();
  return can_start;
}

static bool usb_audio_backend_stop(void *ctx) {
  struct usb_audio_state *state = ctx;
  if (!state || !usb_audio_transition_begin(state))
    return false;
  spinlock_acquire(&state->lock);
  state->running = false;
  state->stopping = true;
  struct usb_isoch_stream *stream = state->stream;
  spinlock_release(&state->lock);
  bool safe = !stream || usb_isoch_cancel(stream);
  spinlock_acquire(&state->lock);
  if (safe) {
    state->stream = NULL;
    state->inflight = 0;
    state->queued_frames = 0;
    state->queue_read_frame = state->queue_write_frame;
    state->drain_tail = false;
    memset(state->packet_active, 0, sizeof(state->packet_active));
    memset(state->packet_real_frames, 0, sizeof(state->packet_real_frames));
    state->stopping = false;
  }
  state->transitioning = false;
  spinlock_release(&state->lock);
  if (!safe)
    kprintf("[USB-AUDIO] stop could not revoke DMA card=%d; buffers retained\n",
          state->card_index);
  else
    kprintf("[USB-AUDIO] stream stopped card=%d completed=%llu submitted=%llu "
          "errors=%llu underruns=%llu queued=%u hw=%llu "
          "last_cc=%u actual=%u/%u last_error=%u actual=%u short=%llu\n",
          state->card_index, (unsigned long long)state->completed_packets,
          (unsigned long long)state->submitted_packets,
          (unsigned long long)state->transfer_errors,
          (unsigned long long)state->underruns, state->queued_frames,
          (unsigned long long)state->hardware_frames,
          state->last_completion_code, state->last_actual_length,
          state->desc.max_packet_size, state->last_error_code,
          state->last_error_actual_length,
          (unsigned long long)state->short_packets);
  usb_audio_wake_worker();
  return safe;
}

static bool usb_audio_backend_drain(void *ctx) {
  struct usb_audio_state *state = ctx;
  if (!state)
    return false;
  spinlock_acquire(&state->lock);
  bool can_drain = state->opened && state->running && !state->stopping &&
                   state->stream != NULL;
  if (can_drain)
    state->drain_tail = true;
  spinlock_release(&state->lock);
  return can_drain;
}

static void usb_audio_backend_close(void *ctx) {
  struct usb_audio_state *state = ctx;
  if (!state || !usb_audio_transition_begin(state))
    return;
  spinlock_acquire(&state->lock);
  state->running = false;
  struct usb_isoch_stream *stream = state->stream;
  struct usb_device *dev = state->dev;
  struct usb_audio_playback_desc desc = state->desc;
  spinlock_release(&state->lock);
  if (stream && !usb_isoch_cancel(stream)) {
    usb_audio_transition_end(state);
    kprintf("[USB-AUDIO] close retained DMA after cancel failure card=%d\n",
          state->card_index);
    return;
  }
  /* Alternate 0 releases the bandwidth; the configuration stays selected. */
  if (dev && dev->connected)
    (void)usb_audio_set_interface(dev, desc.interface_number, 0);

  spinlock_acquire(&state->lock);
  dma_buffer_t *dma_handle = state->dma_handle;
  struct usb_isoch_packet *packets = state->packets;
  uint8_t *software_queue = state->software_queue;
  state->stream = NULL;
  state->opened = false;
  state->stopping = false;
  state->dma_handle = NULL;
  state->dma_buffer = NULL;
  state->dma_phys = 0;
  state->packets = NULL;
  state->software_queue = NULL;
  state->inflight = 0;
  state->queued_frames = 0;
  state->transitioning = false;
  spinlock_release(&state->lock);
  (void)stream; /* A successful cancel retires the endpoint handle. */
  if (dma_handle)
    dma_free(dma_handle);
  if (packets)
    kfree(packets);
  if (software_queue)
    kfree(software_queue);
}

static void *usb_audio_backend_wait_queue(void *ctx) {
  struct usb_audio_state *state = ctx;
  return state ? &state->wait_queue : NULL;
}

static const struct alsa_pcm_backend_ops usb_audio_backend_ops = {
    .open = usb_audio_backend_open,
    .write = usb_audio_backend_write,
    .pointer = usb_audio_backend_pointer,
    .start = usb_audio_backend_start,
    .drain = usb_audio_backend_drain,
    .stop = usb_audio_backend_stop,
    .close = usb_audio_backend_close,
    .wait_queue = usb_audio_backend_wait_queue,
};

static void usb_audio_worker_reconcile(void) {
  for (uint32_t i = 0; i < USB_AUDIO_MAX_DEVICES; i++) {
    struct usb_audio_state *state = &usb_audio_states[i];
    spinlock_acquire(&state->lock);
    struct usb_device *dev = state->dev;
    bool attached = state->registered;
    bool attach = state->attach_pending;
    bool detach = state->detach_pending;
    bool transition = state->transitioning;
    int card_index = state->card_index;
    if (transition) {
      spinlock_release(&state->lock);
      continue;
    }
    if (attach && !attached && dev && dev->connected)
      state->transitioning = true;
    else
      state->transitioning = false;
    spinlock_release(&state->lock);

    if (detach && attached) {
      bool removed = alsa_emu_unregister_pcm_card(card_index);
      spinlock_acquire(&state->lock);
      state->transitioning = false;
      if (removed) {
        state->registered = false;
        state->card_index = -1;
        state->detach_pending = false;
        state->attach_pending = false;
        state->dev = NULL;
      }
      spinlock_release(&state->lock);
      if (removed)
        kprintf("[USB-AUDIO] playback card=%d removed\n", card_index);
      else
        kprintf("[USB-AUDIO] card removal deferred; backend stop still owns DMA card=%d\n",
              card_index);
      continue;
    }
    if (detach && !attached) {
      spinlock_acquire(&state->lock);
      state->detach_pending = false;
      state->attach_pending = false;
      state->dev = NULL;
      state->transitioning = false;
      spinlock_release(&state->lock);
      continue;
    }
    if (attach && !attached && dev && dev->connected) {
      char name[32];
      snprintf(name, sizeof(name), "USB Audio %04X:%04X p%u",
               dev->desc.vendor_id, dev->desc.product_id, dev->port + 1);
      int index = alsa_emu_register_pcm_card(name, state,
                                              &usb_audio_backend_ops);
      spinlock_acquire(&state->lock);
      state->transitioning = false;
      if (index >= 0 && dev->connected) {
        state->registered = true;
        state->card_index = index;
        state->attach_pending = false;
        kprintf("[USB-AUDIO] playback card registered card=%d %s\n", index,
              name);
      } else if (index >= 0) {
        /* A removal raced registration. Keep the card visible only long
         * enough for the next worker pass to unregister it safely. */
        state->registered = true;
        state->card_index = index;
        state->detach_pending = true;
        state->attach_pending = false;
      }
      spinlock_release(&state->lock);
    }
  }
}

/* Runs from the worker and from the xHCI interrupt. */
void usb_audio_poll(void) {
  for (uint32_t n = 0; n < USB_AUDIO_MAX_DEVICES; n++) {
    struct usb_audio_state *state = &usb_audio_states[n];
    int notify_card = -1;
    spinlock_acquire(&state->lock);
    if (!usb_audio_streaming(state)) {
      spinlock_release(&state->lock);
      continue;
    }
    state->refilled = true;
    usb_audio_reap_locked(state);
    if (state->registered && state->inflight < USB_AUDIO_MAX_INFLIGHT)
      notify_card = state->card_index;
    /* Pump newly published mmap frames before refilling the xHCI queue so we
     * don't emit a silence/underrun packet while userspace frames are ready. */
    if (notify_card >= 0) {
      spinlock_release(&state->lock);
      alsa_emu_pcm_notify(notify_card);
      spinlock_acquire(&state->lock);
      if (!usb_audio_streaming(state)) {
        spinlock_release(&state->lock);
        continue;
      }
    }
    while (state->inflight < USB_AUDIO_MAX_INFLIGHT) {
      bool has_audio = state->queued_frames >= USB_AUDIO_FRAMES_PER_PACKET;
      bool dry = state->inflight < USB_AUDIO_MIN_INFLIGHT;
      /* Less than a packet is left: play it when draining, and also when the
       * stream runs dry, because alsa-lib reports an underrun (and the client
       * refills its queue) only once every written frame has been played. */
      bool tail_audio = !has_audio && (state->drain_tail || dry) &&
                        state->queued_frames != 0;
      if (!has_audio && !tail_audio && !dry)
        break;
      uint32_t slot = USB_AUDIO_DMA_SLOTS;
      for (uint32_t i = 0; i < USB_AUDIO_DMA_SLOTS; i++)
        if (!state->packet_active[i]) {
          slot = i;
          break;
        }
      if (slot == USB_AUDIO_DMA_SLOTS)
        break;

      uint8_t *packet_buffer = state->dma_buffer + slot * USB_AUDIO_DMA_STRIDE;
      uint32_t real_frames = has_audio ? USB_AUDIO_FRAMES_PER_PACKET
                                       : tail_audio ? state->queued_frames : 0;
      uint32_t read_frame = state->queue_read_frame;
      if (real_frames) {
        uint32_t first = real_frames;
        if (first > USB_AUDIO_SOFT_FRAMES - read_frame)
          first = USB_AUDIO_SOFT_FRAMES - read_frame;
        memcpy(packet_buffer,
               state->software_queue + read_frame * USB_AUDIO_FRAME_BYTES,
               first * USB_AUDIO_FRAME_BYTES);
        if (first < real_frames)
          memcpy(packet_buffer + first * USB_AUDIO_FRAME_BYTES,
                 state->software_queue,
                 (real_frames - first) *
                     USB_AUDIO_FRAME_BYTES);
        if (real_frames < USB_AUDIO_FRAMES_PER_PACKET)
          memset(packet_buffer + real_frames * USB_AUDIO_FRAME_BYTES, 0,
                 (USB_AUDIO_FRAMES_PER_PACKET - real_frames) *
                     USB_AUDIO_FRAME_BYTES);
      } else {
        memset(packet_buffer, 0, 192);
        state->underruns++;
      }
      struct usb_isoch_packet *packet = &state->packets[slot];
      packet->buffer = packet_buffer;
      packet->buffer_phys = state->dma_phys + slot * USB_AUDIO_DMA_STRIDE;
      packet->length = state->desc.max_packet_size;
      if (usb_isoch_submit(state->stream, packet) < 0)
        break;
      state->packet_active[slot] = true;
      state->packet_real_frames[slot] = real_frames;
      state->inflight++;
      state->submitted_packets++;
      if (real_frames) {
        state->queue_read_frame =
            (read_frame + real_frames) % USB_AUDIO_SOFT_FRAMES;
        state->queued_frames -= real_frames;
        if (tail_audio)
          state->drain_tail = false;
      }
    }
    spinlock_release(&state->lock);
  }
}

/* One pass of the worker. Returns how many milliseconds it may sleep.
 *
 * The xHCI interrupt refills its streams on every packet, so doing the same
 * here each millisecond only cost CPU time. EHCI has no such interrupt path:
 * a stream nobody else refilled since the last pass is served every
 * millisecond. With nothing to do, sleep for one second; discovery, removal
 * and start wake the worker directly. */
static uint32_t usb_audio_worker_pass(void) {
  uint32_t sleep_ms = 1000;
  bool refill = false;
  usb_audio_worker_reconcile();
  for (uint32_t i = 0; i < USB_AUDIO_MAX_DEVICES; i++) {
    struct usb_audio_state *state = &usb_audio_states[i];
    spinlock_acquire(&state->lock);
    if (state->attach_pending || state->detach_pending) {
      sleep_ms = 1;
    } else if (state->running) {
      if (!state->refilled) {
        refill = true;
        sleep_ms = 1;
      } else if (sleep_ms > USB_AUDIO_CHECK_MS) {
        sleep_ms = USB_AUDIO_CHECK_MS;
      }
    }
    spinlock_release(&state->lock);
  }
  if (refill)
    usb_audio_poll();
  for (uint32_t i = 0; i < USB_AUDIO_MAX_DEVICES; i++) {
    struct usb_audio_state *state = &usb_audio_states[i];
    spinlock_acquire(&state->lock);
    state->refilled = false;
    spinlock_release(&state->lock);
  }
  return sleep_ms;
}

static void usb_audio_worker(void) {
  struct thread *self = sched_get_current();
  for (;;) {
    uint32_t sleep_ms = usb_audio_worker_pass();
    self->wakeup_ticks = lapic_timer_get_ticks() + sleep_ms;
    self->state = THREAD_SLEEPING;
    sched_yield();
    self->wakeup_ticks = 0;
  }
}

void usb_audio_start_worker(void) {
  if (usb_audio_worker_started)
    return;
  spinlock_acquire(&usb_audio_states_lock);
  if (!usb_audio_states_initialized) {
    for (uint32_t i = 0; i < USB_AUDIO_MAX_DEVICES; i++) {
      spinlock_init(&usb_audio_states[i].lock);
      wait_queue_init(&usb_audio_states[i].wait_queue);
      usb_audio_states[i].card_index = -1;
    }
    usb_audio_states_initialized = true;
  }
  spinlock_release(&usb_audio_states_lock);
  struct thread *worker =
      sched_create_kernel_thread(usb_audio_worker, cpu_get_current(), false);
  if (!worker) {
    kprintf("%s", ("[USB-AUDIO] failed to start process-context worker\n"));
    return;
  }
  strcpy(worker->comm, "usb-audio");
  sched_set_priority(worker, 0, -5);
  usb_audio_worker_thread = worker;
  usb_audio_worker_started = true;
  sched_enqueue_thread(worker, cpu_get_current());
  kprintf("%s", ("[USB-AUDIO] process-context worker started\n"));
}

void usb_audio_diag(struct usb_diag *d) {
  if (!d)
    return;
  usb_diag_printf(d, "USB audio playback devices:\n");
  for (uint32_t i = 0; i < USB_AUDIO_MAX_DEVICES; i++) {
    struct usb_audio_state *state = &usb_audio_states[i];
    spinlock_acquire(&state->lock);
    if (!state->dev && !state->registered) {
      spinlock_release(&state->lock);
      continue;
    }
    usb_diag_printf(d,
                    "  card=%d vid=%04X pid=%04X connected=%u registered=%u "
                    "open=%u running=%u queue=%u/%u inflight=%u "
                    "packets=%llu/%llu errors=%llu underruns=%llu\n",
                    state->card_index,
                    state->dev ? state->dev->desc.vendor_id : 0,
                    state->dev ? state->dev->desc.product_id : 0,
                    state->dev && state->dev->connected ? 1 : 0,
                    state->registered ? 1 : 0, state->opened ? 1 : 0,
                    state->running ? 1 : 0, state->queued_frames,
                    USB_AUDIO_SOFT_FRAMES, state->inflight,
                    (unsigned long long)state->completed_packets,
                    (unsigned long long)state->submitted_packets,
                    (unsigned long long)state->transfer_errors,
                    (unsigned long long)state->underruns);
    spinlock_release(&state->lock);
  }
}
