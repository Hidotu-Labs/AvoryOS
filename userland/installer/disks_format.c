#include "disks_internal.h"

static void reread_part_table(const disk_t *d, install_progress_fn cb, int pct, void *ctx) {
    int fd = open(d->dev_path, O_RDONLY);
    if (fd >= 0) {
        ioctl(fd, 0x125F, 0); /* BLKRRPART */
        close(fd);
    }
    const char *blk_argv[] = {"blockdev", "--rereadpt", d->dev_path, NULL};
    run_cmd_logged(blk_argv, NULL, cb, pct, "Rereading partition table...", ctx);
}

static bool wait_for_part_nums(const disk_t *d, part_entry_t *parts, int count) {
    const char *p_sep = d->is_nvme ? "p" : "";
    for (int i = 0; i < count; i++) {
        if (parts[i].is_free || parts[i].role == PART_NONE) continue;
        int num = parts[i].part_num > 0 ? parts[i].part_num : (i + 1);
        snprintf(parts[i].dev_path, sizeof(parts[i].dev_path), "%s%s%d", d->dev_path, p_sep, num);
    }

    for (int retry = 0; retry < 30; retry++) {
        bool all_ok = true;
        for (int i = 0; i < count; i++) {
            if (parts[i].is_free || parts[i].role == PART_NONE) continue;
            if (access(parts[i].dev_path, F_OK) != 0) {
                all_ok = false;
                break;
            }
        }
        if (all_ok) return true;

        if (!d->is_nvme) {
            bool alt_ok = true;
            for (int i = 0; i < count; i++) {
                if (parts[i].is_free || parts[i].role == PART_NONE) continue;
                int num = parts[i].part_num > 0 ? parts[i].part_num : (i + 1);
                char alt[80];
                snprintf(alt, sizeof(alt), "%s%d", d->dev_path, num);
                if (access(alt, F_OK) != 0) {
                    snprintf(alt, sizeof(alt), "%sp%d", d->dev_path, num);
                    if (access(alt, F_OK) != 0) {
                        alt_ok = false;
                        break;
                    }
                }
            }
            if (alt_ok) {
                for (int i = 0; i < count; i++) {
                    if (parts[i].is_free || parts[i].role == PART_NONE) continue;
                    int num = parts[i].part_num > 0 ? parts[i].part_num : (i + 1);
                    char alt[80];
                    snprintf(alt, sizeof(alt), "%sp%d", d->dev_path, num);
                    if (access(alt, F_OK) == 0) {
                        snprintf(parts[i].dev_path, sizeof(parts[i].dev_path), "%s", alt);
                    }
                }
                return true;
            }
        }
        usleep(150000);
    }
    return false;
}

static int run_format_with_retry(const char *const argv[], int pct,
                                 const char *stage, install_progress_fn cb, void *ctx) {
    int rc = run_cmd_logged(argv, NULL, cb, pct, stage, ctx);
    if (rc < 0 || rc == 127) {
        rc = run_cmd_logged(argv, NULL, cb, pct, stage, ctx);
    }
    return rc;
}

static int format_one_partition(const part_entry_t *p, int pct, install_progress_fn cb, void *ctx) {
    const char *lbl = p->label[0] ? p->label : "AvoryOS";
    if (p->fs == FS_FAT32) {
        if (cb) cb(pct, "Formatting EFI System Partition (FAT32)...", p->dev_path, ctx);
        const char *mk_vfat[] = {"mkfs.vfat", "-F", "32", "-n", lbl, p->dev_path, NULL};
        const char *bb_vfat[] = {"busybox", "mkfs.vfat", "-F", "32", "-n", lbl, p->dev_path, NULL};
        bool have_dosfstools = access("/usr/bin/mkfs.vfat", X_OK) == 0 || access("/usr/sbin/mkfs.vfat", X_OK) == 0;
        return run_format_with_retry(have_dosfstools ? mk_vfat : bb_vfat, pct, "Formatting ESP...", cb, ctx);
    }
    if (p->fs == FS_SWAP) {
        if (cb) cb(pct, "Formatting swap partition...", p->dev_path, ctx);
        const char *mk_swap[] = {"mkswap", "-L", lbl, p->dev_path, NULL};
        const char *bb_swap[] = {"busybox", "mkswap", p->dev_path, NULL};
        bool have_mkswap = access("/sbin/mkswap", X_OK) == 0 || access("/usr/sbin/mkswap", X_OK) == 0 ||
                           access("/bin/mkswap", X_OK) == 0 || access("/usr/bin/mkswap", X_OK) == 0;
        return run_format_with_retry(have_mkswap ? mk_swap : bb_swap, pct, "Formatting swap...", cb, ctx);
    }
    if (p->fs == FS_EXT4) {
        char stage[96];
        snprintf(stage, sizeof(stage), "Formatting %s (ext4)...", p->mountpoint);
        if (cb) cb(pct, stage, p->dev_path, ctx);
        /* Same layout as disk.img (GNUmakefile): the kernel's ext4 driver refuses
         * flex_bg, mounts metadata_csum/huge_file/dir_nlink/extra_isize read-only,
         * and its VFS has 32-bit file sizes, so large_file and 64bit stay off. */
        const char *mk_ext4[] = {
            "mke2fs", "-t", "ext4", "-F", "-L", lbl, "-b", "1024", "-I", "128",
            "-O", "extent,filetype,has_journal,dir_index,^64bit,^metadata_csum,^flex_bg,"
                  "^huge_file,^large_file,^dir_nlink,^extra_isize,^metadata_csum_seed,^orphan_file",
            p->dev_path, NULL
        };
        return run_format_with_retry(mk_ext4, pct, stage, cb, ctx);
    }
    return 0;
}

static void trim_trailing(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ')) {
        s[--len] = '\0';
    }
}

static void probe_blkid_tag(const char *dev_path, const char *tag, char *out, size_t out_sz) {
    const char *argv[] = {"blkid", "-s", tag, "-o", "value", dev_path, NULL};
    if (run_cmd_capture(argv, out, out_sz) == 0) {
        trim_trailing(out);
    } else {
        out[0] = '\0';
    }
}

int disks_scan_partitions(const disk_t *d, part_entry_t *out, int max_parts) {
    const char *argv[] = {"parted", "-s", "-m", d->dev_path, "unit", "MiB", "print", "free", NULL};
    char buf[8192] = {0};
    if (run_cmd_capture(argv, buf, sizeof(buf)) != 0) return 0;

    int count = 0;
    const char *p_sep = d->is_nvme ? "p" : "";
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line && count < max_parts; line = strtok_r(NULL, "\n", &save)) {
        if (strncmp(line, "BYT;", 4) == 0 || strncmp(line, "/dev/", 5) == 0) continue;
        size_t l = strlen(line);
        if (l > 0 && line[l - 1] == ';') line[l - 1] = '\0';

        char *fields[8] = {0};
        int nf = 0;
        char *cur = line;
        while (nf < 8) {
            fields[nf++] = cur;
            char *colon = strchr(cur, ':');
            if (!colon) break;
            *colon = '\0';
            cur = colon + 1;
        }
        if (nf < 5) continue;

        uint64_t start_mib = strtoull(fields[1], NULL, 10);
        uint64_t end_mib = strtoull(fields[2], NULL, 10);
        uint64_t size_mib = (end_mib > start_mib) ? (end_mib - start_mib) : strtoull(fields[3], NULL, 10);
        const char *fs_str = fields[4];

        uint64_t disk_mib = d->size_bytes / (1024ULL * 1024ULL);
        uint64_t max_end_mib = (disk_mib > 1) ? (disk_mib - 1) : end_mib;
        if (strcmp(fs_str, "free") == 0) {
            if (start_mib < 1) start_mib = 1;
            if (end_mib > max_end_mib) end_mib = max_end_mib;
            size_mib = (end_mib > start_mib) ? (end_mib - start_mib) : 0;
            if (size_mib < 16) continue; /* skip tiny GPT alignment gaps */
            part_entry_t *p = &out[count++];
            memset(p, 0, sizeof(*p));
            p->is_free = true;
            p->role = PART_NONE;
            p->fs = FS_OTHER;
            p->start_mib = start_mib;
            p->size_mib = size_mib;
            snprintf(p->cur_fs, sizeof(p->cur_fs), "free");
            snprintf(p->mountpoint, sizeof(p->mountpoint), "[FREE SPACE]");
            continue;
        }

        int pnum = atoi(fields[0]);
        if (pnum <= 0) continue;

        part_entry_t *p = &out[count++];
        memset(p, 0, sizeof(*p));
        p->existing = true;
        p->part_num = pnum;
        p->role = PART_NONE;
        p->fs = FS_OTHER;
        p->start_mib = start_mib;
        p->size_mib = size_mib;
        snprintf(p->dev_path, sizeof(p->dev_path), "%s%s%d", d->dev_path, p_sep, pnum);
        snprintf(p->mountpoint, sizeof(p->mountpoint), "[ignore]");
        if (nf >= 6 && fields[5][0]) {
            snprintf(p->label, sizeof(p->label), "%s", fields[5]);
        }
        if (fs_str[0]) {
            snprintf(p->cur_fs, sizeof(p->cur_fs), "%s", fs_str);
        } else {
            probe_blkid_tag(p->dev_path, "TYPE", p->cur_fs, sizeof(p->cur_fs));
        }
        if (!p->label[0]) {
            probe_blkid_tag(p->dev_path, "LABEL", p->label, sizeof(p->label));
        }
        if (!p->cur_fs[0]) snprintf(p->cur_fs, sizeof(p->cur_fs), "unknown");
    }
    return count;
}

int disks_delete_partition(const disk_t *d, int part_num) {
    char num_s[16];
    snprintf(num_s, sizeof(num_s), "%d", part_num);
    const char *argv[] = {"parted", "-s", d->dev_path, "rm", num_s, NULL};
    if (run_cmd_logged(argv, NULL, NULL, 0, NULL, NULL) != 0) return -1;
    reread_part_table(d, NULL, 0, NULL);
    return 0;
}

int disks_shrink_partition(const disk_t *d, const part_entry_t *p,
                           uint64_t new_size_mib, char *err, size_t err_sz) {
    if (!p || !p->existing || p->part_num <= 0) {
        snprintf(err, err_sz, "Only existing partitions can be shrunk.");
        return -1;
    }
    if (new_size_mib < 256 || new_size_mib + 64 > p->size_mib) {
        snprintf(err, err_sz, "New size must be between 256 MiB and %llu MiB.",
                 (unsigned long long)(p->size_mib > 64 ? p->size_mib - 64 : 0));
        return -1;
    }

    char sz_arg[32], pnum_s[16], end_s[32];
    snprintf(sz_arg, sizeof(sz_arg), "%lluM", (unsigned long long)new_size_mib);
    snprintf(pnum_s, sizeof(pnum_s), "%d", p->part_num);
    snprintf(end_s, sizeof(end_s), "%lluMiB", (unsigned long long)(p->start_mib + new_size_mib));

    if (strncmp(p->cur_fs, "ext", 3) == 0) {
        const char *fsck_argv[] = {"e2fsck", "-f", "-p", p->dev_path, NULL};
        int frc = run_cmd_logged(fsck_argv, NULL, NULL, 0, NULL, NULL);
        if (frc != 0 && frc != 1) {
            snprintf(err, err_sz, "e2fsck failed on %s (exit %d).", p->dev_path, frc);
            return -1;
        }
        const char *rs_argv[] = {"resize2fs", p->dev_path, sz_arg, NULL};
        if (run_cmd_logged(rs_argv, NULL, NULL, 0, NULL, NULL) != 0) {
            snprintf(err, err_sz, "resize2fs failed on %s (is target size smaller than used data?).", p->dev_path);
            return -1;
        }
    } else if (strcmp(p->cur_fs, "ntfs") == 0) {
        if (access("/usr/bin/ntfsresize", X_OK) != 0 && access("/usr/sbin/ntfsresize", X_OK) != 0) {
            snprintf(err, err_sz, "ntfsresize is not installed; shrink NTFS from Windows or GParted.");
            return -1;
        }
        const char *ntfs_argv[] = {"ntfsresize", "-f", "-s", sz_arg, p->dev_path, NULL};
        if (run_cmd_logged(ntfs_argv, NULL, NULL, 0, NULL, NULL) != 0) {
            snprintf(err, err_sz, "ntfsresize failed on %s.", p->dev_path);
            return -1;
        }
    } else {
        snprintf(err, err_sz, "Shrinking '%s' filesystems is not supported.", p->cur_fs);
        return -1;
    }

    const char *rp_argv[] = {"parted", "---pretend-input-tty", d->dev_path,
                             "resizepart", pnum_s, end_s, NULL};
    if (run_cmd_logged(rp_argv, "Yes\n", NULL, 0, NULL, NULL) != 0) {
        snprintf(err, err_sz, "parted resizepart failed on %s.", p->dev_path);
        return -1;
    }
    reread_part_table(d, NULL, 0, NULL);
    return 0;
}

static int partition_with_sfdisk(const disk_t *d, part_entry_t *parts, int count,
                                 bool use_mbr, uint64_t rem_mib,
                                 install_progress_fn cb, void *ctx) {
    char script[2048];
    size_t off = 0;
    int n = snprintf(script + off, sizeof(script) - off,
                     "label: %s\nunit: sectors\n\n", use_mbr ? "dos" : "gpt");
    if (n < 0 || (size_t)n >= sizeof(script) - off) return -1;
    off += (size_t)n;

    if (!use_mbr) {
        n = snprintf(script + off, sizeof(script) - off,
                     "start=2048, size=2048, type=21686148-6449-6E6F-744E-656564454649, name=\"BIOSBoot\"\n");
        if (n < 0 || (size_t)n >= sizeof(script) - off) return -1;
        off += (size_t)n;
    }

    uint64_t start_mib = use_mbr ? 1 : 2;
    for (int i = 0; i < count; i++) {
        part_entry_t *p = &parts[i];
        uint64_t sz = (p->size_mib == 0) ? rem_mib : p->size_mib;
        uint64_t start_sec = start_mib * 2048ULL;
        bool fill_last = (p->size_mib == 0 && i == count - 1);
        start_mib += sz;

        const char *type_str;
        if (use_mbr) {
            type_str = (p->role == PART_ESP || p->fs == FS_FAT32) ? "c" :
                       (p->fs == FS_SWAP) ? "82" : "83";
        } else {
            type_str = (p->role == PART_ESP) ? "C12A7328-F81F-11D2-BA4B-00A0C93EC93B" :
                       (p->fs == FS_SWAP) ? "0657FD6D-A4AB-43C4-84E5-0933C84B4F4F" :
                       "0FC63DAF-8483-4772-8E79-3D69D8477DE4";
        }

        if (fill_last) {
            n = snprintf(script + off, sizeof(script) - off,
                         "start=%llu, type=%s%s\n",
                         (unsigned long long)start_sec, type_str,
                         (use_mbr && p->role == PART_ESP) ? ", bootable" : "");
        } else {
            uint64_t sz_sec = sz * 2048ULL;
            n = snprintf(script + off, sizeof(script) - off,
                         "start=%llu, size=%llu, type=%s%s\n",
                         (unsigned long long)start_sec,
                         (unsigned long long)sz_sec, type_str,
                         (use_mbr && p->role == PART_ESP) ? ", bootable" : "");
        }
        if (n < 0 || (size_t)n >= sizeof(script) - off) return -1;
        off += (size_t)n;
    }

    const char *sf_argv[] = {"sfdisk", "--no-reread", "--force", d->dev_path, NULL};
    return run_cmd_logged(sf_argv, script, cb, 16, "Creating partitions (sfdisk)...", ctx);
}

int disks_partition_and_format(const disk_t *d,
                               part_entry_t *parts, int count,
                               install_progress_fn cb, void *ctx) {
    install_unmount_target();

    const bool is_uefi = (access("/sys/firmware/efi", F_OK) == 0);
    const uint64_t mbr_max_bytes = 2ULL * 1024ULL * 1024ULL * 1024ULL * 1024ULL;
    const bool use_mbr = !is_uefi && !d->is_nvme && count <= 4 &&
                         d->size_bytes <= mbr_max_bytes;

    if (cb) {
        cb(10, use_mbr ? "Creating MBR partition table..." : "Creating GPT partition table...",
           NULL, ctx);
    }

    uint64_t disk_mib = d->size_bytes / (1024ULL * 1024ULL);
    uint64_t overhead_mib = use_mbr ? 2 : 3;
    uint64_t usable_mib = (disk_mib > overhead_mib) ? (disk_mib - overhead_mib) : 0;
    uint64_t fixed_mib = 0;
    for (int i = 0; i < count; i++) fixed_mib += parts[i].size_mib;
    uint64_t rem_mib = (usable_mib > fixed_mib) ? (usable_mib - fixed_mib) : 0;

    /* Assign partition numbers and build a single-shot parted invocation so
     * parted only opens the disk and syncs kernel partitions once. */
    char arg_buf[MAX_PARTITIONS + 2][4][32];
    const char *p_argv[64];
    int ac = 0;
    p_argv[ac++] = "parted";
    p_argv[ac++] = "-s";
    p_argv[ac++] = d->dev_path;
    p_argv[ac++] = "mklabel";
    p_argv[ac++] = use_mbr ? "msdos" : "gpt";

    if (!use_mbr) {
        p_argv[ac++] = "mkpart";
        p_argv[ac++] = "BIOSBoot";
        p_argv[ac++] = "1MiB";
        p_argv[ac++] = "2MiB";
        p_argv[ac++] = "set";
        p_argv[ac++] = "1";
        p_argv[ac++] = "bios_grub";
        p_argv[ac++] = "on";
        p_argv[ac++] = "disk_set";
        p_argv[ac++] = "pmbr_boot";
        p_argv[ac++] = "on";
    }

    uint64_t start_mib = use_mbr ? 1 : 2;
    for (int i = 0; i < count && ac + 10 < 64; i++) {
        part_entry_t *p = &parts[i];
        p->part_num = use_mbr ? (i + 1) : (i + 2);
        snprintf(arg_buf[i][0], sizeof(arg_buf[i][0]), "%lluMiB", (unsigned long long)start_mib);

        uint64_t sz = (p->size_mib == 0) ? rem_mib : p->size_mib;
        if (p->size_mib == 0 && i == count - 1) {
            snprintf(arg_buf[i][1], sizeof(arg_buf[i][1]), "100%%");
        } else {
            snprintf(arg_buf[i][1], sizeof(arg_buf[i][1]), "%lluMiB", (unsigned long long)(start_mib + sz));
        }
        start_mib += sz;

        const char *parted_fs = (p->fs == FS_FAT32) ? "fat32" :
                                (p->fs == FS_SWAP) ? "linux-swap" : "ext4";
        const char *lbl = p->label[0] ? p->label : (p->role == PART_ESP ? "EFI" : "AvoryOS");

        p_argv[ac++] = "mkpart";
        p_argv[ac++] = use_mbr ? "primary" : lbl;
        p_argv[ac++] = parted_fs;
        p_argv[ac++] = arg_buf[i][0];
        p_argv[ac++] = arg_buf[i][1];

        if (p->role == PART_ESP) {
            snprintf(arg_buf[i][2], sizeof(arg_buf[i][2]), "%d", p->part_num);
            p_argv[ac++] = "set";
            p_argv[ac++] = arg_buf[i][2];
            p_argv[ac++] = use_mbr ? "boot" : "esp";
            p_argv[ac++] = "on";
        }
    }
    p_argv[ac] = NULL;

    if (run_cmd_logged(p_argv, NULL, cb, 15, "Partitioning disk...", ctx) != 0) {
        install_log("parted failed; falling back to sfdisk");
        if (partition_with_sfdisk(d, parts, count, use_mbr, rem_mib, cb, ctx) != 0) {
            return -1;
        }
    }

    reread_part_table(d, cb, 22, ctx);

    if (!wait_for_part_nums(d, parts, count)) {
        if (cb) cb(22, "Timed out waiting for partition device nodes", d->dev_path, ctx);
        return -1;
    }

    for (int i = 0; i < count; i++) {
        int pct = 25 + ((i + 1) * 15) / (count > 0 ? count : 1);
        if (format_one_partition(&parts[i], pct, cb, ctx) != 0) return -1;
    }

    return 0;
}

int disks_apply_existing(const disk_t *d,
                         part_entry_t *parts, int count,
                         install_progress_fn cb, void *ctx) {
    install_unmount_target();
    if (cb) cb(10, "Applying partition changes...", NULL, ctx);

    for (int i = 0; i < count; i++) {
        part_entry_t *p = &parts[i];
        if (p->is_free || p->role == PART_NONE || p->existing) continue;

        uint64_t disk_mib = d->size_bytes / (1024ULL * 1024ULL);
        uint64_t end_mib = p->start_mib + p->size_mib;
        if (disk_mib > 1 && end_mib > disk_mib - 1) end_mib = disk_mib - 1;
        char start_s[32], end_s[32], stage[96];
        snprintf(start_s, sizeof(start_s), "%lluMiB", (unsigned long long)p->start_mib);
        snprintf(end_s, sizeof(end_s), "%lluMiB", (unsigned long long)end_mib);
        const char *parted_fs = (p->fs == FS_FAT32) ? "fat32" :
                                (p->fs == FS_SWAP) ? "linux-swap" : "ext4";
        const char *lbl = p->label[0] ? p->label : (p->role == PART_ESP ? "EFI" : "AvoryOS");

        snprintf(stage, sizeof(stage), "Creating partition (%s) in free space...", p->mountpoint);
        const char *p_mkpart[] = {"parted", "-s", d->dev_path, "mkpart", lbl, parted_fs, start_s, end_s, NULL};
        if (run_cmd_logged(p_mkpart, NULL, cb, 16, stage, ctx) != 0) return -1;

        /* Discover the assigned partition number by matching start_mib */
        part_entry_t scanned[MAX_PARTITIONS];
        int nscan = disks_scan_partitions(d, scanned, MAX_PARTITIONS);
        for (int j = 0; j < nscan; j++) {
            if (!scanned[j].existing) continue;
            uint64_t diff = (scanned[j].start_mib > p->start_mib)
                            ? (scanned[j].start_mib - p->start_mib)
                            : (p->start_mib - scanned[j].start_mib);
            if (diff <= 2) {
                p->part_num = scanned[j].part_num;
                snprintf(p->dev_path, sizeof(p->dev_path), "%s", scanned[j].dev_path);
                break;
            }
        }
        if (p->part_num <= 0) return -1;

        if (p->role == PART_ESP) {
            char pnum_s[16];
            snprintf(pnum_s, sizeof(pnum_s), "%d", p->part_num);
            const char *p_flag[] = {"parted", "-s", d->dev_path, "set", pnum_s, "esp", "on", NULL};
            if (run_cmd_logged(p_flag, NULL, cb, 18, "Setting ESP flag...", ctx) != 0) return -1;
        }
    }

    reread_part_table(d, cb, 22, ctx);

    if (!wait_for_part_nums(d, parts, count)) {
        if (cb) cb(22, "Timed out waiting for partition device nodes", d->dev_path, ctx);
        return -1;
    }

    for (int i = 0; i < count; i++) {
        part_entry_t *p = &parts[i];
        if (p->is_free || p->role == PART_NONE) continue;
        if (p->existing && !p->format) continue;
        int pct = 25 + ((i + 1) * 15) / (count > 0 ? count : 1);
        if (format_one_partition(p, pct, cb, ctx) != 0) return -1;
    }

    return 0;
}

bool disks_get_uuid(const char *dev_path, char *out_uuid, size_t uuid_sz) {
    const char *argv[] = {"blkid", "-s", "UUID", "-o", "value", dev_path, NULL};
    char buf[128] = {0};
    if (run_cmd_capture(argv, buf, sizeof(buf)) != 0) return false;
    size_t len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' ')) {
        buf[--len] = '\0';
    }
    if (len == 0) return false;
    snprintf(out_uuid, uuid_sz, "%s", buf);
    return true;
}
