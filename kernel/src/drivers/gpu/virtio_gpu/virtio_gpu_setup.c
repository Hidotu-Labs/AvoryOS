#include "virtio_gpu_internal.h"
#define GPU_CONTROLQ   0
#define GPU_CURSORQ    1
#define GPU_WORK_CURSOR  (1U << 1)

static bool disable_scanout(uint32_t head);
static struct device_id virtio_gpu_pm_ids[] = {
    {.type = ID_PCI,
     .pci = {.vendor = VIRTIO_GPU_PCI_VENDOR_ID,
             .device = VIRTIO_GPU_PCI_DEVICE_ID_MODERN}}};
static struct driver virtio_gpu_pm_driver = {
    .name = "virtio-gpu-pm",
    .kind = DRIVER_KERNEL,
    .ids = virtio_gpu_pm_ids,
    .id_count = sizeof(virtio_gpu_pm_ids) / sizeof(virtio_gpu_pm_ids[0]),
    .probe = virtio_gpu_pm_probe,
    .suspend = virtio_gpu_pm_suspend,
    .resume = virtio_gpu_pm_resume,
    .resume_early = true};
static void virgl_scanout_replaced(uint32_t head, uint32_t id) {
    struct virgl_scanout_ref **link = &virgl_scanout_refs[head];
    while (*link) {
        struct virgl_scanout_ref *p = *link;
        if (virtio_gpu_virgl_resource_id(p->object) == id) { link = &p->next; continue; }
        *link = p->next;
        if (ascentdrm_gem_put_last(p->object))
            ascentdrm_gem_object_free(p->object->dev, p->object);
        kfree(p);
    }
}
static uint8_t gpu_msix_vectors[3] = {0xFF, 0xFF, 0xFF};
static void gpu_render_prepare(void) {
    /* Preallocate GPU_RENDER_PREALLOC max-size slots before desktop textures
     * fragment the physical allocator; extra slots grow dynamically on demand. */
    uint32_t bytes = ((REQ_CAP + 7U) & ~7U) + sizeof(struct virtio_gpu_ctrl_hdr);
    for (uint32_t i = 0; i < GPU_RENDER_PREALLOC; i++) {
        gpu_render_jobs[i].dma = dma_alloc(bytes, DMA_FLAG_32BIT);
        if (!gpu_render_jobs[i].dma) break;
        gpu_render_capacity++;
    }
}
static bool gpu_present_batch_enabled;
static struct pci_device *find_gpu(void) {
    for (uint32_t i = 0; i < pci_get_device_count(); i++) {
        struct pci_device *p = asc_pci_get_device(i);
        if (p && p->vendor_id == VIRTIO_GPU_PCI_VENDOR_ID &&
            p->device_id == VIRTIO_GPU_PCI_DEVICE_ID_MODERN)
            return p;
    }
    return NULL;
}

static void virtio_gpu_irq(struct registers *regs) {
    (void)regs;
    if (!virtio_gpu_gpu.transport.isr)
        return;
    uint8_t status = *virtio_gpu_gpu.transport.isr;
    if (!status)
        return;
    virtio_gpu_gpu.stats.interrupts++;
    virtio_gpu_gpu.stats.intx_interrupts++;
    uint32_t pending = 0;
    if (status & 1U) {
        pending |= GPU_WORK_CONTROL | GPU_WORK_CURSOR;
        virtio_gpu_gpu.stats.control_interrupts++;
    }
    if (status & 2U) {
        pending |= GPU_WORK_CONFIG;
        virtio_gpu_gpu.stats.config_interrupts++;
    }
    __atomic_fetch_or(&gpu_pending_work, pending, __ATOMIC_RELEASE);
    if (pending & GPU_WORK_CONTROL)
        wait_queue_wake_all(&gpu_command_wait);
    wait_queue_wake_one(&gpu_worker_wait);
}

static void virtio_gpu_msix_irq(struct registers *regs) {
    uint32_t pending = 0;
    virtio_gpu_gpu.stats.interrupts++;
    virtio_gpu_gpu.stats.msix_interrupts++;
    if (regs->int_no == gpu_msix_vectors[0]) {
        pending = GPU_WORK_CONTROL;
        virtio_gpu_gpu.stats.control_interrupts++;
    } else if (regs->int_no == gpu_msix_vectors[1]) {
        pending = GPU_WORK_CURSOR;
        virtio_gpu_gpu.stats.cursor_interrupts++;
    } else if (regs->int_no == gpu_msix_vectors[2]) {
        pending = GPU_WORK_CONFIG;
        virtio_gpu_gpu.stats.config_interrupts++;
    }
    if (pending)
        __atomic_fetch_or(&gpu_pending_work, pending, __ATOMIC_RELEASE);
    if (pending & GPU_WORK_CONTROL)
        wait_queue_wake_all(&gpu_command_wait);
    wait_queue_wake_one(&gpu_worker_wait);
}

static bool virtio_gpu_setup_msix(void) {
    if (!virtio_pci_msix_init(&virtio_gpu_gpu.transport) || virtio_gpu_gpu.transport.msix.table_size < 3)
        return false;
    for (uint32_t i = 0; i < 3; i++) {
        int vector = interrupt_vector_alloc(virtio_gpu_msix_irq);
        if (vector < 0)
            goto fail;
        gpu_msix_vectors[i] = (uint8_t)vector;
        if (!virtio_pci_msix_route(
                &virtio_gpu_gpu.transport, (uint16_t)i, (uint8_t)vector, (uint8_t)lapic_get_id()))
            goto fail;
    }
    if (!virtio_pci_msix_enable(&virtio_gpu_gpu.transport) ||
        !virtio_pci_msix_assign_queue(&virtio_gpu_gpu.transport, GPU_CONTROLQ, 0) ||
        !virtio_pci_msix_assign_queue(&virtio_gpu_gpu.transport, GPU_CURSORQ, 1) ||
        !virtio_pci_msix_assign_config(&virtio_gpu_gpu.transport, 2))
        goto fail;
    for (uint16_t i = 0; i < 3; i++)
        pci_msix_mask(&virtio_gpu_gpu.transport.msix, i, false);
    gpu_irq_mode = GPU_IRQ_MSIX;
    gpu_irq_installed = true;
    return true;
fail:
    virtio_pci_msix_disable(&virtio_gpu_gpu.transport);
    for (uint32_t i = 0; i < 3; i++)
        if (gpu_msix_vectors[i] != 0xFF) {
            interrupt_vector_free(gpu_msix_vectors[i]);
            gpu_msix_vectors[i] = 0xFF;
        }
    return false;
}

bool virtio_gpu_setup_irq(void) {
    if (gpu_irq_installed)
        return true;
    if (virtio_gpu_setup_msix())
        return true;
    struct pci_device *pci = virtio_gpu_gpu.transport.pci;
    if (pci && pci->irq_line < 224 &&
        irq_install_handler(pci->irq_line, virtio_gpu_irq, 0x000F)) {
        uint16_t command = pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
        pci_config_write16(pci->bus, pci->slot, pci->func, 0x04, command & ~(1U << 10));
        gpu_irq_mode = GPU_IRQ_INTX;
        gpu_irq_installed = true;
        return true;
    }
    return false;
}

bool virtio_gpu_restore_msix_routes(void) {
    if (gpu_irq_mode != GPU_IRQ_MSIX)
        return true;
    if (gpu_msix_vectors[0] == 0xFF || gpu_msix_vectors[1] == 0xFF ||
        gpu_msix_vectors[2] == 0xFF ||
        !virtio_pci_msix_init(&virtio_gpu_gpu.transport) ||
        virtio_gpu_gpu.transport.msix.table_size < 3)
        return false;
    for (uint16_t i = 0; i < 3; i++) {
        if (!virtio_pci_msix_route(&virtio_gpu_gpu.transport, i, gpu_msix_vectors[i],
                                   (uint8_t)lapic_get_id()))
            return false;
    }
    if (!virtio_pci_msix_enable(&virtio_gpu_gpu.transport) ||
        !virtio_pci_msix_assign_queue(&virtio_gpu_gpu.transport, GPU_CONTROLQ, 0) ||
        !virtio_pci_msix_assign_queue(&virtio_gpu_gpu.transport, GPU_CURSORQ, 1) ||
        !virtio_pci_msix_assign_config(&virtio_gpu_gpu.transport, 2)) {
        virtio_pci_msix_disable(&virtio_gpu_gpu.transport);
        return false;
    }
    for (uint16_t i = 0; i < 3; i++)
        pci_msix_mask(&virtio_gpu_gpu.transport.msix, i, false);
    return true;
}

static bool virtio_gpu_restore_host_resources(void) {
    virtio_gpu_gpu.resources_live = 0;
    virtio_gpu_gpu.owns_scanout = false;
    memset(virtio_gpu_gpu.head_resource, 0, sizeof(virtio_gpu_gpu.head_resource));
    memset(virtio_gpu_gpu.queued_head_resource, 0, sizeof(virtio_gpu_gpu.queued_head_resource));
    virtio_gpu_gpu.scanout_resource_id = 0;
    virtio_gpu_gpu.queued_scanout_resource_id = 0;

    for (uint32_t i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
        if (i == 0 || scanout_heads[i].current || scanout_heads[i].pending ||
            scanout_heads[i].selected_id) {
            kprintf("[VIRTIO-GPU] S3 recovery: restoring head %u selected=%u\n",
                  i, scanout_heads[i].selected_id);
        }
        if (!vgpu_scanout_restore(&scanout_heads[i], &scanout_ops, i)) {
            kprintf("[VIRTIO-GPU] S3 recovery: failed to restore retained scanout %u\n",
                  i);
            return false;
        }
        if (i == 0)
            kprintf("%s", ("[VIRTIO-GPU] S3 recovery: head 0 resources restored\n"));
    }

    /* The device reset clears every host resource, including Virgl textures.
     * A Virgl head has no retained 2D staging surface, so use the rebuilt host
     * selection as the authority before deciding whether console fallback is
     * needed. */
    if (!virtio_gpu_gpu.head_resource[0]) {
        kprintf("%s", ("[VIRTIO-GPU] S3 recovery: head 0 resource was not retained; restoring console fallback\n"));
        if (fbcon_scanout_id && virtio_gpu_gpu.scanout_dma &&
            (!create_2d(fbcon_scanout_id, virtio_gpu_gpu.scanout_width, virtio_gpu_gpu.scanout_height) ||
             !attach_backing(fbcon_scanout_id, virtio_gpu_gpu.scanout_dma->phys,
                             virtio_gpu_gpu.scanout_width * virtio_gpu_gpu.scanout_height * 4U))) {
            kprintf("%s", ("[VIRTIO-GPU] S3 recovery: failed to recreate console resource\n"));
            return false;
        }
        if (!virtio_gpu_restore_console_scanout_locked()) {
            kprintf("%s", ("[VIRTIO-GPU] S3 recovery: console upload or scanout command failed\n"));
            return false;
        }
        if (!fbcon_scanout_id || virtio_gpu_gpu.head_resource[0] != fbcon_scanout_id) {
            kprintf("%s", ("[VIRTIO-GPU] S3 recovery: console scanout could not be selected\n"));
            return false;
        }
        scanout_heads[0].selected_id = fbcon_scanout_id;
        scanout_heads[0].selection_unknown = false;
        vgpu_scanout_invalidate(&scanout_heads[0]);
    }
    return true;
}

/* GET_DISPLAY_INFO reports whether a monitor is connected, not whether a
 * resource is currently selected on it. After a device reset, use our restored
 * SET_SCANOUT bookkeeping to detect a missing output and fall back to fbcon. */
static bool virtio_gpu_ensure_visible_scanout(void) {
    if (!virtio_gpu_gpu.head_resource[0]) {
        kprintf("%s", ("[VIRTIO-GPU] S3 recovery: no selected resource on head 0; restoring console\n"));
        if (!virtio_gpu_restore_console_scanout_locked()) {
            kprintf("%s", ("[VIRTIO-GPU] S3 recovery: console scanout fallback failed\n"));
            return false;
        }
        scanout_heads[0].selected_id = fbcon_scanout_id;
        scanout_heads[0].selection_unknown = false;
        vgpu_scanout_invalidate(&scanout_heads[0]);
    }

    if (!virtio_gpu_gpu.head_resource[0]) {
        kprintf("%s", ("[VIRTIO-GPU] S3 recovery: head 0 has no selected resource\n"));
        return false;
    }

    kprintf("[VIRTIO-GPU] S3 recovery: head 0 resource %u selected\n",
          virtio_gpu_gpu.head_resource[0]);
    return true;
}

bool virtio_gpu_restart_after_reset(void) {
    const uint64_t wanted = VIRTIO_F_VERSION_1 | VIRTIO_GPU_F_EDID |
                            VIRTIO_GPU_F_VIRGL | VIRTIO_GPU_F_RESOURCE_BLOB |
                            VIRTIO_GPU_F_CONTEXT_INIT;
    if (!virtio_pci_negotiate(&virtio_gpu_gpu.transport, wanted, VIRTIO_F_VERSION_1,
                              &virtio_gpu_gpu.negotiated_features)) {
        kprintf("%s", ("[VIRTIO-GPU] S3 recovery: feature negotiation failed\n"));
        return false;
    }

    virtq_destroy(&virtio_gpu_gpu.controlq);
    virtq_destroy(&virtio_gpu_gpu.cursorq);
    if (!virtio_pci_setup_queue(&virtio_gpu_gpu.transport, GPU_CONTROLQ, &virtio_gpu_gpu.controlq) ||
        !virtio_pci_setup_queue(&virtio_gpu_gpu.transport, GPU_CURSORQ, &virtio_gpu_gpu.cursorq)) {
        kprintf("%s", ("[VIRTIO-GPU] S3 recovery: queue setup failed\n"));
        return false;
    }
    kprintf("%s", ("[VIRTIO-GPU] S3 recovery: queues rebuilt\n"));
    if (!virtio_gpu_restore_msix_routes()) {
        kprintf("%s", ("[VIRTIO-GPU] S3 recovery: MSI-X route restore failed\n"));
        return false;
    }
    kprintf("%s", ("[VIRTIO-GPU] S3 recovery: MSI-X routes restored\n"));
    if (!virtio_pci_set_driver_ok(&virtio_gpu_gpu.transport)) {
        kprintf("%s", ("[VIRTIO-GPU] S3 recovery: DRIVER_OK was rejected\n"));
        return false;
    }
    kprintf("%s", ("[VIRTIO-GPU] S3 recovery: DRIVER_OK restored\n"));

    /* All queues and status bits are live now. Clear pre-S3 failure/inflight
     * state and resume the command path before querying display configuration
     * or recreating host resources. The BSP is still scheduler-frozen, so no
     * other task can race this restore. */
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    gpu_render_failed = false;
    gpu_batch_failed = false;
    gpu_batch_pending = 0;
    gpu_sync_command_pending = 0;
    gpu_batch_waiter = false;
    gpu_sync_command_waiter = false;
    virtio_gpu_gpu.command_busy = false;
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
    gpu_pm_release_command_gate();
    __atomic_store_n(&gpu_pm_quiescing, false, __ATOMIC_RELEASE);
    virtio_gpu_gpu.config = (volatile struct virtio_gpu_config *)virtio_gpu_gpu.transport.device_cfg;
    read_config();
    kprintf("%s", ("[VIRTIO-GPU] S3 recovery: device config read\n"));
    if ((virtio_gpu_gpu.negotiated_features & VIRTIO_GPU_F_VIRGL) &&
        virtio_gpu_virgl_restore_after_reset(virtio_gpu_gpu.negotiated_features,
                                             virtio_gpu_gpu.num_capsets) != 0) {
        kprintf("%s", ("[VIRTIO-GPU] S3 recovery: Virgl context/resource restore failed\n"));
    }
    if (!virtio_gpu_restore_host_resources())
        return false;
    kprintf("%s", ("[VIRTIO-GPU] S3 recovery: host scanouts restored\n"));
    if (!virtio_gpu_ensure_visible_scanout())
        return false;

    /* Re-querying display/EDID state and capsets is not needed to restore the
     * saved scanout, and must not hold the S3 initiator in a synchronous GPU
     * command wait. Refresh it from the normal worker after scheduling thaws. */
    __atomic_fetch_or(&gpu_pending_work, GPU_WORK_RESUME_REFRESH, __ATOMIC_RELEASE);
    __atomic_fetch_or(&gpu_pending_work, GPU_WORK_RESUME_CURSOR, __ATOMIC_RELEASE);
    wait_queue_wake_one(&gpu_worker_wait);
    return true;
}

bool virtio_gpu_init(void) {
    memset(&virtio_gpu_gpu, 0, sizeof(virtio_gpu_gpu));
    spinlock_init(&gpu_poll_lock);
    spinlock_init(&gpu_present_lock);
    spinlock_init(&gpu_cursor_lock);
    spinlock_init(&gpu_cursor_shape_lock);
    wait_queue_init(&gpu_scanout_wait);
    wait_queue_init(&gpu_worker_wait);
    wait_queue_init(&gpu_command_owner_wait);
    wait_queue_init(&gpu_command_wait);
    struct pci_device *pci = find_gpu();
    if (!pci) {
        kprintf("%s", ("[VIRTIO-GPU] Modern PCI device 1af4:1050 not found\n"));
        return false;
    }
    kprintf("%s", ("[VIRTIO-GPU] Found PCI device\n"));
    if (!virtio_pci_init(&virtio_gpu_gpu.transport, pci) || !virtio_gpu_gpu.transport.device_cfg) {
        kprintf("%s", ("[VIRTIO-GPU] Transport capabilities unavailable\n"));
        return false;
    }
    virtio_gpu_gpu.config = (volatile struct virtio_gpu_config *)virtio_gpu_gpu.transport.device_cfg;
    uint64_t wanted = VIRTIO_F_VERSION_1 | VIRTIO_GPU_F_EDID |
                      VIRTIO_GPU_F_VIRGL | VIRTIO_GPU_F_RESOURCE_BLOB |
                      VIRTIO_GPU_F_CONTEXT_INIT;
    if (!virtio_pci_negotiate(
            &virtio_gpu_gpu.transport, wanted, VIRTIO_F_VERSION_1, &virtio_gpu_gpu.negotiated_features)) {
        kprintf("%s", ("[VIRTIO-GPU] Feature negotiation failed\n"));
        return false;
    }
    if (!virtio_pci_setup_queue(&virtio_gpu_gpu.transport, GPU_CONTROLQ, &virtio_gpu_gpu.controlq) ||
        !virtio_pci_setup_queue(&virtio_gpu_gpu.transport, GPU_CURSORQ, &virtio_gpu_gpu.cursorq)) {
        kprintf("%s", ("[VIRTIO-GPU] Queue setup failed\n"));
        virtio_pci_set_failed(&virtio_gpu_gpu.transport);
        return false;
    }
    virtio_gpu_gpu.command_dma = dma_alloc(RESP_OFF + RESP_CAP, DMA_FLAG_32BIT);
    virtio_gpu_gpu.present_dma = dma_alloc(PAGE_SIZE, DMA_FLAG_32BIT);
    if (!virtio_gpu_gpu.command_dma || !virtio_gpu_gpu.present_dma) {
        kprintf("%s", ("[VIRTIO-GPU] Command DMA allocation failed\n"));
        virtio_pci_set_failed(&virtio_gpu_gpu.transport);
        return false;
    }
    if (virtio_gpu_gpu.negotiated_features & VIRTIO_GPU_F_VIRGL)
        gpu_render_prepare();
    virtio_gpu_setup_irq();
    read_config();
    if (!virtio_pci_set_driver_ok(&virtio_gpu_gpu.transport)) {
        kprintf("%s", ("[VIRTIO-GPU] DRIVER_OK rejected\n"));
        virtio_pci_set_failed(&virtio_gpu_gpu.transport);
        return false;
    }
    virtio_gpu_gpu.initialized = true;
    __atomic_store_n(&gpu_pm_quiescing, false, __ATOMIC_RELEASE);
    gpu_pm_suspended = false;
    virtio_gpu_virgl_init(virtio_gpu_gpu.negotiated_features, virtio_gpu_gpu.num_capsets);
    extern const char *kernel_boot_cmdline;
    const char *batch_option = kernel_boot_cmdline ?
        strstr(kernel_boot_cmdline, "virtio_gpu.present_batch=1") : NULL;
    size_t batch_length = sizeof("virtio_gpu.present_batch=1") - 1;
    gpu_present_batch_enabled = batch_option &&
        (batch_option == kernel_boot_cmdline || batch_option[-1] == ' ') &&
        (batch_option[batch_length] == 0 || batch_option[batch_length] == ' ');
    if (gpu_present_batch_enabled)
        kprintf("%s", ("[VIRTIO-GPU] Batched scanout commands enabled; immutable DMA staging retained\n"));
    if (!gpu_refresh_displays()) {
        kprintf("%s", ("[VIRTIO-GPU] GET_DISPLAY_INFO failed\n"));
        virtio_pci_set_failed(&virtio_gpu_gpu.transport);
        virtio_gpu_gpu.initialized = false;
        return false;
    }
    kprintf("%s", ("[VIRTIO-GPU] Ready: scanouts="));
    kprintf("%llu", (unsigned long long)(virtio_gpu_gpu.num_scanouts));
    kprintf("%s", (" capsets="));
    kprintf("%llu", (unsigned long long)(virtio_gpu_gpu.num_capsets));
    kprintf("%s", (" EDID="));
    kprintf("%c", ((virtio_gpu_gpu.negotiated_features & VIRTIO_GPU_F_EDID) ? 49 : 48));
    kprintf("%s", (" blob="));
    kprintf("%c", ((virtio_gpu_gpu.negotiated_features & VIRTIO_GPU_F_RESOURCE_BLOB) ? 49 : 48));
    kprintf("%s", (" ctx_init="));
    kprintf("%c", ((virtio_gpu_gpu.negotiated_features & VIRTIO_GPU_F_CONTEXT_INIT) ? 49 : 48));
    if (virtio_gpu_gpu.transport.shm_present) {
        kprintf("%s", (" shm_size="));
        kprintf("0x%016llX", (unsigned long long)(virtio_gpu_gpu.transport.shm_size));
    }
    kprintf("%s", ("\n"));
    for (uint32_t i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
        struct virtio_gpu_display_one *m = &virtio_gpu_gpu.display_info.pmodes[i];
        if (!m->enabled)
            continue;
        kprintf("%s", ("[VIRTIO-GPU] scanout "));
        kprintf("%llu", (unsigned long long)(i));
        kprintf("%s", (": "));
        kprintf("%llu", (unsigned long long)(m->r.width));
        kprintf("%c", (120));
        kprintf("%llu", (unsigned long long)(m->r.height));
        kprintf("%s", ("\n"));
    }
    dm_register_driver(&virtio_gpu_pm_driver);
    if (pci->kernel_device && pci->kernel_device->driver != &virtio_gpu_pm_driver &&
        pci->kernel_device->state == DEVICE_UNBOUND)
        (void)dm_bind_device(pci->kernel_device, &virtio_gpu_pm_driver);
    if (pci->kernel_device && pci->kernel_device->driver == &virtio_gpu_pm_driver)
        kprintf("%s", ("[VIRTIO-GPU] S3 suspend owner registered\n"));
    else {
        if (pci->kernel_device)
            (void)dm_claim_external_device(pci->kernel_device, "virtio-gpu");
        kprintf("%s", ("[VIRTIO-GPU] S3 suspend owner registration failed\n"));
    }
    return true;
}
bool virtio_gpu_phase2_stress_test(uint32_t iterations) {
    if (!virtio_gpu_gpu.initialized || !iterations)
        return false;
    kprintf("%s", ("[VIRTIO-GPU] Phase 2 command stress starting: iterations="));
    kprintf("%llu", (unsigned long long)(iterations));
    kprintf("%s", ("\n"));
    for (uint32_t i = 0; i < iterations; i++) {
        struct virtio_gpu_resp_display_info r;
        if (!virtio_gpu_get_display_info(&r) || !r.pmodes[0].enabled || !r.pmodes[0].r.width ||
            !r.pmodes[0].r.height) {
            kprintf("%s", ("[VIRTIO-GPU] FAIL: display-info iteration "));
            kprintf("%llu", (unsigned long long)(i));
            kprintf("%s", ("\n"));
            return false;
        }
    }
    struct virtio_gpu_ctrl_hdr bad, answer;
    memset(&bad, 0, sizeof(bad));
    bad.type = 0xDEAD;
    uint32_t type = 0;
    if (!gpu_command(&bad, sizeof(bad), &answer, sizeof(answer), &type) ||
        type < VIRTIO_GPU_RESP_ERR_UNSPEC) {
        kprintf("%s", ("[VIRTIO-GPU] FAIL: invalid command response\n"));
        return false;
    }
    struct virtio_gpu_resp_display_info recovery;
    if (!virtio_gpu_get_display_info(&recovery)) {
        kprintf("%s", ("[VIRTIO-GPU] FAIL: host-error recovery\n"));
        return false;
    }
    struct virtq_stats qs;
    virtq_get_stats(&virtio_gpu_gpu.controlq, &qs);
    if (!virtq_is_idle(&virtio_gpu_gpu.controlq) ||
        virtio_gpu_gpu.stats.commands_submitted != virtio_gpu_gpu.stats.commands_completed ||
        virtio_gpu_gpu.stats.commands_timed_out || virtio_gpu_gpu.stats.invalid_responses ||
        qs.submitted != qs.completed) {
        kprintf("%s", ("[VIRTIO-GPU] FAIL: final counters mismatch\n"));
        return false;
    }
    kprintf("%s", ("[VIRTIO-GPU] PASS: 100000 display queries, host-error recovery, idle queue\n"));
    return true;
}
bool create_2d_format(uint32_t id, uint32_t w, uint32_t h, uint32_t format) {
    struct virtio_gpu_resource_create_2d r;
    memset(&r, 0, sizeof(r));
    init_hdr(&r.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
    r.resource_id = id;
    r.format = format;
    r.width = w;
    r.height = h;
    if (!nodata(&r, sizeof(r)))
        return false;
    virtio_gpu_gpu.resources_live++;
    return true;
}
bool create_2d(uint32_t id, uint32_t w, uint32_t h) {
    return create_2d_format(id, w, h, VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM);
}
bool attach_backing(uint32_t id, uint64_t phys, uint32_t len) {
    struct virtio_gpu_resource_attach_backing r;
    memset(&r, 0, sizeof(r));
    init_hdr(&r.hdr, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
    r.resource_id = id;
    r.nr_entries = 1;
    r.entry.addr = phys;
    r.entry.length = len;
    return nodata(&r, sizeof(r));
}
static bool attach_scanout_backing(uint32_t id,
                                   const struct vgpu_scanout_image *image,
                                   uint32_t bytes) {
    if (image->contiguous)
        return attach_backing(id, image->contiguous->phys, bytes);

    /* QEMU's RESOURCE_ATTACH_BACKING entry limit. Merge adjacent pages
     * in virtual order (the host interprets the list as a byte stream). */
    const uint32_t max_entries = 16384;
    uint32_t capacity = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (capacity > max_entries)
        capacity = max_entries;
    size_t size = sizeof(struct virtio_gpu_resource_attach_backing) +
                  (capacity - 1) * sizeof(struct virtio_gpu_mem_entry);
    struct virtio_gpu_resource_attach_backing *req = kmalloc_fallback(size);
    if (!req)
        return false;

    memset(req, 0, sizeof(*req));
    init_hdr(&req->hdr, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
    req->resource_id = id;
    struct virtio_gpu_mem_entry *entries = &req->entry;
    uint64_t *pml4 = vmm_get_kernel_pml4();
    bool ok = false;
    for (uint32_t offset = 0; offset < bytes; offset += PAGE_SIZE) {
        uint64_t phys = vmm_virt_to_phys(pml4, (uint64_t)image->pixels + offset);
        if (!phys)
            goto out;
        uint32_t length = bytes - offset < PAGE_SIZE ? bytes - offset : PAGE_SIZE;
        uint32_t count = req->nr_entries;
        if (count && entries[count - 1].addr + entries[count - 1].length == phys) {
            entries[count - 1].length += length;
        } else {
            if (count == capacity)
                goto out;
            entries[count] = (struct virtio_gpu_mem_entry){ .addr = phys, .length = length };
            req->nr_entries++;
        }
    }
    size = sizeof(*req) + (req->nr_entries - 1) * sizeof(*entries);
    ok = nodata(req, size);
out:
    kfree(req);
    return ok;
}
bool unref_resource(uint32_t id) {
    struct virtio_gpu_resource_unref r;
    memset(&r, 0, sizeof(r));
    init_hdr(&r.hdr, VIRTIO_GPU_CMD_RESOURCE_UNREF);
    r.resource_id = id;
    if (!nodata(&r, sizeof(r)))
        return false;
    if (virtio_gpu_gpu.resources_live)
        virtio_gpu_gpu.resources_live--;
    return true;
}
bool transfer_2d(uint32_t id, uint32_t w, uint32_t h) {
    struct virtio_gpu_transfer_to_host_2d r;
    memset(&r, 0, sizeof(r));
    init_hdr(&r.hdr, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
    r.r.width = w;
    r.r.height = h;
    r.resource_id = id;
    return nodata(&r, sizeof(r));
}
bool transfer_2d_rect(uint32_t id, uint32_t x, uint32_t y, uint32_t w,
                             uint32_t h, uint64_t off) {
    struct virtio_gpu_transfer_to_host_2d r;
    memset(&r, 0, sizeof(r));
    init_hdr(&r.hdr, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
    r.r.x = x;
    r.r.y = y;
    r.r.width = w;
    r.r.height = h;
    r.offset = off;
    r.resource_id = id;
    return nodata(&r, sizeof(r));
}
bool flush_rect(uint32_t id, uint32_t x, uint32_t y, uint32_t w,
                       uint32_t h) {
    struct virtio_gpu_resource_flush r;
    memset(&r, 0, sizeof(r));
    init_hdr(&r.hdr, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    r.r.x = x;
    r.r.y = y;
    r.r.width = w;
    r.r.height = h;
    r.resource_id = id;
    return nodata(&r, sizeof(r));
}
bool flush_resource(uint32_t id, uint32_t w, uint32_t h) {
    struct virtio_gpu_resource_flush r;
    memset(&r, 0, sizeof(r));
    init_hdr(&r.hdr, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    r.r.width = w;
    r.r.height = h;
    r.resource_id = id;
    return nodata(&r, sizeof(r));
}
bool set_scanout(uint32_t scanout, uint32_t id, uint32_t w, uint32_t h) {
    struct virtio_gpu_set_scanout r;
    memset(&r, 0, sizeof(r));
    init_hdr(&r.hdr, VIRTIO_GPU_CMD_SET_SCANOUT);
    r.r.width = w;
    r.r.height = h;
    r.scanout_id = scanout;
    r.resource_id = id;
    bool ok = nodata(&r, sizeof(r));
    if (ok) virgl_scanout_replaced(scanout, id);
    return ok;
}
uint32_t scanout_resource_id(void) {
    return __atomic_add_fetch(&virtio_gpu_gpu.next_resource_id, 1, __ATOMIC_RELAXED);
}
static bool scanout_destroy(uint32_t id, bool counted) {
    struct virtio_gpu_resource_unref req;
    struct virtio_gpu_ctrl_hdr resp;
    uint32_t type = 0;
    memset(&req, 0, sizeof(req));
    init_hdr(&req.hdr, VIRTIO_GPU_CMD_RESOURCE_UNREF);
    req.resource_id = id;
    if (!gpu_command(&req, sizeof(req), &resp, sizeof(resp), &type) ||
        (type != VIRTIO_GPU_RESP_OK_NODATA && type != VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID))
        return false;
    if (counted && virtio_gpu_gpu.resources_live)
        virtio_gpu_gpu.resources_live--;
    return true;
}
void scanout_record_selection(uint32_t head, uint32_t id) {
    virgl_scanout_replaced(head, id);
    virtio_gpu_gpu.head_resource[head] = id;
    virtio_gpu_gpu.queued_head_resource[head] = id;
    if (head == 0) {
        virtio_gpu_gpu.scanout_resource_id = id;
        virtio_gpu_gpu.queued_scanout_resource_id = id;
    }
    virtio_gpu_gpu.owns_scanout = false;
    for (uint32_t i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++)
        if (virtio_gpu_gpu.head_resource[i] && virtio_gpu_gpu.head_resource[i] != UINT32_MAX)
            virtio_gpu_gpu.owns_scanout = true;
}
static bool scanout_select(uint32_t head, uint32_t id, uint32_t width, uint32_t height) {
    bool ok = id ? set_scanout(head, id, width, height) : disable_scanout(head);
    if (!ok) {
        virtio_gpu_gpu.head_resource[head] = UINT32_MAX;
        return false;
    }
    scanout_record_selection(head, id);
    return true;
}
static int scanout_present_batch(uint32_t head, uint32_t id, uint32_t width,
    uint32_t height, const struct vgpu_scanout_damage *damage, bool transfer, bool select) {
    if (!gpu_present_batch_enabled)
        return 0;
    struct virtio_gpu_transfer_to_host_2d upload = {0};
    struct virtio_gpu_set_scanout scanout = {0};
    struct virtio_gpu_resource_flush flush = {0};
    const void *requests[GPU_BATCH_COMMANDS];
    uint32_t lengths[GPU_BATCH_COMMANDS];
    uint32_t count = 0;
    struct virtio_gpu_rect rect = {damage->x, damage->y, damage->width, damage->height};
    if (!rect.width || !rect.height)
        rect = (struct virtio_gpu_rect){0, 0, width, height};
    if (transfer) {
        init_hdr(&upload.hdr, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
        upload.r = rect;
        upload.offset = ((uint64_t)rect.y * width + rect.x) * 4;
        upload.resource_id = id;
        requests[count] = &upload;
        lengths[count++] = sizeof(upload);
    }
    if (select) {
        init_hdr(&scanout.hdr, VIRTIO_GPU_CMD_SET_SCANOUT);
        scanout.r = (struct virtio_gpu_rect){0, 0, width, height};
        scanout.scanout_id = head;
        scanout.resource_id = id;
        requests[count] = &scanout;
        lengths[count++] = sizeof(scanout);
    }
    init_hdr(&flush.hdr, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    flush.r = rect;
    flush.resource_id = id;
    requests[count] = &flush;
    lengths[count++] = sizeof(flush);
    if (!gpu_command_batch(requests, lengths, count)) {
        if (select)
            virtio_gpu_gpu.head_resource[head] = UINT32_MAX;
        return -1;
    }
    if (select)
        scanout_record_selection(head, id);
    return 1;
}
const struct vgpu_scanout_ops scanout_ops = {
    .ready = gpu_control_ready, .resource_id = scanout_resource_id,
    .create = create_2d, .attach = attach_scanout_backing, .destroy = scanout_destroy,
    .transfer = transfer_2d, .select = scanout_select, .flush = flush_resource,
    .transfer_rect = transfer_2d_rect, .flush_rect = flush_rect,
    .present_batch = scanout_present_batch,
};
void draw_pattern(uint32_t frame) {
    uint32_t *p = (uint32_t *)virtio_gpu_gpu.scanout_dma->virt;
    uint32_t w = virtio_gpu_gpu.scanout_width, h = virtio_gpu_gpu.scanout_height;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint32_t r = (x + frame * 7) & 255U, g = (y + frame * 3) & 255U,
                     b = ((x ^ y) + frame * 11) & 255U;
            if (y < 64) {
                uint32_t band = (x / (w / 8)) & 7U;
                r = (band & 1) ? 255 : 32;
                g = (band & 2) ? 255 : 32;
                b = (band & 4) ? 255 : 32;
            }
            if (x == 0 || y == 0 || x == w - 1 || y == h - 1)
                r = g = b = 255;
            p[(uint64_t)y * w + x] = (r << 16) | (g << 8) | b;
        }
}
bool virtio_gpu_phase3_init_scanout(void) {
    if (!virtio_gpu_gpu.initialized || virtio_gpu_gpu.owns_scanout)
        return false;
    struct virtio_gpu_display_one *m = &virtio_gpu_gpu.display_info.pmodes[0];
    if (!m->enabled || !m->r.width || !m->r.height || m->r.width > 8192 || m->r.height > 8192)
        return false;
    uint64_t bytes = (uint64_t)m->r.width * m->r.height * 4ULL;
    if (bytes > 0xFFFFFFFFULL)
        return false;
    virtio_gpu_gpu.scanout_dma = dma_alloc((size_t)bytes, DMA_FLAG_32BIT);
    if (!virtio_gpu_gpu.scanout_dma) {
        kprintf("%s", ("[VIRTIO-GPU] Phase 3 framebuffer allocation failed\n"));
        return false;
    }
    virtio_gpu_gpu.scanout_width = m->r.width;
    virtio_gpu_gpu.scanout_height = m->r.height;
    uint32_t id = __atomic_add_fetch(&virtio_gpu_gpu.next_resource_id, 1, __ATOMIC_RELAXED);
    if (!create_2d(id, virtio_gpu_gpu.scanout_width, virtio_gpu_gpu.scanout_height) ||
        !attach_backing(id, virtio_gpu_gpu.scanout_dma->phys, (uint32_t)bytes)) {
        if (virtio_gpu_gpu.resources_live)
            unref_resource(id);
        kprintf("%s", ("[VIRTIO-GPU] Phase 3 resource setup failed\n"));
        return false;
    }
    draw_pattern(0);
    if (!transfer_2d(id, virtio_gpu_gpu.scanout_width, virtio_gpu_gpu.scanout_height) ||
        !set_scanout(0, id, virtio_gpu_gpu.scanout_width, virtio_gpu_gpu.scanout_height) ||
        !flush_resource(id, virtio_gpu_gpu.scanout_width, virtio_gpu_gpu.scanout_height)) {
        kprintf("%s", ("[VIRTIO-GPU] Phase 3 native scanout commit failed\n"));
        return false;
    }
    virtio_gpu_gpu.scanout_resource_id = id;
    virtio_gpu_gpu.queued_scanout_resource_id = id;
    virtio_gpu_gpu.head_resource[0] = id;
    virtio_gpu_gpu.queued_head_resource[0] = id;
    virtio_gpu_gpu.owns_scanout = true;
    fbcon_scanout_id = id;
    kprintf("%s", ("[VIRTIO-GPU] Native scanout active: resource="));
    kprintf("%llu", (unsigned long long)(id));
    kprintf("%s", (" size="));
    kprintf("%llu", (unsigned long long)(virtio_gpu_gpu.scanout_width));
    kprintf("%c", (120));
    kprintf("%llu", (unsigned long long)(virtio_gpu_gpu.scanout_height));
    kprintf("%s", ("\n"));
    return true;
}

static bool disable_scanout(uint32_t head) {
    struct virtio_gpu_set_scanout r;
    memset(&r, 0, sizeof(r));
    init_hdr(&r.hdr, VIRTIO_GPU_CMD_SET_SCANOUT);
    r.scanout_id = head;
    r.resource_id = 0;
    bool ok = nodata(&r, sizeof(r));
    if (ok) virgl_scanout_replaced(head, 0);
    return ok;
}
