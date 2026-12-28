#include "disks_internal.h"

static bool is_whole_disk_name(const char *name) {
    if (!name || !name[0]) return false;
    if (strncmp(name, "loop", 4) == 0) return false;
    if (strncmp(name, "ram", 3) == 0) return false;
    if (strncmp(name, "zram", 4) == 0) return false;
    if (strncmp(name, "sr", 2) == 0) return false;
    if (strncmp(name, "fd", 2) == 0) return false;
    if (strncmp(name, "dm-", 3) == 0) return false;
    if (strncmp(name, "nbd", 3) == 0) return false;

    /* nvme0n1 is whole disk; nvme0n1p1 is partition */
    if (strncmp(name, "nvme", 4) == 0) {
        const char *p = strchr(name, 'p');
        if (p && isdigit((unsigned char)p[1])) return false;
        return true;
    }

    /* Pre-sdX AvoryOS AHCI/ATA names (sata0, ata0; partitions sata01...).
     * Current kernels name AHCI/ATA/USB disks sdX, handled below. */
    if (strncmp(name, "sata", 4) == 0) {
        return isdigit((unsigned char)name[4]) && name[5] == '\0';
    }
    if (strncmp(name, "ata", 3) == 0) {
        return isdigit((unsigned char)name[3]) && name[4] == '\0';
    }

    /* sdX, vdX, hdX: trailing digits indicate partition */
    size_t len = strlen(name);
    if (len > 0 && isdigit((unsigned char)name[len - 1])) {
        return false;
    }
    return true;
}

static bool read_sysfs_line(const char *path, char *buf, size_t sz) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool ok = fgets(buf, (int)sz, f) != NULL;
    fclose(f);
    if (!ok) return false;
    size_t len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' ')) {
        buf[--len] = '\0';
    }
    return true;
}

static bool dev_matches_disk(const char *dev_path, const char *disk_name) {
    if (strncmp(dev_path, "/dev/", 5) != 0) return false;
    const char *base = dev_path + 5;
    size_t nlen = strlen(disk_name);
    if (strncmp(base, disk_name, nlen) != 0) return false;
    char next = base[nlen];
    if (next == '\0') return true;
    if (isdigit((unsigned char)next)) return true;
    if (next == 'p' && isdigit((unsigned char)base[nlen + 1])) return true;
    return false;
}

static bool is_sysfs_partition(const char *name) {
    char path[256];
    char buf[256];
    snprintf(path, sizeof(path), "/sys/block/%s/uevent", name);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool is_part = false;
    while (fgets(buf, sizeof(buf), f)) {
        if (strncmp(buf, "DEVTYPE=partition", 17) == 0) {
            is_part = true;
            break;
        }
    }
    fclose(f);
    return is_part;
}

int disks_scan(disk_t *out, int max_disks) {
    int count = 0;
    DIR *dir = opendir("/sys/block");
    if (!dir) return 0;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && count < max_disks) {
        if (ent->d_name[0] == '.') continue;
        if (!is_whole_disk_name(ent->d_name)) continue;
        if (is_sysfs_partition(ent->d_name)) continue;

        char path[256];
        char val[128];
        uint64_t sectors = 0;
        snprintf(path, sizeof(path), "/sys/block/%s/size", ent->d_name);
        if (read_sysfs_line(path, val, sizeof(val))) {
            sectors = strtoull(val, NULL, 10);
        }
        if (sectors == 0) continue;

        disk_t *d = &out[count++];
        memset(d, 0, sizeof(*d));
        snprintf(d->name, sizeof(d->name), "%s", ent->d_name);
        snprintf(d->dev_path, sizeof(d->dev_path), "/dev/%s", ent->d_name);
        d->size_bytes = sectors * 512ULL;
        d->is_nvme = (strncmp(ent->d_name, "nvme", 4) == 0);

        snprintf(path, sizeof(path), "/sys/block/%s/removable", ent->d_name);
        if (read_sysfs_line(path, val, sizeof(val))) {
            d->is_removable = (atoi(val) != 0);
        }

        snprintf(path, sizeof(path), "/sys/block/%s/device/model", ent->d_name);
        if (!read_sysfs_line(path, d->model, sizeof(d->model))) {
            snprintf(d->model, sizeof(d->model), "%s",
                     d->is_nvme ? "NVMe Disk"
                                : (strncmp(ent->d_name, "sd", 2) == 0
                                       ? (d->is_removable ? "USB Disk" : "SATA Disk")
                                       : "Block Disk"));
        }
    }
    closedir(dir);

    FILE *mounts = fopen("/proc/mounts", "r");
    if (mounts) {
        char line[512];
        while (fgets(line, sizeof(line), mounts)) {
            char mdev[128] = {0}, mpoint[128] = {0};
            if (sscanf(line, "%127s %127s", mdev, mpoint) == 2) {
                if (strcmp(mpoint, "/") == 0) {
                    for (int i = 0; i < count; i++) {
                        if (dev_matches_disk(mdev, out[i].name)) {
                            out[i].is_live_media = true;
                        }
                    }
                }
            }
        }
        fclose(mounts);
    }

    return count;
}

void disks_format_size(uint64_t bytes, char *buf, size_t buf_sz) {
    double gib = (double)bytes / (1024.0 * 1024.0 * 1024.0);
    if (gib >= 1024.0) {
        snprintf(buf, buf_sz, "%.1f TiB", gib / 1024.0);
    } else if (gib >= 1.0) {
        snprintf(buf, buf_sz, "%.1f GiB", gib);
    } else {
        double mib = (double)bytes / (1024.0 * 1024.0);
        snprintf(buf, buf_sz, "%.0f MiB", mib);
    }
}

const char *disks_scheme_name(part_scheme_t scheme) {
    switch (scheme) {
        case SCHEME_SINGLE_ROOT:    return "Single Root (ESP + /)";
        case SCHEME_ROOT_SWAP:      return "Root + Swap (ESP + swap + /)";
        case SCHEME_ROOT_HOME:      return "Separate /home (ESP + / + /home)";
        case SCHEME_ROOT_HOME_SWAP: return "Root + /home + Swap";
        case SCHEME_CUSTOM:         return "Custom partition layout";
        case SCHEME_EXISTING:       return "Use existing partitions (non-destructive)";
        default:                    return "Unknown";
    }
}

const char *disks_fs_name(part_fs_t fs) {
    switch (fs) {
        case FS_FAT32: return "fat32";
        case FS_EXT4:  return "ext4";
        case FS_SWAP:  return "swap";
        case FS_OTHER: return "other";
        default:       return "unknown";
    }
}

static void set_part(part_entry_t *p, part_role_t role, part_fs_t fs,
                     const char *mnt, const char *lbl, uint64_t size_mib) {
    memset(p, 0, sizeof(*p));
    p->role = role;
    p->fs = fs;
    p->format = true;
    snprintf(p->mountpoint, sizeof(p->mountpoint), "%s", mnt);
    snprintf(p->label, sizeof(p->label), "%s", lbl);
    p->size_mib = size_mib;
}

void disks_init_preset(part_scheme_t scheme, uint64_t disk_bytes,
                       part_entry_t *out, int *out_count) {
    uint64_t disk_mib = disk_bytes / (1024ULL * 1024ULL);
    uint64_t avail = (disk_mib > 130) ? (disk_mib - 130) : 0;
    uint64_t swap_mib = (avail >= 16384) ? 2048 : ((avail >= 6144) ? 1024 : 512);

    int n = 0;
    set_part(&out[n++], PART_ESP, FS_FAT32, "/boot/efi", "EFI", 128);

    if (scheme == SCHEME_ROOT_SWAP || scheme == SCHEME_ROOT_HOME_SWAP) {
        set_part(&out[n++], PART_SWAP, FS_SWAP, "swap", "AvoryOS-Swap", swap_mib);
    }

    if (scheme == SCHEME_ROOT_HOME || scheme == SCHEME_ROOT_HOME_SWAP) {
        uint64_t rem = (scheme == SCHEME_ROOT_HOME_SWAP && avail > swap_mib) ? (avail - swap_mib) : avail;
        uint64_t root_mib = (rem >= 32768) ? 20480 : (rem / 2);
        if (root_mib < 2048 && rem >= 4096) root_mib = 2048;
        set_part(&out[n++], PART_ROOT, FS_EXT4, "/", "AvoryOS-Root", root_mib);
        set_part(&out[n++], PART_HOME, FS_EXT4, "/home", "AvoryOS-Home", 0);
    } else {
        set_part(&out[n++], PART_ROOT, FS_EXT4, "/", "AvoryOS-Root", 0);
    }

    *out_count = n;
}

static bool has_feature_token(const char *line, const char *tok) {
    size_t tlen = strlen(tok);
    const char *p = line;
    while ((p = strstr(p, tok)) != NULL) {
        bool left_ok = (p == line || p[-1] == ' ' || p[-1] == '\t' || p[-1] == ':');
        char right = p[tlen];
        bool right_ok = (right == '\0' || right == ' ' || right == '\t' || right == '\n' || right == '\r');
        if (left_ok && right_ok) return true;
        p += tlen;
    }
    return false;
}

bool disks_check_ext4_compat(const char *dev_path, char *err, size_t err_sz) {
    const char *t_argv[] = {"tune2fs", "-l", dev_path, NULL};
    char out[4096] = {0};
    if (run_cmd_capture(t_argv, out, sizeof(out)) != 0) {
        const char *d_argv[] = {"dumpe2fs", "-h", dev_path, NULL};
        if (run_cmd_capture(d_argv, out, sizeof(out)) != 0) {
            return true; /* tool unavailable; allow and let mount decide */
        }
    }
    char *feat = strstr(out, "Filesystem features:");
    if (!feat) return true;
    char *eol = strchr(feat, '\n');
    if (eol) *eol = '\0';

    const char *bad[] = {
        "flex_bg", "metadata_csum", "64bit", "huge_file",
        "large_file", "dir_nlink", "extra_isize", "orphan_file", NULL
    };
    for (int i = 0; bad[i]; i++) {
        if (has_feature_token(feat, bad[i])) {
            snprintf(err, err_sz,
                     "%s uses ext4 '%s' (unsupported by AvoryOS kernel); enable Format.",
                     dev_path, bad[i]);
            return false;
        }
    }
    return true;
}

bool disks_validate_parts(const part_entry_t *parts, int count,
                          uint64_t disk_bytes, uint64_t min_root_bytes,
                          bool wipe_disk, char *err, size_t err_sz) {
    if (count < 2 || count > MAX_PARTITIONS) {
        snprintf(err, err_sz, "Need between 2 and %d entries.", MAX_PARTITIONS);
        return false;
    }

    int esp_count = 0, root_count = 0, fill_count = 0;
    uint64_t fixed_mib = 0;
    int root_idx = -1;

    for (int i = 0; i < count; i++) {
        const part_entry_t *p = &parts[i];
        if (p->is_free || p->role == PART_NONE) continue;

        if (p->role == PART_ESP) {
            esp_count++;
            if (p->fs != FS_FAT32) {
                snprintf(err, err_sz, "ESP partition must use fat32.");
                return false;
            }
            if (p->size_mib != 0 && p->size_mib < 128) {
                snprintf(err, err_sz, "ESP partition must be at least 128 MiB.");
                return false;
            }
        } else if (p->role == PART_ROOT || strcmp(p->mountpoint, "/") == 0) {
            root_count++;
            root_idx = i;
            if (p->fs != FS_EXT4) {
                snprintf(err, err_sz, "Root (/) partition must use ext4.");
                return false;
            }
            if (!wipe_disk && !p->format) {
                snprintf(err, err_sz, "Root (/) partition must be formatted.");
                return false;
            }
        } else if (p->fs == FS_EXT4) {
            if (p->mountpoint[0] != '/') {
                snprintf(err, err_sz, "Partition %d mountpoint must start with '/'.", i + 1);
                return false;
            }
            if (!wipe_disk && p->existing && !p->format) {
                if (!disks_check_ext4_compat(p->dev_path, err, err_sz)) {
                    return false;
                }
            }
        }

        if (p->fs != FS_SWAP && p->role != PART_ESP) {
            for (int j = i + 1; j < count; j++) {
                if (parts[j].is_free || parts[j].role == PART_NONE) continue;
                if (parts[j].fs != FS_SWAP && strcmp(p->mountpoint, parts[j].mountpoint) == 0) {
                    snprintf(err, err_sz, "Duplicate mountpoint: %s", p->mountpoint);
                    return false;
                }
            }
        }

        if (wipe_disk) {
            if (p->size_mib == 0) fill_count++;
            else fixed_mib += p->size_mib;
        }
    }

    if (esp_count != 1) {
        snprintf(err, err_sz, "Exactly one EFI System Partition (/boot/efi) is required.");
        return false;
    }
    if (root_count != 1 || root_idx < 0) {
        snprintf(err, err_sz, "Exactly one Root (/) partition is required.");
        return false;
    }

    uint64_t rem_mib = 0;
    if (wipe_disk) {
        if (fill_count > 1) {
            snprintf(err, err_sz, "At most one partition may use remaining free space.");
            return false;
        }
        uint64_t disk_mib = disk_bytes / (1024ULL * 1024ULL);
        uint64_t usable_mib = (disk_mib > 2) ? (disk_mib - 2) : 0;
        if (fixed_mib > usable_mib) {
            snprintf(err, err_sz, "Total partition size (%llu MiB) exceeds usable disk (%llu MiB).",
                     (unsigned long long)fixed_mib, (unsigned long long)usable_mib);
            return false;
        }
        rem_mib = usable_mib - fixed_mib;
        if (fill_count == 1 && rem_mib < 64) {
            snprintf(err, err_sz, "Remaining space for fill partition is too small (%llu MiB).",
                     (unsigned long long)rem_mib);
            return false;
        }
    }

    if (min_root_bytes > 0) {
        uint64_t root_mib = (wipe_disk && parts[root_idx].size_mib == 0) ? rem_mib : parts[root_idx].size_mib;
        uint64_t min_root_mib = (min_root_bytes + (1024ULL * 1024ULL) - 1) / (1024ULL * 1024ULL);
        if (root_mib < min_root_mib) {
            snprintf(err, err_sz, "Root (/) is %llu MiB; this selection needs at least %llu MiB.",
                     (unsigned long long)root_mib, (unsigned long long)min_root_mib);
            return false;
        }
    }

    return true;
}

void disks_format_part_summary(const part_entry_t *parts, int count,
                               char *buf, size_t buf_sz) {
    if (!buf || buf_sz == 0) return;
    int active = 0;
    for (int i = 0; i < count; i++) {
        if (!parts[i].is_free && parts[i].role != PART_NONE) active++;
    }
    if (active <= 0) {
        snprintf(buf, buf_sz, "None assigned");
        return;
    }
    size_t off = (size_t)snprintf(buf, buf_sz, "%d parts (", active);
    int printed = 0;
    for (int i = 0; i < count && off + 4 < buf_sz; i++) {
        if (parts[i].is_free || parts[i].role == PART_NONE) continue;
        const char *tag = (parts[i].role == PART_ESP) ? "ESP" : parts[i].mountpoint;
        char sz[24];
        if (parts[i].size_mib == 0) {
            snprintf(sz, sizeof(sz), "rest");
        } else if (parts[i].size_mib >= 1024 && (parts[i].size_mib % 1024) == 0) {
            snprintf(sz, sizeof(sz), "%lluG", (unsigned long long)(parts[i].size_mib / 1024));
        } else {
            snprintf(sz, sizeof(sz), "%lluM", (unsigned long long)parts[i].size_mib);
        }
        int n = snprintf(buf + off, buf_sz - off, "%s%s %s", (printed > 0) ? ", " : "", tag, sz);
        printed++;
        if (n > 0) off += (size_t)n;
        if (off >= buf_sz) {
            off = buf_sz - 1;
            break;
        }
    }
    if (off + 1 < buf_sz) {
        buf[off++] = ')';
        buf[off] = '\0';
    }
}
