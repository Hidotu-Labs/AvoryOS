#include "alsa_emu_internal.h"

// ALSA Protocol Versions
#define ALSA_CTL_VERSION 0x00020008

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

// ALSA PCM mmap special offsets
#define SNDRV_PCM_MMAP_OFFSET_DATA          0x00000000ULL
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

struct alsa_card_state alsa_hda_card;
struct alsa_card_state *alsa_cards[ALSA_MAX_CARDS];
spinlock_t alsa_cards_lock = SPINLOCK_INIT;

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
void alsa_seed_default_mixer(void) {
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

int alsa_ctl_ioctl(struct vfs_node *node, uint32_t request, uint64_t arg) {
    return alsa_ctl_ioctl_internal(node, request, arg);
}
