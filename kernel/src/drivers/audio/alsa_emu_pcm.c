#include "alsa_emu_internal.h"

static void alsa_set_interval(struct snd_interval *it, uint32_t val) {
    it->min = val;
    it->max = val;
    it->openmin = 0;
    it->openmax = 0;
    it->integer = 1;
    it->empty = 0;
}

/* Refine by intersection, retaining open endpoints. An impossible request
 * must remain impossible so alsa-lib can choose its software converters. */
bool alsa_refine_interval(struct snd_interval *it, uint32_t min, uint32_t max) {
    if (it->empty) return false;
    if (it->min < min) { it->min = min; it->openmin = 0; }
    if (it->max > max) { it->max = max; it->openmax = 0; }
    it->integer = 1;
    if (it->min > it->max ||
        (it->min == it->max && (it->openmin || it->openmax))) {
        it->empty = 1;
        return false;
    }
    return true;
}

uint8_t alsa_format_to_bits(uint32_t fmt_mask) {
    if (!fmt_mask) {
        return 16;
    }
    uint32_t fmt = 1U << __builtin_ctz(fmt_mask);
    if (fmt & ((1U << 10) | (1U << 14))) {
        return 32;
    }
    if (fmt & (1U << 6)) {
        return 24;
    }
    if (fmt & ((1U << 0) | (1U << 1))) {
        return 8;
    }
    return 16;
}

/* Keep the standard ALSA card listing available to tools that consult
 * /proc/asound/cards before opening the control and PCM character devices. */
static uint32_t alsa_proc_cards_read(vfs_node_t *node, uint32_t offset,
                                    uint32_t size, uint8_t *buffer) {
    (void)node;
    static char text[512];
    uint32_t length = 0;
    spinlock_acquire(&alsa_cards_lock);
    struct alsa_card_state *hda = alsa_cards[0];
    if (hda && hda->online) {
        static const char legacy_hda[] =
            " 0 [HDA            ]: HDA - AvoryOS HDA Audio\n"
            "                      AvoryOS QEMU High Definition Audio\n";
        memcpy(text, legacy_hda, sizeof(legacy_hda) - 1);
        length = sizeof(legacy_hda) - 1;
    }
    for (uint32_t i = 1; i < ALSA_MAX_CARDS; i++) {
        struct alsa_card_state *card = alsa_cards[i];
        if (!card || !card->online)
            continue;
        int n = snprintf(text + length, sizeof(text) - length,
                         "%2u [%-16.16s]: %s - %s\n"
                         "                      AvoryOS %s playback\n",
                         i, card->name,
                         card->dynamic ? "USB" : "HDA",
                         card->name,
                         card->dynamic ? "USB audio" : "HDA");
        if (n < 0 || (uint32_t)n >= sizeof(text) - length) {
            length = sizeof(text) - 1;
            break;
        }
        length += (uint32_t)n;
    }
    if (!length) {
        static const char no_cards[] = "--- no soundcards ---\n";
        memcpy(text, no_cards, sizeof(no_cards));
        length = sizeof(no_cards) - 1;
    }
    spinlock_release(&alsa_cards_lock);
    if (offset >= length)
        return 0;
    if (size > length - offset)
        size = length - offset;
    memcpy(buffer, text + offset, size);
    return size;
}

static uint32_t alsa_proc_hda_read(vfs_node_t *node, uint32_t offset,
                                  uint32_t size, uint8_t *buffer) {
    (void)node;
    char text[768];
    int length = hda_format_stats(text, sizeof(text));
    if (length < 0)
        return 0;
    if ((uint32_t)length >= sizeof(text))
        length = sizeof(text) - 1;
    if (offset >= (uint32_t)length)
        return 0;
    if (size > (uint32_t)length - offset)
        size = (uint32_t)length - offset;
    memcpy(buffer, text + offset, size);
    return size;
}

void alsa_register_proc_cards(void) {
    vfs_node_t *proc_dir = vfs_resolve_path("/proc");
    if (!proc_dir)
        return;
    if (VFS_OP(proc_dir, mkdir))
        proc_dir->ops->mkdir(proc_dir, "asound", 0555);
    vfs_close(proc_dir);

    vfs_node_t *asound_dir = vfs_resolve_path("/proc/asound");
    if (!asound_dir)
        return;
    vfs_node_t *cards = kmalloc(sizeof(vfs_node_t));
    if (cards) {
        vfs_node_init(cards);
        strcpy(cards->name, "cards");
        cards->flags = FS_FILE | FS_PERSISTENT;
        cards->mask = 0444;
        cards->read = alsa_proc_cards_read;
        ramfs_mount_node(asound_dir, cards);
    }
    vfs_node_t *hda = hda_is_present() ? kmalloc(sizeof(vfs_node_t)) : NULL;
    if (hda) {
        vfs_node_init(hda);
        strcpy(hda->name, "hda");
        hda->flags = FS_FILE | FS_PERSISTENT;
        hda->mask = 0444;
        hda->read = alsa_proc_hda_read;
        ramfs_mount_node(asound_dir, hda);
    }
    vfs_close(asound_dir);
}

// Publish the hardware pointer into the mmap status page.  alsa-lib reads
// hw_ptr straight from that page to pace writes, so it must advance while the
// stream plays, not only when an ioctl happens to be issued.
//
// Must hold pump_lock: the pointer is derived from two values (frames handed
// over and frames still queued), and mixing an old one with a new one makes it
// jump, so the client writes into the wrong place.
void alsa_publish_hw_ptr_locked(struct alsa_card_state *card) {
    uint32_t frame_size = alsa_frame_bytes(card);
    uint64_t delay_frames = 0;
    uint64_t previous = alsa_hw_ptr;
    // Writers advance appl_ptr after queueing, without pump_lock.  Sampling it
    // before the delay can only make the result too low, never too high.
    uint64_t appl = __atomic_load_n(&alsa_appl_ptr, __ATOMIC_ACQUIRE);
    if (card->dynamic && card->backend_ops.pointer) {
        alsa_hw_ptr = card->backend_ops.pointer(card->backend_ctx);
    } else if (hda_is_present()) {
        delay_frames = hda_get_delay_bytes() / frame_size;
    }
    if (!card->dynamic && alsa_access_mmap) {
        // MMAP mode: frames written by the client may still sit in alsa_dma_buf
        // waiting for the pump, so hw_ptr is derived from what has actually
        // been handed to (and played by) the DMA, not from appl_ptr.
        alsa_hw_ptr = (alsa_mmap_consumed > delay_frames)
                          ? (alsa_mmap_consumed - delay_frames) : 0;
    } else if (!card->dynamic) {
        alsa_hw_ptr = (appl > delay_frames) ? (appl - delay_frames) : 0;
    }
    // Played frames cannot become unplayed while the stream runs.
    if (!card->dynamic && alsa_hw_ptr < previous &&
        (alsa_pcm_state == 3 /* RUNNING */ || alsa_pcm_state == 5 /* DRAINING */))
        alsa_hw_ptr = previous;

    if (alsa_status_page_virt) {
        struct snd_pcm_mmap_status *st = (struct snd_pcm_mmap_status *)alsa_status_page_virt;
        st->state = alsa_pcm_state;
        st->hw_ptr = alsa_hw_ptr;
        extern uint64_t lapic_timer_get_ms(void);
        uint64_t ms = lapic_timer_get_ms();
        st->tstamp.tv_sec = ms / 1000;
        st->tstamp.tv_nsec = (ms % 1000) * 1000000;
    }
}

// Frames that may still be queued without exceeding the negotiated buffer.
uint64_t alsa_avail_frames(struct alsa_card_state *card) {
    uint32_t frame_size = alsa_frame_bytes(card);
    uint64_t buffer_frames = alsa_buffer_frames;
    if (buffer_frames == 0) {
        buffer_frames = ALSA_DMA_BUF_SIZE / frame_size;
    }
    // hw_ptr is the played position; everything between it and the client's
    // write pointer is queued (HDA ring or still in the mmap buffer).
    uint64_t used = (alsa_appl_ptr > alsa_hw_ptr) ? (alsa_appl_ptr - alsa_hw_ptr) : 0;
    if (used > buffer_frames) {
        used = buffer_frames;
    }
    return buffer_frames - used;
}

/* PipeWire deliberately sets LONG_MAX and explicitly starts after priming.
 * A write into PREPARED must not start the hardware behind its back. */
void alsa_start_if_ready(struct alsa_card_state *card) {
    if (alsa_pcm_state == 2 && alsa_appl_ptr >= alsa_start_threshold) {
        if (card->dynamic) {
            if (card->backend_ops.start)
                card->backend_ops.start(card->backend_ctx);
        } else if (hda_is_present()) {
            hda_start_playback();
        }
        alsa_pcm_state = 3;
    }
}

uint32_t alsa_queue_pcm(struct alsa_card_state *card,
                               const uint8_t *samples, uint32_t bytes) {
    uint32_t frame_bytes = alsa_frame_bytes(card);
    if (card->dynamic) {
        if (!card->backend_ops.write || !card->backend_open || !frame_bytes)
            return 0;
        uint32_t frames = bytes / frame_bytes;
        uint32_t accepted = card->backend_ops.write(card->backend_ctx,
                                                     samples, frames);
        if (accepted > frames)
            accepted = frames;
        return accepted * frame_bytes;
    }
    if (hda_is_present())
        return hda_write_pcm((uint8_t *)samples, bytes, alsa_sample_rate,
                             alsa_channels, alsa_bits);
    vfs_node_t *dsp = fb_lookup_device("dsp");
    return dsp && dsp->write ? dsp->write(dsp, 0, bytes, (uint8_t *)samples)
                             : 0;
}

// Move newly written mmap frames from alsa_dma_buf into the HDA ring.  In
// MMAP access mode nothing issues a write ioctl, so the kernel has to observe
// the shared write pointer itself; this runs from the HDA interrupt (tick
// callback) and from the query ioctls.  hda_queue_pcm() handles its own IRQ
// masking and never blocks.
void alsa_mmap_pump_locked(struct alsa_card_state *card) {
    if (!alsa_access_mmap || (!card->dynamic && !hda_is_present()) ||
        (card->dynamic && !card->online) || !alsa_dma_buf_virt ||
        !alsa_buffer_frames) {
        return;
    }

    uint64_t appl = alsa_appl_ptr;
    if (alsa_control_page_virt) {
        uint64_t ctrl_appl = ((struct snd_pcm_mmap_control *)alsa_control_page_virt)->appl_ptr;
        if (ctrl_appl > appl) {
            appl = ctrl_appl;
            alsa_appl_ptr = appl;
        }
    }

    if (appl <= alsa_mmap_consumed) {
        alsa_publish_hw_ptr_locked(card);
        return;
    }

    uint32_t frame_size = alsa_frame_bytes(card);
    uint64_t pending = appl - alsa_mmap_consumed;
    if (pending > alsa_buffer_frames) {
        pending = alsa_buffer_frames;
    }

    while (pending) {
        uint64_t off = alsa_mmap_consumed % alsa_buffer_frames;
        uint64_t cont = alsa_buffer_frames - off;
        if (pending < cont) {
            cont = pending;
        }
        const uint8_t *samples = alsa_dma_buf_virt + off * frame_size;
        uint32_t bytes = (uint32_t)(cont * frame_size);
        uint32_t accepted = card->dynamic
                                ? alsa_queue_pcm(card, samples, bytes)
                                : hda_queue_pcm(samples, bytes, alsa_sample_rate,
                                                alsa_channels, alsa_bits);
        if (accepted < frame_size) {
            break;
        }
        uint64_t done = accepted / frame_size;
        alsa_mmap_consumed += done;
        pending -= done;
    }

    alsa_start_if_ready(card);
    alsa_publish_hw_ptr_locked(card);
}

/* What poll() reports as POLLOUT. */
bool alsa_pcm_writable(struct alsa_card_state *card) {
    if (alsa_pcm_state == 4 /* XRUN */ || alsa_pcm_state == 2 /* PREPARED */)
        return true;
    uint64_t avail_min = alsa_avail_min ? alsa_avail_min : 1;
    if (alsa_control_page_virt) {
        uint64_t m = ((struct snd_pcm_mmap_control *)alsa_control_page_virt)->avail_min;
        if (m)
            avail_min = m;
    }
    return alsa_avail_frames(card) >= avail_min;
}

void alsa_wake_waiters(struct alsa_card_state *card) {
    extern void wait_queue_wake_all(void *wq);
    if (card && card->dynamic) {
        if (card->pcm_node && card->pcm_node->wait_queue)
            wait_queue_wake_all(card->pcm_node->wait_queue);
    } else if (hda_is_present()) {
        wait_queue_wake_all(hda_get_wait_queue());
    }
}

void alsa_emu_pcm_tick(void) {
    struct alsa_card_state *card = &alsa_hda_card;
    if (!card->online)
        return;
    alsa_mmap_pump(card);
    alsa_publish_hw_ptr(card);
}

void alsa_emu_pcm_notify(int card_index) {
    if (card_index < 0 || card_index >= ALSA_MAX_CARDS)
        return;
    spinlock_acquire(&alsa_cards_lock);
    struct alsa_card_state *card = alsa_cards[card_index];
    if (!card || !card->online) {
        spinlock_release(&alsa_cards_lock);
        return;
    }
    __atomic_add_fetch(&card->active_users, 1, __ATOMIC_ACQ_REL);
    spinlock_release(&alsa_cards_lock);
    alsa_mmap_pump(card);
    alsa_publish_hw_ptr(card);
    /* This runs for every packet, 1000 times a second. Only poll() waits
     * here, and it would go back to sleep while there is no room. */
    if (alsa_pcm_writable(card))
        alsa_wake_waiters(card);
    __atomic_sub_fetch(&card->active_users, 1, __ATOMIC_ACQ_REL);
}

/* HW_REFINE intersects constraints; it must never pick a default period or
 * replace an exact buffer. Rate plugins use the negotiated period ratio to
 * map input frames to hardware frames, so changing it in HW_PARAMS drops
 * samples even when the rate fields themselves are correct. */
static uint32_t alsa_div_ceil(uint64_t n, uint32_t d) {
    return (uint32_t)((n + d - 1) / d);
}

int alsa_reconcile_hw_params(struct alsa_card_state *card,
                                    struct snd_pcm_hw_params *p, bool commit) {
    struct snd_interval *it = p->intervals;
    uint32_t formats = p->masks[1].bits[0];
    uint32_t min_bits = (formats & (1U << 2)) ? 16 : 32;
    uint32_t max_bits = (formats & (1U << 10)) ? 32 : 16;
#define NARROW(i, lo, hi) do { \
    if (!alsa_refine_interval(&it[i], (lo), (hi))) return -22; \
} while (0)
    NARROW(0, min_bits, max_bits);
    NARROW(2, 2, 2);
    NARROW(3, 48000, 48000);
    for (unsigned pass = 0; pass < 32; pass++) {
        struct snd_interval before[12];
        memcpy(before, it, sizeof(before));
        uint32_t min_frame = it[0].min / 8 * 2;
        uint32_t max_frame = it[0].max / 8 * 2;
        NARROW(1, min_frame * 8, max_frame * 8);
        NARROW(5, alsa_div_ceil(it[6].min, max_frame), it[6].max / min_frame);
        NARROW(9, alsa_div_ceil(it[10].min, max_frame), it[10].max / min_frame);
        NARROW(6, it[5].min * min_frame, it[5].max * max_frame);
        NARROW(10, it[9].min * min_frame, it[9].max * max_frame);
        NARROW(4, (uint64_t)it[5].min * 1000000 / 48000,
                  alsa_div_ceil((uint64_t)it[5].max * 1000000, 48000));
        NARROW(8, (uint64_t)it[9].min * 1000000 / 48000,
                  alsa_div_ceil((uint64_t)it[9].max * 1000000, 48000));
        NARROW(5, alsa_div_ceil((uint64_t)it[4].min * 48000, 1000000),
                  alsa_div_ceil(((uint64_t)it[4].max + 1) * 48000, 1000000) - 1);
        NARROW(9, alsa_div_ceil((uint64_t)it[8].min * 48000, 1000000),
                  alsa_div_ceil(((uint64_t)it[8].max + 1) * 48000, 1000000) - 1);
        NARROW(9, it[5].min * it[7].min, it[5].max * it[7].max);
        NARROW(5, alsa_div_ceil(it[9].min, it[7].max), it[9].max / it[7].min);
        NARROW(7, alsa_div_ceil(it[9].min, it[5].max), it[9].max / it[5].min);
        if (!memcmp(before, it, sizeof(before))) break;
    }
    if (!commit) return 0;

    uint32_t bits = alsa_format_to_bits(formats);
    uint32_t frame_bytes = bits / 8 * 2;
    NARROW(0, bits, bits);
    NARROW(1, frame_bytes * 8, frame_bytes * 8);
    uint32_t period = it[5].min + !!it[5].openmin;
    NARROW(5, period, period);
    if (alsa_reconcile_hw_params(card, p, false)) return -22;
    uint32_t periods;
    if (alsa_interval_exact(&it[9])) {
        if (it[9].min % period) return -22;
        periods = it[9].min / period;
    } else {
        periods = it[7].min + !!it[7].openmin;
        if (periods < 4 && it[7].max >= 4) periods = 4;
    }
    NARROW(7, periods, periods);
    uint32_t buffer = period * periods;
    NARROW(9, buffer, buffer);
    NARROW(6, period * frame_bytes, period * frame_bytes);
    NARROW(10, buffer * frame_bytes, buffer * frame_bytes);
    /* Time fields may round up or down by a microsecond; retain the exact
     * endpoint selected by alsa-lib instead of replacing its geometry. */
    if (alsa_reconcile_hw_params(card, p, false)) return -22;
    if (!alsa_interval_exact(&it[4])) alsa_set_interval(&it[4], it[4].min);
    if (!alsa_interval_exact(&it[8])) alsa_set_interval(&it[8], it[8].min);
#undef NARROW
    return 0;
}
