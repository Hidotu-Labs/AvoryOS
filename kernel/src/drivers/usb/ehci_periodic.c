#include "ehci_internal.h"

static void ehci_periodic_link_qh(struct ehci_controller *hc,
                                  struct ehci_qh *qh, uint32_t qh_phys) {
  uint32_t entry = qh_phys | EHCI_PTR_QH;
  spinlock_acquire(&hc->periodic_lock);
  qh->link = *ehci_periodic_slot(hc, 0, entry);
  asm volatile("mfence" ::: "memory");
  for (uint32_t i = 0; i < EHCI_PERIODIC_FRAME_COUNT; i += EHCI_INT_FRAME_STEP)
    *ehci_periodic_slot(hc, i, entry) = entry;
  asm volatile("mfence" ::: "memory");
  spinlock_release(&hc->periodic_lock);
}

/* Unlink a QH wherever it sits. Only the chain head is referenced by the
 * frame list; a QH opened before others is referenced by its successor's link.
 * Leaving that link behind turned the chain into a loop once the QH was
 * reused. */
static void ehci_periodic_unlink_qh(struct ehci_controller *hc,
                                    struct ehci_qh *qh, uint32_t qh_phys) {
  uint32_t entry = qh_phys | EHCI_PTR_QH;
  spinlock_acquire(&hc->periodic_lock);
  for (uint32_t i = 0; i < EHCI_PERIODIC_FRAME_COUNT;
       i += EHCI_INT_FRAME_STEP) {
    volatile uint32_t *slot = ehci_periodic_slot(hc, i, entry);
    if (*slot == entry)
      *slot = qh->link;
  }
  for (int i = 0; i < EHCI_MAX_INT_PIPES; i++) {
    struct ehci_int_pipe *other = &int_pipes[i];
    if (other->active && other->hc == hc && other->qh != qh &&
        other->qh->link == entry)
      other->qh->link = qh->link;
  }
  asm volatile("mfence" ::: "memory");
  spinlock_release(&hc->periodic_lock);
}

static uint32_t ehci_current_frame(struct ehci_controller *hc) {
  return (ehci_read_op(hc, EHCI_REG_FRINDEX) >> 3) %
         EHCI_PERIODIC_FRAME_COUNT;
}

/* Wait until the controller can no longer hold a pointer to something that
 * was just unlinked: two frame boundaries, or a stopped schedule. */
void ehci_periodic_quiesce(struct ehci_controller *hc) {
  uint32_t start = ehci_current_frame(hc);
  uint64_t deadline = lapic_timer_get_ms() + 10;
  while (lapic_timer_get_ms() < deadline) {
    if (!(ehci_read_op(hc, EHCI_REG_USBSTS) & EHCI_STS_PSS))
      return;
    if ((ehci_current_frame(hc) - start) % EHCI_PERIODIC_FRAME_COUNT >= 2)
      return;
    hal_cpu_relax();
  }
}

static void ehci_periodic_enable(struct ehci_controller *hc) {
  uint32_t cmd = ehci_read_op(hc, EHCI_REG_USBCMD);
  if (cmd & EHCI_CMD_PSE)
    return;
  ehci_write_op(hc, EHCI_REG_USBCMD, cmd | EHCI_CMD_PSE);
  uint64_t deadline = lapic_timer_get_ms() + 100;
  while (!(ehci_read_op(hc, EHCI_REG_USBSTS) & EHCI_STS_PSS) &&
         lapic_timer_get_ms() < deadline)
    hal_cpu_relax();
}

//
// EHCI Periodic Schedule uses QHs linked into the Periodic Frame List.
// Each QH points to a qTD that performs an IN transfer from the device's
// interrupt endpoint. We use a ping-pong scheme (2 qTDs) for clean resubmit.

struct ehci_int_pipe *ehci_setup_int_in(struct ehci_controller *hc,
                                        uint8_t dev_addr, uint8_t ep_num,
                                        uint16_t max_packet, uint8_t interval,
                                        bool low_speed, void *buffer,
                                        uint32_t buffer_phys) {
  (void)low_speed; // EHCI only handles high-speed devices

  if (int_pipe_count >= EHCI_MAX_INT_PIPES)
    return NULL;

  struct ehci_int_pipe *pipe = &int_pipes[int_pipe_count];
  pipe->hc = hc;
  pipe->data_buf = buffer;
  pipe->data_buf_phys = buffer_phys;
  pipe->max_packet = max_packet;
  pipe->interval = interval;
  pipe->active = true;
  pipe->cur_idx = 0;

  // Allocate QH and 2 qTDs from the dedicated interrupt pools
  int pipe_idx = int_pipe_count;

  pipe->qh = &hc->int_qh_pool[pipe_idx];
  pipe->qh_phys = hc->int_qh_pool_phys + (pipe_idx * sizeof(struct ehci_qh));

  pipe->qtd[0] = &hc->int_qtd_pool[pipe_idx * 2];
  pipe->qtd_phys[0] =
      hc->int_qtd_pool_phys + (pipe_idx * 2 * sizeof(struct ehci_qtd));

  pipe->qtd[1] = &hc->int_qtd_pool[pipe_idx * 2 + 1];
  pipe->qtd_phys[1] =
      hc->int_qtd_pool_phys + ((pipe_idx * 2 + 1) * sizeof(struct ehci_qtd));

  // Build the QH
  memset(pipe->qh, 0, sizeof(struct ehci_qh));

  // ep_char: device address, endpoint number, high speed, max packet size
  // Bit 14 = DTC (Data Toggle Control from qTD)
  /* DTC = 0: the QH overlay carries the data toggle and the HC advances it
   * per transaction; resubmit preserves it (see ehci_int_pipe_resubmit). */
  pipe->qh->ep_char = ((uint32_t)dev_addr) | ((uint32_t)ep_num << 8) |
                      QH_EP_SPEED_HIGH | ((uint32_t)max_packet << 16);

  // ep_caps: Mult = 1 (one transaction per microframe minimum)
  // High-speed interrupt endpoints: S-mask determines which microframes to
  // schedule. We use microframe 0 (bit 0 of S-mask) for simplicity.
  pipe->qh->ep_caps = (1 << 30) | // Mult = 1
                      (0x01);     // S-mask = microframe 0

  // Build qTD[0] as the active transfer
  memset(pipe->qtd[0], 0, sizeof(struct ehci_qtd));
  pipe->qtd[0]->next = EHCI_PTR_TERMINATE;
  pipe->qtd[0]->alt_next = EHCI_PTR_TERMINATE;
  pipe->qtd[0]->token = (QTD_PID_IN << 8) | (3 << 10) | // C_ERR = 3
                        (1 << 15) | // IOC = generate interrupt
                        ((uint32_t)max_packet << 16) | // Total bytes
                        QTD_TOKEN_ACTIVE; // Data toggle = 0 (first xfer)
  pipe->qtd[0]->buffer[0] = buffer_phys;

  // qTD[1] is the inactive spare (for ping-pong resubmit)
  memset(pipe->qtd[1], 0, sizeof(struct ehci_qtd));

  // Link QH overlay to our active qTD
  pipe->qh->overlay.next = pipe->qtd_phys[0];
  pipe->qh->overlay.alt_next = EHCI_PTR_TERMINATE;
  pipe->qh->overlay.token = 0; // HC will override this from qtd[0]

  ehci_periodic_link_qh(hc, pipe->qh, pipe->qh_phys);
  ehci_periodic_enable(hc);

  int_pipe_count++;

  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " EHCI: Interrupt IN pipe: addr="));
  kprintf("%llu", (unsigned long long)(dev_addr));
  kprintf("%s", (", ep="));
  kprintf("%llu", (unsigned long long)(ep_num));
  kprintf("%s", (", mps="));
  kprintf("%llu", (unsigned long long)(max_packet));
  kprintf("%s", (", interval="));
  kprintf("%llu", (unsigned long long)(EHCI_INT_FRAME_STEP));
  kprintf("%s", ("ms\n"));

  return pipe;
}

/* Completion is read from the qTD the HC retires (it writes the final
 * token back there), never from the QH overlay: software zeroes the overlay
 * on open and on every resubmit, so an inactive overlay only means "not
 * fetched yet". Reading it reported an empty report before the HC had run
 * the transfer, then resubmitted on top of the real one. */
static inline uint32_t ehci_int_pipe_token(const struct ehci_int_pipe *pipe) {
  asm volatile("" ::: "memory");
  return *(volatile uint32_t *)&pipe->qtd[pipe->cur_idx]->token;
}

/* Self-heal: an Active qTD the HC can never reach (idle overlay whose next
 * pointer is terminated) would silence the endpoint for good. In that state
 * the HC does not write the overlay, so relinking it is race-free. */
static void ehci_int_pipe_kick(struct ehci_int_pipe *pipe) {
  volatile struct ehci_qh *qh = pipe->qh;
  if ((qh->overlay.token & QTD_TOKEN_ACTIVE) || !(qh->overlay.next & 1U))
    return;
  if (qh->overlay.token & (1U << 6)) /* Halted: resubmit clears it */
    return;
  asm volatile("mfence" ::: "memory");
  qh->overlay.next = pipe->qtd_phys[pipe->cur_idx];
  asm volatile("mfence" ::: "memory");
}

bool ehci_int_pipe_completed(struct ehci_int_pipe *pipe) {
  if (!pipe || !pipe->active)
    return false;
  if (ehci_int_pipe_token(pipe) & QTD_TOKEN_ACTIVE) {
    ehci_int_pipe_kick(pipe);
    return false;
  }
  return true;
}

void ehci_int_pipe_resubmit(struct ehci_int_pipe *pipe) {
  if (!pipe || !pipe->active)
    return;

  int old_active = pipe->cur_idx;
  int new_active = 1 - old_active;

  /* With DTC = 0 the toggle lives in the overlay and the HC has already
   * advanced it for the packet it just accepted. Keep it as-is: flipping it
   * again made every other report look like a retransmission. */
  uint32_t toggle = pipe->qh->overlay.token & (1U << 31);

  // Build the new active qTD
  struct ehci_qtd *qtd = pipe->qtd[new_active];
  memset(qtd, 0, sizeof(struct ehci_qtd));
  qtd->next = EHCI_PTR_TERMINATE;
  qtd->alt_next = EHCI_PTR_TERMINATE;
  qtd->token = (QTD_PID_IN << 8) | (3 << 10) |      // C_ERR = 3
               (1 << 15) |                          // IOC = generate interrupt
               ((uint32_t)pipe->max_packet << 16) | // Total bytes
               QTD_TOKEN_ACTIVE;
  qtd->buffer[0] = pipe->data_buf_phys;
  qtd->buffer[1] = (pipe->data_buf_phys & ~0xFFFU) + 0x1000U;

  pipe->cur_idx = new_active;

  asm volatile("mfence" ::: "memory");

  /* The QH stays linked in the periodic schedule, so the HC can visit it
   * between any two of these stores. Write the idle, unhalted token (only the
   * toggle kept, like Linux qh_update(); this also clears a Halted overlay
   * after a split-transaction error) while overlay.next still has the T-bit
   * from the retired qTD, and publish overlay.next last. The old order
   * (next, then token) let the HC advance onto the new qTD in between; the
   * token store then overwrote the now-active overlay with an idle one whose
   * next is TERMINATE, the qTD stayed Active forever, the keyboard went
   * silent, and software repeat kept typing the last held key. */
  pipe->qh->overlay.alt_next = EHCI_PTR_TERMINATE;
  pipe->qh->overlay.token = toggle;
  asm volatile("mfence" ::: "memory");
  pipe->qh->overlay.next = pipe->qtd_phys[new_active];

  asm volatile("mfence" ::: "memory");
}

struct usb_interrupt_pipe *ehci_hcd_interrupt_open(
    struct usb_hcd *hcd, struct usb_device *dev, uint8_t endpoint,
    uint16_t max_packet, uint8_t interval, void *buffer, uint64_t buffer_phys) {
  if (!hcd || !dev || !(endpoint & 0x80U) || !max_packet || !buffer ||
      !buffer_phys || buffer_phys >= 0x100000000ULL) {
    return NULL;
  }
  struct ehci_controller *hc = (struct ehci_controller *)hcd->priv;
  if (!hc || !hc->present)
    return NULL;

  int pipe_idx = -1;
  for (int i = 0; i < EHCI_MAX_INT_PIPES; i++) {
    if (!int_pipes[i].active) {
      pipe_idx = i;
      break;
    }
  }
  if (pipe_idx < 0)
    return NULL;
  if (pipe_idx >= int_pipe_count)
    int_pipe_count = pipe_idx + 1;

  struct ehci_int_pipe *pipe = &int_pipes[pipe_idx];
  memset(pipe, 0, sizeof(*pipe));
  pipe->hc = hc;
  pipe->data_buf = buffer;
  pipe->data_buf_phys = (uint32_t)buffer_phys;
  pipe->max_packet = max_packet;
  pipe->interval = interval;
  pipe->active = true;
  pipe->cur_idx = 0;

  pipe->qh = &hc->int_qh_pool[pipe_idx];
  pipe->qh_phys = hc->int_qh_pool_phys + (pipe_idx * sizeof(struct ehci_qh));
  pipe->qtd[0] = &hc->int_qtd_pool[pipe_idx * 2];
  pipe->qtd_phys[0] =
      hc->int_qtd_pool_phys + (pipe_idx * 2 * sizeof(struct ehci_qtd));
  pipe->qtd[1] = &hc->int_qtd_pool[pipe_idx * 2 + 1];
  pipe->qtd_phys[1] =
      hc->int_qtd_pool_phys + ((pipe_idx * 2 + 1) * sizeof(struct ehci_qtd));

  memset(pipe->qh, 0, sizeof(struct ehci_qh));
  uint8_t c_mask = (dev->speed == USB_SPEED_HIGH) ? 0x00 : 0x1C;
  ehci_fill_qh_ep(pipe->qh, dev->address, endpoint, dev->speed, max_packet,
                  false, dev->tt_hub, dev->tt_port, 0x01, c_mask);
  /* Interrupt QHs keep the toggle in the overlay (DTC = 0); see
   * ehci_int_pipe_resubmit(). Bulk keeps DTC = 1 and tracks it in software. */
  pipe->qh->ep_char &= ~(1U << 14);

  memset(pipe->qtd[0], 0, sizeof(struct ehci_qtd));
  pipe->qtd[0]->next = EHCI_PTR_TERMINATE;
  pipe->qtd[0]->alt_next = EHCI_PTR_TERMINATE;
  pipe->qtd[0]->token = (QTD_PID_IN << 8) | (3 << 10) | (1 << 15) |
                        ((uint32_t)max_packet << 16) | QTD_TOKEN_ACTIVE;
  pipe->qtd[0]->buffer[0] = (uint32_t)buffer_phys;
  pipe->qtd[0]->buffer[1] = ((uint32_t)buffer_phys & ~0xFFFU) + 0x1000U;

  memset(pipe->qtd[1], 0, sizeof(struct ehci_qtd));

  pipe->qh->overlay.next = pipe->qtd_phys[0];
  pipe->qh->overlay.alt_next = EHCI_PTR_TERMINATE;
  pipe->qh->overlay.token = 0;

  /* bInterval is not honoured: a uniform cadence lets all interrupt QHs share
   * one chain. */
  ehci_periodic_link_qh(hc, pipe->qh, pipe->qh_phys);
  ehci_periodic_enable(hc);

  pipe->usb_pipe.dev = dev;
  pipe->usb_pipe.hcd_data = pipe;
  pipe->usb_pipe.buffer = buffer;
  pipe->usb_pipe.buffer_phys = buffer_phys;
  pipe->usb_pipe.buffer_len = max_packet;
  pipe->usb_pipe.endpoint = endpoint;
  pipe->usb_pipe.active = true;
  return &pipe->usb_pipe;
}

bool ehci_hcd_interrupt_completed(struct usb_hcd *hcd,
                                         struct usb_interrupt_pipe *usb_pipe) {
  (void)hcd;
  if (!usb_pipe || !usb_pipe->active)
    return false;
  struct ehci_int_pipe *pipe = (struct ehci_int_pipe *)usb_pipe->hcd_data;
  if (!pipe || !pipe->active)
    return false;
  uint32_t token = ehci_int_pipe_token(pipe);
  if (token & QTD_TOKEN_ACTIVE) {
    ehci_int_pipe_kick(pipe);
    return false;
  }

  uint32_t rem = (token >> 16) & 0x7FFFU;
  uint16_t actual = (rem <= pipe->max_packet)
                        ? (uint16_t)(pipe->max_packet - rem)
                        : 0;
  usb_pipe->actual_length = actual;
  usb_pipe->last_length = actual;
  usb_pipe->last_completion = (token & 0x7CU) ? 1 : 0;
  return true;
}

int ehci_hcd_interrupt_resubmit(struct usb_hcd *hcd,
                                       struct usb_interrupt_pipe *usb_pipe) {
  (void)hcd;
  if (!usb_pipe || !usb_pipe->active)
    return -1;
  struct ehci_int_pipe *pipe = (struct ehci_int_pipe *)usb_pipe->hcd_data;
  if (!pipe || !pipe->active)
    return -1;
  ehci_int_pipe_resubmit(pipe);
  return 0;
}

void ehci_hcd_interrupt_cancel(struct usb_hcd *hcd,
                                      struct usb_interrupt_pipe *usb_pipe) {
  (void)hcd;
  if (!usb_pipe)
    return;
  struct ehci_int_pipe *pipe = (struct ehci_int_pipe *)usb_pipe->hcd_data;
  if (!pipe || !pipe->active)
    return;
  struct ehci_controller *hc = pipe->hc;
  ehci_periodic_unlink_qh(hc, pipe->qh, pipe->qh_phys);
  ehci_periodic_quiesce(hc);
  pipe->active = false;
  usb_pipe->active = false;
}

// Isochronous OUT (full-speed devices behind a high-speed hub) and
// isochronous IN (high-speed devices)

#define EHCI_ISOCH_LEAD_FRAMES 4 // First packet lands this far ahead
#define EHCI_ISOCH_MAX_INFLIGHT 256U

static uint32_t ehci_frame_distance(uint32_t from, uint32_t to) {
  return (to - from) % EHCI_PERIODIC_FRAME_COUNT;
}

/* Hand finished packets back to their owner. A siTD the controller never
 * reached keeps its Active bit; once its frame is over it is dead for a whole
 * lap of the frame list, so software retires it. Caller holds periodic_lock. */
static void ehci_isoch_reap_locked(struct ehci_isoch_state *state) {
  uint32_t now = ehci_current_frame(state->hc);
  while (state->inflight) {
    uint32_t frame = state->reap_frame;
    struct usb_isoch_packet *packet = state->packets[frame];
    if (packet) {
      struct ehci_sitd *sitd = ehci_sitd_at(state, frame);
      uint32_t token = sitd->token;
      bool missed = false;
      if (token & SITD_TOKEN_ACTIVE) {
        uint32_t age = ehci_frame_distance(frame, now);
        if (age < 2 || age >= EHCI_PERIODIC_FRAME_COUNT / 2)
          break;
        sitd->token = 0;
        missed = true;
      }
      uint32_t rem = (token >> 16) & 0x3FFU;
      packet->actual_length =
          rem <= packet->length ? (uint16_t)(packet->length - rem) : 0;
      /* Completion codes follow xHCI: 1 success, 4 transaction error. */
      packet->completion_code =
          (missed || (token & SITD_TOKEN_ERRORS)) ? 4 : 1;
      state->packets[frame] = NULL;
      state->inflight--;
      __atomic_store_n(&packet->completed, true, __ATOMIC_RELEASE);
    }
    state->reap_frame = (uint16_t)((frame + 1) % EHCI_PERIODIC_FRAME_COUNT);
  }
}

/* The same for a high-speed stream. */
static void ehci_itd_reap_locked(struct ehci_isoch_state *state) {
  uint32_t now = ehci_current_frame(state->hc);
  while (state->inflight) {
    struct ehci_itd_slot *slot = &state->fifo[state->fifo_head];
    uint32_t frame = slot->uframe / 8U;
    volatile uint32_t *word =
        &ehci_itd_at(state, frame)->transaction[slot->uframe % 8U];
    uint32_t status = *word;
    bool missed = false;
    if (status & ITD_ACTIVE) {
      uint32_t age = ehci_frame_distance(frame, now);
      if (age < 2 || age >= EHCI_PERIODIC_FRAME_COUNT / 2)
        break;
      *word = 0;
      missed = true;
    }
    struct usb_isoch_packet *packet = slot->packet;
    uint32_t length = missed ? 0 : ITD_LENGTH(status);
    packet->actual_length =
        (uint16_t)(length <= packet->length ? length : packet->length);
    packet->completion_code = (missed || (status & ITD_ERRORS)) ? 4 : 1;
    slot->packet = NULL;
    state->fifo_head = (state->fifo_head + 1U) % EHCI_ITD_FIFO;
    state->inflight--;
    __atomic_store_n(&packet->completed, true, __ATOMIC_RELEASE);
  }
}

static struct ehci_isoch_state *ehci_isoch_claim(struct usb_device *dev) {
  /* Claiming sets stream.dev; active is set once the descriptors are linked. */
  for (int i = 0; i < EHCI_MAX_ISOCH_STREAMS; i++) {
    struct usb_device *expected = NULL;
    if (__atomic_compare_exchange_n(&isoch_streams[i].stream.dev, &expected,
                                    dev, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_RELAXED))
      return &isoch_streams[i];
  }
  kprintf("%s", ("[EHCI] no free isochronous stream\n"));
  return NULL;
}

struct usb_isoch_stream *
ehci_hcd_isoch_open_in(struct usb_hcd *hcd, struct usb_device *dev,
                       const struct usb_isoch_endpoint *ep) {
  struct ehci_controller *hc = hcd ? hcd->priv : NULL;
  /* A full-speed camera would need split IN transactions. */
  if (!hc || !hc->present || dev->speed != USB_SPEED_HIGH ||
      ep->transactions > 3 || ep->interval > 8 ||
      ep->interval_bytes > (uint32_t)ep->max_packet * ep->transactions)
    return NULL;
  struct ehci_isoch_state *state = ehci_isoch_claim(dev);
  if (!state)
    return NULL;
  for (uint32_t i = 0; i < EHCI_ITD_PAGES; i++) {
    if (!state->itds[i]) {
      uint64_t phys = 0;
      void *page = dma_alloc_page_flags(DMA_FLAG_32BIT, &phys);
      if (!page || !phys || phys >= 0x100000000ULL) {
        if (page)
          dma_free_page(page);
        kprintf("%s", ("[EHCI] isochronous descriptor allocation failed\n"));
        __atomic_store_n(&state->stream.dev, NULL, __ATOMIC_RELEASE);
        return NULL;
      }
      state->itds[i] = page;
      state->itds_phys[i] = (uint32_t)phys;
    }
    memset(state->itds[i], 0, 4096);
  }

  state->hc = hc;
  state->max_packet = ep->max_packet;
  state->interval_bytes = ep->interval_bytes;
  state->uframe_step = (uint16_t)(1U << (ep->interval - 1U));
  state->next_uframe = 0;
  state->open_frame = 0xFFFF;
  state->open_pages = 0;
  state->inflight = 0;
  state->fifo_head = 0;
  state->stopping = false;
  memset(state->fifo, 0, sizeof(state->fifo));
  state->itd_buffer_flags[0] = ((uint32_t)(ep->address & 0x0F) << 8) |
                               (uint32_t)(dev->address & 0x7F);
  state->itd_buffer_flags[1] = ITD_BUFFER1_IN | ep->max_packet;
  state->itd_buffer_flags[2] = ep->transactions;

  spinlock_acquire(&hc->periodic_lock);
  state->high_speed = true;
  for (uint32_t i = 0; i < EHCI_PERIODIC_FRAME_COUNT; i++)
    ehci_itd_at(state, i)->next = hc->periodic_list[i];
  asm volatile("mfence" ::: "memory");
  for (uint32_t i = 0; i < EHCI_PERIODIC_FRAME_COUNT; i++)
    ((volatile uint32_t *)hc->periodic_list)[i] = ehci_isoch_entry(state, i);
  state->linked = true;
  asm volatile("mfence" ::: "memory");
  spinlock_release(&hc->periodic_lock);
  ehci_periodic_enable(hc);

  state->stream.hcd_data = state;
  state->stream.endpoint = ep->address;
  __atomic_store_n(&state->stream.active, true, __ATOMIC_RELEASE);
  return &state->stream;
}

/* Give `packet` the next free microframe. Caller holds periodic_lock. */
static int ehci_itd_submit_locked(struct ehci_isoch_state *state,
                                  struct usb_isoch_packet *packet) {
  if (packet->length > state->interval_bytes ||
      state->inflight >= EHCI_ITD_FIFO)
    return -1;
  uint32_t phys = (uint32_t)packet->buffer_phys;
  uint32_t first = phys & ~0xFFFU;
  uint32_t last = (phys + packet->length - 1U) & ~0xFFFU;
  uint32_t now = ehci_current_frame(state->hc);
  uint32_t uframe = state->next_uframe;
  uint32_t ahead = ehci_frame_distance(now, uframe / 8U);
  if (!state->inflight || ahead < 2 || ahead > EHCI_PERIODIC_FRAME_COUNT / 2)
    uframe = ((now + EHCI_ISOCH_LEAD_FRAMES) % EHCI_PERIODIC_FRAME_COUNT) * 8U;

  for (int attempt = 0; attempt < 2; attempt++) {
    uint32_t frame = uframe / 8U;
    /* Stay within half a lap of the oldest packet, or reaping cannot tell a
     * missed packet from one that is still to come. */
    if (state->inflight &&
        (uframe - state->fifo[state->fifo_head].uframe) % EHCI_UFRAMES >=
            EHCI_UFRAMES / 2U - 64U)
      return -1;
    struct ehci_itd *itd = ehci_itd_at(state, frame);
    uint32_t pages = state->open_pages;
    if (frame != state->open_frame) {
      for (int i = 0; i < 8; i++)
        itd->transaction[i] = 0;
      state->open_frame = (uint16_t)frame;
      pages = 0;
    }
    uint32_t page = pages; // Index of the packet's first page
    if (pages && (itd->buffer[pages - 1U] & ~0xFFFU) == first)
      page = pages - 1U;
    uint32_t end = page + (last != first ? 2U : 1U);
    if (end > ITD_PAGES) {
      /* The packets of this frame are too scattered: use the next frame. */
      state->open_pages = (uint8_t)pages;
      uframe = ((frame + 1U) % EHCI_PERIODIC_FRAME_COUNT) * 8U;
      continue;
    }
    for (uint32_t i = pages; i < end; i++)
      itd->buffer[i] = (i == page ? first : last) |
                       (i < 3 ? state->itd_buffer_flags[i] : 0U);
    if (!pages) {
      /* The endpoint lives in the first three words, used or not. */
      for (uint32_t i = end; i < 3; i++)
        itd->buffer[i] = state->itd_buffer_flags[i];
    }
    state->open_pages = (uint8_t)(end > pages ? end : pages);
    asm volatile("mfence" ::: "memory");
    itd->transaction[uframe % 8U] =
        ITD_ACTIVE | ((uint32_t)packet->length << 16) |
        (page << ITD_PAGE_SHIFT) | (phys & 0xFFFU) |
        (uframe % 8U + state->uframe_step >= 8U ? ITD_IOC : 0U);
    asm volatile("mfence" ::: "memory");
    struct ehci_itd_slot *slot =
        &state->fifo[(state->fifo_head + state->inflight) % EHCI_ITD_FIFO];
    slot->packet = packet;
    slot->uframe = (uint16_t)uframe;
    state->inflight++;
    state->next_uframe =
        (uint16_t)((uframe + state->uframe_step) % EHCI_UFRAMES);
    return 0;
  }
  return -1;
}

struct usb_isoch_stream *ehci_hcd_isoch_open(
    struct usb_hcd *hcd, struct usb_device *dev, uint8_t endpoint,
    uint16_t max_packet, uint8_t interval) {
  struct ehci_controller *hc = hcd ? hcd->priv : NULL;
  if (!hc || !hc->present || !dev || !dev->connected ||
      dev->speed != USB_SPEED_FULL || !dev->tt_hub || (endpoint & 0x80U) ||
      !(endpoint & 0x0FU) || !max_packet || max_packet > 1023 || interval != 1)
    return NULL;

  struct ehci_isoch_state *state = ehci_isoch_claim(dev);
  if (!state)
    return NULL;
  for (uint32_t i = 0; i < EHCI_ISOCH_PAGES; i++) {
    if (!state->sitds[i]) {
      uint64_t phys = 0;
      void *page = dma_alloc_page_flags(DMA_FLAG_32BIT, &phys);
      if (!page || !phys || phys >= 0x100000000ULL) {
        if (page)
          dma_free_page(page);
        kprintf("%s", ("[EHCI] isochronous descriptor allocation failed\n"));
        /* Pages allocated so far stay with the slot for the next open. */
        __atomic_store_n(&state->stream.dev, NULL, __ATOMIC_RELEASE);
        return NULL;
      }
      state->sitds[i] = page;
      state->sitds_phys[i] = (uint32_t)phys;
    }
    memset(state->sitds[i], 0, 4096);
  }

  state->hc = hc;
  state->max_packet = max_packet;
  state->inflight = 0;
  state->next_frame = 0;
  state->reap_frame = 0;
  state->stopping = false;
  memset(state->packets, 0, sizeof(state->packets));
  uint32_t ep_char = ((uint32_t)(dev->tt_port & 0x7F) << 24) |
                     ((uint32_t)(dev->tt_hub->address & 0x7F) << 16) |
                     ((uint32_t)(endpoint & 0x0F) << 8) |
                     (uint32_t)(dev->address & 0x7F);

  spinlock_acquire(&hc->periodic_lock);
  state->high_speed = false;
  for (uint32_t i = 0; i < EHCI_PERIODIC_FRAME_COUNT; i++) {
    struct ehci_sitd *sitd = ehci_sitd_at(state, i);
    sitd->ep_char = ep_char;
    sitd->back = EHCI_PTR_TERMINATE;
    sitd->next = hc->periodic_list[i];
  }
  asm volatile("mfence" ::: "memory");
  for (uint32_t i = 0; i < EHCI_PERIODIC_FRAME_COUNT; i++)
    ((volatile uint32_t *)hc->periodic_list)[i] = ehci_sitd_entry(state, i);
  state->linked = true;
  asm volatile("mfence" ::: "memory");
  spinlock_release(&hc->periodic_lock);
  ehci_periodic_enable(hc);

  state->stream.hcd_data = state;
  state->stream.endpoint = endpoint;
  __atomic_store_n(&state->stream.active, true, __ATOMIC_RELEASE);
  return &state->stream;
}

int ehci_hcd_isoch_submit(struct usb_hcd *hcd,
                                 struct usb_isoch_stream *stream,
                                 struct usb_isoch_packet *packet) {
  struct ehci_controller *hc = hcd ? hcd->priv : NULL;
  struct ehci_isoch_state *state = stream ? stream->hcd_data : NULL;
  if (!hc || !state || !packet ||
      (!state->high_speed && packet->length > state->max_packet) ||
      packet->buffer_phys + packet->length > 0x100000000ULL)
    return -1;

  spinlock_acquire(&hc->periodic_lock);
  if (!stream->active || state->stopping || !stream->dev->connected) {
    spinlock_release(&hc->periodic_lock);
    return -1;
  }
  if (state->high_speed) {
    int result = ehci_itd_submit_locked(state, packet);
    spinlock_release(&hc->periodic_lock);
    return result;
  }
  ehci_isoch_reap_locked(state);

  /* Queue behind the previous packet, unless the stream is starting or ran
   * dry: the controller may already have fetched the current and next frame. */
  uint32_t now = ehci_current_frame(hc);
  uint32_t frame = state->next_frame;
  uint32_t ahead = ehci_frame_distance(now, frame);
  if (!state->inflight || ahead < 2 || ahead > EHCI_PERIODIC_FRAME_COUNT / 2)
    frame = (now + EHCI_ISOCH_LEAD_FRAMES) % EHCI_PERIODIC_FRAME_COUNT;
  if (state->inflight >= EHCI_ISOCH_MAX_INFLIGHT || state->packets[frame]) {
    spinlock_release(&hc->periodic_lock);
    return -1;
  }

  /* An OUT payload needs one start-split per 188 bytes in consecutive
   * microframes, and no complete-splits. */
  uint32_t phys = (uint32_t)packet->buffer_phys;
  uint32_t splits =
      (packet->length + SITD_SPLIT_BYTES - 1U) / SITD_SPLIT_BYTES;
  struct ehci_sitd *sitd = ehci_sitd_at(state, frame);
  sitd->masks = (1U << splits) - 1U;
  sitd->buffer[0] = phys;
  sitd->buffer[1] = ((phys & ~0xFFFU) + 0x1000U) |
                    (splits > 1 ? SITD_TP_BEGIN : 0U) | splits;
  asm volatile("mfence" ::: "memory");
  sitd->token = ((uint32_t)packet->length << 16) | SITD_TOKEN_ACTIVE;
  asm volatile("mfence" ::: "memory");

  state->packets[frame] = packet;
  if (!state->inflight)
    state->reap_frame = (uint16_t)frame;
  state->inflight++;
  state->next_frame = (uint16_t)((frame + 1) % EHCI_PERIODIC_FRAME_COUNT);
  spinlock_release(&hc->periodic_lock);
  return 0;
}

void ehci_hcd_isoch_poll(struct usb_hcd *hcd,
                                struct usb_isoch_stream *stream) {
  struct ehci_controller *hc = hcd ? hcd->priv : NULL;
  struct ehci_isoch_state *state = stream ? stream->hcd_data : NULL;
  if (!hc || !state)
    return;
  spinlock_acquire(&hc->periodic_lock);
  if (stream->active && !state->stopping) {
    if (state->high_speed)
      ehci_itd_reap_locked(state);
    else
      ehci_isoch_reap_locked(state);
  }
  spinlock_release(&hc->periodic_lock);
}
