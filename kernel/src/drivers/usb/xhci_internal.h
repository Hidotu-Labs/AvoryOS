/* Shared by xhci.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_USB_XHCI_INTERNAL_H
#define SRC_DRIVERS_USB_XHCI_INTERNAL_H

#include "xhci.h"
#include "../../apic/lapic.h"
#include "../../apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/cpu/isr.h>
#include <ascension/sched/sched.h>
#include "../../drivers/manager/device.h"
#include <ascension/io/io.h>
#include "../../lib/string.h"
#include <ascension/mm/dma_alloc.h>
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "../../smp/smp.h"
#include "../pci/pci.h"
#include "usb.h"
#include "usb_audio.h"
#include "usb_video.h"
#include "usb_kbd.h"
#include "usb_mouse.h"
#include <stddef.h>

#define XHCI_USBCMD 0x00
#define XHCI_USBSTS 0x04
#define XHCI_CMD_RUN (1U << 0)
#define XHCI_CMD_INTE (1U << 2)
#define XHCI_STS_HALTED (1U << 0)
#define XHCI_IMAN_IP (1U << 0)
#define XHCI_IMAN_IE (1U << 1)
#define XHCI_TRB_CYCLE (1U << 0)
#define XHCI_TRB_TYPE(n) ((uint32_t)(n) << 10)
#define XHCI_TRB_LINK 6U
#define XHCI_TRB_DISABLE_SLOT 10U
#define XHCI_TRB_CONFIGURE_ENDPOINT 12U
#define XHCI_TRB_STOP_ENDPOINT 15U
#define XHCI_TRB_NOOP_CMD 23U
#define XHCI_TRB_NORMAL 1U
#define XHCI_TRB_IOC (1U << 5)
#define XHCI_TRB_ISP (1U << 2)
#define XHCI_PORTSC 0x400
#define XHCI_PORT_CCS (1U << 0)
#define XHCI_PORT_PED (1U << 1)
#define XHCI_PORT_PP (1U << 9)
#define XHCI_PORT_SPEED(s) (((s) >> 10) & 0xFU)
#define XHCI_PORT_CHANGE_MASK (0x7FU << 17)
#define XHCI_COMPLETION_SUCCESS 1U
#define XHCI_COMPLETION_SHORT_PACKET 13U
/* Wall-clock bound for polls that wait on hardware.  A count of io_wait()
   iterations is meaningless on real silicon: 5,000,000 port-0x80 writes take
   seconds, so a single NAKing device used to stall boot for ~15s.  Every wait
   is bounded by elapsed milliseconds instead. */
#define XHCI_WAIT_MS 500

/* Intel chipsets that carry both EHCI and xHCI (7 to 9 series: Panther Point,
 * Lynx Point) wire their USB 3 connectors to either controller through a mux in
 * the xHCI function's config space. Reset, and most firmware, leaves it on EHCI:
 * the connector then works at USB 2 speed through EHCI while every xHCI port
 * reads as empty. The *PRM masks say which ports the board lets us move. */
#define XHCI_INTEL_XUSB2PR 0xD0    /* USB 2 pairs: 1 = xHCI */
#define XHCI_INTEL_XUSB2PRM 0xD4
#define XHCI_INTEL_USB3_PSSEN 0xD8 /* SuperSpeed pairs: 1 = enabled */
#define XHCI_INTEL_USB3PRM 0xDC

static void xhci_wait_event_dispatch(struct xhci_controller *hc);
static void xhci_wait_unlock(uint8_t *busy);

extern struct xhci_controller *xhci_controllers[XHCI_MAX_CONTROLLERS];
extern int controller_count;
extern const char *last_probe_failure;
extern const char *last_dma_object;
extern bool last_ac64;
extern const char *last_dma_layer;
extern uint32_t last_dma_flags;
extern uint64_t last_dma_phys;
int xhci_pm_probe(struct device *dev);
bool xhci_pci_prepare(struct pci_device *pci);
bool xhci_wait32(volatile void *base, uint32_t offset, uint32_t mask,
                        uint32_t expected);
void xhci_delay_ms(uint32_t ms);
void xhci_wait_event_or_relax(struct xhci_controller *hc,
                                     uint64_t seen_seq);
void xhci_legacy_handoff(struct xhci_controller *hc,
                                uint32_t hccparams1);
bool xhci_intel_has_mux(const struct pci_device *pci);
bool xhci_intel_route_ports(struct pci_device *pci, bool to_xhci);
bool xhci_halt_reset(struct xhci_controller *hc);
bool xhci_alloc_runtime(struct xhci_controller *hc);
bool xhci_start(struct xhci_controller *hc);
int xhci_pm_suspend(struct device *dev);
int xhci_pm_resume(struct device *dev);
uint32_t xhci_drain_events(struct xhci_controller *hc,
                                  uint64_t awaited_command);
bool xhci_submit_command(struct xhci_controller *hc, uint64_t parameter,
                                uint32_t status, uint32_t control,
                                uint8_t *slot_id);
enum usb_speed xhci_usb_speed(uint8_t speed_id);
int xhci_prepare_device(struct usb_hcd *hcd, struct usb_device *dev);
int xhci_address_device(struct usb_hcd *hcd, struct usb_device *dev,
                               uint8_t requested_address);
bool xhci_set_endpoint_dequeue(struct xhci_controller *hc,
                                      uint8_t slot_id, uint8_t dci,
                                      uint64_t dequeue_phys, uint8_t cycle);
bool xhci_recover_endpoint(struct xhci_controller *hc, uint8_t slot_id,
                                  uint8_t dci, uint64_t dequeue_phys,
                                  uint8_t cycle);
int xhci_control_device(struct usb_hcd *hcd, struct usb_device *dev,
                               struct usb_control_request *req, void *data,
                               uint16_t len);
void xhci_parse_protocols(struct xhci_controller *hc, uint32_t hcc1);
bool xhci_reset_port(struct xhci_controller *hc, uint8_t port);
void xhci_enumerate_ports(struct xhci_controller *hc);
void xhci_power_ports(struct xhci_controller *hc);
uint8_t xhci_bulk_max_dci(struct xhci_controller *hc,
                                 struct usb_device *dev, uint8_t current);
uint8_t xhci_endpoint_max_dci(struct xhci_controller *hc,
                                     struct usb_device *dev);
int xhci_hub_configure(struct usb_hcd *hcd, struct usb_device *hub,
                              uint8_t nports, bool multi_tt,
                              uint8_t tt_think_time);
struct usb_bulk_pipe *xhci_bulk_open(struct usb_hcd *hcd,
                                            struct usb_device *dev,
                                            uint8_t endpoint,
                                            uint16_t max_packet,
                                            uint8_t max_burst);
int xhci_bulk_transfer(struct usb_hcd *hcd, struct usb_bulk_pipe *pipe,
                              void *buf, uint64_t phys, uint32_t len,
                              uint32_t *actual, uint32_t timeout_ms);
int xhci_bulk_clear_halt(struct usb_hcd *hcd,
                                struct usb_bulk_pipe *pipe);
void xhci_bulk_close(struct usb_hcd *hcd, struct usb_bulk_pipe *pipe);
void xhci_remove_device(struct usb_hcd *hcd, struct usb_device *dev);
void xhci_service_ports(struct xhci_controller *hc);
int xhci_interrupt_submit(struct xhci_controller *hc,
                                 struct xhci_interrupt_state *state);
struct usb_interrupt_pipe *xhci_interrupt_open(
    struct usb_hcd *hcd, struct usb_device *dev, uint8_t endpoint,
    uint16_t max_packet, uint8_t interval, void *buffer,
    uint64_t buffer_phys);
bool xhci_interrupt_completed(struct usb_hcd *hcd,
                                     struct usb_interrupt_pipe *pipe);
int xhci_interrupt_resubmit(struct usb_hcd *hcd,
                                   struct usb_interrupt_pipe *pipe);
void xhci_interrupt_cancel(struct usb_hcd *hcd,
                                  struct usb_interrupt_pipe *pipe);
struct usb_isoch_stream *xhci_isoch_open(
    struct usb_hcd *hcd, struct usb_device *dev, uint8_t endpoint,
    uint16_t max_packet, uint8_t interval);
struct usb_isoch_stream *
xhci_isoch_open_in(struct usb_hcd *hcd, struct usb_device *dev,
                   const struct usb_isoch_endpoint *ep);
bool xhci_wait_lock(uint8_t *busy);
void xhci_isoch_finish_pending(struct xhci_isoch_state *state);
void xhci_irq(struct registers *regs);
extern wait_queue_t xhci_port_wait;
extern bool xhci_port_worker_started;
void xhci_port_worker(void);
bool xhci_probe(struct pci_device *pci);

static inline uint32_t mmio_read32(volatile void *base, uint32_t offset) {
  return *(volatile uint32_t *)((volatile uint8_t *)base + offset);
}

static inline void mmio_write32(volatile void *base, uint32_t offset,
                                uint32_t value) {
  *(volatile uint32_t *)((volatile uint8_t *)base + offset) = value;
}

static inline void mmio_write64(volatile void *base, uint32_t offset,
                                uint64_t value) {
  *(volatile uint64_t *)((volatile uint8_t *)base + offset) = value;
}

static inline bool xhci_alloc_page(struct xhci_controller *hc, void **virt,
                            uint64_t *phys) {
  uint32_t flags = hc->ac64 ? DMA_FLAG_ANYWHERE : DMA_FLAG_32BIT;
  *virt = dma_alloc_page_flags(flags, phys);
  return *virt != NULL && ((*phys & 0xFFFU) == 0);
}

static inline bool xhci_noop_command(struct xhci_controller *hc) {
  return xhci_submit_command(hc, 0, 0, XHCI_TRB_TYPE(XHCI_TRB_NOOP_CMD),
                             NULL);
}

static inline uint32_t *xhci_context(void *base, uint8_t index, bool context_64) {
  return (uint32_t *)((uint8_t *)base + index * (context_64 ? 64U : 32U));
}

static inline uint32_t xhci_port_neutral(uint32_t portsc) {
  return portsc & (XHCI_PORT_CCS | (1U << 3) | (0xFU << 10) |
                   XHCI_PORT_PP | (3U << 14) | (7U << 25));
}

static inline void xhci_wait_unlock(uint8_t *busy) {
  __atomic_clear(busy, __ATOMIC_RELEASE);
  sched_hold_exit();
}

static inline void xhci_wait_event_dispatch(struct xhci_controller *hc) {
  while (__atomic_load_n(&hc->event_dispatching, __ATOMIC_ACQUIRE))
    io_wait();
}

#endif
