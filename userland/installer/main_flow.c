#include "main_internal.h"

static disk_t g_disks[MAX_DISKS];
static int g_disk_count = 0;

static const char *desktop_name(desktop_choice_t d) {
    switch (d) {
        case DE_PLASMA:  return "KDE Plasma 6";
        case DE_XFCE4:   return "XFCE 4";
        case DE_ICEWM:   return "IceWM";
        case DE_CINNAMON: return "Cinnamon";
        case DE_CONSOLE: return "Console only";
        default:         return "Unknown";
    }
}

static void pick_disk(installer_cfg_t *cfg) {
    g_disk_count = disks_scan(g_disks, MAX_DISKS);
    if (g_disk_count == 0) {
        tui_modal_message("No Disks Found", "No block devices were detected in /sys/block.", NULL, true);
        return;
    }

    int sel = (cfg->disk_idx >= 0 && cfg->disk_idx < g_disk_count) ? cfg->disk_idx : 0;
    int w = g_term_cols - 4;
    if (w > 66) w = 66;
    int h = g_disk_count + 5;
    if (h > g_term_rows - 4) h = g_term_rows - 4;

    while (1) {
        int x = (g_term_cols - w) / 2;
        int y = (g_term_rows - h) / 2;
        tui_draw_chrome("Disk Configuration", "Up/Down/j/k: Move   Enter: Select Disk   r: Rescan   Esc: Back");
        tui_draw_box(y, x, h, w, "Select Target Block Device", C_BORDER, C_PANEL);

        tui_put_str(y + 2, x + 3, C_MUTED, C_PANEL, 1, "Device          Size        Model                 Status");
        for (int i = 0; i < g_disk_count && i < h - 4; i++) {
            bool active = (i == sel);
            uint8_t bg = active ? C_SEL_BG : C_PANEL;
            uint8_t fg = g_disks[i].is_live_media ? C_ERR : (active ? C_SEL_FG : C_TEXT);
            char sz[24];
            disks_format_size(g_disks[i].size_bytes, sz, sizeof(sz));

            tui_fill_rect(y + 3 + i, x + 2, 1, w - 4, fg, bg, ' ');
            tui_printf(y + 3 + i, x + 3, fg, bg, active ? 1 : 0,
                       "%-14s  %-10s  %-20.20s  %s",
                       g_disks[i].dev_path, sz, g_disks[i].model,
                       g_disks[i].is_live_media ? "[LIVE MEDIA]" : "Available");
        }
        tui_flush();

        int k = tui_read_key();
        if (k == KEY_ESC) return;
        if (k == 'r') {
            g_disk_count = disks_scan(g_disks, MAX_DISKS);
            if (sel >= g_disk_count) sel = g_disk_count > 0 ? g_disk_count - 1 : 0;
        } else if (k == KEY_UP || k == 'k') {
            sel = (sel - 1 + g_disk_count) % g_disk_count;
        } else if (k == KEY_DOWN || k == 'j') {
            sel = (sel + 1) % g_disk_count;
        } else if (k == KEY_ENTER) {
            if (g_disks[sel].is_live_media) {
                tui_modal_message("Protected Disk",
                                  "Cannot install onto the active live media mounted on /.",
                                  g_disks[sel].dev_path, true);
                continue;
            }
            bool changed = (cfg->disk_idx != sel);
            cfg->disk_idx = sel;
            open_disk_partitions(cfg, &g_disks[sel], changed || cfg->part_count <= 0);
            return;
        }
    }
}

static bool desktop_available(desktop_choice_t d) {
    switch (d) {
        case DE_PLASMA:
            return access("/usr/bin/startplasma-x11", X_OK) == 0 ||
                   access("/usr/bin/startplasma-wayland", X_OK) == 0;
        case DE_XFCE4:   return access("/usr/bin/startxfce4", X_OK) == 0;
        case DE_ICEWM:   return access("/usr/bin/icewm", X_OK) == 0;
        case DE_CINNAMON: return access("/usr/bin/cinnamon-session", X_OK) == 0;
        case DE_CONSOLE: return true;
        default:         return false;
    }
}

static void pick_desktop(installer_cfg_t *cfg) {
    desktop_choice_t avail[DE_COUNT];
    int count = 0;
    int sel = 0;
    for (int i = 0; i < DE_COUNT; i++) {
        desktop_choice_t d = (desktop_choice_t)i;
        if (desktop_available(d)) {
            if (d == cfg->desktop) sel = count;
            avail[count++] = d;
        }
    }
    int w = g_term_cols - 4;
    if (w > 40) w = 40;
    int h = count + 4;
    while (1) {
        int x = (g_term_cols - w) / 2;
        int y = (g_term_rows - h) / 2;
        tui_draw_chrome("Desktop Environment", "Up/Down/j/k: Move   Enter: Select   Esc: Back");
        tui_draw_box(y, x, h, w, "Select Default Session", C_BORDER, C_PANEL);

        for (int i = 0; i < count; i++) {
            bool active = (i == sel);
            uint8_t bg = active ? C_SEL_BG : C_PANEL;
            uint8_t fg = active ? C_SEL_FG : C_TEXT;
            tui_fill_rect(y + 2 + i, x + 2, 1, w - 4, fg, bg, ' ');
            tui_printf(y + 2 + i, x + 4, fg, bg, active ? 1 : 0, "%s", desktop_name(avail[i]));
        }
        tui_flush();

        int k = tui_read_key();
        if (k == KEY_ESC) return;
        if (k == KEY_UP || k == 'k') sel = (sel - 1 + count) % count;
        else if (k == KEY_DOWN || k == 'j') sel = (sel + 1) % count;
        else if (k == KEY_ENTER) {
            cfg->desktop = avail[sel];
            return;
        }
    }
}

static void edit_user_account(installer_cfg_t *cfg) {
    char uname[32], fname[64], pw[64], pw2[64];
    snprintf(uname, sizeof(uname), "%s", cfg->username);
    snprintf(fname, sizeof(fname), "%s", cfg->fullname);
    snprintf(pw, sizeof(pw), "%s", cfg->user_password);
    snprintf(pw2, sizeof(pw2), "%s", cfg->user_password);

    if (!tui_prompt_text("User Account", "Username (lowercase, no spaces):", uname, sizeof(uname), false, false)) return;
    char orig_uname[32];
    snprintf(orig_uname, sizeof(orig_uname), "%s", uname);
    for (size_t i = 0; uname[i]; i++) {
        if (!isalnum((unsigned char)uname[i]) && uname[i] != '_' && uname[i] != '-') {
            tui_modal_message("Invalid Username", "Use only letters, digits, '_' or '-'.", NULL, true);
            return;
        }
        uname[i] = (char)tolower((unsigned char)uname[i]);
    }
    if (strcmp(fname, "AvoryOS User") == 0 && strcmp(orig_uname, "avory") != 0) {
        snprintf(fname, sizeof(fname), "%s", orig_uname);
    }
    tui_prompt_text("User Account", "Full Name (optional):", fname, sizeof(fname), false, true);
    if (!tui_prompt_text("User Password", "Password for user:", pw, sizeof(pw), true, true)) return;
    if (pw[0]) {
        if (!tui_prompt_text("User Password", "Confirm password:", pw2, sizeof(pw2), true, false)) return;
        if (strcmp(pw, pw2) != 0) {
            tui_modal_message("Password Mismatch", "The two passwords did not match.", NULL, true);
            return;
        }
    }
    snprintf(cfg->username, sizeof(cfg->username), "%s", uname);
    snprintf(cfg->fullname, sizeof(cfg->fullname), "%s", fname);
    snprintf(cfg->user_password, sizeof(cfg->user_password), "%s", pw);
}

static void edit_root_password(installer_cfg_t *cfg) {
    char pw[64] = {0}, pw2[64] = {0};
    if (!tui_prompt_text("Root Password", "Enter new root password (leave empty to skip):", pw, sizeof(pw), true, true)) return;
    if (pw[0]) {
        if (!tui_prompt_text("Root Password", "Confirm root password:", pw2, sizeof(pw2), true, false)) return;
        if (strcmp(pw, pw2) != 0) {
            tui_modal_message("Password Mismatch", "The two passwords did not match.", NULL, true);
            return;
        }
    }
    snprintf(cfg->root_password, sizeof(cfg->root_password), "%s", pw);
}

/* Live installation progress & log tail state */
#define LOG_TAIL_LINES 10
typedef struct {
    int pct;
    char stage[128];
    char lines[LOG_TAIL_LINES][128];
} prog_state_t;

static void on_install_progress(int pct, const char *stage, const char *log_line, void *ctx) {
    prog_state_t *st = (prog_state_t *)ctx;
    st->pct = pct;
    if (stage && stage[0]) {
        snprintf(st->stage, sizeof(st->stage), "%s", stage);
    }
    if (log_line && log_line[0]) {
        for (int i = 0; i < LOG_TAIL_LINES - 1; i++) {
            memcpy(st->lines[i], st->lines[i + 1], sizeof(st->lines[i]));
        }
        snprintf(st->lines[LOG_TAIL_LINES - 1], sizeof(st->lines[0]), "%s", log_line);
    }

    int w = g_term_cols - 4;
    if (w > 76) w = 76;
    int h = 18;
    int x = (g_term_cols - w) / 2;
    int y = (g_term_rows - h) / 2;

    tui_draw_chrome("Installing AvoryOS", "Please wait...  Log: " LOG_PATH);
    tui_draw_box(y, x, h, w, "Installation Progress", C_ACCENT, C_PANEL);

    tui_printf(y + 2, x + 3, C_BRIGHT, C_PANEL, 1, "%3d%%  %s", st->pct, st->stage);

    int bar_w = w - 6;
    int filled = (bar_w * st->pct) / 100;
    for (int i = 0; i < bar_w; i++) {
        tui_put_cell(y + 3, x + 3 + i, i < filled ? C_ACCENT : C_BORDER, C_PANEL, 0,
                     i < filled ? 0x2588 : 0x2591);
    }

    tui_put_str(y + 5, x + 3, C_MUTED, C_PANEL, 0, "Recent output:");
    for (int i = 0; i < LOG_TAIL_LINES; i++) {
        tui_put_str_n(y + 6 + i, x + 3, w - 6, C_TEXT, C_PANEL, 0, st->lines[i]);
    }
    tui_flush();
}

static bool run_install_flow(installer_cfg_t *cfg) {
    if (cfg->disk_idx < 0 || cfg->disk_idx >= g_disk_count) {
        tui_modal_message("Missing Disk", "Please select a target disk first.", NULL, true);
        return false;
    }

    disk_t *d = &g_disks[cfg->disk_idx];
    if (cfg->part_count <= 0) {
        if (cfg->wipe_disk) {
            disks_init_preset(cfg->part_scheme, d->size_bytes, cfg->parts, &cfg->part_count);
        } else {
            tui_modal_message("No Partitions Configured",
                              "Please assign ESP (/boot/efi) and Root (/) in Partition layout first.",
                              NULL, true);
            return false;
        }
    }

    char part_err[160] = {0};
    if (!disks_validate_parts(cfg->parts, cfg->part_count, d->size_bytes, 0, cfg->wipe_disk,
                              part_err, sizeof(part_err))) {
        tui_modal_message("Invalid Partition Layout", part_err,
                          "Open Partition layout to configure partitions.", true);
        return false;
    }

    char sz[24], warn_line[128], layout_line[160], summary[128];
    disks_format_size(d->size_bytes, sz, sizeof(sz));
    if (cfg->wipe_disk) {
        snprintf(warn_line, sizeof(warn_line), "ALL DATA ON %s (%s, %s) WILL BE ERASED!", d->dev_path, sz, d->model);
    } else {
        snprintf(warn_line, sizeof(warn_line), "Non-destructive install on %s (%s): only selected/formatted parts change.", d->dev_path, sz);
    }
    disks_format_part_summary(cfg->parts, cfg->part_count, summary, sizeof(summary));
    snprintf(layout_line, sizeof(layout_line), "Layout: %s", summary);

    const char *title = cfg->dry_run ? "Confirm Dry-Run" :
                        (cfg->wipe_disk ? "Confirm Disk Wipe" : "Confirm Non-Destructive Install");
    if (!tui_modal_confirm(title,
                           warn_line,
                           layout_line,
                           !cfg->dry_run)) {
        return false;
    }

    prog_state_t st;
    memset(&st, 0, sizeof(st));
    char err_buf[256] = {0};

    int rc = install_system(cfg, d, on_install_progress, &st, err_buf, sizeof(err_buf));
    if (rc != 0) {
        tui_modal_message("Installation Failed", err_buf[0] ? err_buf : "See " LOG_PATH,
                          "Target filesystems have been unmounted.", true);
        return false;
    }

    /* Post-install menu */
    int sel = 0;
    const char *btns[3] = {"Reboot Now", "Chroot Shell", "Exit Installer"};
    int w = g_term_cols - 4;
    if (w > 60) w = 60;
    int h = 10;
    while (1) {
        int x = (g_term_cols - w) / 2;
        int y = (g_term_rows - h) / 2;
        tui_draw_chrome("Complete", "Left/Right: Select   Enter: Run");
        tui_draw_box(y, x, h, w, "Installation Complete", C_OK, C_PANEL);
        tui_put_str(y + 2, x + 3, C_OK, C_PANEL, 1, "AvoryOS has been installed successfully.");
        tui_put_str(y + 4, x + 3, C_TEXT, C_PANEL, 0, "Remove live installation media before rebooting.");
        tui_put_str(y + 5, x + 3, C_MUTED, C_PANEL, 0, "Full log saved to " LOG_PATH);

        for (int i = 0; i < 3; i++) {
            tui_draw_button(y + h - 2, x + 3 + i * 18, btns[i], sel == i, false);
        }
        tui_flush();

        int k = tui_read_key();
        if (k == KEY_LEFT || k == KEY_BACKTAB) sel = (sel + 2) % 3;
        else if (k == KEY_RIGHT || k == KEY_TAB) sel = (sel + 1) % 3;
        else if (k == KEY_ENTER) {
            if (sel == 1 && !cfg->dry_run) {
                tui_restore();
                printf("\n[*] Entering chroot in %s (type 'exit' to return)...\n", TARGET_MOUNT);
                install_enter_chroot();
                tui_init();
                continue;
            }
            if (!cfg->dry_run) install_unmount_target();
            if (sel == 0) {
                tui_restore();
                sync();
                execlp("reboot", "reboot", (char *)NULL);
                exit(0);
            }
            return true;
        }
    }
}

int main(int argc, char **argv) {
    installer_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.keymap, sizeof(cfg.keymap), "us");
    snprintf(cfg.timezone, sizeof(cfg.timezone), "UTC");
    snprintf(cfg.hostname, sizeof(cfg.hostname), "avoryos");
    cfg.enable_dhcp = true;
    cfg.disk_idx = -1;
    cfg.part_scheme = SCHEME_EXISTING;
    cfg.wipe_disk = false;
    snprintf(cfg.username, sizeof(cfg.username), "avory");
    snprintf(cfg.fullname, sizeof(cfg.fullname), "AvoryOS User");
    if (desktop_available(DE_PLASMA)) {
        cfg.desktop = DE_PLASMA;
    } else if (desktop_available(DE_CINNAMON)) {
        cfg.desktop = DE_CINNAMON;
    } else if (desktop_available(DE_XFCE4)) {
        cfg.desktop = DE_XFCE4;
    } else if (desktop_available(DE_ICEWM)) {
        cfg.desktop = DE_ICEWM;
    } else {
        cfg.desktop = DE_CONSOLE;
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("AvoryOS Installer v%s\n"
                   "Usage: %s [--dry-run] [-h|--help] [-v|--version]\n",
                   INSTALLER_VERSION, argv[0]);
            return 0;
        }
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printf("avory-installer %s\n", INSTALLER_VERSION);
            return 0;
        }
        if (strcmp(argv[i], "--dry-run") == 0) {
            cfg.dry_run = true;
        }
    }

    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "avory-installer: interactive TTY required.\n");
        return 1;
    }

    g_disk_count = disks_scan(g_disks, MAX_DISKS);
    tui_init();

    const char *items[] = {
        "Keyboard layout",
        "Timezone",
        "Network configuration",
        "Disk configuration",
        "Partition layout",
        "Hostname",
        "Root password",
        "User account",
        "Desktop environment",
        "Install",
        "Abort",
    };
    const int n_items = 11;
    int sel = 0;

    while (1) {
        int w = g_term_cols - 4;
        if (w > 66) w = 66;
        int h = n_items + 5;
        int x = (g_term_cols - w) / 2;
        int y = (g_term_rows - h) / 2;

        tui_draw_chrome(cfg.dry_run ? "DRY-RUN MODE" : "Guided Setup",
                        "Up/Down/j/k: Navigate   Enter: Edit/Run   q: Quit");
        tui_draw_box(y, x, h, w, "AvoryOS Installation Menu", C_BORDER, C_PANEL);

        for (int i = 0; i < n_items; i++) {
            int ry = y + 2 + i + (i >= 9 ? 1 : 0);
            bool active = (i == sel);
            uint8_t bg = active ? C_SEL_BG : C_PANEL;
            uint8_t fg = active ? C_SEL_FG : C_TEXT;

            if (i == 9) {
                for (int c = x + 2; c < x + w - 2; c++) {
                    tui_put_cell(y + 11, c, C_BORDER, C_PANEL, 0, 0x2500);
                }
            }

            tui_fill_rect(ry, x + 2, 1, w - 4, fg, bg, ' ');

            char val[96] = {0};
            uint8_t val_fg = active ? C_SEL_FG : C_MUTED;
            if (i == 0) {
                snprintf(val, sizeof(val), "%s", cfg.keymap);
                val_fg = active ? C_SEL_FG : C_OK;
            } else if (i == 1) {
                snprintf(val, sizeof(val), "%s", cfg.timezone);
                val_fg = active ? C_SEL_FG : C_OK;
            } else if (i == 2) {
                snprintf(val, sizeof(val), "%s", cfg.enable_dhcp ? "Automatic (DHCP)" : "Manual");
                val_fg = active ? C_SEL_FG : C_OK;
            } else if (i == 3) {
                if (cfg.disk_idx >= 0 && cfg.disk_idx < g_disk_count) {
                    char sz[24];
                    disks_format_size(g_disks[cfg.disk_idx].size_bytes, sz, sizeof(sz));
                    snprintf(val, sizeof(val), "%s (%s)", g_disks[cfg.disk_idx].dev_path, sz);
                    val_fg = active ? C_SEL_FG : C_OK;
                } else {
                    snprintf(val, sizeof(val), "[not selected]");
                    val_fg = active ? C_SEL_FG : C_WARN;
                }
            } else if (i == 4) {
                if (cfg.disk_idx >= 0 && cfg.disk_idx < g_disk_count) {
                    int active_parts = 0;
                    for (int pi = 0; pi < cfg.part_count; pi++) {
                        if (!cfg.parts[pi].is_free && cfg.parts[pi].role != PART_NONE) active_parts++;
                    }
                    if (!cfg.wipe_disk && active_parts == 0) {
                        snprintf(val, sizeof(val), "[assign partitions]");
                        val_fg = active ? C_SEL_FG : C_WARN;
                    } else {
                        disks_format_part_summary(cfg.parts, cfg.part_count, val, sizeof(val));
                        val_fg = active ? C_SEL_FG : C_OK;
                    }
                } else {
                    snprintf(val, sizeof(val), "[select disk first]");
                    val_fg = active ? C_SEL_FG : C_MUTED;
                }
            } else if (i == 5) {
                snprintf(val, sizeof(val), "%s", cfg.hostname);
                val_fg = active ? C_SEL_FG : C_OK;
            } else if (i == 6) {
                snprintf(val, sizeof(val), "%s", cfg.root_password[0] ? "[password set]" : "[not set]");
                val_fg = active ? C_SEL_FG : (cfg.root_password[0] ? C_OK : C_MUTED);
            } else if (i == 7) {
                snprintf(val, sizeof(val), "%s%s", cfg.username,
                         cfg.user_password[0] ? " (password set)" : " (no password)");
                val_fg = active ? C_SEL_FG : C_OK;
            } else if (i == 8) {
                snprintf(val, sizeof(val), "%s", desktop_name(cfg.desktop));
                val_fg = active ? C_SEL_FG : C_OK;
            } else if (i == 9) {
                fg = active ? C_SEL_FG : C_ACCENT;
            } else if (i == 10) {
                fg = active ? C_SEL_FG : C_ERR;
            }

            tui_put_str(ry, x + 3, fg, bg, (active || i >= 9) ? 1 : 0, items[i]);
            if (val[0]) {
                tui_put_str_n(ry, x + 26, w - 29, val_fg, bg, 0, val);
            }
        }
        tui_flush();

        int k = tui_read_key();
        if (k == 'q' || k == KEY_ESC) break;
        if (k == KEY_UP || k == 'k') sel = (sel - 1 + n_items) % n_items;
        else if (k == KEY_DOWN || k == 'j') sel = (sel + 1) % n_items;
        else if (k == KEY_ENTER) {
            switch (sel) {
                case 0: pick_keymap(&cfg); break;
                case 1: pick_timezone(&cfg); break;
                case 2: pick_network(&cfg); break;
                case 3: pick_disk(&cfg); break;
                case 4:
                    if (cfg.disk_idx < 0 || cfg.disk_idx >= g_disk_count) {
                        tui_modal_message("No Disk Selected", "Please select a target disk first.", NULL, true);
                    } else {
                        open_disk_partitions(&cfg, &g_disks[cfg.disk_idx], false);
                    }
                    break;
                case 5: tui_prompt_text("Hostname", "System hostname:", cfg.hostname, sizeof(cfg.hostname), false, false); break;
                case 6: edit_root_password(&cfg); break;
                case 7: edit_user_account(&cfg); break;
                case 8: pick_desktop(&cfg); break;
                case 9:
                    if (run_install_flow(&cfg)) goto done;
                    break;
                case 10: goto done;
            }
        }
    }

done:
    tui_restore();
    return 0;
}
