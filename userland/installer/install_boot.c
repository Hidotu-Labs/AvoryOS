#include "install_internal.h"

static int append_avory_to_limine_conf(const char *conf_path, const char *kernel_lpath,
                                       const char *root_arg,
                                       bool has_systemd, bool has_sddm) {
    FILE *rf = fopen(conf_path, "r");
    if (!rf) return -1;
    bool already = false;
    char line[512];
    while (fgets(line, sizeof(line), rf)) {
        if (strstr(line, "/AvoryOS (Rcs)") != NULL ||
            strstr(line, "/AvoryOS (OpenRC)") != NULL) {
            already = true;
            break;
        }
    }
    fclose(rf);
    if (already) return 0;

    FILE *af = fopen(conf_path, "a");
    if (!af) return -1;
    fputs("\n# --- AvoryOS ---\n", af);
    write_avory_limine_entries(af, kernel_lpath, root_arg, has_systemd, has_sddm);
    fclose(af);
    return 0;
}

/* Install the kernel and Limine, on the ESP or for BIOS. */
int install_bootloader(const installer_cfg_t *cfg, const disk_t *disk,
                       const part_entry_t *parts, int part_count,
                       bool wipe_disk, const char *esp_dev,
                       const char *root_dev, install_progress_fn cb, void *ctx,
                       char *err_buf, size_t err_sz) {
    /* Bootloader & Kernel: everything is staged on the root's /boot first,
     * then the (unmounted) ESP is written from userspace with mtools so the
     * ESP staging stays independent of the kernel's mounted FAT instance. */
    if (cb) cb(80, "Installing kernel and Limine bootloader...", NULL, ctx);
    ensure_dir(TARGET_MOUNT "/boot/limine", 0755);
    ensure_dir(TARGET_MOUNT "/boot/efi", 0755);

    /* The live root normally has no /boot/kernel (it boots from the ISO or
     * USB stick), so fall back to the kernel's copy of its own boot file. */
    const char *kernel_src = access("/boot/kernel", F_OK) == 0 ? "/boot/kernel" : "/proc/boot_kernel";
    if (copy_file(kernel_src, TARGET_MOUNT "/boot/kernel", 0644) != 0) {
        snprintf(err_buf, err_sz, "Failed to copy the kernel (%s) to the target", kernel_src);
        install_unmount_target();
        return -1;
    }
    /* A copied kernel that is not an ELF image bricks the installed
     * system (Limine: "Unknown kernel executable format"), so verify
     * the magic here and fail the install loudly instead. */
    {
        int kfd = open(TARGET_MOUNT "/boot/kernel", O_RDONLY);
        unsigned char magic[4] = {0, 0, 0, 0};
        bool kernel_ok = kfd >= 0 && read(kfd, magic, sizeof(magic)) == 4 &&
                         magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' &&
                         magic[3] == 'F';
        if (kfd >= 0)
            close(kfd);
        if (!kernel_ok) {
            snprintf(err_buf, err_sz,
                     "Copied kernel (%s) is not a valid ELF image (magic %02x %02x %02x %02x); refusing to install an unbootable system",
                     kernel_src, magic[0], magic[1], magic[2], magic[3]);
            install_unmount_target();
            return -1;
        }
    }
    if (access("/usr/share/limine/BOOTX64.EFI", R_OK) != 0) {
        snprintf(err_buf, err_sz, "/usr/share/limine/BOOTX64.EFI is missing (is limine installed?)");
        install_unmount_target();
        return -1;
    }
    const bool is_uefi = (access("/sys/firmware/efi", F_OK) == 0);
    bool have_bios_stage = access("/usr/share/limine/limine-bios.sys", R_OK) == 0 &&
        copy_file("/usr/share/limine/limine-bios.sys", TARGET_MOUNT "/boot/limine/limine-bios.sys", 0644) == 0;
    if (!is_uefi && !have_bios_stage) {
        snprintf(err_buf, err_sz, "/usr/share/limine/limine-bios.sys is missing; cannot install BIOS bootloader");
        install_unmount_target();
        return -1;
    }
    bool have_wallpaper = access("/usr/share/limine/boo.png", R_OK) == 0 &&
        copy_file("/usr/share/limine/boo.png", TARGET_MOUNT "/boot/limine/boo.png", 0644) == 0;

    bool esp_preserved = false;
    if (!wipe_disk) {
        for (int i = 0; i < part_count; i++) {
            if (!parts[i].is_free && parts[i].role == PART_ESP &&
                parts[i].existing && !parts[i].format) {
                esp_preserved = true;
                break;
            }
        }
    }

    static const char *const limine_paths[] = {
        "::/limine.conf",
        "::/limine/limine.conf",
        "::/boot/limine.conf",
        "::/boot/limine/limine.conf",
        "::/EFI/limine/limine.conf",
        "::/EFI/BOOT/limine.conf",
    };
    const size_t n_limine_paths = sizeof(limine_paths) / sizeof(limine_paths[0]);
    bool has_existing_bootx64 = false;
    bool limine_exists[sizeof(limine_paths) / sizeof(limine_paths[0])] = {0};
    bool found_existing_limine = false;
    if (esp_preserved) {
        char probe_out[512];
        const char *bootx64_argv[] = {"env", "MTOOLS_SKIP_CHECK=1", "mdir", "-b", "-i",
                                      esp_dev, "::/EFI/BOOT/BOOTX64.EFI", NULL};
        if (run_cmd_capture(bootx64_argv, probe_out, sizeof(probe_out)) == 0 && probe_out[0]) {
            has_existing_bootx64 = true;
        }
        for (size_t i = 0; i < n_limine_paths; i++) {
            const char *lprobe_argv[] = {"env", "MTOOLS_SKIP_CHECK=1", "mdir", "-b", "-i",
                                         esp_dev, limine_paths[i], NULL};
            if (run_cmd_capture(lprobe_argv, probe_out, sizeof(probe_out)) == 0 && probe_out[0]) {
                limine_exists[i] = true;
                found_existing_limine = true;
            }
        }
    }

    const bool preserve_existing_limine = (esp_preserved && found_existing_limine);
    const char *kernel_lpath = preserve_existing_limine ? "boot():/boot/avoryos/kernel" : "boot():/boot/kernel";
    const char *kernel_mpath = preserve_existing_limine ? "::/boot/avoryos/kernel" : "::/boot/kernel";

    char root_partuuid[64] = {0};
    char root_arg[96];
    const char *pu_argv[] = {"blkid", "-s", "PARTUUID", "-o", "value", root_dev, NULL};
    if (run_cmd_capture(pu_argv, root_partuuid, sizeof(root_partuuid)) == 0) {
        size_t len = strlen(root_partuuid);
        while (len > 0 && (root_partuuid[len - 1] == '\n' ||
                           root_partuuid[len - 1] == '\r' ||
                           root_partuuid[len - 1] == ' ')) {
            root_partuuid[--len] = '\0';
        }
    }
    if (root_partuuid[0]) {
        snprintf(root_arg, sizeof(root_arg), "root=PARTUUID=%s", root_partuuid);
    } else {
        snprintf(root_arg, sizeof(root_arg), "root=%s", root_dev);
    }

    FILE *lconf = fopen(TARGET_MOUNT "/boot/limine/limine.conf", "w");
    if (!lconf) {
        snprintf(err_buf, err_sz, "Failed to write limine.conf");
        install_unmount_target();
        return -1;
    }
    fprintf(lconf,
            "timeout: 5\n"
            "interface_resolution: 1280x800\n"
            "backdrop: 1a2b3c\n"
            "term_background: 802a3b4c\n"
            "term_foreground: ffffff\n");
    /* boot() is the partition Limine was loaded from: the ESP. */
    if (have_wallpaper) {
        fprintf(lconf,
                "wallpaper: boot():/boot/limine/boo.png\n"
                "term_wallpaper: boot():/boot/limine/boo.png\n");
    }
    const bool has_sddm = (cfg->desktop != DE_CONSOLE) &&
                          (access(TARGET_MOUNT "/usr/bin/sddm", X_OK) == 0);
    /* systemd is the default entry whenever it is installed, AvoryOS Minimal
     * included (its rootfs ships avory-minimal-init.service and an SDDM
     * display-manager link).  The BusyBox "Rcs" entry stays as a fallback. */
    const bool has_systemd = (access(TARGET_MOUNT "/usr/lib/systemd/systemd", X_OK) == 0);

    write_avory_limine_entries(lconf, kernel_lpath, root_arg, has_systemd, has_sddm);

    /* Detect other OS UEFI bootloaders on any existing ESP/FAT partition on the disk */
    if (!wipe_disk && !preserve_existing_limine) {
        static const struct { const char *label; const char *mpath; const char *lpath; } other_os[] = {
            {"Windows Boot Manager", "::/EFI/Microsoft/Boot/bootmgfw.efi", "/EFI/Microsoft/Boot/bootmgfw.efi"},
            {"Ubuntu",               "::/EFI/ubuntu/grubx64.efi",         "/EFI/ubuntu/grubx64.efi"},
            {"Debian",               "::/EFI/debian/grubx64.efi",         "/EFI/debian/grubx64.efi"},
            {"Fedora",               "::/EFI/fedora/grubx64.efi",         "/EFI/fedora/grubx64.efi"},
            {"Arch Linux",           "::/EFI/arch/grubx64.efi",           "/EFI/arch/grubx64.efi"},
            {"Linux (systemd-boot)", "::/EFI/systemd/systemd-bootx64.efi","/EFI/systemd/systemd-bootx64.efi"},
        };
        const size_t n_os = sizeof(other_os) / sizeof(other_os[0]);
        bool found[sizeof(other_os) / sizeof(other_os[0])] = {0};

        /* Build list of FAT partitions to probe: AvoryOS's ESP first (boot()),
         * then any other untouched FAT/ESP partitions on the disk (boot(N)). */
        struct { char dev[80]; char uri[24]; } cands[MAX_PARTITIONS + 1];
        int n_cands = 0;
        snprintf(cands[n_cands].dev, sizeof(cands[n_cands].dev), "%s", esp_dev);
        snprintf(cands[n_cands].uri, sizeof(cands[n_cands].uri), "boot()");
        n_cands++;

        for (int j = 0; j < part_count && n_cands < MAX_PARTITIONS + 1; j++) {
            if (!parts[j].existing || parts[j].is_free || parts[j].format) continue;
            if (!parts[j].dev_path[0] || parts[j].part_num <= 0) continue;
            if (strcmp(parts[j].dev_path, esp_dev) == 0) continue;
            if (strncmp(parts[j].cur_fs, "fat", 3) != 0 &&
                strcmp(parts[j].cur_fs, "vfat") != 0) continue;

            snprintf(cands[n_cands].dev, sizeof(cands[n_cands].dev), "%s", parts[j].dev_path);
            snprintf(cands[n_cands].uri, sizeof(cands[n_cands].uri), "boot(%d)", parts[j].part_num);
            n_cands++;
        }

        char mdir_out[512];
        for (int c = 0; c < n_cands; c++) {
            for (size_t i = 0; i < n_os; i++) {
                if (found[i]) continue;
                const char *mdir_argv[] = {"env", "MTOOLS_SKIP_CHECK=1", "mdir", "-b", "-i",
                                           cands[c].dev, other_os[i].mpath, NULL};
                if (run_cmd_capture(mdir_argv, mdir_out, sizeof(mdir_out)) == 0 && mdir_out[0]) {
                    found[i] = true;
                    fprintf(lconf,
                            "\n/%s\n"
                            "    protocol: efi\n"
                            "    path: %s:%s\n",
                            other_os[i].label, cands[c].uri, other_os[i].lpath);
                }
            }
        }
    }
    fclose(lconf);

    /* Limine's UEFI loader reads limine.conf next to itself first; the BIOS
     * stage searches /boot/limine and the volume root. Install to both
     * EFI/avoryos and EFI/BOOT so firmware with or without NVRAM entries boots.
     * When preserving an existing Limine install (e.g. CachyOS), leave its
     * BOOTX64.EFI intact and append AvoryOS entries to its limine.conf. */
    struct { const char *src; const char *dst; bool want; } esp_files[] = {
        {"/usr/share/limine/BOOTX64.EFI", "::/EFI/BOOT/BOOTX64.EFI", !(preserve_existing_limine && has_existing_bootx64)},
        {"/usr/share/limine/BOOTX64.EFI", "::/EFI/avoryos/BOOTX64.EFI", true},
        {TARGET_MOUNT "/boot/kernel", kernel_mpath, true},
        {TARGET_MOUNT "/boot/limine/limine.conf", "::/EFI/BOOT/limine.conf", !preserve_existing_limine},
        {TARGET_MOUNT "/boot/limine/limine.conf", "::/EFI/avoryos/limine.conf", true},
        {TARGET_MOUNT "/boot/limine/limine.conf", "::/boot/limine/limine.conf", !preserve_existing_limine},
        {TARGET_MOUNT "/boot/limine/limine.conf", "::/limine.conf", !preserve_existing_limine},
        {TARGET_MOUNT "/boot/limine/limine-bios.sys", "::/boot/limine/limine-bios.sys", have_bios_stage && !preserve_existing_limine},
        {TARGET_MOUNT "/boot/limine/boo.png", "::/boot/limine/boo.png", have_wallpaper && !preserve_existing_limine},
    };
    bool esp_ok = true;
    const char *mmd_dirs_full[] = {"::/EFI", "::/EFI/BOOT", "::/EFI/avoryos", "::/boot", "::/boot/limine", NULL};
    const char *mmd_dirs_pres[] = {"::/EFI", "::/EFI/avoryos", "::/boot", "::/boot/avoryos", NULL};
    const char **mmd_dirs = preserve_existing_limine ? mmd_dirs_pres : mmd_dirs_full;
    for (int d_i = 0; mmd_dirs[d_i]; d_i++) {
        const char *mmd_argv[] = {"env", "MTOOLS_SKIP_CHECK=1", "mmd", "-D", "s", "-i", esp_dev,
                                  mmd_dirs[d_i], NULL};
        if (run_cmd_logged(mmd_argv, NULL, cb, 82, "Creating ESP directories...", ctx) != 0) {
            /* mmd -D s can still fail if the directory already exists with special
             * attributes or if mtools rejects the device geometry; verify with mdir. */
            char mdir_chk[256];
            const char *mdir_argv[] = {"env", "MTOOLS_SKIP_CHECK=1", "mdir", "-b", "-i", esp_dev,
                                       mmd_dirs[d_i], NULL};
            if (run_cmd_capture(mdir_argv, mdir_chk, sizeof(mdir_chk)) != 0) {
                esp_ok = false;
                break;
            }
        }
    }
    if (esp_ok) {
        for (size_t i = 0; i < sizeof(esp_files) / sizeof(esp_files[0]); i++) {
            if (!esp_files[i].want) continue;
            const char *mcopy_argv[] = {"env", "MTOOLS_SKIP_CHECK=1", "mcopy", "-o", "-i", esp_dev,
                                        esp_files[i].src, esp_files[i].dst, NULL};
            if (run_cmd_logged(mcopy_argv, NULL, cb, 83, "Writing ESP...", ctx) != 0) {
                esp_ok = false;
                break;
            }
        }
    }
    if (esp_ok && preserve_existing_limine) {
        const char *tmp_lconf = "/tmp/avory_existing_limine.conf";
        for (size_t i = 0; i < n_limine_paths; i++) {
            if (!limine_exists[i]) continue;
            const char *pull_argv[] = {"env", "MTOOLS_SKIP_CHECK=1", "mcopy", "-o", "-i", esp_dev,
                                       limine_paths[i], tmp_lconf, NULL};
            if (run_cmd_logged(pull_argv, NULL, cb, 83, "Reading existing limine.conf...", ctx) != 0 ||
                append_avory_to_limine_conf(tmp_lconf, kernel_lpath, root_arg, has_systemd, has_sddm) != 0) {
                unlink(tmp_lconf);
                esp_ok = false;
                break;
            }
            const char *push_argv[] = {"env", "MTOOLS_SKIP_CHECK=1", "mcopy", "-o", "-i", esp_dev,
                                       tmp_lconf, limine_paths[i], NULL};
            if (run_cmd_logged(push_argv, NULL, cb, 83, "Updating existing limine.conf...", ctx) != 0) {
                unlink(tmp_lconf);
                esp_ok = false;
                break;
            }
            unlink(tmp_lconf);
        }
    }
    if (!esp_ok) {
        install_log("mtools ESP write failed; falling back to mounting ESP...");
        ensure_dir(TARGET_MOUNT "/boot/efi", 0755);
        const char *mnt_esp[] = {"mount", "-t", "vfat", esp_dev, TARGET_MOUNT "/boot/efi", NULL};
        if (mount(esp_dev, TARGET_MOUNT "/boot/efi", "vfat", 0, NULL) != 0) {
            if (run_cmd_logged(mnt_esp, NULL, cb, 83, "Mounting ESP fallback...", ctx) != 0) {
                snprintf(err_buf, err_sz, "Failed to write ESP (%s)", esp_dev);
                install_unmount_target();
                return -1;
            }
        }
        if (cb) cb(83, "Writing ESP (vfat fallback)...", esp_dev, ctx);
        bool vfat_ok = true;
        for (size_t i = 0; i < sizeof(esp_files) / sizeof(esp_files[0]); i++) {
            if (!esp_files[i].want) continue;
            char dst_path[512];
            snprintf(dst_path, sizeof(dst_path), TARGET_MOUNT "/boot/efi%s", esp_files[i].dst + 2);
            if (cb) cb(83, "Writing ESP (vfat fallback)...", esp_files[i].dst, ctx);
            char *slash = strrchr(dst_path, '/');
            if (slash) {
                *slash = '\0';
                ensure_dir(dst_path, 0755);
                *slash = '/';
            }
            if (copy_file(esp_files[i].src, dst_path, 0644) != 0) {
                snprintf(err_buf, err_sz, "Failed to write %s to the ESP", esp_files[i].dst);
                vfat_ok = false;
                break;
            }
        }
        if (vfat_ok && preserve_existing_limine) {
            for (size_t i = 0; i < n_limine_paths; i++) {
                if (!limine_exists[i]) continue;
                char existing_path[512];
                snprintf(existing_path, sizeof(existing_path), TARGET_MOUNT "/boot/efi%s", limine_paths[i] + 2);
                if (access(existing_path, F_OK) == 0 &&
                    append_avory_to_limine_conf(existing_path, kernel_lpath, root_arg, has_systemd, has_sddm) != 0) {
                    snprintf(err_buf, err_sz, "Failed to update %s on the ESP", limine_paths[i] + 2);
                    vfat_ok = false;
                    break;
                }
            }
        }
        sync();
        if (umount(TARGET_MOUNT "/boot/efi") != 0) {
            const char *um_esp[] = {"umount", TARGET_MOUNT "/boot/efi", NULL};
            run_cmd_logged(um_esp, NULL, cb, 83, "Unmounting ESP...", ctx);
        }
        if (!vfat_ok) {
            install_unmount_target();
            return -1;
        }
    }

    if (!preserve_existing_limine && is_uefi &&
        access("/sys/firmware/efi/efivars", F_OK) == 0 &&
        (access("/usr/bin/efibootmgr", X_OK) == 0 || access("/usr/sbin/efibootmgr", X_OK) == 0)) {
        char pnum_s[16] = "1";
        for (int i = 0; i < part_count; i++) {
            if (!parts[i].is_free && parts[i].role == PART_ESP && parts[i].part_num > 0) {
                snprintf(pnum_s, sizeof(pnum_s), "%d", parts[i].part_num);
                break;
            }
        }
        const char *efi_argv[] = {"efibootmgr", "-c", "-d", disk->dev_path, "-p", pnum_s,
                                  "-L", "AvoryOS", "-l", "\\EFI\\avoryos\\BOOTX64.EFI", NULL};
        run_cmd_logged(efi_argv, NULL, cb, 84, "Registering UEFI boot entry...", ctx);
    }

    if (!is_uefi && (wipe_disk || (!disk->is_nvme && !esp_preserved))) {
        const char *limine = access("/usr/local/bin/avory-limine", X_OK) == 0
                           ? "/usr/local/bin/avory-limine" : "limine";
        const char *limine_argv[] = {limine, "bios-install", disk->dev_path, NULL};
        if (run_cmd_logged(limine_argv, NULL, cb, 84, "Installing Limine BIOS stage...", ctx) != 0) {
            if (wipe_disk) {
                snprintf(err_buf, err_sz, "Failed to install Limine BIOS stage onto %s", disk->dev_path);
                install_unmount_target();
                return -1;
            }
            install_log("Warning: limine bios-install failed (non-fatal in non-destructive mode)");
        }
    }
    return 0;
}
