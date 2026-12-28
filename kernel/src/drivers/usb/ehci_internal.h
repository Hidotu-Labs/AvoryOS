/* Shared by ehci.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_USB_EHCI_INTERNAL_H
#define SRC_DRIVERS_USB_EHCI_INTERNAL_H

#include "ehci.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/cpu/irq.h>
#include <ascension/sched/sched.h>
#include <ascension/io/io.h>
#include "../../lib/string.h"
#include <ascension/mm/dma_alloc.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "../pci/pci.h"
#include "usb.h"
#include "usb_kbd.h"
#include "usb_mouse.h"
#include "usb_video.h"
#include <stddef.h>

// Periodic Schedule
//
// Every frame-list entry reads: iTDs and siTDs of the open isochronous streams, then
// the interrupt QHs.  The QH chain is shared by the frames that poll it, so
// siTDs, which are private to one frame, must come first.

#define EHCI_INT_FRAME_STEP 4 // Every interrupt QH is polled each 4 ms

extern struct ehci_int_pipe int_pipes[EHCI_MAX_INT_PIPES];
extern int int_pipe_count;
extern struct ehci_isoch_state isoch_streams[EHCI_MAX_ISOCH_STREAMS];
void ehci_sleep_or_relax(uint32_t ms);
void ehci_delay_ms(uint32_t ms);
bool ehci_async_lock(struct ehci_controller *hc);
void ehci_bios_handover(struct ehci_controller *hc);
void ehci_controller_reset(struct ehci_controller *hc);
void ehci_init_schedule(struct ehci_controller *hc);
void ehci_reset_port(struct ehci_controller *hc, uint8_t port);
void ehci_async_doorbell(struct ehci_controller *hc);
void ehci_fill_qh_ep(struct ehci_qh *qh, uint8_t addr, uint8_t ep_num,
                            enum usb_speed speed, uint16_t mps,
                            bool is_control, struct usb_device *tt_hub,
                            uint8_t tt_port, uint8_t s_mask, uint8_t c_mask);
int ehci_hcd_control_transfer(struct usb_hcd *hcd, uint8_t addr,
                                     struct usb_control_request *req,
                                     void *data, uint16_t len,
                                     enum usb_speed speed);
void ehci_clear_tt_buffer(struct ehci_controller *hc,
                                 struct usb_device *dev, uint8_t endpoint,
                                 bool control);
int ehci_hcd_control_device(struct usb_hcd *hcd, struct usb_device *dev,
                                   struct usb_control_request *req, void *data,
                                   uint16_t len);
uint32_t ehci_isoch_entry(struct ehci_isoch_state *state,
                                 uint32_t frame);
volatile uint32_t *ehci_periodic_slot(struct ehci_controller *hc,
                                             uint32_t frame, uint32_t entry);
void ehci_periodic_quiesce(struct ehci_controller *hc);
struct usb_interrupt_pipe *ehci_hcd_interrupt_open(
    struct usb_hcd *hcd, struct usb_device *dev, uint8_t endpoint,
    uint16_t max_packet, uint8_t interval, void *buffer, uint64_t buffer_phys);
bool ehci_hcd_interrupt_completed(struct usb_hcd *hcd,
                                         struct usb_interrupt_pipe *usb_pipe);
int ehci_hcd_interrupt_resubmit(struct usb_hcd *hcd,
                                       struct usb_interrupt_pipe *usb_pipe);
void ehci_hcd_interrupt_cancel(struct usb_hcd *hcd,
                                      struct usb_interrupt_pipe *usb_pipe);
struct usb_isoch_stream *
ehci_hcd_isoch_open_in(struct usb_hcd *hcd, struct usb_device *dev,
                       const struct usb_isoch_endpoint *ep);
struct usb_isoch_stream *ehci_hcd_isoch_open(
    struct usb_hcd *hcd, struct usb_device *dev, uint8_t endpoint,
    uint16_t max_packet, uint8_t interval);
int ehci_hcd_isoch_submit(struct usb_hcd *hcd,
                                 struct usb_isoch_stream *stream,
                                 struct usb_isoch_packet *packet);
void ehci_hcd_isoch_poll(struct usb_hcd *hcd,
                                struct usb_isoch_stream *stream);

static inline void ehci_async_unlock(struct ehci_controller *hc) {
  __atomic_clear(&hc->async_busy, __ATOMIC_RELEASE);
  sched_hold_exit();
}

/* Pause between two looks at a running transfer. Most finish within a couple
 * of milliseconds, where sleeping a tick at a time would cost throughput. */
static inline void ehci_poll_pause(uint64_t start_ms) {
  if (lapic_timer_get_ms() - start_ms < 2)
    hal_cpu_relax();
  else
    ehci_sleep_or_relax(1);
}

static inline uint32_t ehci_read_cap32(struct ehci_controller *hc,
                                       uint32_t reg) {
  return *(volatile uint32_t *)(hc->cap_base + reg);
}

static inline uint32_t ehci_read_op(struct ehci_controller *hc, uint32_t reg) {
  return *(volatile uint32_t *)(hc->op_base + reg);
}

static inline void ehci_write_op(struct ehci_controller *hc, uint32_t reg,
                                 uint32_t val) {
  *(volatile uint32_t *)(hc->op_base + reg) = val;
}

static inline struct ehci_sitd *ehci_sitd_at(struct ehci_isoch_state *state,
                                      uint32_t frame) {
  return &state->sitds[frame / EHCI_SITDS_PER_PAGE]
                      [frame % EHCI_SITDS_PER_PAGE];
}

static inline uint32_t ehci_sitd_entry(struct ehci_isoch_state *state,
                                uint32_t frame) {
  return (state->sitds_phys[frame / EHCI_SITDS_PER_PAGE] +
          (frame % EHCI_SITDS_PER_PAGE) * (uint32_t)sizeof(struct ehci_sitd)) |
         EHCI_PTR_SITD;
}

static inline struct ehci_itd *ehci_itd_at(struct ehci_isoch_state *state,
                                    uint32_t frame) {
  return &state->itds[frame / EHCI_ITDS_PER_PAGE][frame % EHCI_ITDS_PER_PAGE];
}

static inline volatile uint32_t *ehci_isoch_link(struct ehci_isoch_state *state,
                                          uint32_t frame) {
  return state->high_speed ? &ehci_itd_at(state, frame)->next
                           : &ehci_sitd_at(state, frame)->next;
}

#endif
