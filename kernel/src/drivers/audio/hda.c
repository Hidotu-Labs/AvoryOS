#include "hda_internal.h"
volatile uint8_t *hda_base = NULL;
bool hda_present = false;
bool hda_s3_suspended = false;
bool hda_s3_was_playing = false;
bool hda_s3_failed = false;
uint8_t hda_iss = 0;  // Input Streams count

// Active Codec & Widget Route
uint8_t active_codec = 0;
uint8_t active_dac_nid = 0;
uint8_t active_pin_nid = 0;
uint8_t active_afg_nid = 0;
bool hda_route_valid = false;
uint32_t active_dac_pcm_caps = 0; // HDA_PARAM_PCM_SIZE_RATE of the DAC

// Active Stream Format
uint32_t current_sample_rate = 48000;
uint8_t  current_channels = 2;
uint8_t  current_bits = 16;
uint64_t hda_bdl_phys = 0;
uint8_t *hda_buffers[HDA_BDL_ENTRIES];
volatile uint32_t hda_underflow_count = 0;
// Real audio bytes sitting in the DMA ring that have not played out yet, plus
// per-slot accounting so silence padding never inflates the delay figure.
volatile uint32_t hda_dma_pending = 0;
uint16_t hda_slot_bytes[HDA_BDL_ENTRIES];

// LPIB-driven DMA bookkeeping.  hda_lpib_pos counts bytes played since the
// stream started, hda_refill_pos counts descriptors reprogrammed since then,
// and hda_last_lpib is the raw ring offset at the previous service call.
volatile uint32_t hda_last_lpib = 0;
static uint32_t hda_last_wallclk = 0;
volatile uint64_t hda_lpib_pos = 0;
volatile uint64_t hda_refill_pos = 0;
volatile uint8_t  hda_playing_desc = 0;

// Adaptive queue headroom.  After an underrun the cap doubles so a starved
// application can stay further ahead, then decays back once playback has been
// clean for a while.  Keeps idle latency low without sizzling under load.
#define HDA_SAFETY_MAX_SCALE 4
#define HDA_MAX_QUEUE_BYTES  (128 * 1024)
uint32_t hda_queue_base = HDA_DEFAULT_QUEUE_BYTES;
uint32_t hda_safety_scale = 1;
volatile uint64_t hda_last_underrun_ms = 0;
uint32_t hda_last_grow_ms = 0;
volatile uint32_t hda_queue_limit = HDA_DEFAULT_QUEUE_BYTES;
struct hda_stats_def hda_stats;
uint8_t hda_dac_gain, hda_pin_gain;

// Kernel Audio Ring Buffer
uint8_t *hda_ring = NULL;
volatile uint32_t ring_tail = 0;
volatile uint32_t ring_count = 0;
volatile bool hda_is_playing = false;
volatile uint64_t total_played_bytes = 0;
volatile uint32_t total_played_blocks = 0;

// Wait Queue for blocking writes & poll
wait_queue_t hda_wait_queue;
/* Shared by producers on every CPU and the completion IRQ. */
spinlock_t hda_stream_lock = SPINLOCK_INIT;
// Invoked from the ISR so upper layers can refill the queue (ALSA mmap path).
void (*hda_tick_callback)(void) = NULL;

// MMIO Access Helpers
static inline uint8_t hda_read8(uint32_t reg) {
    return *(volatile uint8_t *)(hda_base + reg);
}

static inline uint16_t hda_sd_read16(uint32_t reg) {
    return *(volatile uint16_t *)(hda_base + hda_stream_offset + reg);
}

static inline uint32_t hda_sd_read32(uint32_t reg) {
    return *(volatile uint32_t *)(hda_base + hda_stream_offset + reg);
}

static inline void hda_sd_write16(uint32_t reg, uint16_t val) {
    *(volatile uint16_t *)(hda_base + hda_stream_offset + reg) = val;
}

static inline void hda_sd_write32(uint32_t reg, uint32_t val) {
    *(volatile uint32_t *)(hda_base + hda_stream_offset + reg) = val;
}

// Write samples back to memory.  A controller that issues no-snoop reads
// bypasses the CPU caches and would otherwise play stale cache lines.
void hda_flush_samples(const void *data, uint32_t bytes) {
    if (!bytes)
        return;
    uintptr_t end = (uintptr_t)data + bytes;
    for (uintptr_t line = (uintptr_t)data & ~(uintptr_t)63; line < end; line += 64)
        __asm__ volatile("clflush (%0)" :: "r"(line) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

// Immediate Command Execution
uint32_t hda_exec_verb(uint8_t codec, uint8_t nid, uint16_t verb, uint8_t param) {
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

uint32_t hda_exec_verb_16(uint8_t codec, uint8_t nid, uint8_t verb, uint16_t param) {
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
uint16_t hda_compute_format(uint32_t rate, uint8_t channels, uint8_t bits) {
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

// Reset the stream and program its descriptor.  The reset is what moves the
// DMA engine back to descriptor 0: toggling RUN only pauses and resumes it on
// real controllers (QEMU rewinds on RUN, which hides the difference).
bool hda_program_stream(void) {
    hda_stop_dma();
    hda_sd_write8(HDA_SD_CTL, HDA_SD_CTL_SRST);
    int timeout = 300;
    while (!(hda_sd_read8(HDA_SD_CTL) & HDA_SD_CTL_SRST) && --timeout)
        io_wait();
    hda_sd_write8(HDA_SD_CTL, 0);
    timeout = 300;
    while ((hda_sd_read8(HDA_SD_CTL) & HDA_SD_CTL_SRST) && --timeout)
        io_wait();
    if (!timeout)
        hda_stats.reset_timeouts++;

    hda_sd_write8(HDA_SD_STS, 0x1C);
    hda_sd_write8(HDA_SD_CTL + 2, (1U << 4)); // Stream Tag 1
    hda_sd_write32(HDA_SD_BDLPL, (uint32_t)hda_bdl_phys);
    hda_sd_write32(HDA_SD_BDLPU, (uint32_t)(hda_bdl_phys >> 32));
    hda_sd_write32(HDA_SD_CBL, HDA_HW_BYTES);
    hda_sd_write16(HDA_SD_LVI, HDA_BDL_ENTRIES - 1);
    hda_sd_write16(HDA_SD_FMT, hda_compute_format(current_sample_rate,
                                                 current_channels,
                                                 current_bits));
    return timeout != 0;
}

// Apply Hardware Format
void hda_apply_format(uint32_t rate, uint8_t channels, uint8_t bits) {
    if (!hda_present) return;

    uint16_t fmt = hda_compute_format(rate, channels, bits);

    hda_stop_dma();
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
        hda_flush_samples(hda_buffers[slot] + offset, count);
        ring_tail = (ring_tail + count) % HDA_RING_SIZE;
        ring_count -= count;
        hda_slot_bytes[slot] += count;
        hda_dma_pending += count;
    }
}

// Effective queue cap = client-requested base x adaptive safety scale.
void hda_apply_queue_limit(void) {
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

// Prime every descriptor from the staging ring and start the DMA engine.
// hda_program_stream() puts the DMA engine at BDL entry 0 with LPIB 0, so the
// slot rotation always starts from zero.
void hda_start_stream(void) {
    if (!hda_present)
        return;

    hda_program_stream();
    hda_stats.starts++;
    hda_last_lpib = 0;
    hda_lpib_pos = 0;
    hda_refill_pos = 0;
    hda_playing_desc = 0;
    hda_underflow_count = 0;

    uint32_t pending = 0;
    for (int i = 0; i < HDA_BDL_ENTRIES; i++) {
        uint32_t copied = hda_fill_dma_slot(hda_buffers[i]);
        hda_flush_samples(hda_buffers[i], HDA_BUFFER_SIZE);
        hda_slot_bytes[i] = (uint16_t)copied;
        pending += copied;
    }
    hda_dma_pending = pending;

    hda_sd_write8(HDA_SD_CTL, HDA_SD_CTL_RUN | HDA_SD_CTL_IOCE |
                              HDA_SD_CTL_FEIE | HDA_SD_CTL_DEIE);
    hda_last_wallclk = hda_read32(HDA_REG_WALCLK);
    hda_is_playing = true;
}

// Bytes played since the last call.  LPIB only gives the position within the
// DMA ring, so the controller's 24 MHz wall clock settles the two ambiguous
// cases: a position that briefly reads lower than before (which would look like
// almost a full revolution and blank the whole ring), and a service gap longer
// than one revolution.
static uint32_t hda_advance_position(void) {
    uint32_t lpib = hda_sd_read32(HDA_SD_LPIB) % HDA_HW_BYTES;
    uint32_t wallclk = hda_read32(HDA_REG_WALCLK);
    uint32_t delta = (lpib + HDA_HW_BYTES - hda_last_lpib) % HDA_HW_BYTES;
    uint64_t byte_rate = (uint64_t)current_sample_rate * current_channels *
                         (current_bits / 8);
    uint64_t expected = (uint64_t)(uint32_t)(wallclk - hda_last_wallclk) *
                        byte_rate / 24000000U;

    if (delta > HDA_HW_BYTES / 2 && expected < delta / 2) {
        hda_stats.lpib_backsteps++;
        return 0; // keep the old position until the register passes it
    }
    if (expected > delta) {
        uint32_t laps = (uint32_t)((expected - delta + HDA_HW_BYTES / 4) /
                                   HDA_HW_BYTES);
        hda_stats.missed_laps += laps;
        delta += laps * HDA_HW_BYTES;
    }
    hda_last_lpib = lpib;
    hda_last_wallclk = wallclk;
    return delta;
}

// Program every descriptor the DAC has finished since the last call.
// The live descriptor is excluded from refilling. Must hold hda_stream_lock.
// This routine never invokes callbacks: callers may be submitting ALSA data.
void hda_service_descriptors(void) {
    uint32_t delta = hda_advance_position();
    uint32_t lpib = hda_last_lpib;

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
            hda_stats.underruns++;
            hda_note_underrun();
        } else hda_underflow_count = 0;
        hda_slot_bytes[slot] = 0;
        memset(hda_buffers[slot], 0, HDA_BUFFER_SIZE);
        hda_flush_samples(hda_buffers[slot], HDA_BUFFER_SIZE);
        hda_refill_pos++;
        refills++;
    }
    // After a gap of more than one revolution every slot has been recycled.
    if (hda_refill_pos < completed)
        hda_refill_pos = completed;

    if (hda_underflow_count > HDA_BDL_ENTRIES)
        hda_underflow_count = HDA_BDL_ENTRIES;
    hda_refill_future_slots(lpib);
}

// Hardware Interrupt Service Routine
void hda_isr(struct registers *regs) {
    (void)regs;
    if (!hda_present)
        return;

    uint32_t intsts = hda_read32(HDA_REG_INTSTS);
    if (intsts == 0xFFFFFFFFU || !(intsts & HDA_INTCTL_SIE(hda_iss)))
        return;

    const uint8_t events = HDA_SD_STS_BCIS | HDA_SD_STS_FIFOE | HDA_SD_STS_DESE;
    uint8_t seen = 0, sts;

    spinlock_acquire(&hda_stream_lock);
    /* MSI sends a new message only after every cause has been cleared, so
     * recheck for one that arrived while the first was being acknowledged. */
    for (int i = 0; i < 4 && (sts = hda_sd_read8(HDA_SD_STS) & events); i++) {
        hda_sd_write8(HDA_SD_STS, sts);
        seen |= sts;
    }
    if (seen) {
        hda_stats.irqs++;
        if (seen & HDA_SD_STS_FIFOE) hda_stats.fifo_errors++;
        if (seen & HDA_SD_STS_DESE) hda_stats.desc_errors++;
        if ((seen & HDA_SD_STS_BCIS) && hda_is_playing)
            hda_service_descriptors();
    }
    spinlock_release(&hda_stream_lock);
    if (seen & HDA_SD_STS_BCIS) {
        if (hda_tick_callback) {
            hda_tick_callback();
        }
        // Wake all threads blocked on wait_queue / poll
        wait_queue_wake_all(&hda_wait_queue);
    }
}

// Output amplifier step that means 0 dB.  Anything above it is a boost, which
// clips full-scale samples.
static uint8_t hda_unity_gain(uint8_t nid) {
    uint32_t wcap = hda_exec_verb(active_codec, nid, HDA_VERB_GET_PARAM,
                                  HDA_PARAM_AUDIO_WIDGET_CAP);
    if (!(wcap & (1U << 2))) // no output amplifier
        return 0;
    // Bit 3: the widget overrides the function group's amplifier parameters.
    uint8_t source = (wcap & (1U << 3)) ? nid : active_afg_nid;
    return hda_exec_verb(active_codec, source, HDA_VERB_GET_PARAM,
                         HDA_PARAM_OUTPUT_AMP_CAP) & 0x7F;
}

// Discover and Route Codec Audio Path
bool hda_setup_codec(void) {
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

    // Configure Pin Complex: Enable Output + EAPD
    hda_exec_verb(active_codec, active_pin_nid, HDA_VERB_SET_PIN_WIDGET_CTRL, 0x40); // Pin Out Enable
    hda_exec_verb(active_codec, active_pin_nid, HDA_VERB_SET_EAPD_BTLENABLE, 0x02);  // EAPD On

    hda_pin_gain = hda_unity_gain(active_pin_nid);
    hda_dac_gain = hda_unity_gain(active_dac_nid);
    hda_apply_gain();
    kprintf("[HDA] Route: codec %u DAC 0x%02x (gain 0x%02x) -> pin 0x%02x (gain 0x%02x)\n",
            active_codec, active_dac_nid, hda_dac_gain, active_pin_nid,
            hda_pin_gain);

    // Configure DAC: Route to Stream 1 Channel 0
    hda_exec_verb(active_codec, active_dac_nid, HDA_VERB_SET_CONV_STREAM_CHAN, (1 << 4) | 0); // Stream 1, Channel 0
    hda_exec_verb_16(active_codec, active_dac_nid, 0x2, HDA_FMT_48KHZ_16BIT_STEREO);

    hda_route_valid = true;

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
