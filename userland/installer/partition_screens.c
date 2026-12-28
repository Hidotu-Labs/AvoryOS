#include "main_internal.h"

static void pick_partition_scheme(installer_cfg_t *cfg, const disk_t *d, bool from_existing);

static void assign_existing_role(part_entry_t *p) {
    const char *roles[] = {
        "/          (ext4  - AvoryOS Root, will format)",
        "/boot/efi  (fat32 - EFI System Partition)",
        "/home      (ext4  - User home directories)",
        "/var       (ext4  - Variable & package data)",
        "swap       (swap  - Swap partition)",
        "Custom     (ext4  - Custom mountpoint)",
        "[ignore]   (leave partition untouched)",
    };
    int sel = 0;
    int w = g_term_cols - 4;
    if (w > 54) w = 54;
    int h = 11;
    while (1) {
        int x = (g_term_cols - w) / 2;
        int y = (g_term_rows - h) / 2;
        tui_draw_chrome("Assign Partition Role", "Up/Down: Move   Enter: Select   Esc: Cancel");
        tui_draw_box(y, x, h, w, p->dev_path[0] ? p->dev_path : "Assign Role", C_BORDER, C_PANEL);
        for (int i = 0; i < 7; i++) {
            bool active = (i == sel);
            uint8_t bg = active ? C_SEL_BG : C_PANEL;
            uint8_t fg = active ? C_SEL_FG : C_TEXT;
            tui_fill_rect(y + 2 + i, x + 2, 1, w - 4, fg, bg, ' ');
            tui_put_str_n(y + 2 + i, x + 3, w - 6, fg, bg, active ? 1 : 0, roles[i]);
        }
        tui_flush();

        int k = tui_read_key();
        if (k == KEY_ESC) return;
        if (k == KEY_UP || k == 'k') sel = (sel + 6) % 7;
        else if (k == KEY_DOWN || k == 'j') sel = (sel + 1) % 7;
        else if (k == KEY_ENTER) break;
    }

    if (sel == 0) {
        p->role = PART_ROOT; p->fs = FS_EXT4; p->format = true;
        snprintf(p->mountpoint, sizeof(p->mountpoint), "/");
        if (!p->label[0]) snprintf(p->label, sizeof(p->label), "AvoryOS-Root");
    } else if (sel == 1) {
        p->role = PART_ESP; p->fs = FS_FAT32;
        p->format = (strncmp(p->cur_fs, "fat", 3) != 0 && strcmp(p->cur_fs, "vfat") != 0);
        snprintf(p->mountpoint, sizeof(p->mountpoint), "/boot/efi");
        if (!p->label[0]) snprintf(p->label, sizeof(p->label), "EFI");
    } else if (sel == 2) {
        p->role = PART_HOME; p->fs = FS_EXT4; p->format = false;
        snprintf(p->mountpoint, sizeof(p->mountpoint), "/home");
        if (!p->label[0]) snprintf(p->label, sizeof(p->label), "AvoryOS-Home");
    } else if (sel == 3) {
        p->role = PART_VAR; p->fs = FS_EXT4; p->format = false;
        snprintf(p->mountpoint, sizeof(p->mountpoint), "/var");
        if (!p->label[0]) snprintf(p->label, sizeof(p->label), "AvoryOS-Var");
    } else if (sel == 4) {
        p->role = PART_SWAP; p->fs = FS_SWAP; p->format = true;
        snprintf(p->mountpoint, sizeof(p->mountpoint), "swap");
        if (!p->label[0]) snprintf(p->label, sizeof(p->label), "AvoryOS-Swap");
    } else if (sel == 5) {
        char mnt[64] = "/data";
        if (!tui_prompt_text("Custom Mountpoint", "Mountpoint (e.g. /data, /opt):", mnt, sizeof(mnt), false, false)) return;
        p->role = PART_CUSTOM; p->fs = FS_EXT4; p->format = false;
        snprintf(p->mountpoint, sizeof(p->mountpoint), "%s", mnt);
    } else {
        p->role = PART_NONE; p->fs = FS_OTHER; p->format = false;
        snprintf(p->mountpoint, sizeof(p->mountpoint), "[ignore]");
    }
}

static void create_in_free_gap(installer_cfg_t *cfg, int idx) {
    if (cfg->part_count >= MAX_PARTITIONS) {
        tui_modal_message("Maximum Entries", "Too many partition entries.", NULL, true);
        return;
    }
    part_entry_t gap = cfg->parts[idx];
    part_entry_t np;
    memset(&np, 0, sizeof(np));
    np.start_mib = gap.start_mib;
    np.size_mib = gap.size_mib;
    np.existing = false;
    np.is_free = false;
    np.format = true;
    snprintf(np.cur_fs, sizeof(np.cur_fs), "new");

    assign_existing_role(&np);
    if (np.role == PART_NONE) return;
    np.format = true; /* newly created partitions must be formatted */

    char sz_buf[32];
    snprintf(sz_buf, sizeof(sz_buf), "%lluM", (unsigned long long)gap.size_mib);
    if (!tui_prompt_text("New Partition Size", "Size (e.g. 8G, 4096M; max available in gap):", sz_buf, sizeof(sz_buf), false, false)) return;
    uint64_t req_mib = 0;
    if (!parse_size_mib(sz_buf, &req_mib)) {
        tui_modal_message("Invalid Size", "Use a number with optional M/G suffix.", NULL, true);
        return;
    }
    if (req_mib == 0 || req_mib > gap.size_mib) req_mib = gap.size_mib;
    if (req_mib < 64) {
        tui_modal_message("Too Small", "Partition must be at least 64 MiB.", NULL, true);
        return;
    }
    np.size_mib = req_mib;

    if (req_mib + 16 <= gap.size_mib) {
        /* Split the free gap: new partition followed by remaining free space */
        for (int i = cfg->part_count; i > idx + 1; i--) {
            cfg->parts[i] = cfg->parts[i - 1];
        }
        cfg->parts[idx] = np;
        cfg->parts[idx + 1] = gap;
        cfg->parts[idx + 1].start_mib = gap.start_mib + req_mib;
        cfg->parts[idx + 1].size_mib = gap.size_mib - req_mib;
        cfg->part_count++;
    } else {
        cfg->parts[idx] = np;
    }
}

static void auto_fill_free_gap(installer_cfg_t *cfg, int idx) {
    if (idx < 0 || idx >= cfg->part_count || !cfg->parts[idx].is_free) return;
    part_entry_t gap = cfg->parts[idx];

    char sz_buf[32];
    if (gap.size_mib >= 1024 && (gap.size_mib % 1024) == 0) {
        snprintf(sz_buf, sizeof(sz_buf), "%lluG", (unsigned long long)(gap.size_mib / 1024));
    } else {
        snprintf(sz_buf, sizeof(sz_buf), "%lluM", (unsigned long long)gap.size_mib);
    }
    char prompt_msg[96];
    snprintf(prompt_msg, sizeof(prompt_msg),
             "Size to use from %llu MiB free (e.g. 20G, 20480M):",
             (unsigned long long)gap.size_mib);
    if (!tui_prompt_text("Preset Space Size", prompt_msg, sz_buf, sizeof(sz_buf), false, false)) {
        return;
    }

    uint64_t alloc_mib = 0;
    if (!parse_size_mib(sz_buf, &alloc_mib)) {
        tui_modal_message("Invalid Size", "Use a number with optional M/G suffix.", NULL, true);
        return;
    }
    if (alloc_mib == 0 || alloc_mib > gap.size_mib) {
        alloc_mib = gap.size_mib;
    }
    if (alloc_mib < 1024) {
        tui_modal_message("Free Space Too Small",
                          "Allocate at least 1024 MiB (1 GiB) for a preset.",
                          NULL, true);
        return;
    }
    bool keep_rem = (alloc_mib + 16 <= gap.size_mib);
    if (!keep_rem) {
        alloc_mib = gap.size_mib;
    }

    bool has_esp = false;
    for (int i = 0; i < cfg->part_count; i++) {
        if (i == idx) continue;
        if (!cfg->parts[i].is_free && cfg->parts[i].role == PART_ESP) {
            has_esp = true;
            break;
        }
    }

    const part_scheme_t schemes[4] = {
        SCHEME_SINGLE_ROOT,
        SCHEME_ROOT_SWAP,
        SCHEME_ROOT_HOME,
        SCHEME_ROOT_HOME_SWAP,
    };
    const char *labels[4] = {
        has_esp ? "Single Root (/)" : "Single Root (ESP + /)",
        has_esp ? "Root + Swap (swap + /)" : "Root + Swap (ESP + swap + /)",
        has_esp ? "Separate /home (/ + /home)" : "Separate /home (ESP + / + /home)",
        has_esp ? "Root + /home + Swap (swap + / + /home)" : "Root + /home + Swap (ESP + swap + / + /home)",
    };

    int sel = 1; /* Default to Root + Swap (/home shares root space, like standard Linux) */
    int w = g_term_cols - 4;
    if (w > 56) w = 56;
    int h = 10;
    while (1) {
        int x = (g_term_cols - w) / 2;
        int y = (g_term_rows - h) / 2;
        tui_draw_box(y, x, h, w, "Auto-Split Free Space", C_BORDER, C_PANEL);
        if (alloc_mib < gap.size_mib) {
            tui_printf(y + 2, x + 3, C_MUTED, C_PANEL, 0,
                       "Using: %llu MiB of %llu MiB%s",
                       (unsigned long long)alloc_mib,
                       (unsigned long long)gap.size_mib,
                       has_esp ? " (keeping ESP)" : "");
        } else {
            tui_printf(y + 2, x + 3, C_MUTED, C_PANEL, 0,
                       "Gap: %llu MiB%s", (unsigned long long)alloc_mib,
                       has_esp ? " (keeping existing ESP)" : "");
        }
        for (int i = 0; i < 4; i++) {
            bool active = (i == sel);
            uint8_t bg = active ? C_SEL_BG : C_PANEL;
            uint8_t fg = active ? C_SEL_FG : C_TEXT;
            tui_fill_rect(y + 3 + i, x + 2, 1, w - 4, fg, bg, ' ');
            tui_put_str_n(y + 3 + i, x + 4, w - 8, fg, bg, active ? 1 : 0, labels[i]);
        }
        tui_put_str(y + h - 2, x + 3, C_MUTED, C_PANEL, 0,
                    "Up/Down/j/k: Move   Enter: Apply   Esc: Cancel");
        tui_flush();

        int k = tui_read_key();
        if (k == KEY_ESC) return;
        if (k == KEY_UP || k == 'k') sel = (sel + 3) % 4;
        else if (k == KEY_DOWN || k == 'j') sel = (sel + 1) % 4;
        else if (k == KEY_ENTER) break;
    }

    part_entry_t raw[MAX_PARTITIONS];
    int n_raw = 0;
    disks_init_preset(schemes[sel], alloc_mib * 1024ULL * 1024ULL, raw, &n_raw);

    part_entry_t add[MAX_PARTITIONS];
    int n_add = 0;
    uint64_t fixed_mib = 0;
    for (int i = 0; i < n_raw; i++) {
        if (has_esp && raw[i].role == PART_ESP) continue;
        add[n_add] = raw[i];
        fixed_mib += add[n_add].size_mib;
        n_add++;
    }
    if (n_add == 0) return;

    int total_insert = n_add + (keep_rem ? 1 : 0);
    if (cfg->part_count - 1 + total_insert > MAX_PARTITIONS) {
        tui_modal_message("Maximum Entries", "Too many partition entries.", NULL, true);
        return;
    }

    uint64_t rem_mib = (alloc_mib > fixed_mib) ? (alloc_mib - fixed_mib) : 0;
    if (rem_mib < 512) {
        tui_modal_message("Free Space Too Small",
                          "Not enough free space for this preset (need >= 512 MiB for fill partition).",
                          NULL, true);
        return;
    }

    uint64_t cur_start = gap.start_mib;
    uint64_t gap_end = gap.start_mib + alloc_mib;
    for (int i = 0; i < n_add; i++) {
        uint64_t sz = (add[i].size_mib == 0) ? (gap_end - cur_start) : add[i].size_mib;
        add[i].start_mib = cur_start;
        add[i].size_mib = sz;
        add[i].existing = false;
        add[i].is_free = false;
        add[i].format = true;
        snprintf(add[i].cur_fs, sizeof(add[i].cur_fs), "new");
        cur_start += sz;
    }

    int shift = total_insert - 1;
    if (shift > 0) {
        for (int i = cfg->part_count - 1; i > idx; i--) {
            cfg->parts[i + shift] = cfg->parts[i];
        }
    }
    for (int i = 0; i < n_add; i++) {
        cfg->parts[idx + i] = add[i];
    }
    if (keep_rem) {
        cfg->parts[idx + n_add] = gap;
        cfg->parts[idx + n_add].start_mib = gap.start_mib + alloc_mib;
        cfg->parts[idx + n_add].size_mib = gap.size_mib - alloc_mib;
    }
    cfg->part_count += shift;
}

static void edit_existing_partitions(installer_cfg_t *cfg, const disk_t *d) {
    int sel = 0;
    int scroll = 0;
    while (1) {
        int total_rows = cfg->part_count + 1;
        int w = g_term_cols - 4;
        if (w > 78) w = 78;
        int visible = total_rows < 10 ? total_rows : 10;
        if (visible < 4) visible = 4;
        int h = visible + 7;
        int x = (g_term_cols - w) / 2;
        int y = (g_term_rows - h) / 2;

        if (sel >= total_rows) sel = total_rows - 1;
        if (sel < 0) sel = 0;
        if (sel < scroll) scroll = sel;
        if (sel >= scroll + visible) scroll = sel - visible + 1;
        if (scroll < 0) scroll = 0;

        tui_draw_chrome("Existing Partitions",
                        "Enter: Role/Fill  a: Add  p: Preset  f: Format  z: Shrink  d: Del  w: Wipe  s: Save");
        tui_draw_box(y, x, h, w, "Non-Destructive Partition Assignment", C_BORDER, C_PANEL);

        char disk_sz[24];
        disks_format_size(d->size_bytes, disk_sz, sizeof(disk_sz));
        tui_printf(y + 1, x + 3, C_ACCENT, C_PANEL, 1,
                   "Disk: %s (%s) - Preserved unless marked Format=Yes",
                   d->dev_path, disk_sz);

        tui_put_str(y + 3, x + 3, C_MUTED, C_PANEL, 1,
                    "Part/Gap         Cur FS    Mountpoint       Format  Size");

        for (int r = 0; r < visible && scroll + r < total_rows; r++) {
            int i = scroll + r;
            bool active = (i == sel);
            uint8_t bg = active ? C_SEL_BG : C_PANEL;

            if (i == cfg->part_count) {
                uint8_t fg = active ? C_SEL_FG : C_ERR;
                tui_fill_rect(y + 4 + r, x + 2, 1, w - 4, fg, bg, ' ');
                tui_put_str_n(y + 4 + r, x + 3, w - 6, fg, bg, 1,
                              "[WIPE ENTIRE DISK]  Choose guided / custom scheme (erases all data)");
                continue;
            }

            part_entry_t *p = &cfg->parts[i];
            uint8_t fg = active ? C_SEL_FG : (p->is_free ? C_OK : (p->role == PART_NONE ? C_MUTED : C_TEXT));

            const char *name = p->is_free ? "[FREE SPACE]" :
                               (p->existing ? p->dev_path : "[NEW PART]");
            const char *fmt_s = p->is_free ? "-" :
                                (p->role == PART_NONE ? "-" : (p->format ? "Yes" : "No"));

            char sz_str[32];
            if (p->size_mib >= 1024 && (p->size_mib % 1024) == 0) {
                snprintf(sz_str, sizeof(sz_str), "%llu GiB", (unsigned long long)(p->size_mib / 1024));
            } else {
                snprintf(sz_str, sizeof(sz_str), "%llu MiB", (unsigned long long)p->size_mib);
            }

            tui_fill_rect(y + 4 + r, x + 2, 1, w - 4, fg, bg, ' ');
            tui_printf(y + 4 + r, x + 3, fg, bg, active ? 1 : 0,
                       "%-15.15s  %-8.8s  %-15.15s  %-6s  %s",
                       name, p->cur_fs, p->mountpoint, fmt_s, sz_str);
        }

        tui_put_str_n(y + h - 2, x + 3, w - 6, C_MUTED, C_PANEL, 0,
                      "Assign ESP + Root (Format=Yes). 's': Save  'w': Full Wipe  'r': Rescan");
        tui_flush();

        int k = tui_read_key();
        if (k == KEY_UP || k == 'k') {
            sel = (sel - 1 + total_rows) % total_rows;
        } else if (k == KEY_DOWN || k == 'j') {
            sel = (sel + 1) % total_rows;
        } else if (k == KEY_ENTER && sel == cfg->part_count) {
            pick_partition_scheme(cfg, d, true);
            if (cfg->wipe_disk) return;
        } else if ((k == KEY_ENTER || k == 'm') && sel < cfg->part_count) {
            if (cfg->parts[sel].is_free) {
                if (k == KEY_ENTER) {
                    auto_fill_free_gap(cfg, sel);
                } else {
                    create_in_free_gap(cfg, sel);
                }
            } else {
                assign_existing_role(&cfg->parts[sel]);
                if (!cfg->parts[sel].existing) cfg->parts[sel].format = true;
            }
        } else if (k == 'a' && sel < cfg->part_count) {
            if (!cfg->parts[sel].is_free) {
                tui_modal_message("Select Free Space", "Move cursor to a [FREE SPACE] row and press 'a'.", NULL, false);
            } else {
                create_in_free_gap(cfg, sel);
            }
        } else if (k == 'p' && sel < cfg->part_count) {
            if (!cfg->parts[sel].is_free) {
                tui_modal_message("Select Free Space", "Move cursor to a [FREE SPACE] row and press 'p'.", NULL, false);
            } else {
                auto_fill_free_gap(cfg, sel);
            }
        } else if ((k == KEY_SPACE || k == 'f') && sel < cfg->part_count) {
            part_entry_t *p = &cfg->parts[sel];
            if (!p->is_free && p->role != PART_NONE && p->existing) {
                if (p->role == PART_ROOT) {
                    tui_modal_message("Format Required", "Root (/) partition must be formatted.", NULL, false);
                } else {
                    p->format = !p->format;
                }
            }
        } else if (k == 'z' && sel < cfg->part_count) {
            part_entry_t *p = &cfg->parts[sel];
            if (!p->existing || p->is_free) {
                tui_modal_message("Select Existing Partition", "Move cursor to an existing partition to shrink it.", NULL, false);
            } else {
                char sz_buf[32] = {0};
                snprintf(sz_buf, sizeof(sz_buf), "%lluM", (unsigned long long)(p->size_mib / 2));
                if (tui_prompt_text("Shrink Partition", "New smaller size (e.g. 4G, 4096M):", sz_buf, sizeof(sz_buf), false, false)) {
                    uint64_t new_mib = 0;
                    if (!parse_size_mib(sz_buf, &new_mib) || new_mib == 0) {
                        tui_modal_message("Invalid Size", "Use a number with optional M/G suffix.", NULL, true);
                    } else {
                        char msg[128];
                        snprintf(msg, sizeof(msg), "Shrink %s from %llu MiB to %llu MiB?",
                                 p->dev_path, (unsigned long long)p->size_mib, (unsigned long long)new_mib);
                        if (tui_modal_confirm("Confirm Partition Shrink", msg, "A [FREE SPACE] gap will be created after it.", true)) {
                            char err[160] = {0};
                            if (disks_shrink_partition(d, p, new_mib, err, sizeof(err)) != 0) {
                                tui_modal_message("Shrink Failed", err, NULL, true);
                            } else {
                                cfg->part_count = disks_scan_partitions(d, cfg->parts, MAX_PARTITIONS);
                                if (sel >= cfg->part_count) sel = cfg->part_count > 0 ? cfg->part_count - 1 : 0;
                            }
                        }
                    }
                }
            }
        } else if (k == 'd' && sel < cfg->part_count) {
            part_entry_t *p = &cfg->parts[sel];
            if (p->existing) {
                if (tui_modal_confirm("Delete Existing Partition",
                                      "PERMANENTLY delete this partition from the disk?",
                                      p->dev_path, true)) {
                    if (disks_delete_partition(d, p->part_num) == 0) {
                        cfg->part_count = disks_scan_partitions(d, cfg->parts, MAX_PARTITIONS);
                        if (sel >= cfg->part_count) sel = cfg->part_count > 0 ? cfg->part_count - 1 : 0;
                    }
                }
            } else if (!p->is_free) {
                /* Revert uncommitted new partition back to free space */
                p->is_free = true;
                p->role = PART_NONE;
                p->fs = FS_OTHER;
                p->format = false;
                snprintf(p->cur_fs, sizeof(p->cur_fs), "free");
                snprintf(p->mountpoint, sizeof(p->mountpoint), "[FREE SPACE]");
            }
        } else if (k == 'r') {
            cfg->part_count = disks_scan_partitions(d, cfg->parts, MAX_PARTITIONS);
            if (sel >= cfg->part_count) sel = cfg->part_count > 0 ? cfg->part_count - 1 : 0;
        } else if (k == 'w') {
            pick_partition_scheme(cfg, d, true);
            if (cfg->wipe_disk) return;
        } else if (k == 's' || k == KEY_ESC) {
            char err[160] = {0};
            if (disks_validate_parts(cfg->parts, cfg->part_count, d->size_bytes, 0, false, err, sizeof(err))) {
                return;
            }
            if (k == KEY_ESC) {
                if (tui_modal_confirm("Incomplete Assignment", err,
                                      "Return to menu anyway? (Install requires ESP + /)", false)) {
                    return;
                }
            } else {
                tui_modal_message("Invalid Partition Assignment", err, NULL, true);
            }
        }
    }
}

static void pick_partition_scheme(installer_cfg_t *cfg, const disk_t *d, bool from_existing) {
    int sel = from_existing ? 0 : (int)cfg->part_scheme;
    const int count = 6;
    int w = g_term_cols - 4;
    if (w > 54) w = 54;
    int h = count + 5;
    while (1) {
        int x = (g_term_cols - w) / 2;
        int y = (g_term_rows - h) / 2;
        tui_draw_chrome("Partition Layout", "Up/Down/j/k: Move   Enter: Select   e: Customize   Esc: Back");
        tui_draw_box(y, x, h, w, "Choose Partition Division Scheme", C_BORDER, C_PANEL);

        char sz[24];
        disks_format_size(d->size_bytes, sz, sizeof(sz));
        tui_printf(y + 1, x + 3, C_MUTED, C_PANEL, 0, "Target: %s (%s)", d->dev_path, sz);

        for (int i = 0; i < count; i++) {
            bool active = (i == sel);
            uint8_t bg = active ? C_SEL_BG : C_PANEL;
            uint8_t fg = active ? C_SEL_FG : C_TEXT;
            tui_fill_rect(y + 3 + i, x + 2, 1, w - 4, fg, bg, ' ');
            tui_put_str_n(y + 3 + i, x + 3, w - 6, fg, bg, active ? 1 : 0,
                          disks_scheme_name((part_scheme_t)i));
        }
        tui_flush();

        int k = tui_read_key();
        if (k == KEY_ESC) return;
        if (k == KEY_UP || k == 'k') sel = (sel - 1 + count) % count;
        else if (k == KEY_DOWN || k == 'j') sel = (sel + 1) % count;
        else if (k == 'e') {
            if (sel == SCHEME_EXISTING) {
                cfg->part_scheme = SCHEME_EXISTING;
                cfg->wipe_disk = false;
                if (!from_existing) {
                    cfg->part_count = disks_scan_partitions(d, cfg->parts, MAX_PARTITIONS);
                    if (cfg->part_count == 0) {
                        tui_modal_message("No Partitions", "No partition table found. Use a Guided or Custom wipe scheme.", NULL, true);
                        continue;
                    }
                    edit_existing_partitions(cfg, d);
                }
                return;
            }
            if (sel < SCHEME_CUSTOM) {
                disks_init_preset((part_scheme_t)sel, d->size_bytes, cfg->parts, &cfg->part_count);
            }
            cfg->part_scheme = SCHEME_CUSTOM;
            cfg->wipe_disk = true;
            edit_partitions(cfg, d);
            return;
        } else if (k == KEY_ENTER) {
            cfg->part_scheme = (part_scheme_t)sel;
            if (cfg->part_scheme == SCHEME_EXISTING) {
                cfg->wipe_disk = false;
                if (!from_existing) {
                    cfg->part_count = disks_scan_partitions(d, cfg->parts, MAX_PARTITIONS);
                    if (cfg->part_count == 0) {
                        tui_modal_message("No Partitions", "No partition table found. Use a Guided or Custom wipe scheme.", NULL, true);
                        continue;
                    }
                    edit_existing_partitions(cfg, d);
                }
            } else if (cfg->part_scheme == SCHEME_CUSTOM) {
                cfg->wipe_disk = true;
                if (cfg->part_count <= 0 || !from_existing) {
                    disks_init_preset(SCHEME_SINGLE_ROOT, d->size_bytes, cfg->parts, &cfg->part_count);
                }
                edit_partitions(cfg, d);
            } else {
                cfg->wipe_disk = true;
                disks_init_preset(cfg->part_scheme, d->size_bytes, cfg->parts, &cfg->part_count);
            }
            return;
        }
    }
}

void open_disk_partitions(installer_cfg_t *cfg, const disk_t *d, bool rescan) {
    if (rescan) {
        part_entry_t scanned[MAX_PARTITIONS];
        int n = disks_scan_partitions(d, scanned, MAX_PARTITIONS);
        if (n > 0) {
            cfg->part_scheme = SCHEME_EXISTING;
            cfg->wipe_disk = false;
            memcpy(cfg->parts, scanned, (size_t)n * sizeof(part_entry_t));
            cfg->part_count = n;
            edit_existing_partitions(cfg, d);
            return;
        }
        /* No partition table on disk yet: offer guided/custom layouts */
        cfg->part_scheme = SCHEME_ROOT_SWAP;
        cfg->wipe_disk = true;
        disks_init_preset(SCHEME_ROOT_SWAP, d->size_bytes, cfg->parts, &cfg->part_count);
        pick_partition_scheme(cfg, d, false);
        return;
    }

    if (!cfg->wipe_disk) {
        if (cfg->part_count <= 0) {
            open_disk_partitions(cfg, d, true);
        } else {
            edit_existing_partitions(cfg, d);
        }
    } else {
        pick_partition_scheme(cfg, d, false);
    }
}
