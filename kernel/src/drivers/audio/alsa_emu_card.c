#include "alsa_emu_internal.h"
#define SNDRV_PCM_MMAP_OFFSET_STATUS_NEW    0x82000000ULL
#define SNDRV_PCM_MMAP_OFFSET_CONTROL_NEW   0x83000000ULL
#define ALSA_DMA_BUF_PAGES (ALSA_DMA_BUF_SIZE / 4096)
#define alsa_dma_buf_phys       (card->dma_buf_phys)
#define alsa_status_page_phys   (card->status_page_phys)
#define alsa_control_page_phys  (card->control_page_phys)
static bool alsa_vfs_ready;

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
        if (VFS_OP(dev_dir, mkdir)) {
            dev_dir->ops->mkdir(dev_dir, "snd", 0755);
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
