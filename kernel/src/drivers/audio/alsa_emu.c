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
#include "lock/spinlock.h"
#include <stdbool.h>
#include <stdint.h>

// ALSA Protocol Versions
#define ALSA_CTL_VERSION 0x00020008
#define ALSA_PCM_VERSION 0x0002000F

// ALSA Control IOCTLs
#define SNDRV_CTL_IOCTL_PVERSION        0x80045500
#define SNDRV_CTL_IOCTL_CARD_INFO       0x81785501
#define SNDRV_CTL_IOCTL_ELEM_LIST       0xC0505510
#define SNDRV_CTL_IOCTL_ELEM_INFO       0xC1105511
#define SNDRV_CTL_IOCTL_ELEM_READ       0xC1085512
#define SNDRV_CTL_IOCTL_ELEM_WRITE      0xC1085513
#define SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS 0xC0045516
#define SNDRV_CTL_IOCTL_ELEM_ADD        0xC1105517
#define SNDRV_CTL_IOCTL_ELEM_REPLACE    0xC1105518
#define SNDRV_CTL_IOCTL_ELEM_REMOVE     0xC0485519
#define SNDRV_CTL_IOCTL_TLV_READ        0xC008551A
#define SNDRV_CTL_IOCTL_TLV_WRITE       0xC008551B
#define SNDRV_CTL_IOCTL_TLV_COMMAND     0xC008551C
#define SNDRV_CTL_IOCTL_HWDEP_NEXT_DEVICE 0xC0045520
#define SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE 0xC0045530
#define SNDRV_CTL_IOCTL_PCM_INFO        0xC1205531
#define SNDRV_CTL_IOCTL_PCM_PREFER_SUBDEVICE 0x40045532
#define SNDRV_CTL_IOCTL_RAWMIDI_NEXT_DEVICE 0xC0045540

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

// ALSA PCM mmap special offsets
#define SNDRV_PCM_MMAP_OFFSET_DATA          0x00000000ULL
#define SNDRV_PCM_MMAP_OFFSET_STATUS_OLD    0x80000000ULL
#define SNDRV_PCM_MMAP_OFFSET_CONTROL_OLD   0x81000000ULL
#define SNDRV_PCM_MMAP_OFFSET_STATUS_NEW    0x82000000ULL
#define SNDRV_PCM_MMAP_OFFSET_CONTROL_NEW   0x83000000ULL
#define SNDRV_PCM_MMAP_OFFSET_STATUS        SNDRV_PCM_MMAP_OFFSET_STATUS_OLD
#define SNDRV_PCM_MMAP_OFFSET_CONTROL       SNDRV_PCM_MMAP_OFFSET_CONTROL_OLD

// ALSA HW_PARAM Indices
#define SNDRV_PCM_HW_PARAM_ACCESS       0
#define SNDRV_PCM_HW_PARAM_FORMAT       1
#define SNDRV_PCM_HW_PARAM_SUBFORMAT    2

#define SNDRV_PCM_HW_PARAM_SAMPLE_BITS  8
#define SNDRV_PCM_HW_PARAM_FRAME_BITS   9
#define SNDRV_PCM_HW_PARAM_CHANNELS     10
#define SNDRV_PCM_HW_PARAM_RATE         11
#define SNDRV_PCM_HW_PARAM_PERIOD_TIME  12
#define SNDRV_PCM_HW_PARAM_PERIOD_SIZE  13
#define SNDRV_PCM_HW_PARAM_PERIOD_BYTES 14
#define SNDRV_PCM_HW_PARAM_PERIODS      15
#define SNDRV_PCM_HW_PARAM_BUFFER_TIME  16
#define SNDRV_PCM_HW_PARAM_BUFFER_SIZE  17
#define SNDRV_PCM_HW_PARAM_BUFFER_BYTES 18
#define SNDRV_PCM_HW_PARAM_TICK_TIME    19

// Data Structures
struct snd_ctl_card_info {
    int card;
    int pad;
    uint8_t id[16];
    uint8_t driver[16];
    uint8_t name[32];
    uint8_t longname[80];
    uint8_t reserved[16];
    uint8_t mixername[80];
    uint8_t components[128];
};

struct snd_ctl_elem_id {
    uint32_t numid;
    int32_t iface;
    uint32_t device;
    uint32_t subdevice;
    uint8_t name[44];
    uint32_t index;
};

struct snd_ctl_elem_list {
    uint32_t offset;
    uint32_t space;
    uint32_t used;
    uint32_t count;
    struct snd_ctl_elem_id *pids;
    uint8_t reserved[50];
};

struct snd_ctl_elem_info {
    struct snd_ctl_elem_id id;
    int32_t type;
    uint32_t access;
    uint32_t count;
    int32_t owner;
    union {
        struct {
            long min;
            long max;
            long step;
        } integer;
        struct {
            long long min;
            long long max;
            long long step;
        } integer64;
        struct {
            uint32_t items;
            uint32_t item;
            char name[64];
            uint64_t names_ptr;
            uint32_t names_length;
        } enumerated;
        uint8_t reserved[128];
    } value;
    union {
        uint16_t d[4];
        uint16_t *d_ptr;
    } dimen;
    uint8_t reserved[64 - 4 * sizeof(uint16_t)];
};

struct snd_ctl_elem_value {
    struct snd_ctl_elem_id id;
    uint32_t indirect: 1;
    union {
        union {
            long value[128];
            long *value_ptr;
        } integer;
        union {
            long long value[64];
            long long *value_ptr;
        } integer64;
        union {
            uint32_t item[128];
            uint32_t *item_ptr;
        } enumerated;
        union {
            uint8_t data[512];
            uint8_t *data_ptr;
        } bytes;
        uint8_t reserved_iec[256];
    } value;
    struct {
        uint64_t tv_sec;
        uint64_t tv_nsec;
    } tstamp;
    uint8_t reserved[128 - 16];
};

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

// PCM DMA ring buffer - 512 KiB, allocated once at init
#define ALSA_DMA_BUF_SIZE  (512 * 1024)
#define ALSA_DMA_BUF_PAGES (ALSA_DMA_BUF_SIZE / 4096)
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

static struct alsa_card_state alsa_hda_card;
static struct alsa_card_state *alsa_cards[ALSA_MAX_CARDS];
static spinlock_t alsa_cards_lock = SPINLOCK_INIT;
static bool alsa_vfs_ready;

/* Internal callback helpers use a local `card` selected from node->device. */
#define alsa_dma_buf_virt       (card->dma_buf_virt)
#define alsa_dma_buf_phys       (card->dma_buf_phys)
#define alsa_mmap_appl_offset   (card->mmap_appl_offset)
#define alsa_status_page_virt   (card->status_page_virt)
#define alsa_status_page_phys   (card->status_page_phys)
#define alsa_control_page_virt  (card->control_page_virt)
#define alsa_control_page_phys  (card->control_page_phys)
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

// ALSA Control Node Callbacks
#define MAX_USER_CONTROLS 16

struct user_control {
    bool used;
    struct snd_ctl_elem_id id;
    int type;
    unsigned int access;
    unsigned int count;
    long min;
    long max;
    long step;
    long values[32];
};

static struct user_control user_controls[MAX_USER_CONTROLS];

// Seed the mixer with the standard controls every HDA card exposes, so
// PipeWire/alsamixer probes (ELEM_INFO/READ by name) succeed instead of
// hitting ENOENT on an empty control array. Full volume, unmuted.
// Idempotent: skips names that already exist (e.g. created via ELEM_ADD).
static void alsa_seed_default_mixer(void) {
    static const struct {
        const char *name;
        int type; // 1=BOOLEAN, 2=INTEGER (Linux SNDRV_CTL_ELEM_TYPE_*)
        long max;
        long value;
    } defaults[] = {
        { "Master Playback Volume", 2, 255, 255 },
        { "Master Playback Switch", 1, 1, 1 },
        { "PCM Playback Volume",    2, 255, 255 },
        { "Capture Volume",         2, 255, 255 },
        { "Capture Switch",         1, 1, 1 },
    };
    for (size_t d = 0; d < sizeof(defaults) / sizeof(defaults[0]); d++) {
        int free_slot = -1;
        bool present = false;
        for (int i = 0; i < MAX_USER_CONTROLS; i++) {
            if (user_controls[i].used) {
                if (strcmp((char *)user_controls[i].id.name, defaults[d].name) == 0) {
                    present = true;
                    break;
                }
            } else if (free_slot < 0) {
                free_slot = i;
            }
        }
        if (present || free_slot < 0)
            continue;
        struct user_control *c = &user_controls[free_slot];
        memset(c, 0, sizeof(*c));
        c->used = true;
        c->id.iface = 2; // SNDRV_CTL_ELEM_IFACE_MIXER
        c->id.device = 0;
        c->id.subdevice = 0;
        c->id.index = 0;
        strncpy((char *)c->id.name, defaults[d].name, sizeof(c->id.name) - 1);
        c->id.numid = (uint32_t)(free_slot + 1);
        c->type = defaults[d].type;
        c->access = (1u << 0) | (1u << 1) | (1u << 29); // READWRITE | USER
        c->count = 2; // stereo
        c->min = 0;
        c->max = defaults[d].max;
        c->step = 0;
        for (unsigned int ch = 0; ch < 2; ch++)
            c->values[ch] = defaults[d].value;
    }
}
/* WirePlumber matches on the resulting card name to pick a queue depth: an
 * emulated controller needs far more slack than a physical one. */
static bool alsa_in_virtual_machine(void) {
    uint32_t eax = 1, ebx, ecx = 0, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    return (ecx >> 31) & 1; // hypervisor present
}

static int alsa_ctl_ioctl_internal(struct vfs_node *node, uint32_t request, uint64_t arg) {
    struct alsa_card_state *card = node && node->device
                                      ? node->device : &alsa_hda_card;
    if (!card->online)
        return -19;
    if (request == SNDRV_CTL_IOCTL_PVERSION) {
        int *ver = (int *)arg;
        if (!ver) return -14;
        *ver = ALSA_CTL_VERSION;
        return 0;
    }

    if (request == SNDRV_CTL_IOCTL_CARD_INFO) {
        struct snd_ctl_card_info *info = (struct snd_ctl_card_info *)arg;
        if (!info) return -14;
        memset(info, 0, sizeof(*info));
        info->card = card->index;
        strncpy((char *)info->id, card->dynamic ? card->id : "AvoryOS",
                sizeof(info->id) - 1);
        strncpy((char *)info->driver,
                card->dynamic ? "AvoryOS-USB" : "AvoryOS-Audio",
                sizeof(info->driver) - 1);
        strncpy((char *)info->name,
                card->dynamic ? card->name : "AvoryOS Audio",
                sizeof(info->name) - 1);
        strncpy((char *)info->longname,
                card->dynamic ? "AvoryOS USB Audio Playback"
                : alsa_in_virtual_machine()
                    ? "AvoryOS HD Audio Controller (virtual)"
                    : "AvoryOS HD Audio Controller",
                sizeof(info->longname) - 1);
        strncpy((char *)info->mixername,
                card->dynamic ? card->name : "AvoryOS Audio Mixer",
                sizeof(info->mixername) - 1);
        strncpy((char *)info->components,
                card->dynamic ? "USB-Audio:UAC1" : "HDA:00000000",
                sizeof(info->components) - 1);
        return 0;
    }

    if (request == SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE) {
        int *dev = (int *)arg;
        if (!dev) return -14;
        if (*dev < 0) {
            *dev = 0;
        } else {
            *dev = -1;
        }
        return 0;
    }

    if (request == SNDRV_CTL_IOCTL_HWDEP_NEXT_DEVICE ||
        request == SNDRV_CTL_IOCTL_RAWMIDI_NEXT_DEVICE) {
        int *dev = (int *)arg;
        if (!dev) return -14;
        *dev = -1;
        return 0;
    }

    if (request == SNDRV_CTL_IOCTL_PCM_PREFER_SUBDEVICE ||
        request == SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS) {
        return 0;
    }

    if (request == SNDRV_CTL_IOCTL_ELEM_LIST || (request & 0xFFFF) == 0x5510) {
        struct snd_ctl_elem_list *list = (struct snd_ctl_elem_list *)arg;
        if (!list) return -14;
        unsigned int cnt = 0;
        for (int i = 0; i < MAX_USER_CONTROLS; i++) {
            if (user_controls[i].used) cnt++;
        }
        list->count = cnt;
        list->used = 0;
        if (list->pids && list->space > 0) {
            unsigned int idx = 0;
            for (int i = 0; i < MAX_USER_CONTROLS && idx < list->space; i++) {
                if (user_controls[i].used) {
                    memcpy(&list->pids[idx], &user_controls[i].id, sizeof(struct snd_ctl_elem_id));
                    idx++;
                }
            }
            list->used = idx;
        }
        return 0;
    }

    // SNDRV_CTL_IOCTL_ELEM_ADD (0xC1105517), ELEM_REPLACE (0xC1105518)
    if (request == 0xC1105517 || request == 0xC1105518 ||
        (request & 0xFFFF) == 0x5517 || (request & 0xFFFF) == 0x5518) {
        struct snd_ctl_elem_info *info = (struct snd_ctl_elem_info *)arg;
        if (!info) return -14;

        int slot = -1;
        for (int i = 0; i < MAX_USER_CONTROLS; i++) {
            if (user_controls[i].used && strcmp((char *)user_controls[i].id.name, (char *)info->id.name) == 0) {
                slot = i;
                break;
            }
        }
        if (slot == -1) {
            for (int i = 0; i < MAX_USER_CONTROLS; i++) {
                if (!user_controls[i].used) {
                    slot = i;
                    break;
                }
            }
        }
        if (slot == -1) return -12; // -ENOMEM

        user_controls[slot].used = true;
        memcpy(&user_controls[slot].id, &info->id, sizeof(struct snd_ctl_elem_id));
        user_controls[slot].id.numid = slot + 1;
        user_controls[slot].type = info->type ? info->type : 1; // default INTEGER
        user_controls[slot].access = info->access | (1<<0) | (1<<1) | (1<<29); // READWRITE | USER
        user_controls[slot].count = info->count ? info->count : 2;
        user_controls[slot].min = info->value.integer.min;
        user_controls[slot].max = info->value.integer.max ? info->value.integer.max : 255;
        user_controls[slot].step = info->value.integer.step;
        for (int c = 0; c < 32; c++) {
            user_controls[slot].values[c] = user_controls[slot].max; // default full volume
        }

        info->id.numid = slot + 1;
        info->access = user_controls[slot].access;
        return 0;
    }

    if (request == SNDRV_CTL_IOCTL_ELEM_INFO || (request & 0xFFFF) == 0x5511) {
        struct snd_ctl_elem_info *info = (struct snd_ctl_elem_info *)arg;
        if (!info) return -14;

        for (int i = 0; i < MAX_USER_CONTROLS; i++) {
            if (user_controls[i].used &&
                ((info->id.numid && info->id.numid == user_controls[i].id.numid) ||
                 (info->id.name[0] && strcmp((char *)user_controls[i].id.name, (char *)info->id.name) == 0))) {
                memcpy(&info->id, &user_controls[i].id, sizeof(struct snd_ctl_elem_id));
                info->type = user_controls[i].type;
                info->access = user_controls[i].access;
                info->count = user_controls[i].count;
                info->value.integer.min = user_controls[i].min;
                info->value.integer.max = user_controls[i].max;
                info->value.integer.step = user_controls[i].step;
                return 0;
            }
        }
        // Diagnostic: name the missing control (first few only) so the next
        // SYSDIAG triage can extend the seeded mixer instead of guessing.
        {
            static uint32_t miss_logs;
            if (miss_logs < 8 && KLOG_RATELIMITED_EX("ALSA ELEM_READ miss", 1, 10000)) {
                miss_logs++;
                kprintf("%s", ("[ALSA] ELEM_INFO miss numid="));
                kprintf("%llu", (unsigned long long)(info->id.numid));
                kprintf("%s", (" name='"));
                kprintf("%s", (info->id.name[0] ? (const char *)info->id.name : "<by-id>"));
                kprintf("%s", ("'\n"));
            }
        }
        return -2; // -ENOENT
    }

    if (request == SNDRV_CTL_IOCTL_ELEM_READ || (request & 0xFFFF) == 0x5512) {
        struct snd_ctl_elem_value *val = (struct snd_ctl_elem_value *)arg;
        if (!val) return -14;
        for (int i = 0; i < MAX_USER_CONTROLS; i++) {
            if (user_controls[i].used &&
                ((val->id.numid && val->id.numid == user_controls[i].id.numid) ||
                 (val->id.name[0] && strcmp((char *)user_controls[i].id.name, (char *)val->id.name) == 0))) {
                for (unsigned int c = 0; c < user_controls[i].count && c < 32; c++) {
                    val->value.integer.value[c] = user_controls[i].values[c];
                }
                return 0;
            }
        }
        {
            static uint32_t miss_logs;
            if (miss_logs < 8) {
                miss_logs++;
                kprintf("%s", ("[ALSA] ELEM_READ miss numid="));
                kprintf("%llu", (unsigned long long)(val->id.numid));
                kprintf("%s", (" name='"));
                kprintf("%s", (val->id.name[0] ? (const char *)val->id.name : "<by-id>"));
                kprintf("%s", ("'\n"));
            }
        }
        return -2; // -ENOENT
    }

    if (request == SNDRV_CTL_IOCTL_ELEM_WRITE || (request & 0xFFFF) == 0x5513) {
        struct snd_ctl_elem_value *val = (struct snd_ctl_elem_value *)arg;
        if (!val) return -14;
        for (int i = 0; i < MAX_USER_CONTROLS; i++) {
            if (user_controls[i].used &&
                ((val->id.numid && val->id.numid == user_controls[i].id.numid) ||
                 (val->id.name[0] && strcmp((char *)user_controls[i].id.name, (char *)val->id.name) == 0))) {
                for (unsigned int c = 0; c < user_controls[i].count && c < 32; c++) {
                    user_controls[i].values[c] = val->value.integer.value[c];
                }
                return 0;
            }
        }
        return -2; // -ENOENT
    }

    if ((request & 0xFFFF) == 0x5519) {
        // SNDRV_CTL_IOCTL_ELEM_REMOVE
        struct snd_ctl_elem_id *id = (struct snd_ctl_elem_id *)arg;
        if (id) {
            for (int i = 0; i < MAX_USER_CONTROLS; i++) {
                if (user_controls[i].used &&
                    ((id->numid && id->numid == user_controls[i].id.numid) ||
                     (id->name[0] && strcmp((char *)user_controls[i].id.name, (char *)id->name) == 0))) {
                    user_controls[i].used = false;
                    return 0;
                }
            }
        }
        return 0;
    }

    if (request == SNDRV_CTL_IOCTL_PCM_INFO || (request & 0xFFFF) == 0x5531) {
        struct snd_pcm_info *info = (struct snd_pcm_info *)arg;
        if (!info) return -14;
        memset(info, 0, sizeof(*info));
        info->device = 0;
        info->subdevice = 0;
        info->stream = 0;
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

    if (request == SNDRV_CTL_IOCTL_TLV_READ || request == SNDRV_CTL_IOCTL_TLV_WRITE ||
        (request & 0xFF00) == 0x5500) {
        return 0; // Silently handle any other control ioctls
    }

    return -25; // -ENOTTY (Inappropriate ioctl for device)
}

static int alsa_ctl_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg) {
    return alsa_ctl_ioctl_internal(node, request, arg);
}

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
static bool alsa_refine_interval(struct snd_interval *it, uint32_t min, uint32_t max) {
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

static uint8_t alsa_format_to_bits(uint32_t fmt_mask) {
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

static bool alsa_interval_exact(const struct snd_interval *it) {
    return it && !it->empty && it->min == it->max;
}

static uint32_t alsa_frame_bytes(struct alsa_card_state *card) {
    uint32_t frame_size = (alsa_bits / 8) * alsa_channels;
    return frame_size ? frame_size : 4;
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

static void alsa_register_proc_cards(void) {
    vfs_node_t *proc_dir = vfs_resolve_path("/proc");
    if (!proc_dir)
        return;
    if (proc_dir->mkdir)
        proc_dir->mkdir(proc_dir, "asound", 0555);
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

// Publish the hardware pointer into the mmap status page.  alsa-lib reads
// hw_ptr straight from that page to pace writes, so it must advance while the
// stream plays, not only when an ioctl happens to be issued.
//
// Must hold pump_lock: the pointer is derived from two values (frames handed
// over and frames still queued), and mixing an old one with a new one makes it
// jump, so the client writes into the wrong place.
static void alsa_publish_hw_ptr_locked(struct alsa_card_state *card) {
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

static void alsa_publish_hw_ptr(struct alsa_card_state *card) {
    spinlock_acquire(&alsa_pump_lock);
    alsa_publish_hw_ptr_locked(card);
    spinlock_release(&alsa_pump_lock);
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

// Frames that may still be queued without exceeding the negotiated buffer.
static uint64_t alsa_avail_frames(struct alsa_card_state *card) {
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
static void alsa_start_if_ready(struct alsa_card_state *card) {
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

static uint32_t alsa_queue_pcm(struct alsa_card_state *card,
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
static void alsa_mmap_pump_locked(struct alsa_card_state *card) {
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

static void alsa_mmap_pump(struct alsa_card_state *card) {
    /* A query on another CPU must not submit the same mmap frames as the
     * completion callback. IRQs stay masked until consumed is published. */
    spinlock_acquire(&alsa_pump_lock);
    alsa_mmap_pump_locked(card);
    spinlock_release(&alsa_pump_lock);
}

static void alsa_wake_waiters(struct alsa_card_state *card) {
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
    if (card->pcm_node && card->pcm_node->wait_queue) {
        extern void wait_queue_wake_all(void *wq);
        wait_queue_wake_all(card->pcm_node->wait_queue);
    }
    __atomic_sub_fetch(&card->active_users, 1, __ATOMIC_ACQ_REL);
}

/* HW_REFINE intersects constraints; it must never pick a default period or
 * replace an exact buffer. Rate plugins use the negotiated period ratio to
 * map input frames to hardware frames, so changing it in HW_PARAMS drops
 * samples even when the rate fields themselves are correct. */
static uint32_t alsa_div_ceil(uint64_t n, uint32_t d) {
    return (uint32_t)((n + d - 1) / d);
}

static int alsa_reconcile_hw_params(struct alsa_card_state *card,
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
                    io_wait();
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

static int alsa_pcm_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg) {
    int ret = alsa_pcm_ioctl_internal(node, request, arg);
    return ret;
}

static uint32_t alsa_pcm_write(struct vfs_node *node, uint32_t offset,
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

static int alsa_pcm_poll(struct vfs_node *node, int events) {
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

    if (alsa_pcm_state == 4 /* SNDRV_PCM_STATE_XRUN */) {
        return (events & (POLLOUT | POLLWRNORM));
    }

    uint64_t avail_min = alsa_avail_min ? alsa_avail_min : 1;
    if (alsa_control_page_virt) {
        uint64_t m = ((struct snd_pcm_mmap_control *)alsa_control_page_virt)->avail_min;
        if (m) {
            avail_min = m;
        }
    }
    int revents = 0;
    if ((events & (POLLOUT | POLLWRNORM)) && alsa_avail_frames(card) >= avail_min) {
        revents |= (events & (POLLOUT | POLLWRNORM));
    }
    return revents;
}

// ALSA Timer Callbacks for /dev/snd/timer
static int alsa_timer_ioctl_internal(struct vfs_node *node, uint32_t request, uint64_t arg) {
    (void)node;

    // SNDRV_TIMER_IOCTL_PVERSION (0x80045400)
    if (request == 0x80045400 || (request & 0xFFFF) == 0x5400) {
        int *ver = (int *)arg;
        if (ver) *ver = 0x00020006; // Timer protocol 2.0.6
        return 0;
    }

    // SNDRV_TIMER_IOCTL_NEXT_DEVICE (0xC0145401)
    if (request == 0xC0145401 || (request & 0xFFFF) == 0x5401) {
        return 0;
    }

    // SNDRV_TIMER_IOCTL_TREAD (0x40045402)
    if (request == 0x40045402 || (request & 0xFFFF) == 0x5402) {
        return 0;
    }

    // SNDRV_TIMER_IOCTL_SELECT (0x40145410)
    if (request == 0x40145410 || (request & 0xFFFF) == 0x5410) {
        return 0;
    }

    // SNDRV_TIMER_IOCTL_INFO (0x80e85411)
    if (request == 0x80E85411 || (request & 0xFFFF) == 0x5411) {
        struct {
            unsigned int flags;
            int card;
            uint8_t id[64];
            uint8_t name[80];
            uint64_t reserved0;
            uint64_t resolution;
            uint8_t reserved[64];
        } *info = (void *)arg;
        if (info) {
            memset(info, 0, sizeof(*info));
            info->card = 0;
            strcpy((char *)info->id, "PCM timer");
            strcpy((char *)info->name, "HDA PCM timer");
            info->resolution = 1000000; // 1 ms
        }
        return 0;
    }

    // SNDRV_TIMER_IOCTL_PARAMS (0x40205412)
    if (request == 0x40205412 || (request & 0xFFFF) == 0x5412) {
        return 0;
    }

    // SNDRV_TIMER_IOCTL_STATUS (0x80385414)
    if (request == 0x80385414 || (request & 0xFFFF) == 0x5414) {
        struct {
            uint64_t tv_sec;
            uint64_t tv_nsec;
            unsigned int resolution;
            unsigned int lost;
            unsigned int overrange;
            unsigned int queue;
            uint8_t reserved[64];
        } *st = (void *)arg;
        if (st) {
            memset(st, 0, sizeof(*st));
            st->resolution = 1000000;
        }
        return 0;
    }

    // SNDRV_TIMER_IOCTL_START (0x54a0), STOP (0x54a1), CONTINUE (0x54a2), PAUSE (0x54a3)
    if ((request & 0xFFF0) == 0x54A0 || request == 0x54A0 || request == 0x54A1 ||
        request == 0x54A2 || request == 0x54A3) {
        return 0;
    }

    return 0; // Accept any other timer ioctls safely
}

static int alsa_timer_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg) {
    return alsa_timer_ioctl_internal(node, request, arg);
}

static uint32_t alsa_timer_read(struct vfs_node *node, uint32_t offset, uint32_t size, uint8_t *buffer) {
    (void)node; (void)offset;
    if (buffer && size >= sizeof(unsigned long)) {
        unsigned long ticks = 1;
        memcpy(buffer, &ticks, sizeof(ticks));
        return sizeof(ticks);
    }
    return size;
}

static int alsa_timer_poll(struct vfs_node *node, int events) {
    (void)node;
    return (events & (POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM));
}

// Map the PCM DMA ring buffer into the calling process's address space.
// ALSA's hw plugin mmap()s three distinct areas using special page offsets:
//   SNDRV_PCM_MMAP_OFFSET_STATUS  = 0x80000000 -> snd_pcm_mmap_status  (read-only)
//   SNDRV_PCM_MMAP_OFFSET_CONTROL = 0x81000000 -> snd_pcm_mmap_control (read-write)
//   SNDRV_PCM_MMAP_OFFSET_DATA    = 0x00000000 -> DMA audio ring buffer
static uint64_t alsa_pcm_mmap(struct vfs_node *node, uint64_t addr,
                               uint64_t length, uint64_t prot,
                               uint64_t flags, uint64_t offset) {
    struct alsa_card_state *card = node && node->device
                                      ? node->device : &alsa_hda_card;
    (void)flags;
    if (!card->online)
        return (uint64_t)-1;

    uint64_t *pml4 = vmm_get_active_pml4();
    if (!pml4) {
        return (uint64_t)-1;
    }

    uint64_t page_flags = PAGE_FLAG_PRESENT | PAGE_FLAG_USER;
    if (prot & 0x2 /* PROT_WRITE */) page_flags |= PAGE_FLAG_RW;

    uint64_t phys_base;
    uint64_t map_size;

    if (offset == SNDRV_PCM_MMAP_OFFSET_CONTROL_OLD ||
        offset == SNDRV_PCM_MMAP_OFFSET_CONTROL_NEW ||
        offset == 0x81000000ULL || offset == 0x83000000ULL) {
        // Control page: the hw plugin writes appl_ptr/avail_min here
        if (!alsa_control_page_phys) { return (uint64_t)-1; }
        phys_base = alsa_control_page_phys;
        map_size  = 4096;
    } else if (offset == SNDRV_PCM_MMAP_OFFSET_STATUS_OLD ||
               offset == SNDRV_PCM_MMAP_OFFSET_STATUS_NEW ||
               offset == 0x80000000ULL || offset == 0x82000000ULL) {
        // Status page: the hw plugin reads state/hw_ptr from here
        if (!alsa_status_page_phys) { return (uint64_t)-1; }
        phys_base = alsa_status_page_phys;
        map_size  = 4096;
        // Reflect current state into the status page
        alsa_publish_hw_ptr(card);
    } else {
        // DATA area: the audio ring buffer
        if (!alsa_dma_buf_virt || !alsa_dma_buf_phys) { return (uint64_t)-1; }
        phys_base = alsa_dma_buf_phys;
        map_size  = ALSA_DMA_BUF_SIZE;
        if (length < map_size) map_size = length;
    }

    uint64_t pages = (map_size + 4095) / 4096;
    for (uint64_t i = 0; i < pages; i++) {
        /* Shared ALSA mappings can outlive the file descriptor and are
         * released one PTE at a time by VMA teardown when this flag is set.
         * Give each installed PTE its own PMM reference. HDA retains its
         * historical device-owned mapping convention (flag clear). */
        if (node && node->mmap_shared_pmm_refs)
            pmm_incref((void *)(phys_base + i * 4096));
        vmm_map_page(pml4, addr + i * 4096, phys_base + i * 4096, page_flags);
    }
    return addr;
}

static bool alsa_card_alloc_buffers(struct alsa_card_state *card) {
    if (!card->dma_buf_virt) {
        void *phys = pmm_alloc_pages(ALSA_DMA_BUF_PAGES);
        if (!phys)
            return false;
        card->dma_buf_phys = (uint64_t)phys;
        card->dma_buf_virt = (uint8_t *)(card->dma_buf_phys +
                                         pmm_get_hhdm_offset());
        memset(card->dma_buf_virt, 0, ALSA_DMA_BUF_SIZE);
    }
    if (!card->status_page_virt) {
        void *phys = pmm_alloc_page();
        if (!phys)
            return false;
        card->status_page_phys = (uint64_t)phys;
        card->status_page_virt = (uint8_t *)(card->status_page_phys +
                                             pmm_get_hhdm_offset());
        memset(card->status_page_virt, 0, 4096);
        ((struct snd_pcm_mmap_status *)card->status_page_virt)->state = 0;
    }
    if (!card->control_page_virt) {
        void *phys = pmm_alloc_page();
        if (!phys)
            return false;
        card->control_page_phys = (uint64_t)phys;
        card->control_page_virt = (uint8_t *)(card->control_page_phys +
                                              pmm_get_hhdm_offset());
        memset(card->control_page_virt, 0, 4096);
        ((struct snd_pcm_mmap_control *)card->control_page_virt)->avail_min = 1;
    }
    return true;
}

static void alsa_card_node_destroy(struct vfs_node *node) {
    struct alsa_card_state *card = node ? node->device : NULL;
    if (!card || !card->dynamic)
        return;
    bool release = false;
    spinlock_acquire(&alsa_cards_lock);
    if (card->node_refs)
        card->node_refs--;
    if (card->retired && card->node_refs == 0) {
        if (card->index >= 0 && card->index < ALSA_MAX_CARDS &&
            alsa_cards[card->index] == card)
            alsa_cards[card->index] = NULL;
        release = true;
    }
    spinlock_release(&alsa_cards_lock);
    if (!release)
        return;
    if (card->dma_buf_phys)
        pmm_free_pages((void *)card->dma_buf_phys, ALSA_DMA_BUF_PAGES);
    if (card->status_page_phys)
        pmm_free_page((void *)card->status_page_phys);
    if (card->control_page_phys)
        pmm_free_page((void *)card->control_page_phys);
    kfree(card);
}

static bool alsa_card_register_nodes(struct alsa_card_state *card) {
    if (!card || !card->dynamic || card->nodes_registered || !alsa_vfs_ready)
        return card && (!card->dynamic || card->nodes_registered);
    if (!alsa_card_alloc_buffers(card))
        return false;
    char ctl_name[32], pcm_name[32], ctl_path[48], pcm_path[48];
    snprintf(ctl_name, sizeof(ctl_name), "controlC%u", (unsigned)card->index);
    snprintf(pcm_name, sizeof(pcm_name), "pcmC%uD0p", (unsigned)card->index);
    snprintf(ctl_path, sizeof(ctl_path), "snd/%s", ctl_name);
    snprintf(pcm_path, sizeof(pcm_path), "snd/%s", pcm_name);
    vfs_node_t *snd_dir = vfs_resolve_path("/dev/snd");
    if (!snd_dir)
        return false;
    vfs_node_t *ctl_node = kmalloc(sizeof(*ctl_node));
    vfs_node_t *pcm_node = kmalloc(sizeof(*pcm_node));
    if (!ctl_node || !pcm_node) {
        if (ctl_node) kfree(ctl_node);
        if (pcm_node) kfree(pcm_node);
        vfs_close(snd_dir);
        return false;
    }
    vfs_node_init(ctl_node);
    strncpy(ctl_node->name, ctl_name, sizeof(ctl_node->name) - 1);
    ctl_node->flags = FS_CHARDEV;
    ctl_node->mask = 0666;
    ctl_node->ioctl = alsa_ctl_ioctl;
    ctl_node->inode = (116U << 8) | (uint32_t)(card->index * 32);
    ctl_node->device = card;
    ctl_node->destroy = alsa_card_node_destroy;

    vfs_node_init(pcm_node);
    strncpy(pcm_node->name, pcm_name, sizeof(pcm_node->name) - 1);
    pcm_node->flags = FS_CHARDEV;
    pcm_node->mask = 0666;
    pcm_node->length = ALSA_DMA_BUF_SIZE;
    pcm_node->write = alsa_pcm_write;
    pcm_node->ioctl = alsa_pcm_ioctl;
    pcm_node->poll = alsa_pcm_poll;
    pcm_node->mmap = alsa_pcm_mmap;
    pcm_node->mmap_shared_only = true;
    pcm_node->mmap_shared_pmm_refs = true;
    pcm_node->inode = (116U << 8) | (uint32_t)(card->index * 32 + 24);
    pcm_node->device = card;
    pcm_node->destroy = alsa_card_node_destroy;
    if (card->backend_ops.wait_queue)
        pcm_node->wait_queue = card->backend_ops.wait_queue(card->backend_ctx);

    card->control_node = ctl_node;
    card->pcm_node = pcm_node;
    card->node_refs = 2;
    fb_register_device_node(ctl_path, ctl_node);
    fb_register_device_node(pcm_path, pcm_node);
    ramfs_mount_node(snd_dir, ctl_node);
    ramfs_mount_node(snd_dir, pcm_node);
    vfs_close(snd_dir);
    card->nodes_registered = true;
    if (!sysfs_sound_card_register((uint32_t)card->index, card->id, true)) {
        vfs_node_t *old_ctl = card->control_node;
        vfs_node_t *old_pcm = card->pcm_node;
        card->control_node = NULL;
        card->pcm_node = NULL;
        card->nodes_registered = false;
        fb_unregister_device_node(ctl_path, old_ctl);
        fb_unregister_device_node(pcm_path, old_pcm);
        return false;
    }
    card->sysfs_registered = true;
    return true;
}

int alsa_emu_register_pcm_card(const char *name, void *ctx,
                               const struct alsa_pcm_backend_ops *ops) {
    if (!name || !ops || !ops->open || !ops->write || !ops->stop)
        return -1;
    struct alsa_card_state *card = kmalloc(sizeof(*card));
    if (!card)
        return -1;
    memset(card, 0, sizeof(*card));
    card->dynamic = true;
    card->online = true;
    card->allocated = true;
    card->sample_rate = 48000;
    card->channels = 2;
    card->bits = 16;
    card->pcm_state = 0;
    card->avail_min = 1;
    card->start_threshold = 1;
    card->pump_lock = (spinlock_t)SPINLOCK_INIT;
    card->backend_ctx = ctx;
    card->backend_ops = *ops;
    strncpy(card->name, name, sizeof(card->name) - 1);
    spinlock_acquire(&alsa_cards_lock);
    int index = -1;
    for (int i = 1; i < ALSA_MAX_CARDS; i++) {
        if (!alsa_cards[i]) {
            index = i;
            card->index = i;
            alsa_cards[i] = card;
            break;
        }
    }
    spinlock_release(&alsa_cards_lock);
    if (index >= 0)
        snprintf(card->id, sizeof(card->id), "USB%d", index);
    if (index < 0 || !alsa_card_alloc_buffers(card)) {
        if (index >= 0) {
            spinlock_acquire(&alsa_cards_lock);
            if (alsa_cards[index] == card)
                alsa_cards[index] = NULL;
            spinlock_release(&alsa_cards_lock);
        }
        if (card->dma_buf_phys)
            pmm_free_pages((void *)card->dma_buf_phys, ALSA_DMA_BUF_PAGES);
        if (card->status_page_phys)
            pmm_free_page((void *)card->status_page_phys);
        if (card->control_page_phys)
            pmm_free_page((void *)card->control_page_phys);
        kfree(card);
        return -1;
    }
    if (alsa_vfs_ready && !alsa_card_register_nodes(card)) {
        (void)alsa_emu_unregister_pcm_card(index);
        return -1;
    }
    return index;
}

bool alsa_emu_unregister_pcm_card(int card_index) {
    if (card_index <= 0 || card_index >= ALSA_MAX_CARDS)
        return false;
    spinlock_acquire(&alsa_cards_lock);
    struct alsa_card_state *card = alsa_cards[card_index];
    if (!card || !card->dynamic || !card->online) {
        spinlock_release(&alsa_cards_lock);
        return false;
    }
    card->online = false; /* Blocks new asynchronous PCM notifications. */
    spinlock_release(&alsa_cards_lock);
    if (card->backend_open && card->backend_ops.stop &&
        !card->backend_ops.stop(card->backend_ctx)) {
        spinlock_acquire(&alsa_cards_lock);
        card->online = true;
        spinlock_release(&alsa_cards_lock);
        return false;
    }
    while (__atomic_load_n(&card->active_users, __ATOMIC_ACQUIRE))
        io_wait();
    if (card->backend_open && card->backend_ops.close)
        card->backend_ops.close(card->backend_ctx);
    card->backend_open = false;
    card->retired = true;
    card->backend_ctx = NULL;
    if (card->pcm_node && card->pcm_node->wait_queue) {
        extern void wait_queue_wake_all(void *wq);
        wait_queue_wake_all(card->pcm_node->wait_queue);
    }
    if (card->nodes_registered) {
        char ctl_name[32], pcm_name[32], ctl_path[48], pcm_path[48];
        snprintf(ctl_name, sizeof(ctl_name), "controlC%u", (unsigned)card_index);
        snprintf(pcm_name, sizeof(pcm_name), "pcmC%uD0p", (unsigned)card_index);
        snprintf(ctl_path, sizeof(ctl_path), "snd/%s", ctl_name);
        snprintf(pcm_path, sizeof(pcm_path), "snd/%s", pcm_name);
        vfs_node_t *ctl_node = card->control_node;
        vfs_node_t *pcm_node = card->pcm_node;
        card->control_node = NULL;
        card->pcm_node = NULL;
        card->nodes_registered = false;
        if (card->sysfs_registered)
            sysfs_sound_card_unregister((uint32_t)card_index);
        card->sysfs_registered = false;
        fb_unregister_device_node(ctl_path, ctl_node);
        fb_unregister_device_node(pcm_path, pcm_node);
    } else {
        if (card->node_refs == 0) {
            spinlock_acquire(&alsa_cards_lock);
            if (alsa_cards[card_index] == card)
                alsa_cards[card_index] = NULL;
            spinlock_release(&alsa_cards_lock);
            if (card->dma_buf_phys)
                pmm_free_pages((void *)card->dma_buf_phys, ALSA_DMA_BUF_PAGES);
            if (card->status_page_phys)
                pmm_free_page((void *)card->status_page_phys);
            if (card->control_page_phys)
                pmm_free_page((void *)card->control_page_phys);
            kfree(card);
        }
    }
    return true;
}

void alsa_emu_init(void) {
    alsa_emu_register_vfs();
}

void alsa_emu_register_vfs(void) {
    struct alsa_card_state *card = &alsa_hda_card;
    if (!card->allocated) {
        memset(card, 0, sizeof(*card));
        card->allocated = true;
        card->online = true;
        card->index = 0;
        strncpy(card->id, "HDA", sizeof(card->id) - 1);
        strncpy(card->name, "AvoryOS HDA Audio", sizeof(card->name) - 1);
        card->sample_rate = 48000;
        card->channels = 2;
        card->bits = 16;
        card->avail_min = 1;
        card->start_threshold = 1;
        spinlock_init(&card->pump_lock);
        alsa_cards[0] = card;
    }
    // Let the HDA interrupt drive the mmap pump and status updates so both
    // MMAP-mode and standard RW-mode clients keep pace with the DMA ring.
    hda_set_tick_callback(alsa_emu_pcm_tick);

    // Standard mixer controls (Master/PCM/Capture): PipeWire and alsamixer
    // probe these by name at startup; without them every ELEM_INFO/READ
    // misses with ENOENT.
    alsa_seed_default_mixer();

    alsa_register_proc_cards();

    vfs_node_t *snd_dir = NULL;
    vfs_node_t *dev_dir = vfs_resolve_path("/dev");
    if (dev_dir) {
        if (dev_dir->mkdir) {
            dev_dir->mkdir(dev_dir, "snd", 0755);
        }
        snd_dir = vfs_resolve_path("/dev/snd");
    }

    (void)alsa_card_alloc_buffers(card);
    if (card->status_page_virt)
        ((struct snd_pcm_mmap_status *)card->status_page_virt)->state = 2;
    alsa_vfs_ready = snd_dir != NULL;

    // 1. Register /dev/snd/controlC0
    vfs_node_t *ctl_node = kmalloc(sizeof(vfs_node_t));
    if (ctl_node) {
        vfs_node_init(ctl_node);
        strcpy(ctl_node->name, "controlC0");
        ctl_node->flags = FS_CHARDEV | FS_PERSISTENT;
        ctl_node->mask = 0666;
        ctl_node->length = 0;
        ctl_node->ioctl = alsa_ctl_ioctl;
        ctl_node->inode = (116 << 8) | 0; // major 116, minor 0
        ctl_node->device = card;
        fb_register_device_node("snd/controlC0", ctl_node);
        fb_register_device_node("controlC0", ctl_node);
        if (snd_dir) {
            ramfs_mount_node(snd_dir, ctl_node);
        }
    }

    // 2. Register /dev/snd/pcmC0D0p
    vfs_node_t *pcm_node = kmalloc(sizeof(vfs_node_t));
    if (pcm_node) {
        vfs_node_init(pcm_node);
        strcpy(pcm_node->name, "pcmC0D0p");
        pcm_node->flags = FS_CHARDEV | FS_PERSISTENT;
        pcm_node->mask = 0666;
        pcm_node->length = ALSA_DMA_BUF_SIZE;
        pcm_node->write = alsa_pcm_write;
        pcm_node->ioctl = alsa_pcm_ioctl;
        pcm_node->poll  = alsa_pcm_poll;
        pcm_node->mmap  = alsa_pcm_mmap;
        pcm_node->mmap_shared_only = true;
        pcm_node->mmap_shared_pmm_refs = false;
        pcm_node->inode = (116 << 8) | 24; // major 116, minor 24
        pcm_node->device = card;
        if (hda_is_present()) {
            pcm_node->wait_queue = hda_get_wait_queue();
        }
        fb_register_device_node("snd/pcmC0D0p", pcm_node);
        fb_register_device_node("pcmC0D0p", pcm_node);
        if (snd_dir) {
            ramfs_mount_node(snd_dir, pcm_node);
        }
    }

    // 3. Register /dev/snd/timer
    vfs_node_t *timer_node = kmalloc(sizeof(vfs_node_t));
    if (timer_node) {
        vfs_node_init(timer_node);
        strcpy(timer_node->name, "timer");
        timer_node->flags = FS_CHARDEV | FS_PERSISTENT;
        timer_node->mask = 0666;
        timer_node->length = 0;
        timer_node->read  = alsa_timer_read;
        timer_node->ioctl = alsa_timer_ioctl;
        timer_node->poll  = alsa_timer_poll;
        timer_node->inode = (116 << 8) | 33; // major 116, minor 33
        fb_register_device_node("snd/timer", timer_node);
        fb_register_device_node("timer", timer_node);
        if (snd_dir) {
            ramfs_mount_node(snd_dir, timer_node);
        }
    }

    // 4. Register /dev/snd/seq
    vfs_node_t *seq_node = kmalloc(sizeof(vfs_node_t));
    if (seq_node) {
        vfs_node_init(seq_node);
        strcpy(seq_node->name, "seq");
        seq_node->flags = FS_CHARDEV | FS_PERSISTENT;
        seq_node->mask = 0666;
        seq_node->length = 0;
        seq_node->inode = (116 << 8) | 1; // major 116, minor 1
        fb_register_device_node("snd/seq", seq_node);
        fb_register_device_node("seq", seq_node);
        if (snd_dir) {
            ramfs_mount_node(snd_dir, seq_node);
        }
    }

    if (alsa_vfs_ready) {
        for (uint32_t i = 1; i < ALSA_MAX_CARDS; i++) {
            struct alsa_card_state *dynamic = alsa_cards[i];
            if (dynamic && dynamic->online &&
                !alsa_card_register_nodes(dynamic))
                (void)alsa_emu_unregister_pcm_card((int)i);
        }
    }
    if (snd_dir)
        vfs_close(snd_dir);
    if (dev_dir)
        vfs_close(dev_dir);
}
