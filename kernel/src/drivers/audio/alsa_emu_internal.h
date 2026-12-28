/* Shared by alsa_emu.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_AUDIO_ALSA_EMU_INTERNAL_H
#define SRC_DRIVERS_AUDIO_ALSA_EMU_INTERNAL_H

#include "alsa_emu.h"
#include "audio_dsp.h"
#include "hda.h"
#include <ascension/fs/sysfs.h>
#include "../../console/klog.h"
#include "../../fb/framebuffer.h"
#include <ascension/fs/ramfs.h>
#include <ascension/fs/vfs.h>
#include <ascension/io/io.h>
#include "../../include/arch/uaccess.h"
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include "lock/spinlock.h"
#include <stdbool.h>
#include <stdint.h>
#define SNDRV_PCM_MMAP_OFFSET_STATUS_OLD    0x80000000ULL
#define SNDRV_PCM_MMAP_OFFSET_CONTROL_OLD   0x81000000ULL

struct snd_pcm_info {
    uint32_t device;
    uint32_t subdevice;
    int32_t stream;
    int32_t card;
    uint8_t id[64];
    uint8_t name[80];
    uint8_t subname[32];
    int32_t dev_class;
    int32_t dev_subclass;
    uint32_t subdevices_count;
    uint32_t subdevices_avail;
    uint8_t sync[16];
    uint8_t reserved[64];
};

struct snd_interval {
    uint32_t min, max;
    uint32_t openmin:1,
             openmax:1,
             integer:1,
             empty:1;
};

struct snd_mask {
    uint32_t bits[8];
};

struct snd_pcm_hw_params {
    uint32_t flags;
    struct snd_mask masks[3];
    struct snd_mask mres[5];
    struct snd_interval intervals[12];
    struct snd_interval ires[9];
    uint32_t rmask;
    uint32_t cmask;
    uint32_t info;
    uint32_t msbits;
    uint32_t rate_num;
    uint32_t rate_den;
    uint64_t fifo_size;
    uint8_t reserved[64];
};

struct snd_pcm_mmap_status {
    int32_t state;
    int32_t pad1;
    uint64_t hw_ptr;
    struct {
        uint64_t tv_sec;
        uint64_t tv_nsec;
    } tstamp;
    int32_t suspended_state;
    struct {
        uint64_t tv_sec;
        uint64_t tv_nsec;
    } audio_tstamp;
};

struct snd_pcm_mmap_control {
    uint64_t appl_ptr;
    uint64_t avail_min;
};

// PCM DMA ring buffer - 512 KiB, allocated once at init
#define ALSA_DMA_BUF_SIZE  (512 * 1024)
#define ALSA_MAX_CARDS 8

struct alsa_card_state {
    bool allocated;
    bool online;
    bool dynamic;
    bool nodes_registered;
    bool sysfs_registered;
    bool backend_open;
    bool retired;
    bool detaching;
    uint32_t node_refs;
    volatile uint32_t active_users;
    int index;
    char id[16];
    char name[32];
    void *backend_ctx;
    struct alsa_pcm_backend_ops backend_ops;
    uint8_t *dma_buf_virt;
    uint64_t dma_buf_phys;
    uint64_t mmap_appl_offset;
    uint8_t *status_page_virt;
    uint64_t status_page_phys;
    uint8_t *control_page_virt;
    uint64_t control_page_phys;
    uint32_t sample_rate;
    uint8_t channels;
    uint8_t bits;
    int pcm_state;
    uint64_t appl_ptr;
    uint64_t hw_ptr;
    uint64_t avail_min;
    uint64_t start_threshold;
    uint64_t buffer_frames;
    bool access_mmap;
    uint64_t mmap_consumed;
    spinlock_t pump_lock;
    vfs_node_t *control_node;
    vfs_node_t *pcm_node;
};

/* Internal callback helpers use a local `card` selected from node->device. */
#define alsa_dma_buf_virt       (card->dma_buf_virt)
#define alsa_mmap_appl_offset   (card->mmap_appl_offset)
#define alsa_status_page_virt   (card->status_page_virt)
#define alsa_control_page_virt  (card->control_page_virt)
#define alsa_sample_rate        (card->sample_rate)
#define alsa_channels           (card->channels)
#define alsa_bits               (card->bits)
#define alsa_pcm_state          (card->pcm_state)
#define alsa_appl_ptr           (card->appl_ptr)
#define alsa_hw_ptr             (card->hw_ptr)
#define alsa_avail_min          (card->avail_min)
#define alsa_start_threshold    (card->start_threshold)
#define alsa_buffer_frames      (card->buffer_frames)
#define alsa_access_mmap        (card->access_mmap)
#define alsa_mmap_consumed      (card->mmap_consumed)
#define alsa_pump_lock          (card->pump_lock)

extern struct alsa_card_state alsa_hda_card;
extern struct alsa_card_state *alsa_cards[ALSA_MAX_CARDS];
extern spinlock_t alsa_cards_lock;
void alsa_seed_default_mixer(void);
int alsa_ctl_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg);
bool alsa_refine_interval(struct snd_interval *it, uint32_t min, uint32_t max);
uint8_t alsa_format_to_bits(uint32_t fmt_mask);
void alsa_register_proc_cards(void);
void alsa_publish_hw_ptr_locked(struct alsa_card_state *card);
uint64_t alsa_avail_frames(struct alsa_card_state *card);
void alsa_start_if_ready(struct alsa_card_state *card);
uint32_t alsa_queue_pcm(struct alsa_card_state *card,
                               const uint8_t *samples, uint32_t bytes);
void alsa_mmap_pump_locked(struct alsa_card_state *card);
bool alsa_pcm_writable(struct alsa_card_state *card);
void alsa_wake_waiters(struct alsa_card_state *card);
void alsa_emu_pcm_tick(void);
int alsa_reconcile_hw_params(struct alsa_card_state *card,
                                    struct snd_pcm_hw_params *p, bool commit);
int alsa_pcm_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg);
uint32_t alsa_pcm_write(struct vfs_node *node, uint32_t offset,
                              uint32_t size, uint8_t *buffer);
int alsa_pcm_poll(struct vfs_node *node, int events);

static inline bool alsa_interval_exact(const struct snd_interval *it) {
    return it && !it->empty && it->min == it->max;
}

static inline uint32_t alsa_frame_bytes(struct alsa_card_state *card) {
    uint32_t frame_size = (alsa_bits / 8) * alsa_channels;
    return frame_size ? frame_size : 4;
}

static inline void alsa_publish_hw_ptr(struct alsa_card_state *card) {
    spinlock_acquire(&alsa_pump_lock);
    alsa_publish_hw_ptr_locked(card);
    spinlock_release(&alsa_pump_lock);
}

static inline void alsa_mmap_pump(struct alsa_card_state *card) {
    /* A query on another CPU must not submit the same mmap frames as the
     * completion callback. IRQs stay masked until consumed is published. */
    spinlock_acquire(&alsa_pump_lock);
    alsa_mmap_pump_locked(card);
    spinlock_release(&alsa_pump_lock);
}

#endif
