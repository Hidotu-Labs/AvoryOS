/* Shared by hda.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_AUDIO_HDA_INTERNAL_H
#define SRC_DRIVERS_AUDIO_HDA_INTERNAL_H

#include "hda.h"
#include "audio_dsp.h"
#include "hal/hal.h"
#include "arch/uaccess.h"
#include "lock/spinlock.h"
#include <ascension/apic/ioapic.h>
#include "../../apic/lapic.h"
#include "../../apic/lapic_timer.h"
#include "../../console/console.h"
#include "../../console/klog.h"
#include <ascension/cpu/irq.h>
#include <ascension/cpu/isr.h>
#include "../../fb/framebuffer.h"
#include <ascension/fs/vfs.h>
#include <ascension/fs/sysfs_pci.h>
#include <ascension/io/io.h>
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include "../manager/device.h"
#include "../pci/pci.h"
#include "../pci/pci_irq.h"

// Cyclic DMA ring.  The whole ring is hardware look-ahead: every byte written
// is only audible once the ring has drained behind it, so keep it to a few
// short periods (16 x 2 KiB = 32 KiB, ~171 ms @ 48 kHz 16-bit stereo).
// Keep 10.7-ms completion IRQs while tolerating delayed IRQ service under load.
#define HDA_BDL_ENTRIES 16
#define HDA_BUFFER_SIZE 2048 // one period: ~10.7 ms @ 48 kHz / ~11.6 ms @ 44.1 kHz
#define HDA_HW_BYTES    (HDA_BDL_ENTRIES * HDA_BUFFER_SIZE)

// Cap on bytes in flight (software ring + DMA ring).  hda_write_pcm() blocks at
// this point instead of letting an application fill the whole staging ring, so
// queued audio cannot run seconds ahead of the DAC.  8 x 2 KiB ≈ 85 ms.
#define HDA_DEFAULT_QUEUE_BYTES (8 * HDA_BUFFER_SIZE)

#define HDA_RING_SIZE   (512 * 1024) // staging ring; latency bounded by the queue cap

// Playback health counters, reported by /proc/asound/hda.
struct hda_stats_def {
    uint64_t irqs;
    uint64_t starts;
    uint64_t underruns;      // descriptors that played some silence
    uint64_t fifo_errors;    // controller could not fetch samples in time
    uint64_t desc_errors;
    uint64_t lpib_backsteps; // position register read lower than before
    uint64_t missed_laps;    // whole DMA revolutions without service
    uint64_t reset_timeouts;
};

extern volatile uint8_t *hda_base;
extern bool hda_present;
extern bool hda_s3_suspended;
extern bool hda_s3_was_playing;
extern bool hda_s3_failed;
extern uint8_t hda_iss;
extern uint32_t hda_stream_offset;
extern uint8_t active_codec;
extern uint8_t active_dac_nid;
extern uint8_t active_pin_nid;
extern uint8_t active_afg_nid;
extern bool hda_route_valid;
extern uint32_t active_dac_pcm_caps;
extern uint32_t current_sample_rate;
extern uint8_t  current_channels;
extern uint8_t  current_bits;
extern uint64_t hda_bdl_phys;
extern uint8_t *hda_buffers[HDA_BDL_ENTRIES];
extern volatile uint32_t hda_underflow_count;
extern volatile uint32_t hda_dma_pending;
extern uint16_t hda_slot_bytes[HDA_BDL_ENTRIES];
extern volatile uint32_t hda_last_lpib;
extern volatile uint64_t hda_lpib_pos;
extern volatile uint64_t hda_refill_pos;
extern volatile uint8_t  hda_playing_desc;
extern uint32_t hda_queue_base;
extern uint32_t hda_safety_scale;
extern volatile uint64_t hda_last_underrun_ms;
extern uint32_t hda_last_grow_ms;
extern volatile uint32_t hda_queue_limit;
extern struct hda_stats_def hda_stats;
extern uint8_t hda_dac_gain, hda_pin_gain;
extern uint8_t *hda_ring;
extern volatile uint32_t ring_tail;
extern volatile uint32_t ring_count;
extern volatile bool hda_is_playing;
extern volatile uint64_t total_played_bytes;
extern volatile uint32_t total_played_blocks;
extern wait_queue_t hda_wait_queue;
extern spinlock_t hda_stream_lock;
extern void (*hda_tick_callback)(void);
void hda_flush_samples(const void *data, uint32_t bytes);
uint32_t hda_exec_verb(uint8_t codec, uint8_t nid, uint16_t verb, uint8_t param);
uint32_t hda_exec_verb_16(uint8_t codec, uint8_t nid, uint8_t verb, uint16_t param);
uint16_t hda_compute_format(uint32_t rate, uint8_t channels, uint8_t bits);
bool hda_program_stream(void);
void hda_apply_format(uint32_t rate, uint8_t channels, uint8_t bits);
void hda_apply_queue_limit(void);
void hda_start_stream(void);
void hda_service_descriptors(void);
void hda_isr(struct registers *regs);
bool hda_setup_codec(void);
int hda_suspend_for_s3(void);
uint32_t hda_write_pcm(const void *buffer, uint32_t bytes, uint32_t rate, uint8_t channels, uint8_t bits);
uint32_t hda_get_delay_bytes(void);
uint32_t hda_get_free_bytes(void);
uint32_t hda_get_queue_limit(void);
void hda_reset_stream(void);

static inline uint16_t hda_read16(uint32_t reg) {
    return *(volatile uint16_t *)(hda_base + reg);
}

static inline uint32_t hda_read32(uint32_t reg) {
    return *(volatile uint32_t *)(hda_base + reg);
}

static inline void hda_write16(uint32_t reg, uint16_t val) {
    *(volatile uint16_t *)(hda_base + reg) = val;
}

static inline void hda_write32(uint32_t reg, uint32_t val) {
    *(volatile uint32_t *)(hda_base + reg) = val;
}

static inline uint8_t hda_sd_read8(uint32_t reg) {
    return *(volatile uint8_t *)(hda_base + hda_stream_offset + reg);
}

static inline void hda_sd_write8(uint32_t reg, uint8_t val) {
    *(volatile uint8_t *)(hda_base + hda_stream_offset + reg) = val;
}

// Clear RUN and wait for the DMA engine to stop.
static inline void hda_stop_dma(void) {
    uint8_t ctl = hda_sd_read8(HDA_SD_CTL);
    hda_sd_write8(HDA_SD_CTL, ctl & ~HDA_SD_CTL_RUN);
    for (int i = 0; i < 300 && (hda_sd_read8(HDA_SD_CTL) & HDA_SD_CTL_RUN); i++)
        io_wait();
}

// Unmute the output amplifiers on the route at 0 dB, left and right.
static inline void hda_apply_gain(void) {
    hda_exec_verb_16(active_codec, active_pin_nid, 0x3, 0xB000 | hda_pin_gain);
    hda_exec_verb_16(active_codec, active_dac_nid, 0x3, 0xB000 | hda_dac_gain);
}

#endif
