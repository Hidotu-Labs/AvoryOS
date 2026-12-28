#ifndef DRIVERS_USB_XHCI_H
#define DRIVERS_USB_XHCI_H

#include "../pci/pci.h"
#include "usb.h"
#include "../../lock/spinlock.h"
#include <ascension/sched/wait.h>
#include <stdbool.h>
#include <stdint.h>

#define XHCI_MAX_CONTROLLERS 4
#define XHCI_RING_TRBS 256

struct xhci_trb {
  uint64_t parameter;
  uint32_t status;
  uint32_t control;
} __attribute__((packed, aligned(16)));

struct xhci_erst_entry {
  uint64_t base;
  uint32_t size;
  uint32_t reserved;
} __attribute__((packed));

struct xhci_slot {
  bool enabled;
  bool removal_pending;
  struct usb_device *device;
  uint8_t id;
  uint8_t port;
  enum usb_speed speed;
  uint16_t ep0_max_packet;
  void *output_context;
  uint64_t output_context_phys;
  void *input_context;
  uint64_t input_context_phys;
  struct xhci_trb *ep0_ring;
  uint64_t ep0_ring_phys;
  uint16_t ep0_enqueue;
  uint8_t ep0_cycle;
  void *control_buffer;
  uint64_t control_buffer_phys;
  uint32_t isoch_quarantined_mask;
  volatile uint32_t isoch_transition;
};

#define XHCI_MAX_INTERRUPT_PIPES 16
#define XHCI_MAX_ISOCH_STREAMS 8
#define XHCI_ISOCH_RING_TRBS (XHCI_RING_TRBS - 1)
struct xhci_interrupt_state {
  struct usb_interrupt_pipe pipe;
  struct xhci_trb *ring;
  uint64_t ring_phys;
  uint16_t enqueue;
  uint8_t cycle;
  uint8_t endpoint_id;
  uint64_t expected_trb;
  uint8_t completion_code;
  bool completed;
  volatile bool needs_resubmit;
  uint64_t completions;
  uint32_t pipe_errors;
  /* Verbose per-pipe tracing counters, reported at /proc/usb. */
  uint32_t submitted;      // Normal TRBs placed on the ring
  uint32_t doorbell_rings; // Doorbell writes for this endpoint
  uint32_t resubmits;      // Resubmissions after a completion
  uint32_t completions_ok;    // Completion code 1 (Success)
  uint32_t completions_short; // Completion code 13 (Short Packet)
  uint32_t errors;            // Any other completion code
  uint32_t logged_events;     // Transfer events logged so far
  uint32_t orphan_events;     // Transfer events with no matching TRB
  uint32_t last_residual;     // Residual bytes of the last transfer event
  uint32_t last_length;       // buffer_len - residual of the last event
  uint32_t last_event_status; // Raw status dword of the last event
  uint32_t last_event_control;// Raw control dword of the last event
};

struct xhci_isoch_state {
  struct usb_isoch_stream stream;
  struct xhci_trb *ring;
  uint64_t ring_phys;
  uint16_t enqueue;
  uint8_t cycle;
  uint8_t endpoint_id;
  uint16_t max_packet;
  uint8_t max_burst; /* Packets per burst, less one */
  uint8_t interval;
  uint32_t interval_bytes; /* Largest TD: the bytes of one service interval */
  struct usb_isoch_packet * volatile packets[XHCI_ISOCH_RING_TRBS];
  uint32_t submitted;
  uint32_t completed;
  uint32_t errors;
  uint32_t cancellations;
  uint32_t ring_empty; /* Ring Underrun/Overrun: nothing queued in time */
  uint32_t doorbells;
  volatile uint32_t submitting;
  volatile uint32_t reserved;
  bool quarantined;
  volatile bool stopping;
  volatile bool disconnected;
  /* A Missed Service Error was reported: the controller skipped TDs, which get
   * no event of their own. The next completion retires them. */
  volatile bool skipped;
};

/* Bulk endpoint state.  A transfer is one TD of at most XHCI_BULK_MAX_TRBS
 * Normal TRBs (each within one 64 KiB window).  The owning caller waits on
 * `waiting`/`done`, which the event dispatcher sets when a TRB of the TD
 * reports completion. */
#define XHCI_MAX_BULK_PIPES 4
#define XHCI_BULK_MAX_TRBS 32
#define XHCI_BULK_CHUNK_BYTES 65536U
#define XHCI_BULK_CC_CANCELLED 0xFFU
struct xhci_bulk_state {
  struct usb_bulk_pipe pipe;
  struct xhci_trb *ring;
  uint64_t ring_phys;
  uint16_t enqueue;
  uint8_t cycle;
  uint8_t slot_id;
  uint8_t dci;
  uint8_t max_burst;
  uint16_t td_count;
  uint64_t td_phys[XHCI_BULK_MAX_TRBS];
  uint32_t td_len[XHCI_BULK_MAX_TRBS];
  volatile bool waiting;
  volatile bool done;
  volatile uint8_t cc;
  volatile uint32_t residual;
  volatile uint16_t event_index;
  uint32_t stalls;
  uint32_t timeouts;
  uint32_t completions;
};

struct xhci_controller {
  struct pci_device *pci;
  volatile uint8_t *cap;
  volatile uint8_t *op;
  volatile uint8_t *runtime;
  volatile uint32_t *doorbells;
  uint64_t mmio_phys;
  uint16_t version;
  uint8_t cap_length;
  uint8_t max_slots;
  uint8_t max_ports;
  uint16_t max_interrupters;
  uint16_t scratchpad_count;
  bool context_64;
  bool ac64;
  bool running;
  volatile bool suspending;
  bool suspended;
  /* Suppress commands while S3 recovery invalidates controller-owned slots. */
  volatile bool recovering;
  volatile bool enumerating;
  /* Set at the very end of probe, once the hcd operations are installed and
   * the initial port scan is done. Until then the IRQ handler and watchdog
   * must not enumerate ports: an early event (QEMU can keep the MSI-X vector
   * "used" across a guest reboot, so interrupts may work as soon as MSI-X is
   * enabled) otherwise enumerated against a half-built driver, failed every
   * device and left its port claimed -- no keyboard or mouse that boot. */
  volatile bool probed;
  volatile uint32_t pm_activity;
  /* Bitmap of ports whose Supported Protocol capability says USB3.  A port's
   * speed field reads 0 until a SuperSpeed link trains, so the reset type
   * (warm reset vs bus reset) must come from the protocol, not the speed. */
  uint8_t usb3_ports[32];
  struct usb_hcd hcd;
  struct xhci_slot slots[256];
  struct xhci_interrupt_state interrupt_pipes[XHCI_MAX_INTERRUPT_PIPES];
  struct xhci_isoch_state isoch_streams[XHCI_MAX_ISOCH_STREAMS];
  /* An isochronous event arrived; the interrupt handler refills the stream. */
  volatile bool isoch_event;
  struct xhci_bulk_state bulk_pipes[XHCI_MAX_BULK_PIPES];
  uint32_t pending_ports;
  uint32_t connected_ports;
  /* Bounded late-enumeration attempts for ports that only report their
   * attached device some time after the host reset (real controllers can
   * take hundreds of milliseconds; QEMU reports the connection instantly). */
  uint16_t late_rescan_attempts;

  void *dcbaa;
  uint64_t dcbaa_phys;
  void *scratchpad_array;
  uint64_t scratchpad_array_phys;
  struct xhci_trb *command_ring;
  uint64_t command_ring_phys;
  uint16_t command_enqueue;
  uint8_t command_cycle;

  struct xhci_trb *event_ring;
  uint64_t event_ring_phys;
  uint16_t event_dequeue;
  uint8_t event_cycle;
  /* Event-ring access is shared by the ISR, the timer watchdog and control
   * transfer waiters.  Without this lock two drainers can consume the same
   * event and skip the next one, which loses control-transfer completions
   * (random enumeration failures) and interrupt reports. */
  spinlock_t event_lock;
  wait_queue_t event_wq;
  /* Counts events copied from the ring but not fully dispatched. A stop path
   * waits for this to reach zero before returning packet ownership. */
  volatile uint32_t event_dispatching;
  /* Command-ring submission is shared by thread context (probes, HID LED
   * reports) and IRQ context (silent-endpoint recovery and the GET_REPORT
   * fallback).  The ring cursor and the completion wait are not reentrant. */
  uint8_t command_busy; /* xhci_wait_lock: never held with IRQs masked */
  /* EP0 transfers share one control buffer and one TRB ring per slot.  A
   * thread-context control transfer can overlap the IRQ-driven GET_REPORT
   * fallback, so the whole transfer is serialized per controller. */
  uint8_t control_busy; /* xhci_wait_lock: never held with IRQs masked */
  /* Serialises bulk TD construction, waiting and endpoint recovery across
   * pipes.  Never taken from the interrupt path. */
  uint8_t bulk_busy; /* xhci_wait_lock: never held with IRQs masked */
  struct xhci_erst_entry *erst;
  uint64_t erst_phys;

  struct pci_msix msix;
  struct pci_msi msi;
  uint8_t irq_vector;
  bool msix_enabled;
  bool msi_enabled;
  bool irq_reported;
  uint64_t commands_submitted;
  uint64_t commands_completed;
  uint64_t events_seen;
  uint64_t ring_wraps;
  uint64_t interrupts;
  uint64_t timeouts;
  /* Transfer-event tracing.  A configured-but-silent interrupt endpoint leaves
   * no other trace, so every transfer event (matched or orphaned) is counted
   * and the last one is kept for /proc/usb. */
  uint64_t transfer_events;
  uint64_t orphan_transfer_events;
  uint64_t irq_count;
  uint32_t last_transfer_event_status;
  uint32_t last_transfer_event_control;
  uint64_t last_transfer_event_parameter;
  /* EP0 transfer events are tracked separately: the shared last_transfer_*
   * fields are overwritten by interrupt transfers on other endpoints, which
   * made control transfers time out whenever a keyboard/mouse was active.
   * The event lock protects this state, including the data-stage residual
   * that must survive the following status-stage event. */
  uint64_t last_ep0_event_trb;
  uint64_t ep0_data_trb;
  uint32_t ep0_data_residual;
  uint8_t last_ep0_event_code;
  uint32_t ep0_events_logged;
  uint32_t transfer_events_logged;
  uint32_t debug_ep0_logs;
  volatile uint64_t last_command_trb;
  volatile uint8_t last_completion_code;
  volatile uint8_t last_command_slot;
  volatile uint64_t last_transfer_trb;
  volatile uint8_t last_transfer_code;
  const char *debug_stage;
  uint32_t debug_usbcmd;
  uint32_t debug_usbsts;
  uint32_t debug_portsc[256];
  uint8_t debug_port_result[256];
  uint8_t debug_last_port;
  uint8_t debug_last_slot;
  uint8_t debug_last_command_type;
  uint8_t debug_last_ep0_request;
  uint16_t debug_last_ep0_value;
  uint16_t debug_last_ep0_length;
  uint8_t debug_ep0_data[8];
};

void xhci_init(void);
/* Before reboot or power-off: stop the controllers and give the ports they
 * share with EHCI back to it. */
void xhci_shutdown(void);
void xhci_msix_watchdog(void);
void xhci_diag(struct usb_diag *d);
/* Per-pipe state for a generic (xHCI) interrupt pipe: endpoint state from the
 * output device context, submit/doorbell/completion counters and the last
 * transfer event.  Used by /proc/usb_mouse so one short read is decisive. */
void xhci_interrupt_pipe_diag(struct usb_diag *d,
                              struct usb_interrupt_pipe *pipe);
bool xhci_interrupt_pipe_healthy(const struct usb_interrupt_pipe *pipe);
int xhci_get_controller_count(void);
int xhci_get_matched_count(void);
const char *xhci_get_last_probe_failure(void);
const char *xhci_get_last_dma_object(void);
bool xhci_get_last_ac64(void);
const char *xhci_get_last_dma_layer(void);
uint32_t xhci_get_last_dma_flags(void);
uint64_t xhci_get_last_dma_phys(void);
struct xhci_controller *xhci_get_controller(int index);
bool xhci_phase2_stress(uint32_t reset_cycles, uint32_t command_count);

#endif
