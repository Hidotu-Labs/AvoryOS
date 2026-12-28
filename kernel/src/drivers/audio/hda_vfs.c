#include "hda_internal.h"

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
