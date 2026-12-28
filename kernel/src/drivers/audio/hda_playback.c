#include "hda_internal.h"
#define HDA_MIN_QUEUE_BYTES     (HDA_HW_BYTES + HDA_BUFFER_SIZE)

static int hda_dm_probe(struct device *dev);
static int hda_dm_suspend(struct device *dev);
static int hda_dm_resume(struct device *dev);

// Hardware PCI & Base MMIO
static struct pci_device *hda_pci = NULL;
static uint8_t hda_oss = 0;  // Output Streams count
uint32_t hda_stream_offset = 0; // Stream 0 MMIO offset

// DMA Structures
static struct hda_bdl_entry *hda_bdl = NULL;
static uint64_t hda_buffers_phys[HDA_BDL_ENTRIES];

static struct pci_irq hda_irq;
static volatile uint32_t ring_head = 0;
static bool hda_autostart = true;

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

static inline void hda_write8(uint32_t reg, uint8_t val) {
    *(volatile uint8_t *)(hda_base + reg) = val;
}

// Bus-level setup that QEMU does not model.  Must be repeated after S3.
static void hda_init_pci_link(void) {
    uint8_t bus = hda_pci->bus, slot = hda_pci->slot, func = hda_pci->func;

    if (hda_pci->vendor_id == 0x8086) {
        // TCSEL: keep sample fetches on traffic class 0.  Other classes are
        // not snooped and give static on some boards.
        uint8_t tcsel = pci_config_read8(bus, slot, func, 0x44);
        pci_config_write8(bus, slot, func, 0x44, tcsel & ~0x07);
    } else if (hda_pci->vendor_id == 0x1002 && hda_pci->device_id == 0x4383) {
        // SB600/700 southbridge: enable snooping.
        uint8_t misc = pci_config_read8(bus, slot, func, 0x42);
        pci_config_write8(bus, slot, func, 0x42, (misc & ~0x07) | 0x02);
    }

    uint8_t pcie = asc_pci_find_capability(hda_pci, 0x10);
    if (pcie) { // Device Control bit 11: Enable No Snoop
        uint16_t devctl = pci_config_read16(bus, slot, func, pcie + 8);
        if (devctl & (1U << 11))
            pci_config_write16(bus, slot, func, pcie + 8,
                               devctl & ~(1U << 11));
    }
}

// Enable only the output stream interrupt.  Codec wake events are never
// handled here, so a latched one would hold the interrupt asserted: a storm
// on INTx, and no further messages on MSI.
static void hda_enable_interrupts(void) {
    hda_write16(HDA_REG_WAKEEN, 0);
    hda_write16(HDA_REG_STATESTS, 0x7FFF);
    hda_write8(HDA_REG_RIRBSTS, 0x05);
    hda_sd_write8(HDA_SD_STS, 0x1C);
    hda_write32(HDA_REG_INTCTL, HDA_INTCTL_GIE | HDA_INTCTL_SIE(hda_iss));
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
    hda_apply_gain();
    hda_exec_verb(active_codec, active_dac_nid,
                  HDA_VERB_SET_CONV_STREAM_CHAN, (1U << 4));
    return true;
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
                       command | 0x0006 |
                           (hda_irq.mode == PCI_IRQ_MSI ? (1U << 10) : 0));
    if (hda_irq.mode == PCI_IRQ_MSI &&
        !pci_msi_enable(hda_pci, &hda_irq.msi, pci_irq_vector(&hda_irq, 0),
                        (uint8_t)lapic_get_id()))
        goto failed;
    hda_init_pci_link();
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

    if (!hda_program_stream())
        goto failed;
    hda_exec_verb_16(active_codec, active_dac_nid, 0x2,
                     hda_compute_format(current_sample_rate, current_channels,
                                        current_bits));

    hal_irq_state_t irq_flags = hal_irq_save();
    spinlock_acquire(&hda_stream_lock);
    hda_last_lpib = 0;
    hda_lpib_pos = 0;
    hda_refill_pos = 0;
    hda_playing_desc = 0;
    hda_enable_interrupts();
    if (hda_s3_was_playing)
        hda_start_stream();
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
    hda_init_pci_link();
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
    hda_flush_samples(hda_bdl, HDA_BDL_ENTRIES * sizeof(*hda_bdl));

    // Allocate software ring buffer
    hda_ring = kmalloc(HDA_RING_SIZE);
    if (!hda_ring) return;
    memset(hda_ring, 0, HDA_RING_SIZE);

    if (!hda_program_stream()) {
        kprintf("%s", ("[HDA] Output stream reset failed!\n"));
        return;
    }

    // Prefer MSI: a PCI interrupt line read from config space is only a guess
    // once the I/O APIC is in use, and it is shared with other devices.
    const isr_t handler = hda_isr;
    if (!pci_irq_request_modes(hda_pci, &hda_irq, &handler, 1,
                               (uint8_t)lapic_get_id(),
                               PCI_IRQ_MODE_MSI | PCI_IRQ_MODE_INTX))
        kprintf("%s", ("[HDA] No interrupt available; playback will stutter.\n"));
    else
        kprintf("[HDA] Using %s\n",
                hda_irq.mode == PCI_IRQ_MSI ? "MSI" : "INTx");
    hda_enable_interrupts();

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

int hda_format_stats(char *buffer, uint32_t size) {
    if (!hda_present)
        return snprintf(buffer, size, "no HDA controller\n");
    spinlock_acquire(&hda_stream_lock);
    int n = snprintf(
        buffer, size,
        "controller:     %04x:%04x\n"
        "interrupt:      %s\n"
        "route:          codec %u dac 0x%02x gain 0x%02x pin 0x%02x gain 0x%02x\n"
        "format:         %u Hz %u ch %u bit\n"
        "playing:        %u\n"
        "queued bytes:   %u of %u\n"
        "irqs:           %llu\n"
        "starts:         %llu\n"
        "underruns:      %llu\n"
        "fifo errors:    %llu\n"
        "desc errors:    %llu\n"
        "lpib backsteps: %llu\n"
        "missed laps:    %llu\n"
        "reset timeouts: %llu\n",
        hda_pci->vendor_id, hda_pci->device_id,
        hda_irq.mode == PCI_IRQ_MSI    ? "MSI"
        : hda_irq.mode == PCI_IRQ_INTX ? "INTx"
                                       : "none",
        active_codec, active_dac_nid, hda_dac_gain, active_pin_nid,
        hda_pin_gain, current_sample_rate, current_channels, current_bits,
        hda_is_playing, ring_count + hda_dma_pending, hda_queue_limit,
        (unsigned long long)hda_stats.irqs,
        (unsigned long long)hda_stats.starts,
        (unsigned long long)hda_stats.underruns,
        (unsigned long long)hda_stats.fifo_errors,
        (unsigned long long)hda_stats.desc_errors,
        (unsigned long long)hda_stats.lpib_backsteps,
        (unsigned long long)hda_stats.missed_laps,
        (unsigned long long)hda_stats.reset_timeouts);
    spinlock_release(&hda_stream_lock);
    return n;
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
    hda_stop_dma();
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
