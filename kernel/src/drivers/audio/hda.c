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
#define HDA_MIN_QUEUE_BYTES     (HDA_HW_BYTES + HDA_BUFFER_SIZE)

#define HDA_RING_SIZE   (512 * 1024) // staging ring; latency bounded by the queue cap

// Hardware PCI & Base MMIO
static struct pci_device *hda_pci = NULL;
static volatile uint8_t *hda_base = NULL;
static bool hda_present = false;
static bool hda_s3_suspended = false;
static bool hda_s3_was_playing = false;
static bool hda_s3_failed = false;
static uint8_t hda_iss = 0;  // Input Streams count
static uint8_t hda_oss = 0;  // Output Streams count
static uint32_t hda_stream_offset = 0; // Stream 0 MMIO offset

// Active Codec & Widget Route
static uint8_t active_codec = 0;
static uint8_t active_dac_nid = 0;
static uint8_t active_pin_nid = 0;
static uint8_t active_afg_nid = 0;
static bool hda_route_valid = false;
static uint32_t active_dac_pcm_caps = 0; // HDA_PARAM_PCM_SIZE_RATE of the DAC

// Active Stream Format
static uint32_t current_sample_rate = 48000;
static uint8_t  current_channels = 2;
static uint8_t  current_bits = 16;

// DMA Structures
static struct hda_bdl_entry *hda_bdl = NULL;
static uint64_t hda_bdl_phys = 0;
static uint8_t *hda_buffers[HDA_BDL_ENTRIES];
static uint64_t hda_buffers_phys[HDA_BDL_ENTRIES];
static volatile uint32_t hda_underflow_count = 0;
// Real audio bytes sitting in the DMA ring that have not played out yet, plus
// per-slot accounting so silence padding never inflates the delay figure.
static volatile uint32_t hda_dma_pending = 0;
static uint16_t hda_slot_bytes[HDA_BDL_ENTRIES];

// LPIB-driven DMA bookkeeping.  hda_lpib_pos counts bytes played since the
// stream started, hda_refill_pos counts descriptors reprogrammed since then,
// and hda_last_lpib is the raw ring offset at the previous service call.
static volatile uint32_t hda_last_lpib = 0;
static volatile uint64_t hda_lpib_pos = 0;
static volatile uint64_t hda_refill_pos = 0;
static volatile uint8_t  hda_playing_desc = 0;

// Adaptive queue headroom.  After an underrun the cap doubles so a starved
// application can stay further ahead, then decays back once playback has been
// clean for a while.  Keeps idle latency low without sizzling under load.
#define HDA_SAFETY_MAX_SCALE 4
#define HDA_MAX_QUEUE_BYTES  (128 * 1024)
static uint32_t hda_queue_base = HDA_DEFAULT_QUEUE_BYTES;
static uint32_t hda_safety_scale = 1;
static volatile uint64_t hda_last_underrun_ms = 0;
static uint32_t hda_last_grow_ms = 0;
static volatile uint32_t hda_queue_limit = HDA_DEFAULT_QUEUE_BYTES;

// Kernel Audio Ring Buffer
static uint8_t *hda_ring = NULL;
static volatile uint32_t ring_head = 0;
static volatile uint32_t ring_tail = 0;
static volatile uint32_t ring_count = 0;
static volatile bool hda_is_playing = false;
static bool hda_autostart = true;
static volatile uint64_t total_played_bytes = 0;
static volatile uint32_t total_played_blocks = 0;

// Wait Queue for blocking writes & poll
static wait_queue_t hda_wait_queue;
/* Shared by producers on every CPU and the completion IRQ. */
static spinlock_t hda_stream_lock = SPINLOCK_INIT;
// Invoked from the ISR so upper layers can refill the queue (ALSA mmap path).
static void (*hda_tick_callback)(void) = NULL;
static void hda_start_stream(void);

static int hda_dm_probe(struct device *dev);
static int hda_dm_suspend(struct device *dev);
static int hda_dm_resume(struct device *dev);

static struct device_id hda_device_ids[] = {
    {.type = ID_PCI,
     .pci = {.match_class = true, .class = 0x04, .subclass = 0x03}},
};

static struct driver hda_device_driver = {
    .name = "hda",
    .kind = DRIVER_KERNEL,
    .ids = hda_device_ids,
    .id_count = sizeof(hda_device_ids) / sizeof(hda_device_ids[0]),
    .probe = hda_dm_probe,
    .suspend = hda_dm_suspend,
    .resume = hda_dm_resume,
};

// MMIO Access Helpers
static inline uint8_t hda_read8(uint32_t reg) {
    return *(volatile uint8_t *)(hda_base + reg);
}

static inline uint16_t hda_read16(uint32_t reg) {
    return *(volatile uint16_t *)(hda_base + reg);
}

static inline uint32_t hda_read32(uint32_t reg) {
    return *(volatile uint32_t *)(hda_base + reg);
}

static inline void hda_write8(uint32_t reg, uint8_t val) {
    *(volatile uint8_t *)(hda_base + reg) = val;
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

static inline uint16_t hda_sd_read16(uint32_t reg) {
    return *(volatile uint16_t *)(hda_base + hda_stream_offset + reg);
}

static inline uint32_t hda_sd_read32(uint32_t reg) {
    return *(volatile uint32_t *)(hda_base + hda_stream_offset + reg);
}

static inline void hda_sd_write8(uint32_t reg, uint8_t val) {
    *(volatile uint8_t *)(hda_base + hda_stream_offset + reg) = val;
}

static inline void hda_sd_write16(uint32_t reg, uint16_t val) {
    *(volatile uint16_t *)(hda_base + hda_stream_offset + reg) = val;
}

static inline void hda_sd_write32(uint32_t reg, uint32_t val) {
    *(volatile uint32_t *)(hda_base + hda_stream_offset + reg) = val;
}

// Immediate Command Execution
static uint32_t hda_exec_verb(uint8_t codec, uint8_t nid, uint16_t verb, uint8_t param) {
    if (!hda_present && !hda_base)
        return 0;

    int timeout = 10000;
    while ((hda_read16(HDA_REG_ICS) & HDA_ICS_ICB) && --timeout) {
        io_wait();
    }
    if (timeout <= 0) return 0;

    uint32_t cmd = ((uint32_t)codec << 28) |
                   ((uint32_t)nid << 20) |
                   ((uint32_t)(verb & 0xFFF) << 8) |
                   (uint32_t)param;

    hda_write32(HDA_REG_IC, cmd);
    hda_write16(HDA_REG_ICS, HDA_ICS_ICB | HDA_ICS_IRV);

    timeout = 10000;
    while ((hda_read16(HDA_REG_ICS) & HDA_ICS_ICB) && --timeout) {
        io_wait();
    }
    if (timeout <= 0) return 0;

    timeout = 10000;
    while (!(hda_read16(HDA_REG_ICS) & HDA_ICS_IRV) && --timeout) {
        io_wait();
    }

    return hda_read32(HDA_REG_IR);
}

static uint32_t hda_exec_verb_16(uint8_t codec, uint8_t nid, uint8_t verb, uint16_t param) {
    if (!hda_present && !hda_base)
        return 0;

    int timeout = 10000;
    while ((hda_read16(HDA_REG_ICS) & HDA_ICS_ICB) && --timeout) {
        io_wait();
    }
    if (timeout <= 0) return 0;

    uint32_t cmd = ((uint32_t)codec << 28) |
                   ((uint32_t)nid << 20) |
                   ((uint32_t)(verb & 0x0F) << 16) |
                   (uint32_t)param;

    hda_write32(HDA_REG_IC, cmd);
    hda_write16(HDA_REG_ICS, HDA_ICS_ICB | HDA_ICS_IRV);

    timeout = 10000;
    while ((hda_read16(HDA_REG_ICS) & HDA_ICS_ICB) && --timeout) {
        io_wait();
    }
    if (timeout <= 0) return 0;

    timeout = 10000;
    while (!(hda_read16(HDA_REG_ICS) & HDA_ICS_IRV) && --timeout) {
        io_wait();
    }

    return hda_read32(HDA_REG_IR);
}

// Compute Intel HDA Format Bitmask
static uint16_t hda_compute_format(uint32_t rate, uint8_t channels, uint8_t bits) {
    uint16_t fmt = 0;

    if (rate == 44100) {
        fmt |= (1U << 14); // 44.1 kHz base
    } else if (rate == 88200) {
        fmt |= (1U << 14) | (1U << 11);
    } else if (rate == 176400) {
        fmt |= (1U << 14) | (3U << 11);
    } else if (rate == 22050) {
        fmt |= (1U << 14) | (1U << 8); // 44.1 kHz / 2
    } else if (rate == 11025) {
        fmt |= (1U << 14) | (3U << 8); // 44.1 kHz / 4
    } else if (rate == 96000) {
        fmt |= (1U << 11);
    } else if (rate == 192000) {
        fmt |= (3U << 11);
    } else if (rate == 32000) {
        fmt |= (1U << 11) | (2U << 8); // 48 kHz * 2/3
    } else if (rate == 24000) {
        fmt |= (1U << 8); // 48 kHz / 2
    } else if (rate == 16000) {
        fmt |= (2U << 8); // 48 kHz / 3
    } else if (rate == 8000) {
        fmt |= (5U << 8); // 48 kHz / 6
    }

    // Sample size codes (HDA spec / AC_FMT_BITS_*): 0 = 8, 1 = 16, 2 = 20,
    // 3 = 24, 4 = 32 bits.
    if (bits == 24) {
        fmt |= (3U << 4);
    } else if (bits == 32) {
        fmt |= (4U << 4);
    } else if (bits == 8) {
        fmt |= (0U << 4);
    } else {
        fmt |= (1U << 4); // 16-bit
    }

    if (channels > 0 && channels <= 16) {
        fmt |= (uint16_t)(channels - 1);
    }

    return fmt;
}

// Apply Hardware Format
static void hda_apply_format(uint32_t rate, uint8_t channels, uint8_t bits) {
    if (!hda_present) return;

    uint16_t fmt = hda_compute_format(rate, channels, bits);

    uint8_t ctl = hda_sd_read8(HDA_SD_CTL);
    hda_sd_write8(HDA_SD_CTL, ctl & ~HDA_SD_CTL_RUN);

    hda_sd_write16(HDA_SD_FMT, fmt);

    if (active_dac_nid) {
        hda_exec_verb_16(active_codec, active_dac_nid, 0x2, fmt);
    }

    if (hda_is_playing) {
        hda_start_stream();
    }
}

// Copy up to HDA_BUFFER_SIZE bytes from the software ring into one DMA slot
// and return how many real audio bytes went in; the tail is padded with
// silence.  A partial chunk is copied greedily instead of being left in the
// ring, so the last bytes of a write are not stranded behind a whole period.
static uint32_t hda_fill_dma_slot(uint8_t *dst) {
    uint32_t chunk = ring_count;
    if (chunk > HDA_BUFFER_SIZE) {
        chunk = HDA_BUFFER_SIZE;
    }
    uint32_t frame_bytes = (current_bits / 8) * current_channels;
    if (!frame_bytes) return 0;
    chunk -= chunk % frame_bytes;

    if (chunk == 0) {
        memset(dst, 0, HDA_BUFFER_SIZE);
        return 0;
    }

    uint32_t unread1 = HDA_RING_SIZE - ring_tail;
    if (chunk <= unread1) {
        memcpy(dst, hda_ring + ring_tail, chunk);
        ring_tail = (ring_tail + chunk) % HDA_RING_SIZE;
    } else {
        memcpy(dst, hda_ring + ring_tail, unread1);
        uint32_t rem = chunk - unread1;
        memcpy(dst + unread1, hda_ring, rem);
        ring_tail = rem;
    }
    if (chunk < HDA_BUFFER_SIZE) {
        memset(dst + chunk, 0, HDA_BUFFER_SIZE - chunk);
    }
    ring_count -= chunk;
    return chunk;
}

/* Fill unused look-ahead after the last queued sample, never the descriptor
 * currently owned by the DAC. A short first write leaves future slots empty;
 * waiting for each of those slots to complete before refilling inserts whole
 * silent periods even when the following write arrived before playback. */
static void hda_refill_future_slots(uint32_t lpib) {
    unsigned current = lpib / HDA_BUFFER_SIZE;
    unsigned last = 0;
    for (unsigned ahead = 1; ahead < HDA_BDL_ENTRIES; ahead++)
        if (hda_slot_bytes[(current + ahead) % HDA_BDL_ENTRIES]) last = ahead;
    unsigned first = last ? last : 1;
    for (unsigned ahead = first; ahead < HDA_BDL_ENTRIES && ring_count; ahead++) {
        unsigned slot = (current + ahead) % HDA_BDL_ENTRIES;
        uint32_t offset = hda_slot_bytes[slot];
        uint32_t count = HDA_BUFFER_SIZE - offset;
        if (count > ring_count) count = ring_count;
        uint32_t frame_bytes = current_channels * (current_bits / 8);
        if (!frame_bytes) return;
        count -= count % frame_bytes;
        uint32_t first_part = HDA_RING_SIZE - ring_tail;
        if (first_part > count) first_part = count;
        memcpy(hda_buffers[slot] + offset, hda_ring + ring_tail, first_part);
        if (count > first_part)
            memcpy(hda_buffers[slot] + offset + first_part, hda_ring, count - first_part);
        ring_tail = (ring_tail + count) % HDA_RING_SIZE;
        ring_count -= count;
        hda_slot_bytes[slot] += count;
        hda_dma_pending += count;
    }
}

// Effective queue cap = client-requested base x adaptive safety scale.
static void hda_apply_queue_limit(void) {
    uint64_t limit = (uint64_t)hda_queue_base * hda_safety_scale;
    if (limit > HDA_MAX_QUEUE_BYTES) {
        limit = HDA_MAX_QUEUE_BYTES;
    }
    if (limit > HDA_RING_SIZE) {
        limit = HDA_RING_SIZE;
    }
    hda_queue_limit = (uint32_t)limit;
}

// Called whenever a descriptor had to be padded with silence: grow the
// headroom so a starved writer can rebuild its lead (at most every 500 ms).
static void hda_note_underrun(void) {
    uint64_t now = lapic_timer_get_ticks();
    hda_last_underrun_ms = now;
    if (hda_safety_scale >= HDA_SAFETY_MAX_SCALE) {
        return;
    }
    if (now - hda_last_grow_ms < 500) {
        return;
    }
    hda_last_grow_ms = (uint32_t)now;
    hda_safety_scale *= 2;
    hda_apply_queue_limit();
}

// Keep queue headroom stable during continuous playback to avoid abrupt queue shrinkage.
static void hda_safety_tick(void) {
    return;
}

// Prime every descriptor from the staging ring and start the DMA engine.
// RUN 0->1 restarts the DMA at BDL entry 0: the controller re-parses the BDL
// and clears LPIB (QEMU's intel_hda_parse_bdl() does exactly this, and the
// previous refill code relied on it).  Never seed the rotation from the frozen
// LPIB left by a previous run -- that shifts every refill by one or more
// descriptors and overwrites slots the DAC has not played yet, which drops
// whole periods and makes playback stutter.
static void hda_start_stream(void) {
    if (!hda_present)
        return;

    hda_last_lpib = 0;
    hda_lpib_pos = 0;
    hda_refill_pos = 0;
    hda_playing_desc = 0;
    hda_underflow_count = 0;

    uint32_t pending = 0;
    for (int i = 0; i < HDA_BDL_ENTRIES; i++) {
        uint32_t copied = hda_fill_dma_slot(hda_buffers[i]);
        hda_slot_bytes[i] = (uint16_t)copied;
        pending += copied;
    }
    hda_dma_pending = pending;

    uint8_t ctl = hda_sd_read8(HDA_SD_CTL);
    hda_sd_write8(HDA_SD_CTL, ctl | HDA_SD_CTL_RUN | HDA_SD_CTL_IOCE |
                              HDA_SD_CTL_FEIE | HDA_SD_CTL_DEIE);
    hda_is_playing = true;
}

// Program every descriptor the DAC has finished since the last call.  LPIB is
// authoritative within one DMA revolution, including delayed/coalesced IRQs.
// The live descriptor is excluded from refilling. Longer service gaps cannot
// be inferred from the modulo LPIB alone. Must hold hda_stream_lock.
// This routine never invokes callbacks: callers may be submitting ALSA data.
static void hda_service_descriptors(void) {
    uint32_t lpib = hda_sd_read32(HDA_SD_LPIB) % HDA_HW_BYTES;
    uint32_t delta = (lpib + HDA_HW_BYTES - hda_last_lpib) % HDA_HW_BYTES;
    hda_last_lpib = lpib;

    if (delta) {
        hda_lpib_pos += delta;
        total_played_bytes += delta;
        total_played_blocks = (uint32_t)(total_played_bytes / HDA_BUFFER_SIZE);
    }

    uint64_t completed = hda_lpib_pos / HDA_BUFFER_SIZE;
    int refills = 0;
    while (hda_refill_pos < completed && refills < HDA_BDL_ENTRIES) {
        uint8_t slot = (uint8_t)((hda_playing_desc + hda_refill_pos) % HDA_BDL_ENTRIES);

        // The slot's old contents are behind the DAC now.
        if (hda_dma_pending >= hda_slot_bytes[slot]) {
            hda_dma_pending -= hda_slot_bytes[slot];
        } else {
            hda_dma_pending = 0;
        }

        if (hda_slot_bytes[slot] < HDA_BUFFER_SIZE) {
            hda_underflow_count++;
            hda_note_underrun();
        } else hda_underflow_count = 0;
        hda_slot_bytes[slot] = 0;
        memset(hda_buffers[slot], 0, HDA_BUFFER_SIZE);
        hda_refill_pos++;
        refills++;
    }

    if (hda_underflow_count > HDA_BDL_ENTRIES)
        hda_underflow_count = HDA_BDL_ENTRIES;
    hda_refill_future_slots(lpib);
}

// Hardware Interrupt Service Routine
static void hda_isr(struct registers *regs) {
    (void)regs;
    if (!hda_present)
        return;

    uint32_t intsts = hda_read32(HDA_REG_INTSTS);
    if (!(intsts & (1U << 31))) {
        return;
    }

    spinlock_acquire(&hda_stream_lock);
    uint8_t sts = hda_sd_read8(HDA_SD_STS);
    if (!(sts & (HDA_SD_STS_BCIS | HDA_SD_STS_FIFOE | HDA_SD_STS_DESE))) {
        spinlock_release(&hda_stream_lock);
        return;
    }

    // Clear interrupt status bits
    hda_sd_write8(HDA_SD_STS, sts);

    if (sts & HDA_SD_STS_BCIS) {
        if (hda_is_playing) {
            hda_service_descriptors();
            hda_safety_tick();
        }
    }
    spinlock_release(&hda_stream_lock);
    if (sts & HDA_SD_STS_BCIS) {
        if (hda_tick_callback) {
            hda_tick_callback();
        }
        // Wake all threads blocked on wait_queue / poll
        wait_queue_wake_all(&hda_wait_queue);
    }
}

// Discover and Route Codec Audio Path
static bool hda_setup_codec(void) {
    uint16_t statests = hda_read16(HDA_REG_STATESTS);
    if (!statests) {
        kprintf("%s", ("[HDA] No codecs detected on STATESTS.\n"));
        return false;
    }

    active_codec = 0xFF;
    for (uint8_t c = 0; c < 15; c++) {
        if (statests & (1 << c)) {
            active_codec = c;
            break;
        }
    }
    if (active_codec == 0xFF) return false;

    // Discover Function Groups
    uint32_t root_subnodes = hda_exec_verb(active_codec, 0, HDA_VERB_GET_PARAM, HDA_PARAM_SUB_NODE_COUNT);
    uint8_t fg_start = (root_subnodes >> 16) & 0xFF;
    uint8_t fg_count = root_subnodes & 0xFF;

    uint8_t afg_nid = 0;
    for (uint8_t i = 0; i < fg_count; i++) {
        uint8_t nid = fg_start + i;
        uint32_t fg_type = hda_exec_verb(active_codec, nid, HDA_VERB_GET_PARAM, HDA_PARAM_FUNC_GROUP_TYPE);
        if ((fg_type & 0xFF) == 0x01) { // Audio Function Group
            afg_nid = nid;
            break;
        }
    }
    if (!afg_nid) afg_nid = 1;
    active_afg_nid = afg_nid;

    // Power up Audio Function Group (D0)
    hda_exec_verb(active_codec, afg_nid, HDA_VERB_SET_POWER_STATE, 0x00);

    // Enumerate Widgets in AFG
    uint32_t afg_subnodes = hda_exec_verb(active_codec, afg_nid, HDA_VERB_GET_PARAM, HDA_PARAM_SUB_NODE_COUNT);
    uint8_t w_start = (afg_subnodes >> 16) & 0xFF;
    uint8_t w_count = afg_subnodes & 0xFF;

    active_dac_nid = 0;
    active_pin_nid = 0;

    for (uint8_t i = 0; i < w_count; i++) {
        uint8_t nid = w_start + i;
        uint32_t wcap = hda_exec_verb(active_codec, nid, HDA_VERB_GET_PARAM, HDA_PARAM_AUDIO_WIDGET_CAP);
        uint8_t wtype = (wcap >> 20) & 0x0F;

        // Power up widget
        hda_exec_verb(active_codec, nid, HDA_VERB_SET_POWER_STATE, 0x00);

        if (wtype == HDA_WIDGET_AUDIO_OUTPUT && !active_dac_nid) {
            active_dac_nid = nid;
        } else if (wtype == HDA_WIDGET_PIN_COMPLEX && !active_pin_nid) {
            uint32_t pincap = hda_exec_verb(active_codec, nid, HDA_VERB_GET_PARAM, HDA_PARAM_PIN_CAP);
            if (pincap & (1 << 4)) { // Output capable
                active_pin_nid = nid;
            }
        }
    }

    if (!active_dac_nid) active_dac_nid = 0x02;
    if (!active_pin_nid) active_pin_nid = 0x03;

    // Ask the codec which PCM sizes/rates the DAC can actually render.  The
    // ALSA layer uses this so it never advertises a format the hardware would
    // misinterpret (float or 32-bit on a 16-bit-only codec sounds like noise).
    uint32_t dac_cap = hda_exec_verb(active_codec, active_dac_nid,
                                     HDA_VERB_GET_PARAM, HDA_PARAM_AUDIO_WIDGET_CAP);
    uint32_t pcm_caps = 0;
    if (dac_cap & (1U << 4)) { // Format Override: widget reports its own caps
        pcm_caps = hda_exec_verb(active_codec, active_dac_nid,
                                 HDA_VERB_GET_PARAM, HDA_PARAM_PCM_SIZE_RATE);
    }
    if (!pcm_caps || pcm_caps == 0xFFFFFFFF) {
        pcm_caps = hda_exec_verb(active_codec, afg_nid,
                                 HDA_VERB_GET_PARAM, HDA_PARAM_PCM_SIZE_RATE);
    }
    if (!pcm_caps || pcm_caps == 0xFFFFFFFF) {
        pcm_caps = (1U << 17); // assume 16-bit
    }
    active_dac_pcm_caps = pcm_caps;
    kprintf("%s", ("[HDA] DAC PCM caps: "));
    kprintf("0x%08X", (unsigned)(active_dac_pcm_caps));
    kprintf("%s", ("\n"));

    // Configure Pin Complex: Enable Output + EAPD + 0dB Gain
    hda_exec_verb(active_codec, active_pin_nid, HDA_VERB_SET_PIN_WIDGET_CTRL, 0x40); // Pin Out Enable
    hda_exec_verb(active_codec, active_pin_nid, HDA_VERB_SET_EAPD_BTLENABLE, 0x02);  // EAPD On
    hda_exec_verb_16(active_codec, active_pin_nid, 0x3, 0xB07F); // Unmute + Max Amp Gain Left/Right

    // Configure DAC: Unmute + Max Gain + Route to Stream 1 Channel 0
    hda_exec_verb_16(active_codec, active_dac_nid, 0x3, 0xB07F); // Unmute + Max Amp Gain Left/Right
    hda_exec_verb(active_codec, active_dac_nid, HDA_VERB_SET_CONV_STREAM_CHAN, (1 << 4) | 0); // Stream 1, Channel 0
    hda_exec_verb_16(active_codec, active_dac_nid, 0x2, HDA_FMT_48KHZ_16BIT_STEREO);

    hda_route_valid = true;

    return true;
}

/* The controller reset during S3 clears codec widget power and routing, but
 * the codec topology is stable. Reapply the cached route instead of probing
 * every function group and widget again on the resume critical path. */
static bool hda_restore_cached_codec_route(void) {
    if (!hda_route_valid || active_codec >= 15 || !active_afg_nid ||
        !active_dac_nid || !active_pin_nid)
        return false;

    hda_exec_verb(active_codec, active_afg_nid,
                  HDA_VERB_SET_POWER_STATE, 0x00);
    hda_exec_verb(active_codec, active_pin_nid,
                  HDA_VERB_SET_POWER_STATE, 0x00);
    hda_exec_verb(active_codec, active_dac_nid,
                  HDA_VERB_SET_POWER_STATE, 0x00);
    hda_exec_verb(active_codec, active_pin_nid,
                  HDA_VERB_SET_PIN_WIDGET_CTRL, 0x40);
    hda_exec_verb(active_codec, active_pin_nid,
                  HDA_VERB_SET_EAPD_BTLENABLE, 0x02);
    hda_exec_verb_16(active_codec, active_pin_nid, 0x3, 0xB07F);
    hda_exec_verb_16(active_codec, active_dac_nid, 0x3, 0xB07F);
    hda_exec_verb(active_codec, active_dac_nid,
                  HDA_VERB_SET_CONV_STREAM_CHAN, (1U << 4));
    return true;
}

int hda_suspend_for_s3(void) {
    if (!hda_present)
        return 0;
    if (hda_s3_failed)
        return -5;
    if (hda_s3_suspended)
        return -16;

    hal_irq_state_t irq_flags = hal_irq_save();
    spinlock_acquire(&hda_stream_lock);
    uint32_t saved_intctl = hda_read32(HDA_REG_INTCTL);
    uint32_t saved_stream_ctl = hda_sd_read32(HDA_SD_CTL);
    hda_write32(HDA_REG_INTCTL, 0);
    hda_sd_write32(HDA_SD_CTL, saved_stream_ctl & ~HDA_SD_CTL_RUN);

    uint32_t timeout = 100000;
    while ((hda_sd_read32(HDA_SD_CTL) & HDA_SD_CTL_RUN) && --timeout)
        io_wait();
    if (!timeout) {
        hda_sd_write32(HDA_SD_CTL, saved_stream_ctl);
        hda_write32(HDA_REG_INTCTL, saved_intctl);
        spinlock_release(&hda_stream_lock);
        hal_irq_restore(irq_flags);
        return -16;
    }

    hda_s3_was_playing = hda_is_playing;
    hda_is_playing = false;
    hda_s3_suspended = true;
    spinlock_release(&hda_stream_lock);
    hal_irq_restore(irq_flags);
    return 0;
}

int hda_resume_from_s3(void) {
    if (!hda_present || !hda_s3_suspended)
        return hda_present ? -22 : 0;

    /* Firmware may have reset the controller and PCI command register while
     * asleep. Re-enable MMIO/DMA access, reset the link, then rebuild the
     * codec route and stream descriptor before unmasking its interrupt. */
    if (!pci_restore_bars(hda_pci))
        goto failed;
    uint16_t command = pci_config_read16(hda_pci->bus, hda_pci->slot,
                                         hda_pci->func, 0x04);
    pci_config_write16(hda_pci->bus, hda_pci->slot, hda_pci->func, 0x04,
                       command | 0x0006);
    hda_write32(HDA_REG_INTCTL, 0);

    uint32_t gctl = hda_read32(HDA_REG_GCTL);
    hda_write32(HDA_REG_GCTL, gctl & ~HDA_GCTL_CRST);
    uint32_t timeout = 100000;
    while ((hda_read32(HDA_REG_GCTL) & HDA_GCTL_CRST) && --timeout)
        io_wait();
    if (!timeout)
        goto failed;

    hda_write32(HDA_REG_GCTL, HDA_GCTL_CRST);
    timeout = 100000;
    while (!(hda_read32(HDA_REG_GCTL) & HDA_GCTL_CRST) && --timeout)
        io_wait();
    if (!timeout)
        goto failed;
    for (uint32_t i = 0; i < 2000; i++)
        io_wait();

    if (!hda_restore_cached_codec_route() && !hda_setup_codec())
        goto failed;

    hda_sd_write8(HDA_SD_CTL, HDA_SD_CTL_SRST);
    timeout = 100000;
    while (!(hda_sd_read8(HDA_SD_CTL) & HDA_SD_CTL_SRST) && --timeout)
        io_wait();
    if (!timeout)
        goto failed;
    hda_sd_write8(HDA_SD_CTL, 0);
    timeout = 100000;
    while ((hda_sd_read8(HDA_SD_CTL) & HDA_SD_CTL_SRST) && --timeout)
        io_wait();
    if (!timeout)
        goto failed;

    hda_sd_write8(HDA_SD_STS, 0x1C);
    hda_sd_write32(HDA_SD_BDLPL, (uint32_t)hda_bdl_phys);
    hda_sd_write32(HDA_SD_BDLPU, (uint32_t)(hda_bdl_phys >> 32));
    hda_sd_write32(HDA_SD_CBL, HDA_BDL_ENTRIES * HDA_BUFFER_SIZE);
    hda_sd_write16(HDA_SD_LVI, HDA_BDL_ENTRIES - 1);
    uint16_t format = hda_compute_format(current_sample_rate,
                                         current_channels, current_bits);
    hda_sd_write16(HDA_SD_FMT, format);
    hda_exec_verb_16(active_codec, active_dac_nid, 0x2, format);
    hda_sd_write8(HDA_SD_CTL + 2, (1U << 4));
    hda_write32(HDA_REG_INTSTS, 0xFFFFFFFFU);

    hal_irq_state_t irq_flags = hal_irq_save();
    spinlock_acquire(&hda_stream_lock);
    hda_last_lpib = 0;
    hda_lpib_pos = 0;
    hda_refill_pos = 0;
    hda_playing_desc = 0;
    if (hda_s3_was_playing)
        hda_start_stream();
    else
        hda_sd_write8(HDA_SD_CTL, HDA_SD_CTL_IOCE | HDA_SD_CTL_FEIE |
                                      HDA_SD_CTL_DEIE);
    hda_write32(HDA_REG_INTCTL,
                HDA_INTCTL_GIE | HDA_INTCTL_CIE | (1U << hda_iss));
    hda_s3_was_playing = false;
    hda_s3_suspended = false;
    spinlock_release(&hda_stream_lock);
    hal_irq_restore(irq_flags);
    wait_queue_wake_all(&hda_wait_queue);
    return 0;

failed:
    hda_s3_failed = true;
    kprintf("%s", ("[HDA] S3 resume failed; audio controller left quiesced.\n"));
    return -5;
}

static int hda_dm_probe(struct device *dev) {
    return hda_present && hda_pci && hda_pci->kernel_device == dev ? 0 : -19;
}

static int hda_dm_suspend(struct device *dev) {
    return hda_pci && hda_pci->kernel_device == dev
               ? hda_suspend_for_s3()
               : -19;
}

static int hda_dm_resume(struct device *dev) {
    return hda_pci && hda_pci->kernel_device == dev
               ? hda_resume_from_s3()
               : -19;
}

// Initialize Intel HDA Hardware
void hda_init(void) {
    kprintf("%s", ("[HDA] Probing for High Definition Audio controller...\n"));

    hda_pci = pci_find_device_by_id(0x8086, 0x2668); // ICH6
    if (!hda_pci) hda_pci = pci_find_device_by_id(0x8086, 0x27D8); // ICH7 / QEMU
    if (!hda_pci) hda_pci = pci_find_device_by_id(0x8086, 0x284B); // ICH8
    if (!hda_pci) hda_pci = pci_find_device_by_id(0x8086, 0x293E); // ICH9
    if (!hda_pci) hda_pci = pci_find_device_by_id(0x1002, 0x4383); // AMD
    if (!hda_pci) hda_pci = pci_find_device(0x04, 0x03);          // Audio Controller Class

    if (!hda_pci) {
        kprintf("%s", ("[HDA] No Intel HDA device found.\n"));
        return;
    }

    hda_device_driver.bus = asc_pci_bus_type();

    kprintf("%s", ("[HDA] Controller found at PCI "));
    kprintf("%llu", (unsigned long long)(hda_pci->bus));
    kprintf("%c", (':'));
    kprintf("%llu", (unsigned long long)(hda_pci->slot));
    kprintf("%c", ('.'));
    kprintf("%llu", (unsigned long long)(hda_pci->func));
    kprintf("%s", ("\n"));

    pci_enable_bus_mastering(hda_pci);
    uint16_t cmd = pci_config_read16(hda_pci->bus, hda_pci->slot, hda_pci->func, 0x04);
    pci_config_write16(hda_pci->bus, hda_pci->slot, hda_pci->func, 0x04, cmd | 0x0006);

    void *mapped = pci_map_bar(hda_pci, 0, NULL);
    if (!mapped) {
        kprintf("%s", ("[HDA] Failed to map BAR0!\n"));
        return;
    }
    hda_base = (volatile uint8_t *)mapped;
    uint64_t hhdm = pmm_get_hhdm_offset();

    // Controller Reset Sequence
    uint32_t gctl = hda_read32(HDA_REG_GCTL);
    hda_write32(HDA_REG_GCTL, gctl & ~HDA_GCTL_CRST);

    int timeout = 10000;
    while ((hda_read32(HDA_REG_GCTL) & HDA_GCTL_CRST) && --timeout) io_wait();

    hda_write32(HDA_REG_GCTL, HDA_GCTL_CRST);
    timeout = 10000;
    while (!(hda_read32(HDA_REG_GCTL) & HDA_GCTL_CRST) && --timeout) io_wait();

    if (timeout <= 0) {
        kprintf("%s", ("[HDA] Controller reset failed!\n"));
        return;
    }

    /* HDA spec requires waiting at least 521 us after CRST=1 before codec access. */
    lapic_timer_sleep(1);

    uint16_t gcap = hda_read16(HDA_REG_GCAP);
    hda_iss = (gcap >> 8) & 0x0F;
    hda_oss = (gcap >> 12) & 0x0F;
    hda_stream_offset = HDA_SD_BASE + (hda_iss * HDA_SD_SIZE);

    if (!hda_setup_codec()) {
        kprintf("%s", ("[HDA] Codec setup failed.\n"));
        return;
    }

    // Allocate physical memory for BDL
    hda_bdl_phys = (uint64_t)pmm_alloc_pages(1);
    hda_bdl = (struct hda_bdl_entry *)(hda_bdl_phys + hhdm);
    memset(hda_bdl, 0, 4096);

    // Allocate physical memory for DMA buffers
    for (int i = 0; i < HDA_BDL_ENTRIES; i++) {
        hda_buffers_phys[i] = (uint64_t)pmm_alloc_pages(1);
        hda_buffers[i] = (uint8_t *)(hda_buffers_phys[i] + hhdm);
        memset(hda_buffers[i], 0, HDA_BUFFER_SIZE);

        hda_bdl[i].addr_low = (uint32_t)(hda_buffers_phys[i] & 0xFFFFFFFF);
        hda_bdl[i].addr_high = (uint32_t)(hda_buffers_phys[i] >> 32);
        hda_bdl[i].length = HDA_BUFFER_SIZE;
        hda_bdl[i].flags = HDA_BDL_FLAG_IOC;
    }

    // Allocate software ring buffer
    hda_ring = kmalloc(HDA_RING_SIZE);
    if (!hda_ring) return;
    memset(hda_ring, 0, HDA_RING_SIZE);

    // Reset Output Stream
    hda_sd_write8(HDA_SD_CTL, HDA_SD_CTL_SRST);
    timeout = 10000;
    while (!(hda_sd_read8(HDA_SD_CTL) & HDA_SD_CTL_SRST) && --timeout) io_wait();

    hda_sd_write8(HDA_SD_CTL, 0);
    timeout = 10000;
    while ((hda_sd_read8(HDA_SD_CTL) & HDA_SD_CTL_SRST) && --timeout) io_wait();

    hda_sd_write8(HDA_SD_STS, 0x1C);

    // Program Stream Descriptor
    hda_sd_write32(HDA_SD_BDLPL, (uint32_t)(hda_bdl_phys & 0xFFFFFFFF));
    hda_sd_write32(HDA_SD_BDLPU, (uint32_t)(hda_bdl_phys >> 32));
    hda_sd_write32(HDA_SD_CBL, HDA_BDL_ENTRIES * HDA_BUFFER_SIZE);
    hda_sd_write16(HDA_SD_LVI, HDA_BDL_ENTRIES - 1);
    hda_sd_write16(HDA_SD_FMT, HDA_FMT_48KHZ_16BIT_STEREO);

    // Install IRQ Handler (Level-triggered active-low)
    uint8_t irq = hda_pci->irq_line;
    irq_install_handler(irq, hda_isr, 0x000F);

    // Enable Controller & Stream Interrupts
    uint32_t intctl = hda_read32(HDA_REG_INTCTL);
    hda_write32(HDA_REG_INTCTL, intctl | HDA_INTCTL_GIE | HDA_INTCTL_CIE | (1U << hda_iss));

    hda_sd_write8(HDA_SD_CTL + 2, (1 << 4)); // Stream Tag 1
    hda_sd_write8(HDA_SD_CTL, HDA_SD_CTL_IOCE | HDA_SD_CTL_FEIE | HDA_SD_CTL_DEIE);

    hda_present = true;
    kprintf("%s", ("[OK] Intel High Definition Audio (HDA) Initialized.\n"));

    dm_register_driver(&hda_device_driver);
    sysfs_pci_driver_registered(&hda_device_driver);
    if (hda_pci->kernel_device &&
        hda_pci->kernel_device->driver == &hda_device_driver) {
        sysfs_pci_device_bound(hda_pci->kernel_device);
    } else {
        kprintf("%s", ("[HDA] Device-manager binding failed; S3 will remain disabled.\n"));
    }
}

bool hda_is_present(void) {
    return hda_present;
}

// HDA_PARAM_PCM_SIZE_RATE of the active DAC (0 if unknown).
bool hda_get_pcm_caps(uint32_t *caps) {
    if (!hda_present || !caps || !active_dac_pcm_caps) {
        return false;
    }
    *caps = active_dac_pcm_caps;
    return true;
}

// Bytes not yet played out of the speaker: software ring + DMA ring.
static inline uint32_t hda_inflight_bytes(void) {
    return ring_count + hda_dma_pending;
}

// PCM Write with Blocking Wait Queue
uint32_t hda_write_pcm(const void *buffer, uint32_t bytes, uint32_t rate, uint8_t channels, uint8_t bits) {
    if (!hda_present || !buffer || !bytes || !channels || !bits)
        return 0;
    uint32_t frame_bytes = (bits / 8) * channels;
    if (!frame_bytes || frame_bytes > 4096)
        return 0;
    bytes -= bytes % frame_bytes;
    /* Fault user pages before taking the IRQ-masking stream lock. */
    uint8_t *scratch = kmalloc(4096);
    if (!scratch)
        return 0;
    const uint8_t *src = buffer;
    uint32_t written = 0;
    while (written < bytes) {
        uint32_t chunk = bytes - written;
        uint32_t max_chunk = 4096 - 4096 % frame_bytes;
        if (chunk > max_chunk) chunk = max_chunk;
        if (is_user_ptr((uint64_t)src)) {
            if (copy_from_user(scratch, src + written, chunk))
                break;
        } else {
            memcpy(scratch, src + written, chunk);
        }
        uint32_t done = 0;
        while (done < chunk) {
            uint32_t accepted = hda_queue_pcm(scratch + done, chunk - done,
                                              rate, channels, bits);
            done += accepted;
            written += accepted;
            if (done == chunk) break;
            struct thread *t = sched_get_current();
            hal_irq_state_t flags = hal_irq_save();
            if (!t || !(flags & SPINLOCK_RFLAGS_IF)) {
                hal_irq_restore(flags);
                kfree(scratch);
                return written;
            }
            wait_queue_entry_t entry = {.thread = t};
            t->wakeup_ticks = lapic_timer_get_ticks() + 50;
            t->state = THREAD_BLOCKED;
            wait_queue_add(&hda_wait_queue, &entry);
            bool ready = hda_get_free_bytes() >= frame_bytes;
            if (ready) {
                t->state = THREAD_RUNNING;
                t->wakeup_ticks = 0;
            }
            hal_irq_restore(flags);
            if (!ready) sched_yield();
            t->state = THREAD_RUNNING;
            t->wakeup_ticks = 0;
            wait_queue_remove(&hda_wait_queue, &entry);
            if (thread_has_pending_signal(t)) {
                kfree(scratch);
                return written;
            }
        }
    }
    kfree(scratch);
    return written;
}

void hda_set_tick_callback(void (*cb)(void)) {
    hda_tick_callback = cb;
}

// Non-blocking queue: copy what fits under the queue cap and return the number
// of bytes accepted. The stream lock serializes producers with the completion
// ISR and restores the caller's original interrupt state.
uint32_t hda_queue_pcm(const void *buffer, uint32_t bytes, uint32_t rate,
                       uint8_t channels, uint8_t bits) {
    if (!hda_present || !buffer || bytes == 0)
        return 0;

    spinlock_acquire(&hda_stream_lock);
    if (rate != current_sample_rate || channels != current_channels || bits != current_bits) {
        current_sample_rate = rate;
        current_channels = channels;
        current_bits = bits;
        hda_apply_format(rate, channels, bits);
    }

    const uint8_t *src = (const uint8_t *)buffer;

    uint32_t inflight = hda_inflight_bytes();
    uint32_t space = (hda_queue_limit > inflight) ? (hda_queue_limit - inflight) : 0;
    uint32_t ring_space = HDA_RING_SIZE - ring_count;
    if (space > ring_space) space = ring_space;
    if (bytes < space) space = bytes;
    uint32_t frame_bytes = (bits / 8) * channels;
    if (!frame_bytes) {
        spinlock_release(&hda_stream_lock);
        return 0;
    }
    space -= space % frame_bytes;

    if (space) {
        uint32_t unwritten1 = HDA_RING_SIZE - ring_head;
        if (space <= unwritten1) {
            memcpy(hda_ring + ring_head, src, space);
            ring_head = (ring_head + space) % HDA_RING_SIZE;
        } else {
            memcpy(hda_ring + ring_head, src, unwritten1);
            uint32_t rem = space - unwritten1;
            memcpy(hda_ring, src + unwritten1, rem);
            ring_head = rem;
        }
        ring_count += space;

        if (hda_is_playing) {
            hda_service_descriptors();
        } else if (ring_count > 0 && hda_autostart) {
            hda_start_stream();
        }
    }

    spinlock_release(&hda_stream_lock);
    return space;
}

uint32_t hda_get_ring_count(void) {
    spinlock_acquire(&hda_stream_lock);
    uint32_t count = ring_count;
    spinlock_release(&hda_stream_lock);
    return count;
}

uint64_t hda_get_played_bytes(void) {
    return total_played_bytes;
}

void *hda_get_wait_queue(void) {
    return &hda_wait_queue;
}

// Everything written but not yet played: software ring + DMA ring.
uint32_t hda_get_delay_bytes(void) {
    spinlock_acquire(&hda_stream_lock);
    if (hda_is_playing) hda_service_descriptors();
    uint32_t delay = hda_inflight_bytes();
    if (hda_is_playing) {
        /* The current descriptor is partly played between completion IRQs.
         * Pair a live position with the caller's timestamp, rather than
         * reporting a stale whole-period pointer to PipeWire's clock loop. */
        uint32_t pos = hda_last_lpib;
        uint32_t played = pos % HDA_BUFFER_SIZE;
        uint32_t valid = hda_slot_bytes[pos / HDA_BUFFER_SIZE];
        if (played > valid) played = valid;
        if (played > delay) played = delay;
        delay -= played;
    }
    spinlock_release(&hda_stream_lock);
    return delay;
}

// How much more may be queued before hda_write_pcm() blocks.
uint32_t hda_get_free_bytes(void) {
    spinlock_acquire(&hda_stream_lock);
    uint32_t used = hda_inflight_bytes();
    uint32_t limit = hda_queue_limit;
    spinlock_release(&hda_stream_lock);
    return (limit > used) ? (limit - used) : 0;
}

uint32_t hda_get_queue_limit(void) {
    return hda_queue_limit;
}

void hda_set_queue_limit(uint32_t bytes) {
    if (bytes == 0) {
        bytes = HDA_DEFAULT_QUEUE_BYTES;
    }
    if (bytes < HDA_MIN_QUEUE_BYTES) {
        bytes = HDA_MIN_QUEUE_BYTES;
    }
    if (bytes > HDA_RING_SIZE) {
        bytes = HDA_RING_SIZE;
    }
    spinlock_acquire(&hda_stream_lock);
    hda_queue_base = bytes;
    // A newly negotiated stream starts with fresh, tight headroom.
    hda_safety_scale = 1;
    hda_last_underrun_ms = 0;
    hda_last_grow_ms = 0;
    hda_apply_queue_limit();
    spinlock_release(&hda_stream_lock);
    // A blocked writer may now fit within the new limit.
    wait_queue_wake_all(&hda_wait_queue);
}

void hda_reset_stream(void) {
    if (!hda_present) return;
    spinlock_acquire(&hda_stream_lock);
    ring_head = ring_tail = ring_count = 0;
    total_played_bytes = 0;
    total_played_blocks = 0;
    hda_is_playing = false;
    hda_autostart = true;
    hda_underflow_count = 0;
    hda_dma_pending = 0;
    hda_last_lpib = 0;
    hda_lpib_pos = 0;
    hda_refill_pos = 0;
    hda_playing_desc = 0;
    memset(hda_slot_bytes, 0, sizeof(hda_slot_bytes));
    uint32_t ctl = hda_sd_read32(HDA_SD_CTL);
    hda_sd_write32(HDA_SD_CTL, ctl & ~HDA_SD_CTL_RUN);
    spinlock_release(&hda_stream_lock);
    wait_queue_wake_all(&hda_wait_queue);
}

void hda_set_format(uint32_t rate, uint8_t channels, uint8_t bits) {
    if (!hda_present) return;
    spinlock_acquire(&hda_stream_lock);
    current_sample_rate = rate;
    current_channels = channels;
    current_bits = bits;
    hda_apply_format(rate, channels, bits);
    spinlock_release(&hda_stream_lock);
}

bool hda_is_stream_playing(void) {
    return hda_is_playing;
}

void hda_set_autostart(bool enable) {
    spinlock_acquire(&hda_stream_lock);
    hda_autostart = enable;
    spinlock_release(&hda_stream_lock);
}

void hda_start_playback(void) {
    if (!hda_present) return;
    spinlock_acquire(&hda_stream_lock);
    if (!hda_is_playing) {
        hda_start_stream();
    }
    spinlock_release(&hda_stream_lock);
}

// VFS Callbacks
static uint32_t hda_vfs_write(struct vfs_node *node, uint32_t offset,
                              uint32_t size, uint8_t *buffer) {
    (void)node;
    (void)offset;
    return hda_write_pcm(buffer, size, current_sample_rate, current_channels, current_bits);
}

int hda_ioctl_handler(uint32_t request, uint64_t arg) {
    if (!hda_present)
        return -5; // EIO

    switch (request) {
    case 0x5000: // SNDCTL_DSP_RESET
    {
        hda_reset_stream();
        return 0;
    }
    case 0x5001: // SNDCTL_DSP_SYNC
    case 0x5008: // SNDCTL_DSP_POST
    case 0x500B: // SNDCTL_DSP_NONBLOCK (legacy)
    case 0x500E: // SNDCTL_DSP_NONBLOCK
    case 0xC0045009: // SNDCTL_DSP_SUBDIVIDE
    case 0xC004500A: // SNDCTL_DSP_SETFRAGMENT
        return 0; // Success

    case 0x8004500B: // SNDCTL_DSP_GETFMTS
    {
        int *mask = (int *)arg;
        if (!mask) return -14;
        *mask = 0x00000010 | 0x00000008 | 0x00000020 | 0x00001000 | 0x00000040 | 0x00000080;
        return 0;
    }
    case 0x8004500F: // SNDCTL_DSP_GETCAPS
    {
        int *caps = (int *)arg;
        if (!caps) return -14;
        *caps = 0x00001000 | 0x00000100 | 0x00000200 | 0x00020000 | 0x00010000;
        return 0;
    }
    case 0x80045004: // SOUND_PCM_READ_BLKSIZE
    case 0xC0045004: // SNDCTL_DSP_GETBLKSIZE
    {
        int *blksize = (int *)arg;
        if (!blksize) return -14;
        *blksize = HDA_BUFFER_SIZE;
        return 0;
    }
    case 0x8010500C: // SNDCTL_DSP_GETOSPACE
    {
        struct {
            int fragments;
            int fragstotal;
            int fragsize;
            int bytes;
        } *info = (void *)arg;
        if (!info) return -14;
        uint32_t free_bytes = hda_get_free_bytes();
        info->fragsize = HDA_BUFFER_SIZE;
        info->fragstotal = (int)(hda_get_queue_limit() / HDA_BUFFER_SIZE);
        info->bytes = (int)free_bytes;
        info->fragments = info->bytes / info->fragsize;
        return 0;
    }
    case 0x8010500D: // SNDCTL_DSP_GETISPACE
    {
        struct {
            int fragments;
            int fragstotal;
            int fragsize;
            int bytes;
        } *info = (void *)arg;
        if (!info) return -14;
        info->fragsize = HDA_BUFFER_SIZE;
        info->fragstotal = HDA_RING_SIZE / HDA_BUFFER_SIZE;
        info->bytes = 0;
        info->fragments = 0;
        return 0;
    }
    case 0x800C5012: // SNDCTL_DSP_GETOPTR (OSS 3.x/4.x count_info)
    case 0x80105012: // SNDCTL_DSP_GETOPTR (16-byte count_info)
    case 0x80045012: // SNDCTL_DSP_GETOPTR
    case 0x00005012: // SNDCTL_DSP_GETOPTR
    case 0x800C5007: // SNDCTL_DSP_GETPTR (legacy OSS)
    case 0x80045007: // SNDCTL_DSP_GETPTR (legacy OSS)
    {
        struct {
            int bytes;
            int blocks;
            int ptr;
        } *info = (void *)arg;
        if (!info) return -14;
        spinlock_acquire(&hda_stream_lock);
        int bytes = (int)(total_played_bytes & 0x7FFFFFFF);
        int blocks = (int)(total_played_blocks & 0x7FFFFFFF);
        int ptr = (int)ring_tail;
        spinlock_release(&hda_stream_lock);
        info->bytes = bytes;
        info->blocks = blocks;
        info->ptr = ptr;
        return 0;
    }
    case 0x800C5011: // SNDCTL_DSP_GETIPTR (OSS 3.x/4.x count_info)
    case 0x80105011: // SNDCTL_DSP_GETIPTR (16-byte count_info)
    case 0x80045011: // SNDCTL_DSP_GETIPTR
    case 0x00005011: // SNDCTL_DSP_GETIPTR
    {
        struct {
            int bytes;
            int blocks;
            int ptr;
        } *info = (void *)arg;
        if (!info) return -14;
        spinlock_acquire(&hda_stream_lock);
        int bytes = (int)(total_played_bytes & 0x7FFFFFFF);
        int blocks = (int)(total_played_blocks & 0x7FFFFFFF);
        int ptr = (int)ring_tail;
        spinlock_release(&hda_stream_lock);
        info->bytes = bytes;
        info->blocks = blocks;
        info->ptr = ptr;
        return 0;
    }
    case 0x40045010: // SNDCTL_DSP_SETTRIGGER
    case 0xC0045010:
    case 0x00005010:
    {
        int *trig = (int *)arg;
        if (!trig) return -14;
        int requested = *trig;
        spinlock_acquire(&hda_stream_lock);
        if (requested & 0x02) { // PCM_ENABLE_OUTPUT
            if (!hda_is_playing && ring_count >= HDA_BUFFER_SIZE) {
                hda_start_stream();
            }
        } else if (requested == 0) {
            if (hda_is_playing) {
                uint8_t ctl0 = hda_sd_read8(HDA_SD_CTL);
                hda_sd_write8(HDA_SD_CTL, ctl0 & ~HDA_SD_CTL_RUN);
                hda_is_playing = false;
            }
        }
        spinlock_release(&hda_stream_lock);
        return 0;
    }
    case 0x80045010: // SNDCTL_DSP_GETTRIGGER
    {
        int *trig = (int *)arg;
        if (!trig) return -14;
        spinlock_acquire(&hda_stream_lock);
        int value = hda_is_playing ? 0x02 : 0x00;
        spinlock_release(&hda_stream_lock);
        *trig = value;
        return 0;
    }
    case 0x80044D1D: // SNDCTL_DSP_GETODELAY (OSS 4.0)
    case 0x80045017: // SNDCTL_DSP_GETODELAY (OSS 3.x)
    {
        int *delay = (int *)arg;
        if (!delay) return -14;
        *delay = (int)hda_get_delay_bytes();
        return 0;
    }
    case 0x80045002: // SOUND_PCM_READ_RATE
    case 0xC0045002: // SNDCTL_DSP_SPEED
    {
        uint32_t *rate = (uint32_t *)arg;
        if (!rate) return -14;
        uint32_t requested = *rate;
        spinlock_acquire(&hda_stream_lock);
        if (requested >= 8000 && requested <= 192000) {
            current_sample_rate = requested;
            hda_apply_format(current_sample_rate, current_channels, current_bits);
        }
        uint32_t value = current_sample_rate;
        spinlock_release(&hda_stream_lock);
        *rate = value;
        return 0;
    }
    case 0xC0045003: // SNDCTL_DSP_STEREO
    {
        int *stereo = (int *)arg;
        if (!stereo) return -14;
        int requested = *stereo;
        spinlock_acquire(&hda_stream_lock);
        current_channels = requested ? 2 : 1;
        hda_apply_format(current_sample_rate, current_channels, current_bits);
        int value = (current_channels == 2);
        spinlock_release(&hda_stream_lock);
        *stereo = value;
        return 0;
    }
    case 0x80045006: // SOUND_PCM_READ_CHANNELS
    case 0xC0045006: // SNDCTL_DSP_CHANNELS
    {
        int *ch = (int *)arg;
        if (!ch) return -14;
        int requested = *ch;
        spinlock_acquire(&hda_stream_lock);
        if (requested == 1 || requested == 2) {
            current_channels = (uint8_t)requested;
            hda_apply_format(current_sample_rate, current_channels, current_bits);
        }
        int value = current_channels;
        spinlock_release(&hda_stream_lock);
        *ch = value;
        return 0;
    }
    case 0x80045005: // SOUND_PCM_READ_BITS
    case 0xC0045005: // SNDCTL_DSP_SETFMT
    {
        int *fmt = (int *)arg;
        if (!fmt) return -14;
        int requested = *fmt;
        spinlock_acquire(&hda_stream_lock);
        if (requested == 0x00000008) { // AFMT_U8
            current_bits = 8;
        } else if (requested == 0x00000010 || requested == 0x00000020 || requested == 0x00001000) { // AFMT_S16_LE / BE / S32
            current_bits = 16;
        }
        hda_apply_format(current_sample_rate, current_channels, current_bits);
        int value = (current_bits == 8) ? 0x00000008 : 0x00000010;
        spinlock_release(&hda_stream_lock);
        *fmt = value;
        return 0;
    }
    case 0x80044D76: // OSS_GETVERSION
    {
        int *ver = (int *)arg;
        if (!ver) return -14;
        *ver = 0x040000;
        return 0;
    }
    case 0x80044D00: // SOUND_MIXER_READ_VOLUME
    case 0x80044D04: // SOUND_MIXER_READ_PCM
    case 0xC0044D00: // SOUND_MIXER_WRITE_VOLUME
    case 0xC0044D04: // SOUND_MIXER_WRITE_PCM
    {
        int *vol = (int *)arg;
        if (!vol) return -14;
        *vol = 0x6464; // 100% Left, 100% Right
        return 0;
    }
    case 0x80044DFF: // SOUND_MIXER_READ_DEVMASK
    case 0x80044DFE: // SOUND_MIXER_READ_RECMASK
    case 0x80044DFD: // SOUND_MIXER_READ_STEREODEVS
    {
        int *mask = (int *)arg;
        if (!mask) return -14;
        *mask = 0x11;
        return 0;
    }
    default:
        return -25; // ENOTTY
    }
}

int hda_poll_handler(int events) {
    if (!hda_present)
        return 0;

    int revents = 0;
    // Writable while hda_write_pcm() would not block.
    if ((events & (POLLOUT | POLLWRNORM)) && hda_get_free_bytes() >= 4) {
        revents |= (events & (POLLOUT | POLLWRNORM));
    }
    return revents;
}

static int hda_vfs_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg) {
    (void)node;
    return hda_ioctl_handler(request, arg);
}

static int hda_vfs_poll(struct vfs_node *node, int events) {
    (void)node;
    return hda_poll_handler(events);
}

void hda_register_vfs(void) {
    if (!hda_present)
        return;

    vfs_node_t *node = kmalloc(sizeof(vfs_node_t));
    if (!node)
        return;

    vfs_node_init(node);
    strcpy(node->name, "hda_audio");
    node->flags = FS_CHARDEV;
    node->mask = 0666;
    node->length = 0;
    node->write = hda_vfs_write;
    node->ioctl = hda_vfs_ioctl;
    node->poll = hda_vfs_poll;
    wait_queue_init(&hda_wait_queue);
    node->wait_queue = &hda_wait_queue;

    fb_register_device_node("hda_audio", node);
}
