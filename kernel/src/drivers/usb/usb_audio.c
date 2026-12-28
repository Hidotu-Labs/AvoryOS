#include "usb_audio_internal.h"

#define USB_AUDIO_CONFIG_MAX 512
#define USB_AUDIO_PROBE_BATCH 16
#define USB_AUDIO_PROBE_BATCHES 20
#define USB_AUDIO_PROBE_QUEUED 128
#define USB_DT_CS_INTERFACE 0x24
#define USB_DT_CS_ENDPOINT 0x25

static uint16_t audio_le16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t audio_le24(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
}

static void usb_audio_probe_poll(void) {
  io_wait();
  /* The boot probe runs before normal periodic USB polling is fully active.
   * Drain xHCI's event ring while waiting for transfer completions. */
  xhci_msix_watchdog();
}

struct audio_alt_state {
  bool is_streaming;
  uint8_t interface_number;
  uint8_t alternate;
  uint8_t declared_endpoints;
  uint8_t endpoint_count;
  bool has_general;
  bool has_format;
  uint8_t terminal_link;
  bool pcm_tag;
  bool stereo_s16_48k;
  bool has_endpoint;
  uint8_t endpoint_address;
  uint8_t endpoint_attributes;
  uint8_t interval;
  uint16_t max_packet;
};

struct usb_audio_state usb_audio_states[USB_AUDIO_MAX_DEVICES];
spinlock_t usb_audio_states_lock = SPINLOCK_INIT;
bool usb_audio_states_initialized;
struct thread *usb_audio_worker_thread;

static bool audio_alt_matches(const struct audio_alt_state *alt) {
  if (!alt->is_streaming || !alt->alternate || !alt->has_general ||
      !alt->has_format || !alt->pcm_tag ||
      !alt->stereo_s16_48k || !alt->has_endpoint ||
      alt->declared_endpoints != 1 || alt->endpoint_count != 1)
    return false;

  /* Full-speed isochronous OUT, synchronous or adaptive, one 1 ms service
   * interval, with one 192-byte S16 stereo frame payload.  Reject high-bandwidth
   * transaction bits and feedback/implicit-feedback usage. */
  uint8_t transfer_type = alt->endpoint_attributes & 0x03;
  uint8_t sync_type = (alt->endpoint_attributes >> 2) & 0x03;
  uint8_t usage_type = (alt->endpoint_attributes >> 4) & 0x03;
  return (alt->endpoint_address & 0x70) == 0 &&
         (alt->endpoint_address & 0x0f) != 0 &&
         !(alt->endpoint_address & 0x80) && transfer_type == 1 &&
         (sync_type == 2 || sync_type == 3) && usage_type == 0 &&
         alt->interval == 1 && alt->max_packet == 192;
}

bool usb_audio_parse_configuration(const uint8_t *bytes, uint16_t length,
                                   struct usb_audio_playback_desc *selected) {
  if (!bytes || !selected || length < 9 || bytes[0] < 9 || bytes[1] != 2)
    return false;

  uint16_t total = audio_le16(bytes + 2);
  if (total < bytes[0] || total != length)
    return false;

  bool in_ac = false;
  bool saw_ac_header = false;
  bool ac_header_valid = false;
  uint16_t ac_class_bytes = 0;
  uint16_t ac_declared_bytes = 0;
  bool ac_stream_terminal = false;
  uint8_t terminal_ids[16];
  uint8_t terminal_types[16];
  uint8_t terminal_count = 0;
  uint8_t collection_interfaces[16];
  uint8_t collection_count = 0;
  struct audio_alt_state alt;
  memset(&alt, 0, sizeof(alt));
  uint16_t offset = bytes[0];
  struct usb_audio_playback_desc found;
  bool have_found = false;

  while (offset < total) {
    if (total - offset < 2)
      return false;
    uint8_t dlen = bytes[offset];
    uint8_t dtype = bytes[offset + 1];
    if (dlen < 2 || dlen > total - offset)
      return false;

    if (dtype == 4) { /* Interface descriptor */
      if (dlen < 9)
        return false;
      if (in_ac) {
        if (ac_header_valid && ac_class_bytes != ac_declared_bytes)
          ac_header_valid = false;
        in_ac = false;
      }
      if (audio_alt_matches(&alt)) {
        found.configuration_value = bytes[5];
        found.interface_number = alt.interface_number;
        found.alternate_setting = alt.alternate;
        found.terminal_link = alt.terminal_link;
        found.endpoint_address = alt.endpoint_address;
        found.endpoint_attributes = alt.endpoint_attributes;
        found.interval = alt.interval;
        found.max_packet_size = alt.max_packet;
        have_found = true;
      }

      uint8_t klass = bytes[offset + 5];
      uint8_t subclass = bytes[offset + 6];
      uint8_t alternate = bytes[offset + 3];
      memset(&alt, 0, sizeof(alt));
      if (klass == 1 && subclass == 1) { /* AudioControl */
        in_ac = true;
        saw_ac_header = true;
        ac_header_valid = false;
        ac_class_bytes = 0;
        ac_declared_bytes = 0;
        ac_stream_terminal = false;
        terminal_count = 0;
      } else if (klass == 1 && subclass == 2) { /* AudioStreaming */
        alt.is_streaming = true;
        alt.interface_number = bytes[offset + 2];
        alt.alternate = alternate;
        alt.declared_endpoints = bytes[offset + 4];
      }
    } else if (dtype == USB_DT_CS_INTERFACE) {
      if (in_ac) {
        ac_class_bytes += dlen;
        if (dlen < 3)
          return false;
        uint8_t subtype = bytes[offset + 2];
        if (subtype == 1) { /* UAC1 AC header */
          if (dlen < 8 || audio_le16(bytes + offset + 3) != 0x0100)
            return false;
          uint8_t in_collection = bytes[offset + 7];
          if (dlen != (uint8_t)(8 + in_collection) ||
              in_collection > sizeof(collection_interfaces))
            return false;
          ac_declared_bytes = audio_le16(bytes + offset + 5);
          ac_header_valid = ac_declared_bytes >= dlen;
          collection_count = in_collection;
          for (uint8_t i = 0; i < collection_count; i++)
            collection_interfaces[i] = bytes[offset + 8 + i];
        } else if (subtype == 2 && dlen >= 12) { /* Input Terminal */
          uint8_t id = bytes[offset + 3];
          uint16_t type = audio_le16(bytes + offset + 4);
          if (terminal_count < sizeof(terminal_ids)) {
            terminal_ids[terminal_count] = id;
            terminal_types[terminal_count++] = type == 0x0101 ? 1 : 0;
          }
        }
      } else if (alt.is_streaming && alt.alternate) {
        if (dlen < 3)
          return false;
        uint8_t subtype = bytes[offset + 2];
        if (subtype == 1) { /* AS General */
          if (dlen < 7 || alt.has_general)
            return false;
          alt.has_general = true;
          alt.terminal_link = bytes[offset + 3];
          alt.pcm_tag = audio_le16(bytes + offset + 5) == 1;
        } else if (subtype == 2) { /* Format Type I */
          if (dlen < 8 || alt.has_format)
            return false;
          alt.has_format = true;
          uint8_t channels = bytes[offset + 4];
          uint8_t subframe = bytes[offset + 5];
          uint8_t bit_resolution = bytes[offset + 6];
          uint8_t frequency_type = bytes[offset + 7];
          bool exactly_48k = false;
          if (frequency_type == 1 && dlen == 11)
            exactly_48k = audio_le24(bytes + offset + 8) == 48000;
          alt.stereo_s16_48k = bytes[offset + 3] == 1 && channels == 2 &&
                               subframe == 2 && bit_resolution == 16 &&
                               exactly_48k;
        }
      }
    } else if (dtype == 5 && alt.is_streaming && alt.alternate) {
      if (dlen < 7)
        return false;
      alt.endpoint_count++;
      if (alt.endpoint_count == 1) {
        alt.has_endpoint = true;
        alt.endpoint_address = bytes[offset + 2];
        alt.endpoint_attributes = bytes[offset + 3];
        alt.max_packet = audio_le16(bytes + offset + 4);
        alt.interval = bytes[offset + 6];
      }
    } else if (dtype == USB_DT_CS_ENDPOINT && alt.is_streaming &&
               alt.alternate && dlen < 3) {
      return false;
    }
    offset += dlen;
  }

  if (in_ac && ac_header_valid && ac_class_bytes != ac_declared_bytes)
    ac_header_valid = false;
  if (audio_alt_matches(&alt)) {
    found.configuration_value = bytes[5];
    found.interface_number = alt.interface_number;
    found.alternate_setting = alt.alternate;
    found.terminal_link = alt.terminal_link;
    found.endpoint_address = alt.endpoint_address;
    found.endpoint_attributes = alt.endpoint_attributes;
    found.interval = alt.interval;
    found.max_packet_size = alt.max_packet;
    have_found = true;
  }

  /* Verify that the AS terminal link names the UAC1 USB-streaming input
   * terminal from the same AudioControl interface.  The class-specific AC
   * descriptor totals are also checked above, so broken class subtrees fail
   * closed rather than being mistaken for a playback interface. */
  if (!saw_ac_header || !ac_header_valid)
    have_found = false;
  if (have_found)
    for (uint8_t i = 0; i < terminal_count; i++)
      if (terminal_ids[i] == found.terminal_link && terminal_types[i])
        ac_stream_terminal = true;
  bool in_collection = false;
  if (have_found)
    for (uint8_t i = 0; i < collection_count; i++)
      if (collection_interfaces[i] == found.interface_number)
        in_collection = true;
  if (!ac_stream_terminal || !in_collection)
    have_found = false;

  if (have_found)
    *selected = found;
  return have_found;
}

bool usb_audio_discover(struct usb_device *dev,
                        struct usb_audio_playback_desc *selected) {
  if (!dev || !selected || dev->speed != USB_SPEED_FULL || !dev->connected)
    return false;
  uint8_t config[USB_AUDIO_CONFIG_MAX];
  struct usb_control_request req = {
      .request_type = 0x80,
      .request = USB_REQ_GET_DESCRIPTOR,
      .value = (USB_DESC_CONFIGURATION << 8),
      .index = 0,
      .length = 9,
  };
  if (usb_control_transfer(dev, &req, config, 9) < 0 || config[0] < 9 ||
      config[1] != USB_DESC_CONFIGURATION)
    return false;
  uint16_t total = audio_le16(config + 2);
  if (total < config[0] || total > sizeof(config))
    return false;
  req.length = total;
  if (usb_control_transfer(dev, &req, config, total) < 0)
    return false;
  return usb_audio_parse_configuration(config, total, selected);
}

void usb_audio_selftest(void) {
  /* QEMU usb-audio UAC1 configuration, captured at full speed. */
  static const uint8_t valid[] = {
      0x09,0x02,0x71,0x00,0x02,0x01,0x04,0xc0,0x32,
      0x09,0x04,0x00,0x00,0x00,0x01,0x01,0x00,0x05,
      0x09,0x24,0x01,0x00,0x01,0x2b,0x00,0x01,0x01,
      0x0c,0x24,0x02,0x01,0x01,0x01,0x00,0x02,0x03,0x00,0x00,0x06,
      0x0d,0x24,0x06,0x02,0x01,0x02,0x01,0x00,0x02,0x00,0x02,0x00,0x07,
      0x09,0x24,0x03,0x03,0x01,0x03,0x00,0x02,0x08,
      0x09,0x04,0x01,0x00,0x00,0x01,0x02,0x00,0x09,
      0x09,0x04,0x01,0x01,0x01,0x01,0x02,0x00,0x0a,
      0x07,0x24,0x01,0x01,0x00,0x01,0x00,
      0x0b,0x24,0x02,0x01,0x02,0x02,0x10,0x01,0x80,0xbb,0x00,
      0x09,0x05,0x01,0x0d,0xc0,0x00,0x01,0x00,0x00,
      0x07,0x25,0x01,0x00,0x00,0x00,0x00,
  };
  struct usb_audio_playback_desc selection;
  bool accepted = usb_audio_parse_configuration(valid, sizeof(valid),
                                                &selection);
  bool ok = accepted && selection.interface_number == 1 &&
            selection.alternate_setting == 1 &&
            selection.endpoint_address == 1 &&
            selection.max_packet_size == 192;

  uint8_t adaptive[sizeof(valid)];
  memcpy(adaptive, valid, sizeof(valid));
  adaptive[100] = 0x09; /* Adaptive synchronization is also supported. */
  ok = ok && usb_audio_parse_configuration(adaptive, sizeof(adaptive),
                                            &selection);

  uint8_t malformed[sizeof(valid)];
  memcpy(malformed, valid, sizeof(valid));
  malformed[9 + 9 + 1] = 0; /* invalid descriptor type inside AudioControl */
  ok = ok && !usb_audio_parse_configuration(malformed, sizeof(malformed),
                                             &selection);
  memcpy(malformed, valid, sizeof(valid));
  malformed[94] = 0x44; /* 44.1 kHz is outside the supported format. */
  malformed[95] = 0xac;
  ok = ok && !usb_audio_parse_configuration(malformed, sizeof(malformed),
                                             &selection);
  memcpy(malformed, valid, sizeof(valid));
  malformed[103] = 2; /* Full-speed interval must be one frame. */
  ok = ok && !usb_audio_parse_configuration(malformed, sizeof(malformed),
                                             &selection);
  memcpy(malformed, valid, sizeof(valid));
  malformed[sizeof(valid) - 14] = 0x81; /* IN endpoint is not playback OUT. */
  ok = ok && !usb_audio_parse_configuration(malformed, sizeof(malformed),
                                             &selection);
  kprintf("%s", (ok ? "[USB-AUDIO-TEST] descriptor parser PASS\n"
               : "[USB-AUDIO-TEST] descriptor parser FAIL\n"));
}

static bool usb_audio_probe_requested(void) {
  extern const char *kernel_boot_cmdline;
  if (!kernel_boot_cmdline)
    return false;
  const char *p = kernel_boot_cmdline;
  const char *option = "usb_audio_probe=1";
  size_t option_len = strlen(option);
  while ((p = strstr(p, option)) != NULL) {
    if ((p == kernel_boot_cmdline || p[-1] == ' ') &&
        (p[option_len] == '\0' || p[option_len] == ' '))
      return true;
    p += option_len;
  }
  return false;
}

int usb_audio_set_interface(struct usb_device *dev, uint8_t iface,
                                   uint8_t alternate) {
  struct usb_control_request req = {
      .request_type = 0x01, /* OUT | standard | interface */
      .request = 0x0b,      /* SET_INTERFACE */
      .value = alternate,
      .index = iface,
      .length = 0,
  };
  return usb_control_transfer(dev, &req, NULL, 0);
}

static void usb_audio_smoke_restore(struct usb_device *dev,
                                    const struct usb_audio_playback_desc *desc) {
  (void)usb_audio_set_interface(dev, desc->interface_number, 0);
  struct usb_control_request req = {
      .request_type = 0x00,
      .request = USB_REQ_SET_CONFIGURATION,
      .value = 0,
      .index = 0,
      .length = 0,
  };
  (void)usb_control_transfer(dev, &req, NULL, 0);
  dev->configured = false;
  dev->configuration_value = 0;
}

void usb_audio_probe_smoke(struct usb_device *dev) {
  if (!usb_audio_probe_requested() || !dev || !dev->connected ||
      dev->speed != USB_SPEED_FULL || dev->desc.vendor_id != 0x46f4 ||
      dev->desc.product_id != 0x0002)
    return;

  struct usb_audio_playback_desc desc;
  if (!usb_audio_discover(dev, &desc)) {
    kprintf("%s", ("[USB-AUDIO-PROBE] pinned QEMU device did not match descriptor contract\n"));
    return;
  }
  if (!dev->hcd || !dev->hcd->isoch_open || !dev->hcd->isoch_submit ||
      !dev->hcd->isoch_cancel) {
    kprintf("%s", ("[USB-AUDIO-PROBE] HCD lacks isochronous transport\n"));
    return;
  }

  kprintf("%s", ("[USB-AUDIO-PROBE] starting boot-context transport smoke\n"));
  struct usb_control_request req = {
      .request_type = 0x00,
      .request = USB_REQ_SET_CONFIGURATION,
      .value = desc.configuration_value,
      .index = 0,
      .length = 0,
  };
  if (usb_control_transfer(dev, &req, NULL, 0) < 0) {
    kprintf("%s", ("[USB-AUDIO-PROBE] SET_CONFIGURATION failed\n"));
    return;
  }
  dev->configured = true;
  dev->configuration_value = desc.configuration_value;
  if (usb_audio_set_interface(dev, desc.interface_number,
                              desc.alternate_setting) < 0) {
    kprintf("%s", ("[USB-AUDIO-PROBE] SET_INTERFACE failed\n"));
    usb_audio_smoke_restore(dev, &desc);
    return;
  }

  uint64_t buffer_phys = 0;
  uint8_t *buffer = dma_alloc_page_flags(DMA_FLAG_32BIT, &buffer_phys);
  if (!buffer || !buffer_phys) {
    kprintf("%s", ("[USB-AUDIO-PROBE] DMA buffer allocation failed\n"));
    if (buffer)
      dma_free_page(buffer);
    usb_audio_smoke_restore(dev, &desc);
    return;
  }
  memset(buffer, 0, 4096);
  struct usb_isoch_packet *packets =
      kmalloc(sizeof(*packets) * USB_AUDIO_PROBE_QUEUED);
  if (!packets) {
    kprintf("%s", ("[USB-AUDIO-PROBE] packet metadata allocation failed\n"));
    dma_free_page(buffer);
    usb_audio_smoke_restore(dev, &desc);
    return;
  }
  memset(packets, 0, sizeof(*packets) * USB_AUDIO_PROBE_QUEUED);
  struct usb_isoch_stream *stream =
      usb_isoch_open(dev, desc.endpoint_address, desc.max_packet_size,
                     desc.interval);
  bool ok = stream != NULL;
  bool safe_to_free = true;
  bool stream_open = stream != NULL;
  if (ok) {
    packets[0].buffer = buffer;
    packets[0].buffer_phys = buffer_phys;
    packets[0].length = desc.max_packet_size;
    if (usb_isoch_submit(stream, &packets[0]) < 0) {
      kprintf("%s", ("[USB-AUDIO-PROBE] initial submit failed\n"));
      ok = false;
    } else {
      uint64_t deadline = lapic_timer_get_ms() + 100;
      while (!usb_isoch_completed(&packets[0]) &&
             lapic_timer_get_ms() < deadline)
        usb_audio_probe_poll();
      ok = usb_isoch_completed(&packets[0]) &&
           packets[0].completion_code == 1 &&
           packets[0].actual_length == desc.max_packet_size;
      if (!ok)
        kprintf("[USB-AUDIO-PROBE] initial packet timeout=%u cc=%u actual=%u\n",
              usb_isoch_completed(&packets[0]) ? 0 : 1,
              packets[0].completion_code, packets[0].actual_length);
    }
  }

  if (ok) {
      for (uint32_t batch = 0; batch < USB_AUDIO_PROBE_BATCHES && ok;
           batch++) {
        memset(packets, 0, sizeof(*packets) * USB_AUDIO_PROBE_BATCH);
        uint32_t submitted = 0;
        for (uint32_t i = 0; i < USB_AUDIO_PROBE_BATCH; i++) {
          packets[i].buffer = buffer + i * desc.max_packet_size;
          packets[i].buffer_phys = buffer_phys + i * desc.max_packet_size;
          packets[i].length = desc.max_packet_size;
          if (usb_isoch_submit(stream, &packets[i]) < 0) {
            kprintf("[USB-AUDIO-PROBE] batch=%u submit-index=%u failed\n",
                  batch, i);
            ok = false;
            break;
          }
          submitted++;
        }
        uint64_t deadline = lapic_timer_get_ms() + 100;
        bool all_completed = false;
        while (ok && submitted && !all_completed &&
               lapic_timer_get_ms() < deadline) {
          all_completed = true;
          for (uint32_t i = 0; i < submitted; i++)
            if (!usb_isoch_completed(&packets[i])) {
              all_completed = false;
              break;
            }
          if (!all_completed)
            usb_audio_probe_poll();
        }
        if (!all_completed) {
          ok = false;
          kprintf("[USB-AUDIO-PROBE] batch=%u timeout submitted=%u completed=",
                batch, submitted);
          uint32_t completed = 0;
          for (uint32_t i = 0; i < submitted; i++)
            if (usb_isoch_completed(&packets[i]))
              completed++;
          kprintf("%u\n", completed);
        }
        for (uint32_t i = 0; i < submitted; i++)
          if (!usb_isoch_completed(&packets[i]) ||
              packets[i].completion_code != 1 ||
              packets[i].actual_length != desc.max_packet_size) {
            ok = false;
            kprintf("[USB-AUDIO-PROBE] batch=%u index=%u completed=%u cc=%u actual=%u\n",
                  batch, i, usb_isoch_completed(&packets[i]) ? 1 : 0,
                  packets[i].completion_code, packets[i].actual_length);
          }
      }

      /* Queue a long tail and stop immediately. The completion/cancel paths
       * must settle every caller-owned descriptor before this metadata goes
       * away. */
      memset(packets, 0, sizeof(*packets) * USB_AUDIO_PROBE_QUEUED);
      uint32_t queued = 0;
      if (!ok)
        kprintf("%s", ("[USB-AUDIO-PROBE] skip queued tail after batch failure\n"));
      if (ok) {
        for (uint32_t i = 0; i < USB_AUDIO_PROBE_QUEUED; i++) {
          /* The zeroed silence payload is immutable, so pending OUT TDs can
           * safely point to the same caller-owned DMA range. */
          packets[i].buffer = buffer;
          packets[i].buffer_phys = buffer_phys;
          packets[i].length = desc.max_packet_size;
          if (usb_isoch_submit(stream, &packets[i]) < 0) {
            kprintf("[USB-AUDIO-PROBE] queued submit-index=%u failed\n", i);
            ok = false;
            break;
          }
          queued++;
        }
      }
      uint32_t pending_before_cancel = 0;
      for (uint32_t i = 0; i < queued; i++)
        if (!usb_isoch_completed(&packets[i]))
          pending_before_cancel++;
      if (pending_before_cancel == 0)
        ok = false;
      kprintf("[USB-AUDIO-PROBE] queued-cancel owners=%u pending-before-stop=%u\n",
            queued, pending_before_cancel);
  }

  /* Cancel the first endpoint only after its ring has wrapped and the queued
   * tail is in flight. */
  if (stream_open) {
    if (!usb_isoch_cancel(stream)) {
      safe_to_free = false;
      ok = false;
      kprintf("%s", ("[USB-AUDIO-PROBE] first stream cancel failed; retaining DMA owners\n"));
    } else {
      stream = NULL;
      stream_open = false;
      for (uint32_t i = 0; i < USB_AUDIO_PROBE_QUEUED; i++)
        if (packets[i].buffer && !usb_isoch_completed(&packets[i]))
          ok = false;
    }
  }

  /* Reopen after a completed cancel and prove the endpoint can transfer again. */
  if (ok && safe_to_free) {
    stream = usb_isoch_open(dev, desc.endpoint_address, desc.max_packet_size,
                            desc.interval);
    stream_open = stream != NULL;
    if (!stream_open) {
      kprintf("%s", ("[USB-AUDIO-PROBE] reopen failed\n"));
      ok = false;
    } else {
      memset(packets, 0, sizeof(*packets));
      packets[0].buffer = buffer;
      packets[0].buffer_phys = buffer_phys;
      packets[0].length = desc.max_packet_size;
      if (usb_isoch_submit(stream, &packets[0]) < 0) {
        kprintf("%s", ("[USB-AUDIO-PROBE] post-reopen submit failed\n"));
        ok = false;
      } else {
        uint64_t deadline = lapic_timer_get_ms() + 100;
        while (!usb_isoch_completed(&packets[0]) &&
               lapic_timer_get_ms() < deadline)
          usb_audio_probe_poll();
        if (!usb_isoch_completed(&packets[0]) ||
            packets[0].completion_code != 1 ||
            packets[0].actual_length != desc.max_packet_size) {
          kprintf("[USB-AUDIO-PROBE] post-reopen timeout=%u cc=%u actual=%u\n",
                usb_isoch_completed(&packets[0]) ? 0 : 1,
                packets[0].completion_code, packets[0].actual_length);
          ok = false;
        }
      }
      if (!usb_isoch_cancel(stream)) {
        safe_to_free = false;
        ok = false;
        kprintf("%s", ("[USB-AUDIO-PROBE] post-reopen cancel failed; retaining DMA owners\n"));
      } else {
        stream = NULL;
        stream_open = false;
      }
    }
  }

  if (safe_to_free) {
    dma_free_page(buffer);
    kfree(packets);
    usb_audio_smoke_restore(dev, &desc);
  } else {
    kprintf("%s", ("[USB-AUDIO-PROBE] device state left active because DMA may still be owned\n"));
  }
  kprintf("%s", (ok ? "[USB-AUDIO-PROBE] PASS submit/reap/320-packet-ring-wrap/reopen/queued-cancel\n"
               : "[USB-AUDIO-PROBE] FAIL submit/reap/320-packet-ring-wrap/reopen/queued-cancel\n"));
}

static struct usb_audio_state *usb_audio_state_for(struct usb_device *dev) {
  struct usb_audio_state *found = NULL;
  spinlock_acquire(&usb_audio_states_lock);
  for (uint32_t i = 0; i < USB_AUDIO_MAX_DEVICES; i++) {
    struct usb_audio_state *state = &usb_audio_states[i];
    spinlock_acquire(&state->lock);
    bool matches = state->dev == dev;
    spinlock_release(&state->lock);
    if (matches) {
      found = state;
      break;
    }
  }
  spinlock_release(&usb_audio_states_lock);
  return found;
}

void usb_audio_device_discovered(
    struct usb_device *dev,
    const struct usb_audio_playback_desc *selected) {
  if (!dev || !selected || !dev->hcd)
    return;
  if (!dev->hcd->isoch_open || !dev->hcd->isoch_submit ||
      !dev->hcd->isoch_cancel) {
    kprintf("[USB-AUDIO] %s has no isochronous transport; playback card not "
            "registered\n", dev->hcd->name ? dev->hcd->name : "host controller");
    return;
  }
  spinlock_acquire(&usb_audio_states_lock);
  if (!usb_audio_states_initialized) {
    for (uint32_t i = 0; i < USB_AUDIO_MAX_DEVICES; i++) {
      spinlock_init(&usb_audio_states[i].lock);
      wait_queue_init(&usb_audio_states[i].wait_queue);
      usb_audio_states[i].card_index = -1;
    }
    usb_audio_states_initialized = true;
  }
  struct usb_audio_state *state = NULL;
  for (uint32_t i = 0; i < USB_AUDIO_MAX_DEVICES; i++) {
    spinlock_acquire(&usb_audio_states[i].lock);
    bool same = usb_audio_states[i].dev == dev;
    bool empty = usb_audio_states[i].dev == NULL;
    spinlock_release(&usb_audio_states[i].lock);
    if (same) {
      state = &usb_audio_states[i];
      break;
    }
    if (!state && empty)
      state = &usb_audio_states[i];
  }
  if (state) {
    spinlock_acquire(&state->lock);
    if (!state->dev) {
      state->card_index = -1;
      state->dev = dev;
      state->registered = false;
      state->opened = false;
      state->running = false;
      state->stopping = false;
      state->transitioning = false;
      state->detach_pending = false;
      state->dma_buffer = NULL;
      state->dma_phys = 0;
      state->packets = NULL;
      state->software_queue = NULL;
      state->inflight = 0;
      state->queued_frames = 0;
      state->hardware_frames = 0;
      state->submitted_packets = 0;
      state->completed_packets = 0;
      state->transfer_errors = 0;
      state->underruns = 0;
      state->short_packets = 0;
      state->last_completion_code = 0;
      state->last_actual_length = 0;
      state->last_error_code = 0;
      state->last_error_actual_length = 0;
    }
    state->desc = *selected;
    if (!state->registered)
      state->attach_pending = true;
    spinlock_release(&state->lock);
  } else {
    kprintf("%s", ("[USB-AUDIO] device limit reached; playback card not registered\n"));
  }
  spinlock_release(&usb_audio_states_lock);
  if (state)
    usb_audio_wake_worker();
}

void usb_audio_device_removed(struct usb_device *dev) {
  struct usb_audio_state *state = usb_audio_state_for(dev);
  if (!state)
    return;
  spinlock_acquire(&state->lock);
  if (state->dev == dev) {
    state->running = false;
    state->detach_pending = true;
    state->attach_pending = false;
  }
  spinlock_release(&state->lock);
  usb_audio_wake_worker();
}

/* Device objects are recycled after a controller reset. Audio card removal is
 * asynchronous, so keep the old object alive until its worker drops the last
 * state reference. */
bool usb_audio_device_reusable(struct usb_device *dev) {
  if (!dev || !usb_audio_states_initialized)
    return dev != NULL;
  for (uint32_t i = 0; i < USB_AUDIO_MAX_DEVICES; i++) {
    struct usb_audio_state *state = &usb_audio_states[i];
    spinlock_acquire(&state->lock);
    bool referenced = state->dev == dev;
    spinlock_release(&state->lock);
    if (referenced)
      return false;
  }
  return true;
}
