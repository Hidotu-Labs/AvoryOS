#include "alsa_emu_internal.h"
#define ALSA_PCM_VERSION 0x0002000F

// ALSA PCM IOCTLs
#define SNDRV_PCM_IOCTL_PVERSION        0x80044100
#define SNDRV_PCM_IOCTL_INFO            0x81204101
#define SNDRV_PCM_IOCTL_TSTAMP          0x40044102
#define SNDRV_PCM_IOCTL_TTSTAMP         0x40044103
#define SNDRV_PCM_IOCTL_USER_PVERSION   0x40044104
#define SNDRV_PCM_IOCTL_HW_REFINE       0xC2604110
#define SNDRV_PCM_IOCTL_HW_PARAMS       0xC2604111
#define SNDRV_PCM_IOCTL_HW_FREE         0x00004112
#define SNDRV_PCM_IOCTL_SW_PARAMS       0xC0884113
#define SNDRV_PCM_IOCTL_SW_PARAMS_OLD   0xC0684113
#define SNDRV_PCM_IOCTL_STATUS          0x80984120
#define SNDRV_PCM_IOCTL_DELAY           0x80084121
#define SNDRV_PCM_IOCTL_HWSYNC          0x00004122
#define SNDRV_PCM_IOCTL_SYNC_PTR        0xC0884123
#define SNDRV_PCM_IOCTL_STATUS_EXT      0xC0984124
#define SNDRV_PCM_IOCTL_CHANNEL_INFO    0x80184132
#define SNDRV_PCM_IOCTL_PREPARE         0x00004140
#define SNDRV_PCM_IOCTL_RESET           0x00004141
#define SNDRV_PCM_IOCTL_START           0x00004142
#define SNDRV_PCM_IOCTL_DROP            0x00004143
#define SNDRV_PCM_IOCTL_DRAIN           0x00004144
#define SNDRV_PCM_IOCTL_PAUSE           0x40044145
#define SNDRV_PCM_IOCTL_REWIND          0x40084146
#define SNDRV_PCM_IOCTL_RESUME          0x00004147
#define SNDRV_PCM_IOCTL_XRUN           0x00004148
#define SNDRV_PCM_IOCTL_FORWARD         0x40084149
#define SNDRV_PCM_IOCTL_WRITEI_FRAMES   0x40184150
#define SNDRV_PCM_IOCTL_READI_FRAMES    0x80184151
#define SNDRV_PCM_IOCTL_WRITEN_FRAMES   0x40104152
#define SNDRV_PCM_IOCTL_READN_FRAMES    0x80104153
#define SNDRV_PCM_IOCTL_MMAP_BEGIN      0x80184160
#define SNDRV_PCM_IOCTL_MMAP_COMMIT     0x40184161
#define SNDRV_PCM_IOCTL_LINK            0x40044170
#define SNDRV_PCM_IOCTL_UNLINK          0x00004171

struct snd_pcm_sw_params {
    int32_t tstamp_mode;
    uint32_t period_step;
    uint32_t sleep_min;
    uint64_t avail_min;
    uint64_t xfer_align;
    uint64_t start_threshold;
    uint64_t stop_threshold;
    uint64_t silence_threshold;
    uint64_t silence_size;
    uint64_t boundary;
    uint32_t proto;
    uint32_t tstamp_type;
    uint8_t reserved[56];
};

struct snd_pcm_status {
    int32_t state;
    struct {
        uint64_t tv_sec;
        uint64_t tv_nsec;
    } trigger_tstamp;
    struct {
        uint64_t tv_sec;
        uint64_t tv_nsec;
    } tstamp;
    uint64_t appl_ptr;
    uint64_t hw_ptr;
    int64_t delay;
    uint64_t avail;
    uint64_t avail_max;
    uint64_t overrange;
    int32_t suspended_state;
    uint32_t audio_tstamp_data;
    struct {
        uint64_t tv_sec;
        uint64_t tv_nsec;
    } audio_tstamp;
    struct {
        uint64_t tv_sec;
        uint64_t tv_nsec;
    } driver_tstamp;
    uint32_t audio_tstamp_accuracy;
    uint8_t reserved[52 - 32];
};

struct snd_pcm_sync_ptr {
    uint32_t flags;
    union {
        struct snd_pcm_mmap_status status;
        uint8_t reserved[64];
    } s;
    union {
        struct snd_pcm_mmap_control control;
        uint8_t reserved[64];
    } c;
};

struct snd_pcm_channel_info {
    uint32_t channel;
    uint64_t offset;
    uint32_t first;
    uint32_t step;
};

struct snd_xferi {
    int64_t result;
    void *buf;
    uint64_t frames;
};

struct snd_pcm_mmap_begin_area {
    uint32_t offset;   /* offset in frames */
    uint32_t frames;   /* available frames */
    uint32_t cont;     /* frames until ring wrap */
};

// alsa-lib passes 0/1 by value for some _IOW('A', …, int) PCM ioctls (e.g. PAUSE).
static int alsa_ioctl_get_int(uint64_t arg, int *out) {
    if (!out) {
        return -14;
    }
    if (arg <= 1) {
        *out = (int)arg;
        return 0;
    }
    if (!is_user_ptr(arg) || !vmm_is_user_addr_range_valid(arg, sizeof(int))) {
        return -14;
    }
    if (copy_from_user(out, (void *)arg, sizeof(int)) != 0) {
        return -14;
    }
    return 0;
}

// Sample formats this emulation can hand to the HDA engine sample-for-sample.
// HDA DACs have no float format and are little-endian, so those are never
// advertised, and 32-bit is only offered when the codec reports that it can
// play it.  This matters: ALSA clients such as VLC keep the decoder's native
// format whenever the mask claims support, so advertising FLOAT made AAC
// streams (float) reach the DAC as garbage while S16 MP3 stayed fine.
static uint32_t alsa_supported_formats(struct alsa_card_state *card) {
    uint32_t formats = (1U << 2); // S16_LE is always renderable
    if (card && card->dynamic)
        return formats;
    uint32_t caps = 0;
    if (hda_get_pcm_caps(&caps) && (((caps >> 16) & 0x1F) & (1U << 4))) {
        formats |= (1U << 10); // S32_LE (codec advertises 32-bit)
    }
    return formats;
}

// Return every stream pointer to zero in one step.  The completion interrupt
// must not see a cleared appl_ptr next to a stale mmap control page: it would
// queue the old buffer again.
static void alsa_reset_pointers(struct alsa_card_state *card, int state) {
    spinlock_acquire(&alsa_pump_lock);
    alsa_pcm_state = state;
    alsa_appl_ptr = 0;
    alsa_hw_ptr = 0;
    alsa_mmap_consumed = 0;
    alsa_mmap_appl_offset = 0;
    if (alsa_control_page_virt)
        ((struct snd_pcm_mmap_control *)alsa_control_page_virt)->appl_ptr = 0;
    alsa_publish_hw_ptr_locked(card);
    spinlock_release(&alsa_pump_lock);
}

// ALSA PCM Node Callbacks
static int alsa_pcm_ioctl_internal(struct vfs_node *node, uint32_t request, uint64_t arg) {
    struct alsa_card_state *card = node && node->device
                                      ? node->device : &alsa_hda_card;
    if (!card->online)
        return -19;

    if (request == SNDRV_PCM_IOCTL_PVERSION) {
        int *ver = (int *)arg;
        if (!ver) return -14;
        *ver = ALSA_PCM_VERSION;
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_INFO) {
        struct snd_pcm_info *info = (struct snd_pcm_info *)arg;
        if (!info) return -14;
        memset(info, 0, sizeof(*info));
        info->device = 0;
        info->subdevice = 0;
        info->stream = 0; // Playback
        info->card = card->index;
        strncpy((char *)info->id, card->dynamic ? "USB PCM" : "HDA PCM",
                sizeof(info->id) - 1);
        strncpy((char *)info->name, card->dynamic ? "USB Audio PCM" : "HDA Intel PCM",
                sizeof(info->name) - 1);
        strcpy((char *)info->subname, "subdevice #0");
        info->subdevices_count = 1;
        info->subdevices_avail = 1;
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_TSTAMP || request == SNDRV_PCM_IOCTL_TTSTAMP ||
        request == SNDRV_PCM_IOCTL_USER_PVERSION) {
        // USER_PVERSION: client informs us of its ALSA protocol version — acknowledge silently
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_HW_REFINE) {
        struct snd_pcm_hw_params *params = (struct snd_pcm_hw_params *)arg;
        if (!params) return -14;

        // ALSA access enum: MMAP_INTERLEAVED=0, MMAP_NONINTERLEAVED=1, MMAP_COMPLEX=2,
        //                   RW_INTERLEAVED=3, RW_NONINTERLEAVED=4
        uint32_t supported_access = (1U << 0) | (1U << 3);
        uint32_t supported_format = alsa_supported_formats(card);
        uint32_t supported_subformat = (1U << 0);

        uint32_t supported[3] = {supported_access, supported_format, supported_subformat};
        for (unsigned m = 0; m < 3; m++) {
            params->masks[m].bits[0] &= supported[m];
            for (unsigned b = 1; b < 8; b++) params->masks[m].bits[b] = 0;
            if (!params->masks[m].bits[0]) return -22;
        }

        #define REFINE_INTERVAL(idx, hw_min, hw_max) do { \
            struct snd_interval *it = &params->intervals[idx]; \
            if (!alsa_refine_interval(it, (hw_min), (hw_max))) return -22; \
        } while (0)

        REFINE_INTERVAL(0, 8, 32);          // SAMPLE_BITS
        REFINE_INTERVAL(1, 8, 64);          // FRAME_BITS
        REFINE_INTERVAL(2, 2, 2);           // CHANNELS: stereo only, cubeb upmixes mono
        REFINE_INTERVAL(3, 48000, 48000);   // RATE: 48k only, cubeb resamples (single global HDA format)
        REFINE_INTERVAL(4, 100, 10000000);  // PERIOD_TIME
        REFINE_INTERVAL(5, 16, 65536);      // PERIOD_SIZE
        REFINE_INTERVAL(6, 64, 262144);     // PERIOD_BYTES
        REFINE_INTERVAL(7, 2, 1024);        // PERIODS
        REFINE_INTERVAL(8, 1000, 10000000); // BUFFER_TIME
        REFINE_INTERVAL(9, 32, card->dynamic ? 32768 : 131072); // BUFFER_SIZE
        REFINE_INTERVAL(10, 128, card->dynamic ? 131072 : 524288); // BUFFER_BYTES
        REFINE_INTERVAL(11, 0, 0);          // TICK_TIME
        #undef REFINE_INTERVAL

        params->info = 0x00000001 | 0x00000002 | 0x00000100 |
                       0x00010000;
        if (!card->dynamic)
            params->info |= 0x00040000 | 0x00080000;
        params->msbits = 16;
        params->fifo_size = 0;
        params->cmask = params->rmask ? params->rmask : 0xFFFFFFFF;
        params->rmask = 0;

        if (alsa_reconcile_hw_params(card, params, false)) return -22;

        if (alsa_interval_exact(&params->intervals[3])) {
            params->rate_num = params->intervals[3].min;
            params->rate_den = 1;
        } else {
            params->rate_num = 0;
            params->rate_den = 0;
        }

        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_HW_PARAMS) {
        struct snd_pcm_hw_params *params = (struct snd_pcm_hw_params *)arg;
        if (!params) return -14;

        /* Validate the requested constraints before programming hardware.
         * Never silently turn e.g. exact 32 kHz into 48 kHz: the caller would
         * then send samples at the wrong playback rate. */
        int refine = alsa_pcm_ioctl_internal(node, SNDRV_PCM_IOCTL_HW_REFINE, arg);
        if (refine) return refine;

        // 1. Collapse ACCESS to a single bit
        uint32_t chosen_access = (1U << 3); // RW_INTERLEAVED
        if (params->masks[0].bits[0]) {
            chosen_access = 1U << (__builtin_ctz(params->masks[0].bits[0]));
        }
        alsa_access_mmap = (chosen_access & ((1U << 0) | (1U << 1) | (1U << 2))) != 0;
        params->masks[0].bits[0] = chosen_access;
        for (int b = 1; b < 8; b++) params->masks[0].bits[b] = 0;

        // 2. Collapse FORMAT to a single bit
        uint32_t chosen_format = (1U << 2); // S16_LE
        if (params->masks[1].bits[0]) {
            chosen_format = 1U << (__builtin_ctz(params->masks[1].bits[0]));
        }
        if (!(chosen_format & alsa_supported_formats(card))) {
            return -22; // -EINVAL: format would not render correctly
        }
        params->masks[1].bits[0] = chosen_format;
        for (int b = 1; b < 8; b++) params->masks[1].bits[b] = 0;

        // 3. Collapse SUBFORMAT
        params->masks[2].bits[0] = (1U << 0);
        for (int b = 1; b < 8; b++) params->masks[2].bits[b] = 0;

        if (alsa_reconcile_hw_params(card, params, true)) return -22;

        alsa_bits = alsa_format_to_bits(params->masks[1].bits[0]);
        alsa_channels = (uint8_t)params->intervals[2].min;
        alsa_sample_rate = params->intervals[3].min;
        alsa_buffer_frames = params->intervals[9].min; // BUFFER_SIZE in frames
        if (alsa_buffer_frames < 2) {
            alsa_buffer_frames = 2;
        }
        kprintf("[ALSA] HW_PARAMS access=%u fmt=0x%x ch=%u rate=%u buf=%u per=%u\n",
              chosen_access, params->masks[1].bits[0], alsa_channels,
              alsa_sample_rate, params->intervals[9].min, params->intervals[5].min);

        params->rmask = 0;
        params->cmask = 0;
        params->info = 0x00000001 | 0x00000002 | 0x00000100 |
                       0x00010000;
        if (!card->dynamic)
            params->info |= 0x00040000 | 0x00080000;
        params->flags &= ~0x4U;
        params->msbits = alsa_bits;
        params->rate_num = alsa_sample_rate;
        params->rate_den = 1;
        params->fifo_size = 0;

        if (!card->dynamic && hda_is_present()) {
            hda_set_format(alsa_sample_rate, alsa_channels, alsa_bits);
            // Ensure ample queue headroom so video decode jitter doesn't starve the audio engine
            uint32_t qlimit = (uint32_t)(alsa_buffer_frames * alsa_frame_bytes(card));
            if (qlimit < 65536) {
                qlimit = 65536;
            }
            hda_set_queue_limit(qlimit);
            hda_reset_stream();
        }
        if (card->dynamic) {
            if (card->backend_open && card->backend_ops.stop &&
                !card->backend_ops.stop(card->backend_ctx))
                return -16;
            if (card->backend_open && card->backend_ops.close)
                card->backend_ops.close(card->backend_ctx);
            card->backend_open = false;
            if (!card->backend_ops.open ||
                card->backend_ops.open(card->backend_ctx, alsa_sample_rate,
                                       alsa_channels, alsa_bits) != 0)
                return -22;
            card->backend_open = true;
        }
        alsa_reset_pointers(card, 1 /* SNDRV_PCM_STATE_SETUP */);
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_HW_FREE) {
        if (card->dynamic && card->backend_open) {
            if (card->backend_ops.stop &&
                !card->backend_ops.stop(card->backend_ctx))
                return -16;
            if (card->backend_ops.close)
                card->backend_ops.close(card->backend_ctx);
            card->backend_open = false;
        }
        alsa_buffer_frames = 0;
        if (!card->dynamic && hda_is_present()) {
            hda_set_queue_limit(0); // back to the default cap
        }
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_SW_PARAMS || request == SNDRV_PCM_IOCTL_SW_PARAMS_OLD ||
        (request & 0xFFFF) == 0x4113) {
        struct snd_pcm_sw_params *sw = (struct snd_pcm_sw_params *)arg;
        if (!sw) return -14;
        uint64_t buf_frames = alsa_buffer_frames ? alsa_buffer_frames : (ALSA_DMA_BUF_SIZE / alsa_frame_bytes(card));
        uint64_t boundary = buf_frames;
        while (boundary * 2 <= 0x7FFFFFFFFFFFFFFFULL - buf_frames) {
            boundary *= 2;
        }
        sw->boundary = boundary;
        if (sw->avail_min == 0) {
            sw->avail_min = 1;
        }
        alsa_avail_min = sw->avail_min;
        alsa_start_threshold = sw->start_threshold;
        if (alsa_control_page_virt) {
            ((struct snd_pcm_mmap_control *)alsa_control_page_virt)->avail_min = sw->avail_min;
        }
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_CHANNEL_INFO) {
        struct snd_pcm_channel_info *ch = (struct snd_pcm_channel_info *)arg;
        if (!ch) return -14;
        if (ch->channel >= alsa_channels) {
            return -22; // -EINVAL
        }
        ch->offset = 0; // Page-aligned byte offset for mmap (0 for interleaved DMA buffer)
        ch->first = ch->channel * alsa_bits; // Bit offset of this channel within the frame (0 or 16)
        ch->step = alsa_channels * alsa_bits; // Bit step between samples for this channel (32 bits)
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_DELAY) {
        int64_t *delay = (int64_t *)arg;
        if (!delay) return -14;
        alsa_mmap_pump(card);
        alsa_publish_hw_ptr(card);
        *delay = (int64_t)(alsa_appl_ptr - alsa_hw_ptr);
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_SYNC_PTR || (request & 0xFFFF) == 0x4123) {
        struct snd_pcm_sync_ptr *sync = (struct snd_pcm_sync_ptr *)arg;
        if (!sync) return -14;

        if (!(sync->flags & (1U << 1) /* SNDRV_PCM_SYNC_PTR_APPL */)) {
            alsa_appl_ptr = sync->c.control.appl_ptr;
            if (alsa_control_page_virt) {
                ((struct snd_pcm_mmap_control *)alsa_control_page_virt)->appl_ptr = alsa_appl_ptr;
            }
        } else {
            sync->c.control.appl_ptr = alsa_appl_ptr;
        }
        if (!(sync->flags & (1U << 2) /* SNDRV_PCM_SYNC_PTR_AVAIL_MIN */)) {
            if (alsa_control_page_virt) {
                ((struct snd_pcm_mmap_control *)alsa_control_page_virt)->avail_min = sync->c.control.avail_min;
            }
        } else {
            if (alsa_control_page_virt) {
                sync->c.control.avail_min = ((struct snd_pcm_mmap_control *)alsa_control_page_virt)->avail_min;
            } else {
                sync->c.control.avail_min = 1;
            }
        }

        alsa_mmap_pump(card);
        alsa_publish_hw_ptr(card);
        sync->s.status.state = alsa_pcm_state;
        sync->s.status.hw_ptr = alsa_hw_ptr;
        extern uint64_t lapic_timer_get_ms(void);
        uint64_t ms = lapic_timer_get_ms();
        sync->s.status.tstamp.tv_sec = ms / 1000;
        sync->s.status.tstamp.tv_nsec = (ms % 1000) * 1000000;
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_PREPARE) {
        if (card->dynamic) {
            if (card->backend_open && card->backend_ops.stop &&
                !card->backend_ops.stop(card->backend_ctx))
                return -16;
            if (card->backend_open && card->backend_ops.close)
                card->backend_ops.close(card->backend_ctx);
            card->backend_open = false;
            if (card->backend_ops.open &&
                card->backend_ops.open(card->backend_ctx, alsa_sample_rate,
                                       alsa_channels, alsa_bits) == 0)
                card->backend_open = true;
        } else if (hda_is_present()) {
            hda_reset_stream();
            hda_set_autostart(false);
        }
        alsa_reset_pointers(card, 2 /* SNDRV_PCM_STATE_PREPARED */);
        alsa_wake_waiters(card);
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_START) {
        alsa_pcm_state = 3; // SNDRV_PCM_STATE_RUNNING
        alsa_mmap_pump(card);
        if (card->dynamic) {
            if (card->backend_ops.start &&
                !card->backend_ops.start(card->backend_ctx))
                return -5;
        } else if (hda_is_present()) {
            hda_start_playback();
        }
        alsa_publish_hw_ptr(card);
        alsa_wake_waiters(card);
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_DROP) {
        if (card->dynamic && card->backend_open && card->backend_ops.stop &&
            !card->backend_ops.stop(card->backend_ctx))
            return -16;
        if (!card->dynamic && hda_is_present()) {
            hda_reset_stream();
        }
        alsa_reset_pointers(card, 1 /* SNDRV_PCM_STATE_SETUP */);
        alsa_wake_waiters(card);
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_RESET) {
        if (card->dynamic && card->backend_open && card->backend_ops.stop &&
            !card->backend_ops.stop(card->backend_ctx))
            return -16;
        if (!card->dynamic && hda_is_present()) {
            hda_reset_stream();
        }
        alsa_reset_pointers(card, (alsa_pcm_state == 2 /* PREPARED */ ||
                                   alsa_pcm_state == 3 /* RUNNING */)
                                      ? alsa_pcm_state
                                      : 1 /* SETUP */);
        alsa_wake_waiters(card);
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_DRAIN) {
        if (card->dynamic)
            alsa_mmap_pump(card);
        if (alsa_pcm_state == 2 && alsa_appl_ptr) {
            if (card->dynamic) {
                if (card->backend_ops.start)
                    card->backend_ops.start(card->backend_ctx);
            } else if (hda_is_present()) {
                hda_start_playback();
            }
            alsa_pcm_state = 3;
        }
        if (alsa_pcm_state == 3 /* RUNNING */) {
            alsa_pcm_state = 5; // SNDRV_PCM_STATE_DRAINING
            if (alsa_status_page_virt) {
                ((struct snd_pcm_mmap_status *)alsa_status_page_virt)->state = alsa_pcm_state;
            }
            if (card->dynamic && card->backend_ops.pointer) {
                extern uint64_t lapic_timer_get_ms(void);
                if (card->backend_ops.drain &&
                    !card->backend_ops.drain(card->backend_ctx))
                    return -5;
                uint64_t deadline = lapic_timer_get_ms() + 10000;
                while (card->backend_ops.pointer(card->backend_ctx) < alsa_appl_ptr &&
                       lapic_timer_get_ms() < deadline) {
                    alsa_mmap_pump(card);
                    /* Sound plays for up to a buffer length; do not spin. */
                    struct thread *self = sched_get_current();
                    sched_prepare_sleep(self, lapic_timer_get_ms() + 1);
                    sched_yield();
                    self->wakeup_ticks = 0;
                    self->state = THREAD_RUNNING;
                }
                alsa_publish_hw_ptr(card);
                if (alsa_hw_ptr < alsa_appl_ptr)
                    return -5;
                if (card->backend_ops.stop &&
                    !card->backend_ops.stop(card->backend_ctx))
                    return -16;
                alsa_pcm_state = 1; // drained; backend remains configured
                if (alsa_status_page_virt)
                    ((struct snd_pcm_mmap_status *)alsa_status_page_virt)->state = alsa_pcm_state;
            }
        }
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_HWSYNC) {
        alsa_mmap_pump(card);
        alsa_publish_hw_ptr(card);
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_PAUSE) {
        int enable = 0;
        int ret = alsa_ioctl_get_int(arg, &enable);
        if (ret < 0) {
            return ret;
        }
        if (enable) {
            alsa_pcm_state = 6; // SNDRV_PCM_STATE_PAUSED
        } else {
            alsa_pcm_state = 3; // SNDRV_PCM_STATE_RUNNING
        }
        if (alsa_status_page_virt) {
            ((struct snd_pcm_mmap_status *)alsa_status_page_virt)->state = alsa_pcm_state;
        }
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_WRITEI_FRAMES) {
        struct snd_xferi *xferi = (struct snd_xferi *)arg;
        if (!xferi || !xferi->buf) return -14;

        if (alsa_pcm_state == 4 /* SNDRV_PCM_STATE_XRUN */) return -32;

        uint32_t frame_size = (alsa_bits / 8) * alsa_channels;
        if (frame_size == 0) frame_size = 4;
        uint32_t total_bytes = (uint32_t)(xferi->frames * frame_size);

        uint32_t written = 0;
        written = alsa_queue_pcm(card, xferi->buf, total_bytes);

        uint64_t frames_written = (written / frame_size);
        xferi->result = frames_written;
        alsa_appl_ptr += frames_written;
        alsa_start_if_ready(card);
        if (alsa_control_page_virt) {
            ((struct snd_pcm_mmap_control *)alsa_control_page_virt)->appl_ptr = alsa_appl_ptr;
        }
        // Let alsa-lib see how much of what it just wrote is still queued.
        alsa_publish_hw_ptr(card);
        alsa_wake_waiters(card);
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_READI_FRAMES) {
        return -22; // -EINVAL (capture not supported)
    }

    if (request == SNDRV_PCM_IOCTL_MMAP_BEGIN) {
        struct snd_pcm_mmap_begin_area *area = (struct snd_pcm_mmap_begin_area *)arg;
        if (!area) return -14;
        uint32_t frame_size = (alsa_bits / 8) * alsa_channels;
        if (frame_size == 0) frame_size = 4;
        uint32_t buf_frames = alsa_buffer_frames ? (uint32_t)alsa_buffer_frames
                                                 : ALSA_DMA_BUF_SIZE / frame_size;
        if (buf_frames == 0) buf_frames = 2;
        uint32_t off = (uint32_t)(alsa_mmap_appl_offset % buf_frames);
        area->offset = off;
        area->frames = buf_frames - off; // contiguous frames available
        area->cont   = buf_frames - off;
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_MMAP_COMMIT) {
        struct snd_xferi *xferi = (struct snd_xferi *)arg;
        if (!xferi) return -14;
        uint32_t frame_size = (alsa_bits / 8) * alsa_channels;
        if (frame_size == 0) frame_size = 4;
        uint32_t buf_frames = alsa_buffer_frames ? (uint32_t)alsa_buffer_frames
                                                 : ALSA_DMA_BUF_SIZE / frame_size;
        if (buf_frames == 0) buf_frames = 2;
        uint64_t frames = xferi->frames;
        if (frames == 0) { xferi->result = 0; return 0; }
        if (frames > 16384)
            kprintf("[ALSA] MMAP_COMMIT large frames=%llu buf=%u rate=%u\n",
                  (unsigned long long)frames, buf_frames, alsa_sample_rate);
        if (frames > buf_frames) frames = buf_frames;
        uint32_t off = (uint32_t)(alsa_mmap_appl_offset % buf_frames);
        uint32_t byte_off = off * frame_size;
        uint32_t byte_len = (uint32_t)(frames * frame_size);
        // Flush mmap buffer to hardware
        if (alsa_dma_buf_virt) {
            uint8_t *src = alsa_dma_buf_virt + byte_off;
            alsa_queue_pcm(card, src, byte_len);
        }
        alsa_mmap_appl_offset += frames;
        alsa_appl_ptr += frames;
        alsa_pcm_state = 3; // SNDRV_PCM_STATE_RUNNING
        xferi->result = (int64_t)frames;
        if (alsa_control_page_virt) {
            ((struct snd_pcm_mmap_control *)alsa_control_page_virt)->appl_ptr = alsa_appl_ptr;
        }
        alsa_publish_hw_ptr(card);
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_LINK || request == SNDRV_PCM_IOCTL_UNLINK) {
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_STATUS_EXT || request == SNDRV_PCM_IOCTL_STATUS) {
        // Extended/standard status
        struct snd_pcm_status *st = (struct snd_pcm_status *)arg;
        if (!st) return -14;
        memset(st, 0, sizeof(*st));
        alsa_mmap_pump(card);
        alsa_publish_hw_ptr(card);
        st->state = alsa_pcm_state;
        extern uint64_t lapic_timer_get_ms(void);
        uint64_t ms = lapic_timer_get_ms();
        st->tstamp.tv_sec = ms / 1000;
        st->tstamp.tv_nsec = (ms % 1000) * 1000000;
        st->appl_ptr  = alsa_appl_ptr;
        st->hw_ptr    = alsa_hw_ptr;
        st->delay     = (int64_t)(alsa_appl_ptr - alsa_hw_ptr);
        st->avail     = alsa_avail_frames(card);
        st->avail_max = alsa_buffer_frames ? alsa_buffer_frames
                                           : ALSA_DMA_BUF_SIZE / alsa_frame_bytes(card);
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_RESUME) {
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_XRUN) {
        alsa_pcm_state = 4; // SNDRV_PCM_STATE_XRUN
        if (alsa_status_page_virt) {
            ((struct snd_pcm_mmap_status *)alsa_status_page_virt)->state = alsa_pcm_state;
        }
        alsa_wake_waiters(card);
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_REWIND || request == SNDRV_PCM_IOCTL_FORWARD) {
        // Rewind/forward pointer — just acknowledge
        return 0;
    }

    if (request == SNDRV_PCM_IOCTL_WRITEN_FRAMES || request == SNDRV_PCM_IOCTL_READN_FRAMES) {
        return -22; // -EINVAL (non-interleaved not supported)
    }

    kprintf("[ALSA] Unhandled PCM ioctl 0x%08x\n", request);
    return -25; // -ENOTTY (Inappropriate ioctl for device)
}

int alsa_pcm_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg) {
    int ret = alsa_pcm_ioctl_internal(node, request, arg);
    return ret;
}

uint32_t alsa_pcm_write(struct vfs_node *node, uint32_t offset,
                              uint32_t size, uint8_t *buffer) {
    struct alsa_card_state *card = node && node->device
                                      ? node->device : &alsa_hda_card;
    (void)offset;
    if (!card->online)
        return 0;
    uint32_t written = alsa_queue_pcm(card, buffer, size);
    alsa_appl_ptr += written / alsa_frame_bytes(card);
    alsa_start_if_ready(card);
    alsa_publish_hw_ptr(card);
    return written;
}

int alsa_pcm_poll(struct vfs_node *node, int events) {
    struct alsa_card_state *card = node && node->device
                                      ? node->device : &alsa_hda_card;
    if (!card->online)
        return POLLHUP | POLLERR;
    if (!card->dynamic && !hda_is_present()) {
        return (events & (POLLOUT | POLLWRNORM));
    }

    if (alsa_pcm_state == 4 /* SNDRV_PCM_STATE_XRUN */) {
        return (events & (POLLOUT | POLLWRNORM));
    }

    if (alsa_pcm_state == 2 /* SNDRV_PCM_STATE_PREPARED */) {
        return (events & (POLLOUT | POLLWRNORM));
    }

    alsa_mmap_pump(card);
    alsa_publish_hw_ptr(card);

    return alsa_pcm_writable(card) ? events & (POLLOUT | POLLWRNORM) : 0;
}
