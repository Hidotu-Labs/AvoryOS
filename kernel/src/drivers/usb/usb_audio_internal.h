/* Shared by usb_audio.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_USB_USB_AUDIO_INTERNAL_H
#define SRC_DRIVERS_USB_USB_AUDIO_INTERNAL_H

#include "usb_audio.h"
#include "usb.h"
#include "../audio/alsa_emu.h"
#include "../../console/klog.h"
#include "../../apic/lapic_timer.h"
#include <ascension/io/io.h>
#include "../../lock/spinlock.h"
#include "../../lib/string.h"
#include <ascension/mm/dma_alloc.h>
#include <ascension/mm/heap.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include "../../smp/smp.h"
#include "xhci.h"
#define USB_AUDIO_MAX_DEVICES 16
#define USB_AUDIO_DMA_SLOTS 72

struct usb_audio_state {
  spinlock_t lock;
  wait_queue_t wait_queue;
  struct usb_device *dev;
  struct usb_audio_playback_desc desc;
  int card_index;
  bool registered;
  bool attach_pending;
  bool detach_pending;
  bool opened;
  bool running;
  bool stopping;
  bool transitioning;
  bool drain_tail;
  bool refilled; /* usb_audio_poll() ran since the worker last looked */
  struct usb_isoch_stream *stream;
  dma_buffer_t *dma_handle;
  uint8_t *dma_buffer;
  uint64_t dma_phys;
  struct usb_isoch_packet *packets;
  bool packet_active[USB_AUDIO_DMA_SLOTS];
  uint8_t packet_real_frames[USB_AUDIO_DMA_SLOTS];
  uint8_t *software_queue;
  uint32_t queue_read_frame;
  uint32_t queue_write_frame;
  uint32_t queued_frames;
  uint32_t inflight;
  uint64_t hardware_frames;
  uint64_t submitted_packets;
  uint64_t completed_packets;
  uint64_t transfer_errors;
  uint64_t underruns;
  uint64_t short_packets;
  uint8_t last_completion_code;
  uint16_t last_actual_length;
  uint8_t last_error_code;
  uint16_t last_error_actual_length;
};

extern struct usb_audio_state usb_audio_states[USB_AUDIO_MAX_DEVICES];
extern spinlock_t usb_audio_states_lock;
extern bool usb_audio_states_initialized;
extern struct thread *usb_audio_worker_thread;
int usb_audio_set_interface(struct usb_device *dev, uint8_t iface,
                                   uint8_t alternate);

static inline void usb_audio_wake_worker(void) {
  struct thread *worker =
      __atomic_load_n(&usb_audio_worker_thread, __ATOMIC_ACQUIRE);
  if (worker && sched_get_current() != worker)
    sched_wakeup(worker);
}

#endif
