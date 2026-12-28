#include "usb_mouse_internal.h"

static void usb_mouse_poll_release(void);

static void usb_mouse_poll_locked(void);
static bool usb_mouse_worker_started;
/* HCD IRQ/watchdog polling and the process-context fallback worker share this
 * try-gate so they cannot consume the same completion or race the same pipe. */
static volatile uint8_t usb_mouse_polling;
/* Set by every poll request.  A caller that loses the try-gate leaves this
 * set, and the gate holder re-runs the poll before leaving.  Without it a
 * completion that arrived while another CPU held the gate (xHCI watchdog,
 * fallback worker) was never decoded: EHCI/OHCI/UHCI only poll from their
 * IRQ, the pipe is not resubmitted, so no further IRQ ever comes.  The mouse
 * froze with whatever button state it last reported, typically mid-drag
 * with the left button held, leaving xfwm4 stuck in its move grab. */
static volatile bool usb_mouse_repoll;

static void usb_mouse_decode(struct usb_mouse_state *ms, const uint8_t *buf,
                             uint16_t len) {
  struct hid_mouse_delta delta;
  if (!usb_mouse_parse_report(ms, buf, len, &delta))
    return;

  ms->reports_decoded++;
  ms->last_report_ms = lapic_timer_get_ms();
  ms->reports_logged++;
  if (ms->reports_logged <= 16 || (ms->reports_logged & 0xFFU) == 0) {
  }

  if (delta.absolute_x && delta.absolute_y)
    mouse_apply_absolute_report(delta.x, delta.y, delta.wheel, delta.pan,
                                delta.buttons);
  else
    mouse_apply_report(delta.dx, delta.dy, delta.wheel, delta.pan,
                       delta.buttons);
}

void usb_mouse_disconnect(struct usb_device *dev) {
  bool gated = usb_hid_gate_acquire(&usb_mouse_polling);
  for (int i = 0; i < mouse_count; i++) {
    struct usb_mouse_state *ms = &usb_mouse_mice[i];
    if (!ms->active || ms->dev != dev)
      continue;
    if (ms->generic_pipe)
      usb_interrupt_cancel(ms->generic_pipe);
    ms->generic_pipe = NULL;
    ms->active = false;
    ms->dev = NULL;
    ms->control_poll_active = false;
    kprintf("%s", ("[USB-MOUSE] Mouse detached\n"));
  }
  if (gated)
    usb_mouse_poll_release();
  bool absolute = false;
  for (int i = 0; i < mouse_count; i++)
    absolute |= usb_mouse_mice[i].active && usb_mouse_mice[i].absolute_pointer;
  mouse_configure_absolute(absolute);
}

// Polling
//
// Called from the HCD IRQ handlers (and the xHCI watchdog) to decode one
// completed report per mouse and resubmit its interrupt transfer.

static void usb_mouse_poll_pipe(struct usb_mouse_state *ms, const void *buf,
                                uint16_t len) {
  if (!buf || len == 0)
    return;
  usb_mouse_decode(ms, (const uint8_t *)buf, len);
}

static void usb_mouse_log_event(struct usb_mouse_state *ms, uint8_t code,
                                uint16_t len, const uint8_t *data) {
  struct usb_mouse_event *ev = &ms->event_log[ms->event_head];
  ev->ms = (uint32_t)lapic_timer_get_ms();
  ev->code = code;
  ev->len = len > sizeof(ev->data) ? (uint8_t)sizeof(ev->data) : (uint8_t)len;
  if (data && ev->len)
    memcpy(ev->data, data, ev->len);
  else
    memset(ev->data, 0, sizeof(ev->data));
  ms->event_head = (uint8_t)((ms->event_head + 1) % USB_MOUSE_EVENT_LOG);
  if (ms->event_count < USB_MOUSE_EVENT_LOG)
    ms->event_count++;
}

static uint16_t usb_mouse_report_bytes(const struct hid_mouse_layout *layout) {
  if (!layout->valid)
    return 0;
  uint16_t id = usb_mouse_layout_report_id(layout);
  for (uint8_t i = 0; i < HID_MAX_REPORTS; i++) {
    const struct hid_mouse_report *report = &layout->reports[i];
    if (!report->used || report->id != id)
      continue;
    uint16_t bytes = (uint16_t)((report->total_bits + 7) / 8);
    return bytes + (layout->has_report_id ? 1 : 0);
  }
  return 0;
}

/* Some receiver firmware returns useful mouse reports on GET_REPORT while its
 * interrupt endpoint stays pending. This runs only in the worker thread. */
static void usb_mouse_control_poll(struct usb_mouse_state *ms) {
  if (!ms->active || !ms->dev || !ms->dev->connected)
    return;

  uint8_t report[16];
  memset(report, 0, sizeof(report));
  uint16_t id = usb_mouse_layout_report_id(&ms->layout);
  struct usb_control_request req = {
      .request_type = 0xA1,
      .request = 0x01,
      .value = (uint16_t)(0x0100 | id),
      .index = ms->interface_number,
      .length = sizeof(report),
  };
  int result = usb_control_transfer(ms->dev, &req, report, sizeof(report));
  ms->control_polls++;
  ms->last_control_result = (int8_t)result;
  if (result < 0) {
    ms->control_poll_failures++;
    if (ms->control_poll_failures <= 3)
      kprintf("[USB-MOUSE] GET_REPORT fallback failed (%d), failure %u\n",
            result, ms->control_poll_failures);
    return;
  }
  ms->control_poll_failures = 0;

  uint16_t len = usb_mouse_report_bytes(&ms->layout);
  if (ms->have_report_layout) {
    uint16_t report_len = usb_mouse_report_bytes(&ms->report_layout);
    if (report_len > len)
      len = report_len;
  }
  if (len == 0 || len > sizeof(report))
    return;
  if (ms->have_last_control_report && len == ms->last_control_len &&
      memcmp(report, ms->last_control_report, len) == 0)
    return;

  memcpy(ms->last_control_report, report, len);
  ms->last_control_len = (uint8_t)len;
  ms->have_last_control_report = true;
  usb_mouse_decode(ms, report, len);
}

/* For the frame-stall watcher: completed interrupt-IN mouse reports. */
uint64_t usb_mouse_reports_total;

/* Release the poll gate, then take it back and poll again for as long as a
 * request arrived while it was held. */
static void usb_mouse_poll_release(void) {
  for (;;) {
    __atomic_clear(&usb_mouse_polling, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&usb_mouse_repoll, __ATOMIC_ACQUIRE))
      return;
    if (__atomic_test_and_set(&usb_mouse_polling, __ATOMIC_ACQUIRE))
      return; // The new holder sees the request.
    usb_mouse_poll_locked();
  }
}

void usb_mouse_poll(void) {
  __atomic_store_n(&usb_mouse_repoll, true, __ATOMIC_RELEASE);
  if (__atomic_test_and_set(&usb_mouse_polling, __ATOMIC_ACQUIRE))
    return;
  usb_mouse_poll_locked();
  usb_mouse_poll_release();
}

static void usb_mouse_poll_locked(void) {
  __atomic_store_n(&usb_mouse_repoll, false, __ATOMIC_SEQ_CST);
  for (int i = 0; i < mouse_count; i++) {
    struct usb_mouse_state *ms = &usb_mouse_mice[i];
    if (!ms->active)
      continue;
    if (ms->generic_pipe) {
      ms->poll_calls++;
      if (!usb_interrupt_completed(ms->generic_pipe)) {
        /* Interrupt-IN transfers remain pending while an HID device has no
         * input to report. Silence is normal. This function also runs from
         * the xHCI timer/IRQ path, so it must not issue synchronous control
         * transfers or rebuild the pipe here. */
        continue;
      }
      ms->pipe_completions++;
      __atomic_add_fetch(&usb_mouse_reports_total, 1, __ATOMIC_RELAXED);
      if (!ms->interrupt_proven) {
        ms->interrupt_proven = true;
        if (ms->control_poll_active) {
          ms->control_poll_active = false;
          ms->have_last_control_report = false;
          kprintf("%s", ("[USB-MOUSE] interrupt endpoint recovered; stopping "
                    "GET_REPORT fallback\n"));
          usb_mouse_wake_worker();
        }
      }
      uint16_t raw_len = ms->generic_pipe->actual_length;
      uint16_t len = raw_len ? raw_len : ms->generic_pipe->buffer_len;
      usb_mouse_log_event(ms, ms->generic_pipe->last_completion, raw_len,
                          ms->generic_pipe->buffer);
      if (raw_len == 0)
        ms->zero_len_completions++;
      if (ms->pipe_completions <= 16) {
      }
      usb_mouse_poll_pipe(ms, ms->generic_pipe->buffer, len);
      if (usb_interrupt_resubmit(ms->generic_pipe) < 0)
        ms->resubmit_failures++;
      continue;
    }

    // EHCI path
    if (ms->ehci_pipe) {
      if (!ehci_int_pipe_completed(ms->ehci_pipe))
        continue;
      usb_mouse_poll_pipe(ms, ms->ehci_pipe->data_buf, ms->max_packet);
      ehci_int_pipe_resubmit(ms->ehci_pipe);
      continue;
    }
  }
}

/* UHCI and OHCI mice are also polled by the worker: it covers controllers
 * whose INTx is misrouted and restarts pipes that are backing off. */
static bool usb_mouse_on_companion(const struct usb_mouse_state *ms) {
  return ms->active && ms->generic_pipe && ms->dev && ms->dev->hcd &&
         (strcmp(ms->dev->hcd->name, "uhci") == 0 ||
          strcmp(ms->dev->hcd->name, "ohci") == 0);
}

static uint64_t usb_mouse_poll_fallbacks(void) {
  uint64_t now = lapic_timer_get_ms();
  uint64_t next_wake_ms = now + 1000;
  if (__atomic_test_and_set(&usb_mouse_polling, __ATOMIC_ACQUIRE))
    return 1;

  for (int i = 0; i < mouse_count; i++) {
    struct usb_mouse_state *ms = &usb_mouse_mice[i];
    if (!ms->active || !ms->generic_pipe || ms->interrupt_proven ||
        ms->get_report_result < 0 || !ms->dev || !ms->dev->connected)
      continue;
    if (!ms->control_poll_active && xhci_interrupt_pipe_healthy(ms->generic_pipe))
      continue;
    if (usb_mouse_on_companion(ms) && ms->generic_pipe->errors == 0)
      continue;
    if (!ms->control_poll_active && now < ms->attach_ms + 3000) {
      uint64_t start_ms = ms->attach_ms + 3000;
      if (start_ms < next_wake_ms)
        next_wake_ms = start_ms;
      continue;
    }
    if (!ms->control_poll_active) {
      ms->control_poll_active = true;
      ms->next_control_poll_ms = now;
      kprintf("%s", ("[USB-MOUSE] interrupt endpoint silent; starting "
                "process-context GET_REPORT fallback\n"));
    }
    if (now >= ms->next_control_poll_ms) {
      usb_mouse_control_poll(ms);
      /* Keep mouse response near 50 Hz when the request works; back off to
       * one per second if the control endpoint fails. This is process context,
       * so a slow EP0 transaction cannot stall timers or input IRQs. */
      ms->next_control_poll_ms = lapic_timer_get_ms() +
                                 (ms->control_poll_failures ? 1000 : 20);
    }
    if (ms->next_control_poll_ms < next_wake_ms)
      next_wake_ms = ms->next_control_poll_ms;
  }

  usb_mouse_poll_release();
  now = lapic_timer_get_ms();
  return next_wake_ms > now ? next_wake_ms - now : 1;
}

static void usb_mouse_worker(void) {
  struct thread *self = sched_get_current();
  for (;;) {
    uint64_t wait_ms = usb_mouse_poll_fallbacks();
    if (usb_kbd_active_count() > 0) {
      usb_kbd_poll();
      if (wait_ms > 8)
        wait_ms = 8;
    }
    for (int i = 0; i < mouse_count; i++) {
      if (!usb_mouse_on_companion(&usb_mouse_mice[i]))
        continue;
      usb_mouse_poll();
      if (wait_ms > 8)
        wait_ms = 8;
      break;
    }
    self->wakeup_ticks = lapic_timer_get_ms() + wait_ms;
    self->state = THREAD_SLEEPING;
    sched_yield();
    self->wakeup_ticks = 0;
  }
}

void usb_mouse_start_worker(void) {
  if (usb_mouse_worker_started)
    return;
  struct thread *worker =
      sched_create_kernel_thread(usb_mouse_worker, cpu_get_current(), false);
  if (!worker) {
    kprintf("%s", ("[USB-MOUSE] failed to start process-context fallback worker\n"));
    return;
  }
  strcpy(worker->comm, "usb-mouse");
  sched_set_priority(worker, 0, -5);
  __atomic_store_n(&usb_mouse_worker_thread, worker, __ATOMIC_RELEASE);
  usb_mouse_worker_started = true;
  sched_enqueue_thread(worker, cpu_get_current());
  kprintf("%s", ("[USB-MOUSE] process-context fallback worker started\n"));
}

// Layout self-test
//
// Compiled in with `make USB_MOUSE_SELFTEST=1`.  Parses report descriptors
// from the three device classes the driver has to support and decodes sample
// reports through the same code path the interrupt handlers use, so the
// parser/decoder can be exercised without the corresponding hardware.

#if defined(USB_MOUSE_SELFTEST) && USB_MOUSE_SELFTEST

static int usb_mouse_selftest_failures;

static void usb_mouse_selftest_check(const char *name, bool ok) {
  kprintf("%s", (ok ? "[USB-MOUSE-TEST] PASS " : "[USB-MOUSE-TEST] FAIL "));
  kprintf("%s", (name));
  kprintf("%s", ("\n"));
  if (!ok)
    usb_mouse_selftest_failures++;
}

// Boot-protocol mouse: 3 buttons, 8-bit X/Y, wheel, no report ID.
static const uint8_t hid_test_boot_descriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09,
    0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01,
    0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30,
    0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x03,
    0x81, 0x06, 0xC0, 0xC0};

// Report-protocol gaming mouse: Report ID 1, 16-bit X/Y, 8 buttons,
// wheel and AC pan.
static const uint8_t hid_test_gaming_descriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x01, 0x09, 0x01, 0xA1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x08, 0x15, 0x00, 0x25, 0x01, 0x95, 0x08,
    0x75, 0x01, 0x81, 0x02, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x00,
    0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06, 0x09, 0x38,
    0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0x09, 0x39,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0xC0, 0xC0};

// Relative touchpad: absolute X/Y with logical range 0..32767.
static const uint8_t hid_test_touchpad_descriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09,
    0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01,
    0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30,
    0x09, 0x31, 0x15, 0x00, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81,
    0x02, 0xC0, 0xC0};

// Logitech Unifying receiver mouse report: Report ID 2, 16 buttons declared
// before the axes, 12-bit X/Y, wheel and AC pan.  The 16 buttons alone used
// to fill the parser's field table and silently drop X/Y, leaving a pointer
// that could never move.
static const uint8_t hid_test_receiver_descriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x02, 0x09, 0x01, 0xA1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x10, 0x15, 0x00, 0x25, 0x01, 0x95, 0x10,
    0x75, 0x01, 0x81, 0x02, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01,
    0xF8, 0x26, 0xFF, 0x07, 0x75, 0x0C, 0x95, 0x02, 0x81, 0x06, 0x09, 0x38,
    0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0x09, 0x39,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0xC0, 0xC0};

static void usb_mouse_selftest_layout(const char *name, const uint8_t *desc,
                                      uint32_t len, bool expect_report_id,
                                      uint8_t expect_buttons) {
  struct hid_mouse_layout layout;
  bool parsed = hid_parse_mouse_layout(desc, len, &layout);
  usb_mouse_selftest_check(name, parsed &&
                                     layout.has_report_id == expect_report_id &&
                                     layout.button_count == expect_buttons &&
                                     layout.dropped_fields == 0);
  if (parsed)
    hid_log_layout(&layout);
}

void usb_mouse_selftest(void) {
  usb_mouse_selftest_failures = 0;
  kprintf("%s", ("[USB-MOUSE-TEST] Running HID mouse parser self-test\n"));

  usb_mouse_selftest_layout("boot layout", hid_test_boot_descriptor,
                            sizeof(hid_test_boot_descriptor), false, 3);
  usb_mouse_selftest_layout("gaming layout", hid_test_gaming_descriptor,
                            sizeof(hid_test_gaming_descriptor), true, 8);
  usb_mouse_selftest_layout("touchpad layout", hid_test_touchpad_descriptor,
                            sizeof(hid_test_touchpad_descriptor), false, 3);
  usb_mouse_selftest_layout("receiver layout", hid_test_receiver_descriptor,
                            sizeof(hid_test_receiver_descriptor), true, 16);

  // Decode a boot report: buttons=0x01, X=+5, Y=-3, wheel=+1.
  struct usb_mouse_state ms;
  memset(&ms, 0, sizeof(ms));
  hid_build_boot_layout(&ms.layout, 4);
  const uint8_t boot_report[4] = {0x01, 0x05, 0xFD, 0x01};
  struct hid_mouse_delta delta;
  bool ok = usb_mouse_parse_report(&ms, boot_report, sizeof(boot_report),
                                   &delta) &&
            delta.dx == 5 && delta.dy == -3 && delta.wheel == 1 &&
            delta.buttons == 0x01;
  usb_mouse_selftest_check("boot report decode", ok);

  // A 3-byte boot report (no wheel byte) must still decode.
  memset(&ms, 0, sizeof(ms));
  hid_build_boot_layout(&ms.layout, 20);
  const uint8_t boot3_report[3] = {0x01, 0x05, 0xFD};
  ok = usb_mouse_parse_report(&ms, boot3_report, sizeof(boot3_report),
                              &delta) &&
       delta.dx == 5 && delta.dy == -3 && delta.wheel == 0 &&
       delta.buttons == 0x01;
  usb_mouse_selftest_check("3-byte boot report decode", ok);

  // A boot-capable device that ignored SET_PROTOCOL(boot) keeps sending its
  // report layout; the driver must notice the report ID and switch back.
  memset(&ms, 0, sizeof(ms));
  hid_parse_mouse_layout(hid_test_receiver_descriptor,
                         sizeof(hid_test_receiver_descriptor),
                         &ms.report_layout);
  ms.have_report_layout = ms.report_layout.valid;
  ms.using_boot = true;
  hid_build_boot_layout(&ms.layout, 20);
  const uint8_t auto_report[8] = {0x02, 0x01, 0x00, 0x64,
                                  0x80, 0xF3, 0x01, 0xFF};
  ok = usb_mouse_parse_report(&ms, auto_report, sizeof(auto_report), &delta) &&
       !ms.using_boot && delta.dx == 100 && delta.dy == -200 &&
       delta.buttons == 0x01;
  usb_mouse_selftest_check("report-format auto-detect", ok);

  // Decode a gaming report: report id 1, buttons 0x03, X=+0x1234,
  // Y=-0x0100, wheel=-1, pan=+2.
  memset(&ms, 0, sizeof(ms));
  hid_parse_mouse_layout(hid_test_gaming_descriptor,
                         sizeof(hid_test_gaming_descriptor), &ms.layout);
  const uint8_t gaming_report[8] = {0x01, 0x03, 0x34, 0x12,
                                    0x00, 0xFF, 0xFF, 0x02};
  ok = usb_mouse_parse_report(&ms, gaming_report, sizeof(gaming_report),
                              &delta) &&
       delta.dx == 0x1234 && delta.dy == -0x100 && delta.wheel == -1 &&
       delta.pan == 2 && delta.buttons == 0x03;
  usb_mouse_selftest_check("gaming report decode", ok);

  // A touchpad reports motion as the difference between successive absolute
  // positions.  The first report only establishes the reference, so it must
  // produce no motion.
  memset(&ms, 0, sizeof(ms));
  hid_parse_mouse_layout(hid_test_touchpad_descriptor,
                         sizeof(hid_test_touchpad_descriptor), &ms.layout);
  const uint8_t touch_report_a[5] = {0x00, 0x00, 0x00, 0x64, 0x00};
  const uint8_t touch_report_b[5] = {0x00, 0x00, 0x00, 0x32, 0x00};
  ok = usb_mouse_parse_report(&ms, touch_report_a, sizeof(touch_report_a),
                              &delta) &&
       delta.dx == 0 && delta.dy == 0;
  ok = ok && usb_mouse_parse_report(&ms, touch_report_b,
                                    sizeof(touch_report_b), &delta) &&
       delta.dx == 0 && delta.dy == -50;
  usb_mouse_selftest_check("touchpad absolute decode", ok);

  // A Logitech Unifying receiver report: Report ID 2, 16 buttons declared
  // first, then 12-bit X/Y, wheel and pan.  This is the layout whose buttons
  // used to consume the whole field table and hide the axes.
  memset(&ms, 0, sizeof(ms));
  hid_parse_mouse_layout(hid_test_receiver_descriptor,
                         sizeof(hid_test_receiver_descriptor), &ms.layout);
  const uint8_t receiver_report[8] = {0x02, 0x01, 0x00, 0x64,
                                      0x80, 0xF3, 0x01, 0xFF};
  ok = usb_mouse_parse_report(&ms, receiver_report, sizeof(receiver_report),
                              &delta) &&
       delta.dx == 100 && delta.dy == -200 && delta.wheel == 1 &&
       delta.pan == -1 && delta.buttons == 0x01;
  usb_mouse_selftest_check("receiver report decode", ok);

  // A report with an unknown ID must be ignored, not decoded.
  memset(&ms, 0, sizeof(ms));
  hid_parse_mouse_layout(hid_test_gaming_descriptor,
                         sizeof(hid_test_gaming_descriptor), &ms.layout);
  const uint8_t wrong_report[8] = {0x02, 0x03, 0x34, 0x12,
                                   0x00, 0xFF, 0xFF, 0x02};
  ok = !usb_mouse_parse_report(&ms, wrong_report, sizeof(wrong_report),
                               &delta);
  usb_mouse_selftest_check("unknown report id ignored", ok);

  // A truncated transfer must be ignored.
  ok = !usb_mouse_parse_report(&ms, gaming_report, 3, &delta);
  usb_mouse_selftest_check("truncated report ignored", ok);

  kprintf("%s", (usb_mouse_selftest_failures ? "[USB-MOUSE-TEST] FAILED\n"
                                        : "[USB-MOUSE-TEST] PASSED\n"));
}

#endif // USB_MOUSE_SELFTEST

// Diagnostics (/proc/usb)

void usb_mouse_diag(struct usb_diag *d) {
  usb_diag_printf(d, "USB mouse driver:\n");
  usb_diag_printf(d, "  build=%s %s\n", __DATE__, __TIME__);
  usb_diag_printf(d, "  last_probe_failure=%s\n", mouse_last_probe_failure);
  int active = 0;
  for (int i = 0; i < mouse_count; i++) {
    struct usb_mouse_state *ms = &usb_mouse_mice[i];
    if (!ms->active)
      continue;
    active++;
    usb_diag_printf(d,
                    "  mouse%d: addr=%u iface=%u ep=0x%02X maxpkt=%u "
                    "interval=%u transport=%s layout=%s reports=%u "
                    "unknown=%u\n",
                    i, ms->dev ? ms->dev->address : 0, ms->interface_number,
                    ms->ep_addr, ms->max_packet, ms->interval, ms->transport,
                    ms->using_boot ? "boot" : "report", ms->reports_decoded,
                    ms->unknown_reports);
    usb_diag_printf(d,
                    "    halt_result=%d report_id=%s buttons=%u "
                    "boot_capable=%u\n",
                    ms->halt_result,
                    ms->layout.has_report_id ? "yes" : "no",
                    ms->layout.button_count, ms->boot_capable ? 1 : 0);
    usb_diag_printf(d,
                    "    counters: polls=%u completions=%u zero_len=%u "
                    "resubmit_fail=%u parse_fail=%u\n",
                    ms->poll_calls, ms->pipe_completions,
                    ms->zero_len_completions, ms->resubmit_failures,
                    ms->parse_failures);
    usb_diag_printf(d,
                    "    protocol: get_protocol_res=%d value=%u set_idle=%d "
                    "get_report=%d\n",
                    (int)ms->get_protocol_result, ms->get_protocol_value,
                    (int)ms->set_idle_result, ms->get_report_result);
    usb_diag_printf(d,
                    "    get_report_fallback: active=%u polls=%u failures=%u "
                    "last_res=%d\n",
                    ms->control_poll_active ? 1 : 0, ms->control_polls,
                    ms->control_poll_failures, (int)ms->last_control_result);
    if (ms->generic_pipe) {
      struct usb_interrupt_pipe *p = ms->generic_pipe;
      usb_diag_printf(d,
                      "    pipe: active=%u len=%u actual=%u completions=%u "
                      "errors=%u zero=%u last_cc=%u last_len=%u\n",
                      p->active ? 1 : 0, p->buffer_len, p->actual_length,
                      p->completions, p->errors, p->zero_length,
                      p->last_completion, p->last_length);
      xhci_interrupt_pipe_diag(d, p);
    }
    if (ms->event_count) {
      uint8_t start =
          (uint8_t)((ms->event_head + USB_MOUSE_EVENT_LOG - ms->event_count) %
                    USB_MOUSE_EVENT_LOG);
      usb_diag_printf(d, "    events (last %u):\n", ms->event_count);
      for (uint8_t e = 0; e < ms->event_count; e++) {
        struct usb_mouse_event *ev =
            &ms->event_log[(start + e) % USB_MOUSE_EVENT_LOG];
        if (ev->code >= 0xF0) {
          usb_diag_printf(d, "      t=%ums recovery stage=%u\n", ev->ms,
                          ev->code - 0xF0);
          continue;
        }
        usb_diag_printf(d, "      t=%ums cc=%u len=%u bytes=", ev->ms, ev->code,
                        ev->len);
        for (uint8_t b = 0; b < ev->len && b < sizeof(ev->data); b++)
          usb_diag_printf(d, "%02X ", ev->data[b]);
        usb_diag_printf(d, "\n");
      }
    } else {
      usb_diag_printf(d, "    events: none (no interrupt completion yet)\n");
    }
    /* Layout detail: the parsed field map is what decides whether a received
     * report can be decoded at all, so print every report and field. */
    for (uint8_t r = 0; r < HID_MAX_REPORTS; r++) {
      const struct hid_mouse_report *rep = &ms->layout.reports[r];
      if (!rep->used)
        continue;
      usb_diag_printf(d,
                      "    layout report id=%u bits=%u fields=%u dropped=%u\n",
                      rep->id, rep->total_bits, rep->field_count,
                      rep->dropped_fields);
      for (uint8_t f = 0; f < rep->field_count; f++) {
        const struct hid_mouse_field *field = &rep->fields[f];
        usb_diag_printf(d,
                        "      field %s#%u bit=%u size=%u signed=%u abs=%u\n",
                        hid_field_name(field->kind), field->button_index + 1,
                        field->bit_offset, field->bit_size,
                        field->is_signed ? 1 : 0, field->is_absolute ? 1 : 0);
      }
    }
    if (ms->last_report_len) {
      usb_diag_printf(d, "    last_report len=%u bytes=", ms->last_report_len);
      for (uint8_t b = 0; b < ms->last_report_len; b++)
        usb_diag_printf(d, "%02X ", ms->last_report[b]);
      usb_diag_printf(d, "\n");
    }
    usb_diag_printf(d, "    get_report_result=%d bytes=",
                    ms->get_report_result);
    for (uint8_t b = 0; b < sizeof(ms->get_report); b++)
      usb_diag_printf(d, "%02X ", ms->get_report[b]);
    usb_diag_printf(d, "\n");
  }
  if (!active)
    usb_diag_printf(d, "  none active\n");
}
