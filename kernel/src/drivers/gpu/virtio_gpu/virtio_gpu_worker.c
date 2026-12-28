#include "virtio_gpu_internal.h"

static void gpu_drain_cursor_completions(void);
static uint16_t gpu_pm_saved_pci_command;
static bool detach_backing(uint32_t id) {
    struct virtio_gpu_resource_detach_backing r;
    memset(&r, 0, sizeof(r));
    init_hdr(&r.hdr, VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING);
    r.resource_id = id;
    return nodata(&r, sizeof(r));
}
bool virtio_gpu_phase3_stress_test(uint32_t cycles, uint32_t frames) {
    if (!virtio_gpu_gpu.owns_scanout || !cycles || !frames)
        return false;
    kprintf("%s", ("[VIRTIO-GPU] Phase 3 stress: resource cycles="));
    kprintf("%llu", (unsigned long long)(cycles));
    kprintf("%s", (" frames="));
    kprintf("%llu", (unsigned long long)(frames));
    kprintf("%s", ("\n"));
    for (uint32_t i = 0; i < cycles; i++) {
        uint32_t id = __atomic_add_fetch(&virtio_gpu_gpu.next_resource_id, 1, __ATOMIC_RELAXED);
        if (!create_2d(id, 64, 64) || !attach_backing(id, virtio_gpu_gpu.scanout_dma->phys, 64U * 64U * 4U) ||
            !transfer_2d(id, 64, 64) || !detach_backing(id) || !unref_resource(id)) {
            kprintf("%s", ("[VIRTIO-GPU] FAIL: resource lifecycle at "));
            kprintf("%llu", (unsigned long long)(i));
            kprintf("%s", ("\n"));
            return false;
        }
    }
    for (uint32_t i = 1; i <= frames; i++) {
        draw_pattern(i);
        if (!transfer_2d(virtio_gpu_gpu.scanout_resource_id, virtio_gpu_gpu.scanout_width, virtio_gpu_gpu.scanout_height) ||
            !set_scanout(0, virtio_gpu_gpu.scanout_resource_id, virtio_gpu_gpu.scanout_width, virtio_gpu_gpu.scanout_height) ||
            !flush_resource(virtio_gpu_gpu.scanout_resource_id, virtio_gpu_gpu.scanout_width, virtio_gpu_gpu.scanout_height)) {
            kprintf("%s", ("[VIRTIO-GPU] FAIL: frame stress at "));
            kprintf("%llu", (unsigned long long)(i));
            kprintf("%s", ("\n"));
            return false;
        }
    }
    struct virtq_stats qs;
    virtq_get_stats(&virtio_gpu_gpu.controlq, &qs);
    if (virtio_gpu_gpu.resources_live != 1 || !virtq_is_idle(&virtio_gpu_gpu.controlq) ||
        virtio_gpu_gpu.stats.commands_submitted != virtio_gpu_gpu.stats.commands_completed ||
        virtio_gpu_gpu.stats.commands_timed_out || virtio_gpu_gpu.stats.invalid_responses ||
        qs.submitted != qs.completed) {
        kprintf("%s", ("[VIRTIO-GPU] FAIL: Phase 3 final state mismatch\n"));
        return false;
    }
    kprintf("%s", (
        "[VIRTIO-GPU] PASS: native scanout, 10000 resource lifecycles, fenced frame transfers\n"));
    return true;
}
#define GPU_CURSOR_SLOTS       16U
struct gpu_cursor_slot {
    bool in_use;
};
static struct gpu_cursor_slot cursor_slots[GPU_CURSOR_SLOTS];
dma_buffer_t *cursor_command_dma;
static uint32_t cursor_in_flight, cursor_active_head;
uint64_t cursor_phase7_started_ms;
static bool cursor_pending_move, cursor_visible, cursor_phase7_reported;
static int32_t cursor_pending_x, cursor_pending_y;
static uint32_t cursor_pending_resource, cursor_pending_head;
static int32_t cursor_pending_hot_x, cursor_pending_hot_y;
static struct drm_gem_object *cursor_last_gem;
static uint32_t cursor_last_width, cursor_last_height, cursor_last_pitch;
static uint32_t cursor_last_head, cursor_shape_reports;
static int32_t cursor_last_hot_x, cursor_last_hot_y;

static uint32_t cursor_coord(int32_t value, uint32_t limit) {
    if (value < 0)
        return 0;
    uint32_t v = (uint32_t)value;
    return v > limit ? limit : v;
}

static bool cursor_submit_locked(
    uint32_t head, uint32_t type, uint32_t resource_id,
    int32_t x, int32_t y, int32_t hot_x, int32_t hot_y) {
    if (__atomic_load_n(&gpu_pm_quiescing, __ATOMIC_ACQUIRE))
        return false;
    uint32_t slot = GPU_CURSOR_SLOTS;
    for (uint32_t i = 0; i < GPU_CURSOR_SLOTS; i++)
        if (!cursor_slots[i].in_use) {
            slot = i;
            break;
        }
    if (slot == GPU_CURSOR_SLOTS)
        return false;
    struct virtio_gpu_update_cursor *cmd =
        (void *)((uint8_t *)cursor_command_dma->virt + slot * 64U);
    memset(cmd, 0, 64);
    init_hdr(&cmd->hdr, type);
    cmd->pos.scanout_id = head;
    uint32_t cw = virtio_gpu_gpu.display_info.pmodes[head].r.width,
             ch = virtio_gpu_gpu.display_info.pmodes[head].r.height;
    cmd->pos.x = cursor_coord(x, cw + 63U);
    cmd->pos.y = cursor_coord(y, ch + 63U);
    cmd->resource_id = resource_id;
    cmd->hot_x = cursor_coord(hot_x, 63);
    cmd->hot_y = cursor_coord(hot_y, 63);
    struct virtq_iov out = {cursor_command_dma->phys + slot * 64U, sizeof(*cmd)};
    cursor_slots[slot].in_use = true;
    if (virtq_submit(&virtio_gpu_gpu.cursorq, &out, 1, NULL, 0, &cursor_slots[slot]) < 0) {
        cursor_slots[slot].in_use = false;
        return false;
    }
    cursor_in_flight++;
    if (cursor_in_flight > virtio_gpu_gpu.stats.cursor_max_in_flight)
        virtio_gpu_gpu.stats.cursor_max_in_flight = cursor_in_flight;
    virtio_gpu_gpu.stats.cursor_commands++;
    if (type == VIRTIO_GPU_CMD_MOVE_CURSOR)
        virtio_gpu_gpu.stats.cursor_moves++;
    else if (resource_id)
        virtio_gpu_gpu.stats.cursor_updates++;
    else
        virtio_gpu_gpu.stats.cursor_hides++;
    return true;
}

static bool cursor_submit(
    uint32_t type, uint32_t resource_id, int32_t x, int32_t y, int32_t hot_x, int32_t hot_y) {
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_CURSOR, &gpu_cursor_lock);
    bool ok = cursor_submit_locked(cursor_active_head, type, resource_id,
                                   x, y, hot_x, hot_y);
    /* A newer queued command supersedes a move retained when the queue was
     * full. Replaying it after a hide/show or a newer move would restore stale
     * coordinates (and can hide the newly shown cursor). */
    if (ok)
        cursor_pending_move = false;
    if (!ok && type == VIRTIO_GPU_CMD_MOVE_CURSOR) {
        cursor_pending_move = true;
        cursor_pending_x = x;
        cursor_pending_y = y;
        cursor_pending_resource = resource_id;
        cursor_pending_head = cursor_active_head;
        cursor_pending_hot_x = hot_x;
        cursor_pending_hot_y = hot_y;
        virtio_gpu_gpu.stats.cursor_coalesced++;
        ok = true;
    }
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_CURSOR, &gpu_cursor_lock);
    return ok;
}

static void gpu_drain_cursor_completions(void) {
    for (;;) {
        void *cookie = NULL;
        uint32_t used = 0;
        if (!virtq_poll_complete(&virtio_gpu_gpu.cursorq, &cookie, &used))
            break;
        (void)used;
        LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_CURSOR, &gpu_cursor_lock);
        struct gpu_cursor_slot *slot = (struct gpu_cursor_slot *)cookie;
        if ((uintptr_t)slot < (uintptr_t)cursor_slots ||
            (uintptr_t)slot >= (uintptr_t)(cursor_slots + GPU_CURSOR_SLOTS) || !slot->in_use)
            virtio_gpu_gpu.stats.cursor_failures++;
        else {
            slot->in_use = false;
            if (cursor_in_flight)
                cursor_in_flight--;
            virtio_gpu_gpu.stats.cursor_completions++;
        }
        if (cursor_pending_move) {
            int32_t x = cursor_pending_x, y = cursor_pending_y;
            cursor_pending_move = false;
            /* Keep the exact command state. cursor_visible is changed after
             * submission by the producer, so sampling it here races show/hide
             * and can turn a valid deferred move into resource_id=0 (hide). */
            if (!cursor_submit_locked(cursor_pending_head,
                                      VIRTIO_GPU_CMD_MOVE_CURSOR,
                                      cursor_pending_resource,
                                      x,
                                      y,
                                      cursor_pending_hot_x,
                                      cursor_pending_hot_y)) {
                cursor_pending_move = true;
                cursor_pending_x = x;
                cursor_pending_y = y;
            }
        }
        if (!cursor_phase7_reported &&
            lapic_timer_get_ms() - cursor_phase7_started_ms >= 3600000ULL &&
            virtio_gpu_gpu.stats.cursor_moves >= 10000000ULL && virtio_gpu_gpu.stats.cursor_updates >= 1000ULL &&
            virtio_gpu_gpu.stats.cursor_failures == 0 &&
            virtio_gpu_gpu.stats.cursor_commands == virtio_gpu_gpu.stats.cursor_completions + cursor_in_flight) {
            cursor_phase7_reported = true;
            kprintf("%s", ("[VIRTIO-GPU] PASS: Phase 7 10000000 cursor moves, shape/hotspot churn, "
                      "independent cursorq\n"));
        }
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_CURSOR, &gpu_cursor_lock);
    }
}

static bool cursor_submit_important(
    uint32_t type, uint32_t resource_id, int32_t x, int32_t y, int32_t hot_x, int32_t hot_y) {
    if (cursor_submit(type, resource_id, x, y, hot_x, hot_y))
        return true;
    gpu_drain_cursor_completions();
    if (cursor_submit(type, resource_id, x, y, hot_x, hot_y))
        return true;
    virtio_gpu_gpu.stats.cursor_failures++;
    return false;
}

int virtio_gpu_pm_suspend(struct device *dev) {
    if (!virtio_gpu_gpu.initialized || !virtio_gpu_gpu.transport.pci ||
        virtio_gpu_gpu.transport.pci->kernel_device != dev)
        return -1;
    if (gpu_pm_suspended)
        return 0;

    __atomic_store_n(&gpu_pm_quiescing, true, __ATOMIC_RELEASE);
    if (!gpu_gate_try_acquire(&gpu_command_owner)) {
        __atomic_store_n(&gpu_pm_quiescing, false, __ATOMIC_RELEASE);
        kprintf("%s", ("[VIRTIO-GPU] S3 refused: a control command is still owned\n"));
        return -16;
    }
    gpu_pm_command_gate_held = true;
    uint64_t deadline = lapic_timer_get_ms() + GPU_TIMEOUT_MS;
    for (;;) {
        gpu_drain_completions();
        gpu_drain_cursor_completions();
        LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        bool control_idle = !virtio_gpu_gpu.command_busy && !gpu_sync_command_pending &&
                            !gpu_batch_pending && !gpu_render_pending;
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_POLL, &gpu_poll_lock);
        if (control_idle && virtq_is_idle(&virtio_gpu_gpu.controlq) &&
            virtq_is_idle(&virtio_gpu_gpu.cursorq)) {
            gpu_pm_saved_pci_command = pci_config_read16(
                virtio_gpu_gpu.transport.pci->bus, virtio_gpu_gpu.transport.pci->slot,
                virtio_gpu_gpu.transport.pci->func, 0x04);
            gpu_pm_suspended = true;
            kprintf("%s", ("[VIRTIO-GPU] queues drained for S3\n"));
            return 0;
        }
        if (lapic_timer_get_ms() >= deadline) {
            gpu_pm_release_command_gate();
            __atomic_store_n(&gpu_pm_quiescing, false, __ATOMIC_RELEASE);
            kprintf("%s", ("[VIRTIO-GPU] S3 refused: command queues did not drain\n"));
            return -16;
        }
        hal_cpu_relax();
    }
}

int virtio_gpu_pm_resume(struct device *dev) {
    if (!virtio_gpu_gpu.initialized || !virtio_gpu_gpu.transport.pci ||
        virtio_gpu_gpu.transport.pci->kernel_device != dev)
        return -1;
    if (!gpu_pm_suspended)
        return 0;
    if (!pci_restore_bars(virtio_gpu_gpu.transport.pci)) {
        gpu_pm_release_command_gate();
        gpu_pm_suspended = false;
        __atomic_store_n(&gpu_pm_quiescing, false, __ATOMIC_RELEASE);
        return -5;
    }
    pci_config_write16(virtio_gpu_gpu.transport.pci->bus, virtio_gpu_gpu.transport.pci->slot,
                       virtio_gpu_gpu.transport.pci->func, 0x04,
                       gpu_pm_saved_pci_command | 0x0006U);
    if (!virtio_pci_init(&virtio_gpu_gpu.transport, virtio_gpu_gpu.transport.pci)) {
        gpu_pm_release_command_gate();
        gpu_pm_suspended = false;
        __atomic_store_n(&gpu_pm_quiescing, false, __ATOMIC_RELEASE);
        return -5;
    }
    virtio_gpu_gpu.config = (volatile struct virtio_gpu_config *)virtio_gpu_gpu.transport.device_cfg;
    if (!(virtio_pci_get_status(&virtio_gpu_gpu.transport) & VIRTIO_STATUS_DRIVER_OK)) {
        kprintf("%s", ("[VIRTIO-GPU] device lost DRIVER_OK across S3; rebuilding transport\n"));
        __atomic_store_n(&gpu_pm_quiescing, true, __ATOMIC_RELEASE);
        if (!virtio_gpu_restart_after_reset()) {
            gpu_pm_release_command_gate();
            virtio_gpu_gpu.initialized = false;
            gpu_pm_suspended = false;
            __atomic_store_n(&gpu_pm_quiescing, false, __ATOMIC_RELEASE);
            kprintf("%s", ("[VIRTIO-GPU] failed to restore device after S3\n"));
            return -5;
        }
        gpu_pm_suspended = false;
        __atomic_store_n(&gpu_pm_quiescing, false, __ATOMIC_RELEASE);
        kprintf("%s", ("[VIRTIO-GPU] transport and scanout restored after S3\n"));
    } else {
        if (!virtio_gpu_restore_msix_routes()) {
            kprintf("%s", ("[VIRTIO-GPU] S3 recovery: MSI-X route restore failed\n"));
        }
        gpu_pm_release_command_gate();
        __atomic_store_n(&gpu_pm_quiescing, false, __ATOMIC_RELEASE);
        gpu_pm_suspended = false;
    }

    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_CURSOR, &gpu_cursor_lock);
    if (cursor_pending_move) {
        cursor_pending_move = false;
        if (!cursor_submit_locked(cursor_pending_head, VIRTIO_GPU_CMD_MOVE_CURSOR,
                                  cursor_pending_resource, cursor_pending_x,
                                  cursor_pending_y, cursor_pending_hot_x,
                                  cursor_pending_hot_y))
            cursor_pending_move = true;
    }
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_CURSOR, &gpu_cursor_lock);
    kprintf("%s", ("[VIRTIO-GPU] resumed after S3\n"));
    return 0;
}

/* Reclaim retired generations after late acknowledgements even if the
 * producer stopped issuing commits. Never wait behind a fence-owning task
 * in the completion worker; control/cursor draining must keep progressing. */
static void gpu_collect_scanouts(void) {
    uint32_t available = 0;
    if (!__atomic_compare_exchange_n(&gpu_scanout_busy, &available, 1, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return;
    for (uint32_t i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++)
        vgpu_scanout_collect(&scanout_heads[i], &scanout_ops);
    gpu_scanout_release();
}

void gpu_handle_config_event(bool force_refresh) {
    uint32_t events = __atomic_load_n(&virtio_gpu_gpu.config->events_read, __ATOMIC_ACQUIRE);
    if (!force_refresh && !(events & VIRTIO_GPU_EVENT_DISPLAY)) {
        read_config();
        return;
    }
    if (events & VIRTIO_GPU_EVENT_DISPLAY)
        __atomic_store_n(&virtio_gpu_gpu.config->events_clear, events, __ATOMIC_RELEASE);
    virtio_gpu_gpu.stats.config_events++;
    bool old_enabled[VIRTIO_GPU_MAX_SCANOUTS];
    uint32_t old_w[VIRTIO_GPU_MAX_SCANOUTS], old_h[VIRTIO_GPU_MAX_SCANOUTS];
    for (uint32_t i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
        old_enabled[i] = virtio_gpu_gpu.scanouts[i].enabled;
        old_w[i] = virtio_gpu_gpu.display_info.pmodes[i].r.width;
        old_h[i] = virtio_gpu_gpu.display_info.pmodes[i].r.height;
    }
    read_config();
    if (!gpu_refresh_displays())
        return;
    if (!gpu_phase8_started)
        return;
    ascentdrm_ensure_outputs(&global_ascentdrm_dev, virtio_gpu_gpu.num_scanouts);
    for (uint32_t i = 0; i < virtio_gpu_gpu.num_scanouts && i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
        bool changed = old_enabled[i] != virtio_gpu_gpu.scanouts[i].enabled ||
                       old_w[i] != virtio_gpu_gpu.display_info.pmodes[i].r.width ||
                       old_h[i] != virtio_gpu_gpu.display_info.pmodes[i].r.height;
        ascentdrm_update_output_state(&global_ascentdrm_dev, i, virtio_gpu_gpu.scanouts[i].enabled);
        gpu_scanout_acquire();
        if (old_enabled[i] && !virtio_gpu_gpu.scanouts[i].enabled && virtio_gpu_gpu.head_resource[i]) {
            if (vgpu_scanout_detach(&scanout_heads[i], &scanout_ops, i)) {
                virtio_gpu_gpu.head_resource[i] = 0;
                virtio_gpu_gpu.queued_head_resource[i] = 0;
                if (i == 0) {
                    virtio_gpu_gpu.scanout_resource_id = 0;
                    virtio_gpu_gpu.queued_scanout_resource_id = 0;
                }
            }
        }
        gpu_scanout_release();
        char modes[512];
        bool enabled = false;
        virtio_gpu_scanout_summary(i, &enabled, modes, sizeof(modes));
        sysfs_gpu_update_connector(i, enabled, modes);
        if (changed) {
            char path[192], num[12];
            strcpy(path, sysfs_gpu_devpath);
            strcat(path, "/card0-HDMI-A-");
            char *p = num + sizeof(num);
            *--p = 0;
            uint32_t v = i + 1;
            if (!v)
                *--p = 48;
            while (v) {
                *--p = (char)(48 + v % 10);
                v /= 10;
            }
            strcat(path, p);
            netlink_broadcast_drm_hotplug(path, i + 1);
            virtio_gpu_gpu.stats.hotplug_events++;
        }
    }
    if (!gpu_phase8_reported && lapic_timer_get_ms() - gpu_phase8_started_ms >= 3600000ULL &&
        virtio_gpu_gpu.stats.config_events >= 10000ULL) {
        gpu_phase8_reported = true;
        bool pass = virtio_gpu_gpu.stats.present_failures == 0 && virtio_gpu_gpu.stats.commands_timed_out == 0 &&
                    virtio_gpu_gpu.stats.invalid_responses == 0;
        kprintf("%s", (pass ? "[VIRTIO-GPU] PASS: Phase 8 one-hour resize/hotplug stress, live "
                         "EDID/DRM/sysfs synchronization\n"
                       : "[VIRTIO-GPU] FAIL: Phase 8 runtime stress counters\n"));
    }
}

static void gpu_restore_cursor_after_resume(void) {
    if (!cursor_resource_id || !cursor_shape_dma)
        return;
    if (!create_2d_format(cursor_resource_id, 64, 64,
                          VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM) ||
        !attach_backing(cursor_resource_id, cursor_shape_dma->phys,
                        GPU_CURSOR_IMAGE_BYTES) ||
        !transfer_2d(cursor_resource_id, 64, 64)) {
        kprintf("%s", ("[VIRTIO-GPU] deferred cursor restore failed after S3\n"));
        return;
    }
    kprintf("%s", ("[VIRTIO-GPU] cursor resource restored after S3\n"));
}

static void virtio_gpu_worker(void) {
    struct thread *self = sched_get_current();
    wait_queue_entry_t entry = {.thread = self, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
    for (;;) {
        uint32_t pending = __atomic_exchange_n(&gpu_pending_work, 0, __ATOMIC_ACQ_REL);
        /* Poll periodically only when interrupts are unavailable.  In IRQ mode,
         * waking this worker every millisecond wastes a substantial share of a
         * QEMU vCPU and competes directly with Xorg and the renderer. */
        if (!pending && !gpu_irq_installed)
            virtio_gpu_gpu.stats.watchdog_polls++;
        if (pending & GPU_WORK_CONFIG)
            gpu_handle_config_event(false);
        if (pending & GPU_WORK_RESUME_REFRESH)
            gpu_handle_config_event(true);
        if (pending & GPU_WORK_RESUME_CURSOR)
            gpu_restore_cursor_after_resume();
        gpu_drain_completions();
        gpu_render_reclaim();
        gpu_collect_scanouts();
        gpu_drain_cursor_completions();
        /* A timer must not switch us out after BLOCKED is published but
         * before the wake entry and fallback deadline exist. Keep the ready
         * recheck and fast-path cleanup inside the same IRQ-masked window. */
        hal_irq_state_t irq_flags = hal_irq_save();
        self->wakeup_ticks = gpu_irq_installed ? 0 : lapic_timer_get_ticks() + 1;
        self->state = THREAD_BLOCKED;
        wait_queue_add(&gpu_worker_wait, &entry);
        if (virtio_gpu_gpu.controlq.last_used_idx == virtio_gpu_gpu.controlq.used->idx &&
            virtio_gpu_gpu.cursorq.last_used_idx == virtio_gpu_gpu.cursorq.used->idx &&
            !__atomic_load_n(&gpu_pending_work, __ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&gpu_render_reclaim_pending, __ATOMIC_ACQUIRE)) {
            hal_irq_restore(irq_flags);
            sched_yield();
            irq_flags = hal_irq_save();
        }
        self->wakeup_ticks = 0;
        wait_queue_remove(&gpu_worker_wait, &entry);
        self->state = THREAD_RUNNING;
        hal_irq_restore(irq_flags);
    }
}

/* ---- Frame-stall watcher (/proc/drmstalls) --------------------------------
 * A compositor streaming frames every ~17 ms that suddenly delivers none for
 * 50 ms+ is a visible hitch. Averages hide it, and a single snapshot rarely
 * lands inside one, so this thread notices the gap while it is happening and
 * samples, every 5 ms until frames resume, what the flip-submitting thread is
 * doing and whether the present worker is still busy with the last flip:
 *   user/kern  - the compositor is running (its own code / inside a syscall)
 *   ready      - runnable but not on a CPU (scheduler)
 *   blocked    - asleep; the syscall numbers say in what (271 ppoll = idle
 *                waiting for input/events, 202 futex, 16 ioctl, ...)
 *   worker     - the present worker was still presenting (host GPU/QEMU)
 * A gap that is all "blocked in 271" with the worker idle is just the user
 * pausing, not a stall. */
#define GPU_STALL_REPORTS 8
#define GPU_STALL_SYSCALLS 4
struct gpu_stall_report {
    uint64_t start_ms, dur_ms;
    uint32_t samples, user, kern, ready, blocked, other, worker_busy;
    uint32_t render_pending_max;
    uint32_t syscall_nr[GPU_STALL_SYSCALLS], syscall_count[GPU_STALL_SYSCALLS];
    uint64_t input_start;      /* evdev_input_events when the gap began */
    uint64_t irq_start, report_start;
    uint32_t xhci_irqs;        /* xHCI interrupts during the gap */
    uint32_t mouse_reports;    /* USB mouse reports completed during the gap */
    uint32_t inputs;           /* evdev events delivered during the gap */
    uint32_t render_busy;      /* samples with host GPU work outstanding */
    /* What the BSP -- the only CPU xHCI interrupts are routed to -- ran:
     * idle samples, then the two busiest thread names and their last
     * syscall (0xFFFF = not in a syscall: user code or a fault). */
    uint32_t cpu0_idle;
    char cpu0_comm[2][16];
    uint32_t cpu0_count[2];
    uint32_t cpu0_sys[2];
    uint32_t input_gap_max_ms; /* longest stretch without input inside it */
};
static struct gpu_stall_report gpu_stalls[GPU_STALL_REPORTS];
static uint32_t gpu_stall_next;
static struct sched_thread_snapshot gpu_stall_snap; /* watcher thread only */

static void gpu_stall_sample(struct gpu_stall_report *r, uint32_t tid) {
    r->samples++;
    {
        struct cpu_info *bsp = cpu_get_bsp();
        struct thread *t = bsp ? __atomic_load_n(&bsp->current_thread, __ATOMIC_ACQUIRE) : NULL;
        if (!t || t->is_idle) {
            r->cpu0_idle++;
        } else {
            char comm[16];
            memcpy(comm, t->comm, sizeof(comm));
            comm[15] = 0;
            uint32_t sys = __atomic_load_n(&t->in_syscall, __ATOMIC_RELAXED)
                               ? (uint32_t)t->last_syscall_num : 0xFFFFu;
            for (uint32_t k = 0; k < 2; k++) {
                if (r->cpu0_count[k] && !strncmp(r->cpu0_comm[k], comm, 16)) {
                    r->cpu0_count[k]++;
                    r->cpu0_sys[k] = sys;
                    break;
                }
                if (!r->cpu0_count[k]) {
                    memcpy(r->cpu0_comm[k], comm, 16);
                    r->cpu0_count[k] = 1;
                    r->cpu0_sys[k] = sys;
                    break;
                }
            }
        }
    }
    {
        uint64_t now = lapic_timer_get_ns();
        uint64_t last_in = __atomic_load_n(&evdev_last_input_ns, __ATOMIC_RELAXED);
        uint64_t since = last_in && now > last_in ? (now - last_in) / 1000000ULL : 0;
        uint64_t into = now / 1000000ULL > r->start_ms ? now / 1000000ULL - r->start_ms : 0;
        if (since > into)
            since = into; /* only count the part inside this gap */
        if (since > r->input_gap_max_ms)
            r->input_gap_max_ms = (uint32_t)since;
    }
    if (__atomic_load_n(&gpu_async_flip_state, __ATOMIC_RELAXED) != 0)
        r->worker_busy++;
    uint32_t pending = __atomic_load_n(&gpu_render_pending, __ATOMIC_RELAXED);
    if (pending > r->render_pending_max)
        r->render_pending_max = pending;
    if (pending)
        r->render_busy++;
    if (!tid || !sched_get_thread_snapshot(tid, &gpu_stall_snap)) {
        r->other++;
        return;
    }
    struct sched_thread_snapshot *s = &gpu_stall_snap;
    if (s->on_cpu) {
        if (s->in_syscall) r->kern++;
        else r->user++;
    } else if (s->state == THREAD_RUNNING || s->state == THREAD_READY) {
        r->ready++;
    } else if (s->state == THREAD_BLOCKED || s->state == THREAD_SLEEPING) {
        r->blocked++;
        uint32_t nr = s->in_syscall ? (uint32_t)s->last_syscall_num : 0xFFFFu;
        for (uint32_t i = 0; i < GPU_STALL_SYSCALLS; i++) {
            if (r->syscall_count[i] && r->syscall_nr[i] == nr) {
                r->syscall_count[i]++;
                return;
            }
            if (!r->syscall_count[i]) {
                r->syscall_nr[i] = nr;
                r->syscall_count[i] = 1;
                return;
            }
        }
    } else {
        r->other++;
    }
}

static void virtio_gpu_stall_watcher(void) {
    struct thread *self = sched_get_current();
    struct gpu_stall_report cur;
    bool in_stall = false;
    uint64_t stall_last = 0, reported_last = 0;
    for (;;) {
        self->wakeup_ticks = lapic_timer_get_ms() + 5;
        self->state = THREAD_SLEEPING;
        sched_yield();
        self->wakeup_ticks = 0;

        uint64_t now = lapic_timer_get_ns();
        uint64_t last = __atomic_load_n(&gpu_last_flip_event_ns, __ATOMIC_RELAXED);
        if (!in_stall) {
            uint64_t interval = __atomic_load_n(&gpu_last_flip_interval_ns, __ATOMIC_RELAXED);
            if (last && last != reported_last && interval && interval < 40000000ULL &&
                now - last > 50000000ULL) {
                memset(&cur, 0, sizeof(cur));
                cur.start_ms = last / 1000000ULL;
                cur.input_start = __atomic_load_n(&evdev_input_events, __ATOMIC_RELAXED);
                cur.irq_start = __atomic_load_n(&xhci_irq_total, __ATOMIC_RELAXED);
                cur.report_start = __atomic_load_n(&usb_mouse_reports_total, __ATOMIC_RELAXED);
                stall_last = last;
                reported_last = last;
                in_stall = true;
            } else {
                continue;
            }
        }
        if (last != stall_last || now - stall_last > 3000000000ULL) {
            /* Frames resumed (or the gap became a real pause): file it. */
            uint64_t end = last != stall_last ? last : now;
            cur.dur_ms = (end - stall_last) / 1000000ULL;
            cur.inputs = (uint32_t)(__atomic_load_n(&evdev_input_events, __ATOMIC_RELAXED) -
                                    cur.input_start);
            cur.xhci_irqs = (uint32_t)(__atomic_load_n(&xhci_irq_total, __ATOMIC_RELAXED) -
                                       cur.irq_start);
            cur.mouse_reports = (uint32_t)(__atomic_load_n(&usb_mouse_reports_total,
                                                           __ATOMIC_RELAXED) - cur.report_start);
            gpu_stalls[gpu_stall_next % GPU_STALL_REPORTS] = cur;
            __atomic_store_n(&gpu_stall_next, gpu_stall_next + 1, __ATOMIC_RELEASE);
            in_stall = false;
            continue;
        }
        gpu_stall_sample(&cur, __atomic_load_n(&gpu_flip_owner_tid, __ATOMIC_RELAXED));
    }
}

int virtio_gpu_stall_format(char *buf, int cap) {
    int len = snprintf(buf, (size_t)cap,
        "# each row: one gap of 50ms+ after frames were streaming, sampled every 5ms\n"
        "# user/kern=compositor running, ready=waiting for CPU, blocked=asleep (syscalls nr:samples),\n"
        "# worker=present worker still busy with the previous flip (host GPU/QEMU)\n"
        "# inputs=evdev events delivered during the gap, in_gap=longest ms with no input in it\n"
        "# gpubusy=samples with virgl work still outstanding on the host\n"
        "# irqs=xHCI interrupts in the gap, reports=USB mouse reports completed in it\n"
        "# cpu0 = what the boot CPU (where xHCI interrupts land) ran: name:samples(last syscall, -1=none)\n"
        "%10s %7s %5s %5s %5s %5s %7s %6s %6s %7s %7s %7s %6s %5s %7s  %s\n", "start_ms",
        "dur_ms", "samp", "user", "kern", "ready", "blocked", "other", "worker", "render",
        "gpubusy", "inputs", "in_gap", "irqs", "reports", "blocked_in");
    uint32_t next = __atomic_load_n(&gpu_stall_next, __ATOMIC_ACQUIRE);
    uint32_t count = next < GPU_STALL_REPORTS ? next : GPU_STALL_REPORTS;
    for (uint32_t i = 0; i < count && len > 0 && len < cap - 320; i++) {
        const struct gpu_stall_report *r = &gpu_stalls[(next - count + i) % GPU_STALL_REPORTS];
        len += snprintf(buf + len, (size_t)(cap - len),
            "%10llu %7llu %5u %5u %5u %5u %7u %6u %6u %7u %7u %7u %6u %5u %7u ",
            (unsigned long long)r->start_ms, (unsigned long long)r->dur_ms, r->samples,
            r->user, r->kern, r->ready, r->blocked, r->other, r->worker_busy,
            r->render_pending_max, r->render_busy, r->inputs, r->input_gap_max_ms,
            r->xhci_irqs, r->mouse_reports);
        for (uint32_t k = 0; k < GPU_STALL_SYSCALLS && r->syscall_count[k]; k++) {
            if (r->syscall_nr[k] == 0xFFFFu)
                len += snprintf(buf + len, (size_t)(cap - len), " fault/kernel:%u",
                                r->syscall_count[k]);
            else
                len += snprintf(buf + len, (size_t)(cap - len), " %u:%u",
                                r->syscall_nr[k], r->syscall_count[k]);
        }
        len += snprintf(buf + len, (size_t)(cap - len), "  | cpu0 idle:%u", r->cpu0_idle);
        for (uint32_t k = 0; k < 2 && r->cpu0_count[k]; k++)
            len += snprintf(buf + len, (size_t)(cap - len), " %s:%u(sys %d)",
                            r->cpu0_comm[k], r->cpu0_count[k],
                            r->cpu0_sys[k] == 0xFFFFu ? -1 : (int)r->cpu0_sys[k]);
        len += snprintf(buf + len, (size_t)(cap - len), "\n");
    }
    if (len >= cap)
        len = cap - 1;
    return len < 0 ? 0 : len;
}

bool virtio_gpu_phase6_start(void) {
    virtio_gpu_setup_irq();
    struct thread *worker = sched_create_kernel_thread(virtio_gpu_worker, NULL, true);
    if (!worker)
        return false;
    strcpy(worker->comm, "virtio-gpu");
    gpu_worker_started = true;
    wait_queue_init(&gpu_flip_wait);
    struct thread *presenter = sched_create_kernel_thread(virtio_gpu_flip_worker, NULL, true);
    if (!presenter)
        return false;
    strcpy(presenter->comm, "virtio-present");
    gpu_flip_worker_started = true;
    struct thread *watcher = sched_create_kernel_thread(virtio_gpu_stall_watcher, NULL, true);
    if (watcher)
        strcpy(watcher->comm, "gpu-stallwatch");
    if (gpu_irq_mode == GPU_IRQ_MSIX)
        kprintf("%s", ("[VIRTIO-GPU] Phase 6: MSI-X control/cursor/config, scanout-owned frame pairs\n"));
    else if (gpu_irq_mode == GPU_IRQ_INTX)
        kprintf("%s", ("[VIRTIO-GPU] Phase 6: INTx control/cursor/config, scanout-owned frame pairs\n"));
    else
        kprintf("%s", ("[VIRTIO-GPU] Phase 6: polling control/cursor/config, scanout-owned frame pairs\n"));
    return true;
}

void virtio_gpu_cursor_update(uint32_t crtc_id,
                                     struct drm_gem_object *gem,
                                     uint32_t width,
                                     uint32_t height,
                                     uint32_t pitch,
                                     int32_t x,
                                     int32_t y,
                                     int32_t hot_x,
                                     int32_t hot_y,
                                     uint32_t flags) {
    if (!cursor_resource_id)
        return;
    /* A compositor may render a cursor into a host texture too. Read it
     * back before acquiring the IRQ-saving shape lock -- but only when the
     * shape will actually be re-uploaded. The readback is a render-fence
     * wait plus a synchronous TRANSFER_FROM_HOST_3D round trip; doing it on
     * every MOVE stalled legacy-KMS compositors (Muffin/Cinnamon issue
     * cursor ioctls from their main thread) once per mouse event, and every
     * atomic commit re-syncs the cursor too. A move never reads pixels. */
    bool read_back = false;
    uint32_t head = ascentdrm_crtc_scanout_id(crtc_id);
    if (head >= VIRTIO_GPU_MAX_SCANOUTS)
        head = 0;
    bool shape;
retry:
    if (gem && !read_back && virtio_gpu_virgl_resource_id(gem)) {
        /* Unlocked hint; re-checked under the lock below. */
        bool want = (flags & DRM_MODE_CURSOR_BO) || gem != cursor_last_gem ||
                    head != cursor_last_head || width != cursor_last_width ||
                    height != cursor_last_height || pitch != cursor_last_pitch ||
                    hot_x != cursor_last_hot_x || hot_y != cursor_last_hot_y;
        if (want) {
            if (virtio_gpu_virgl_readback(gem)) {
                virtio_gpu_gpu.stats.cursor_failures++;
                return;
            }
            read_back = true;
        }
    }
    LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_SHAPE, &gpu_cursor_shape_lock);
    cursor_active_head = head;
    shape = (flags & DRM_MODE_CURSOR_BO) || gem != cursor_last_gem ||
            cursor_active_head != cursor_last_head ||
            width != cursor_last_width || height != cursor_last_height ||
            pitch != cursor_last_pitch || hot_x != cursor_last_hot_x ||
            hot_y != cursor_last_hot_y;
    if (shape && gem && !read_back && virtio_gpu_virgl_resource_id(gem)) {
        /* Another update changed the cached shape since the hint. */
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_SHAPE, &gpu_cursor_shape_lock);
        goto retry;
    }
    if (!gem) {
        if (cursor_visible || (flags & DRM_MODE_CURSOR_BO))
            cursor_submit_important(VIRTIO_GPU_CMD_UPDATE_CURSOR, 0, x, y, hot_x, hot_y);
        LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_CURSOR, &gpu_cursor_lock);
        cursor_visible = false;
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_CURSOR, &gpu_cursor_lock);
        cursor_last_gem = NULL;
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_SHAPE, &gpu_cursor_shape_lock);
        return;
    }
    if (!width || !height || width > 64 || height > 64 || !gem->virt_addr) {
        virtio_gpu_gpu.stats.cursor_failures++;
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_SHAPE, &gpu_cursor_shape_lock);
        return;
    }
    if (!pitch)
        pitch = width * 4U;
    if (pitch < width * 4U || (uint64_t)(height - 1) * pitch + width * 4U > gem->size) {
        virtio_gpu_gpu.stats.cursor_failures++;
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_SHAPE, &gpu_cursor_shape_lock);
        return;
    }
    bool ok = true;
    if (shape) {
        uint32_t visible_pixels = 0;
        memset(cursor_shape_dma->virt, 0, GPU_CURSOR_IMAGE_BYTES);
        for (uint32_t row = 0; row < height; row++) {
            memcpy((uint8_t *)cursor_shape_dma->virt + row * 64U * 4U,
                   (uint8_t *)gem->virt_addr + row * pitch,
                   width * 4U);
            uint32_t *pixels = (uint32_t *)((uint8_t *)gem->virt_addr + row * pitch);
            for (uint32_t col = 0; col < width; col++)
                if (pixels[col] >> 24) visible_pixels++;
        }
        if (cursor_shape_reports++ < 4) {
            kprintf("%s", ("[VIRTIO-GPU] cursor upload: head="));
            kprintf("%llu", (unsigned long long)(cursor_active_head));
            kprintf("%s", (" visible_pixels="));
            kprintf("%llu", (unsigned long long)(visible_pixels));
            kprintf("%s", (" resource="));
            kprintf("%llu", (unsigned long long)(cursor_resource_id));
            kprintf("%s", ("\n"));
        }
        if (!transfer_2d(cursor_resource_id, 64, 64)) {
            virtio_gpu_gpu.stats.cursor_failures++;
            ok = false;
        } else
            ok = cursor_submit_important(
                VIRTIO_GPU_CMD_UPDATE_CURSOR, cursor_resource_id, x, y, hot_x, hot_y);
    } else
        ok = cursor_submit(VIRTIO_GPU_CMD_MOVE_CURSOR, cursor_resource_id, x, y, hot_x, hot_y);
    if (ok) {
        LOCKDIAG_SPOT_LOCK(LOCKDIAG_SPOT_GPU_CURSOR, &gpu_cursor_lock);
        cursor_visible = true;
        LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_CURSOR, &gpu_cursor_lock);
        cursor_last_gem = gem;
        cursor_last_width = width;
        cursor_last_height = height;
        cursor_last_pitch = pitch;
        cursor_last_head = cursor_active_head;
        cursor_last_hot_x = hot_x;
        cursor_last_hot_y = hot_y;
    }
    LOCKDIAG_SPOT_UNLOCK(LOCKDIAG_SPOT_GPU_SHAPE, &gpu_cursor_shape_lock);
}
