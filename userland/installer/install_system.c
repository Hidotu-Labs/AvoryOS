#include "install_internal.h"

int install_system(const installer_cfg_t *cfg, const disk_t *disk,
                   install_progress_fn cb, void *ctx,
                   char *err_buf, size_t err_sz) {
    /* Truncate log file */
    FILE *lf = fopen(LOG_PATH, "w");
    if (lf) {
        fprintf(lf, "AvoryOS Installer v%s\nTarget: %s\n", INSTALLER_VERSION, disk->dev_path);
        fclose(lf);
    }

    if (cfg->dry_run) {
        const char *stages[] = {
            "Dry-run: would partition GPT + ESP + ext4",
            "Dry-run: would format FAT32 + ext4",
            "Dry-run: would copy selected packages",
            "Dry-run: would install Limine & kernel",
            "Dry-run: would configure fstab, keymap, users",
        };
        for (int i = 0; i < 5; i++) {
            if (cb) cb(20 * (i + 1), stages[i], stages[i], ctx);
            usleep(350000);
        }
        return 0;
    }

    if (cb) cb(5, "Resolving packages...", NULL, ctx);
    pkgsel_t *sel = pkgsel_load(cfg, err_buf, err_sz);
    if (!sel) return -1;

    /* ESP, filesystem metadata, firmware and unpackaged files need room on
     * top of the packages themselves. */
    uint64_t need = pkgsel_installed_bytes(sel) + pkgsel_installed_bytes(sel) / 4 + (1ULL << 30);

    part_entry_t parts[MAX_PARTITIONS];
    int part_count = cfg->part_count;
    bool wipe_disk = cfg->wipe_disk;
    if (part_count > 0 && part_count <= MAX_PARTITIONS) {
        memcpy(parts, cfg->parts, (size_t)part_count * sizeof(part_entry_t));
    } else {
        wipe_disk = true;
        disks_init_preset(SCHEME_SINGLE_ROOT, disk->size_bytes, parts, &part_count);
    }

    if (!disks_validate_parts(parts, part_count, disk->size_bytes, need, wipe_disk, err_buf, err_sz)) {
        pkgsel_free(sel);
        return -1;
    }

    int part_rc = wipe_disk
        ? disks_partition_and_format(disk, parts, part_count, cb, ctx)
        : disks_apply_existing(disk, parts, part_count, cb, ctx);
    if (part_rc != 0) {
        snprintf(err_buf, err_sz, "Partitioning or formatting %s failed. See %s", disk->dev_path, LOG_PATH);
        pkgsel_free(sel);
        return -1;
    }

    char esp_dev[80] = {0};
    char root_dev[80] = {0};
    for (int i = 0; i < part_count; i++) {
        if (parts[i].is_free || parts[i].role == PART_NONE) continue;
        if (parts[i].role == PART_ESP) {
            snprintf(esp_dev, sizeof(esp_dev), "%s", parts[i].dev_path);
        } else if (parts[i].role == PART_ROOT || strcmp(parts[i].mountpoint, "/") == 0) {
            snprintf(root_dev, sizeof(root_dev), "%s", parts[i].dev_path);
        }
    }

    /* Validate newly formatted filesystems before writing the installation.
     * Leave preserved partitions to the normal boot-time filesystem check. */
    for (int i = 0; i < part_count; i++) {
        const part_entry_t *p = &parts[i];
        if (p->is_free || p->role == PART_NONE || p->fs != FS_EXT4 ||
            (!wipe_disk && !p->format))
            continue;
        const char *check[] = {"e2fsck", "-p", p->dev_path, NULL};
        int status = run_cmd_logged(check, NULL, cb, 41, "Checking new filesystem...", ctx);
        if (status > 128)
            status = run_cmd_logged(check, NULL, cb, 41, "Re-checking new filesystem...", ctx);
        if (status > 128) {
            /* mke2fs just succeeded on this partition; a checker that dies
             * from a signal says nothing about the filesystem itself. */
            char warn[160];
            snprintf(warn, sizeof(warn),
                     "warning: e2fsck crashed (signal %d) on freshly formatted %s; continuing",
                     status - 128, p->dev_path);
            install_log(warn);
            if (cb) cb(41, "Checking new filesystem...", warn, ctx);
            continue;
        }
        if (status != 0 && status != 1) {
            snprintf(err_buf, err_sz, "Filesystem check failed on %s. See %s",
                     p->dev_path, LOG_PATH);
            pkgsel_free(sel);
            return -1;
        }
    }

    /* Mount root */
    if (cb) cb(42, "Mounting target root filesystem...", root_dev, ctx);
    if (ensure_dir(TARGET_MOUNT, 0755) != 0 ||
        mount(root_dev, TARGET_MOUNT, "ext4", 0, NULL) != 0) {
        snprintf(err_buf, err_sz, "Failed to mount %s on %s: %s",
                 root_dev, TARGET_MOUNT, strerror(errno));
        pkgsel_free(sel);
        return -1;
    }

    /* Mount additional ext4 partitions shallowest-first before copying files */
    int extra_idx[MAX_PARTITIONS];
    int n_extra = 0;
    for (int i = 0; i < part_count; i++) {
        if (parts[i].is_free || parts[i].role == PART_NONE) continue;
        if (parts[i].fs == FS_EXT4 && parts[i].role != PART_ROOT && strcmp(parts[i].mountpoint, "/") != 0) {
            extra_idx[n_extra++] = i;
        }
    }
    for (int i = 0; i < n_extra - 1; i++) {
        for (int j = i + 1; j < n_extra; j++) {
            if (strlen(parts[extra_idx[j]].mountpoint) < strlen(parts[extra_idx[i]].mountpoint)) {
                int tmp = extra_idx[i];
                extra_idx[i] = extra_idx[j];
                extra_idx[j] = tmp;
            }
        }
    }
    for (int k = 0; k < n_extra; k++) {
        part_entry_t *p = &parts[extra_idx[k]];
        char mpath[192];
        snprintf(mpath, sizeof(mpath), TARGET_MOUNT "%s", p->mountpoint);
        if (cb) cb(44, "Mounting additional partition...", p->mountpoint, ctx);
        if (ensure_dir(mpath, 0755) != 0 ||
            mount(p->dev_path, mpath, "ext4", 0, NULL) != 0) {
            snprintf(err_buf, err_sz, "Failed to mount %s on %s: %s",
                     p->dev_path, mpath, strerror(errno));
            install_unmount_target();
            pkgsel_free(sel);
            return -1;
        }
    }

    /* Copy the selected packages and AvoryOS's own files */
    /* The copy runs in a child that exits without freeing its multi-MiB
     * tables: a crash there (seen as heap corruption at teardown on AvoryOS)
     * then fails the install with a message instead of killing the TUI, and
     * a finished copy no longer depends on free() succeeding. The selection
     * itself is left for exit to reclaim for the same reason. */
    pid_t copier = fork();
    if (copier == 0) {
        _exit(pkgsel_copy(sel, cb, ctx, 46, 78, err_buf, err_sz) == 0 ? 0 : 1);
    }
    int copy_status = 0;
    bool copy_ok = copier > 0;
    if (copy_ok) {
        while (waitpid(copier, &copy_status, 0) < 0 && errno == EINTR) {}
        copy_ok = WIFEXITED(copy_status) && WEXITSTATUS(copy_status) == 0;
    }
    tui_invalidate(); /* the child drew into its own copy of the screen state */
    if (!copy_ok) {
        if (copier < 0)
            snprintf(err_buf, err_sz, "Could not start the copy process: %s", strerror(errno));
        else if (WIFSIGNALED(copy_status))
            snprintf(err_buf, err_sz, "Copy process crashed (signal %d). See %s", WTERMSIG(copy_status), LOG_PATH);
        else
            snprintf(err_buf, err_sz, "Copying system files failed. See %s", LOG_PATH);
        install_log(err_buf);
        install_unmount_target();
        return -1;
    }

    /* Create virtual & runtime mount points */
    ensure_dir(TARGET_MOUNT "/home", 0755);
    ensure_dir(TARGET_MOUNT "/proc", 0755);
    ensure_dir(TARGET_MOUNT "/sys", 0755);
    ensure_dir(TARGET_MOUNT "/dev", 0755);
    ensure_dir(TARGET_MOUNT "/run", 0755);
    ensure_dir(TARGET_MOUNT "/tmp", 0755);
    ensure_dir(TARGET_MOUNT "/mnt", 0755);
    chmod(TARGET_MOUNT "/tmp", 01777);
    chmod(TARGET_MOUNT "/run", 01777);
    ensure_dir(TARGET_MOUNT "/var/cache/axon/pkg", 0755);
    ensure_dir(TARGET_MOUNT "/var/cache/pacman/pkg", 0755);
    ensure_dir(TARGET_MOUNT "/var/lib/axon/sync", 0755);
    ensure_dir(TARGET_MOUNT "/var/log", 0755);
    ensure_dir(TARGET_MOUNT "/var/tmp", 0755);
    chmod(TARGET_MOUNT "/var/tmp", 01777);

    if (install_bootloader(cfg, disk, parts, part_count, wipe_disk, esp_dev,
                           root_dev, cb, ctx, err_buf, err_sz) != 0)
        return -1;
    return configure_target(cfg, parts, part_count, extra_idx, n_extra,
                            esp_dev, root_dev, cb, ctx, err_buf, err_sz);
}
