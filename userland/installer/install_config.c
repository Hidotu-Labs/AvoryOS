#include "install_internal.h"

/* AvoryOS Minimal: BusyBox init with its own inittab (no /etc/init.d/rcS)
 * that starts SDDM itself. */
static bool target_is_minimal(void) {
    if (access(TARGET_MOUNT "/etc/init.d/rcS", X_OK) == 0)
        return false;
    FILE *f = fopen(TARGET_MOUNT "/etc/inittab", "r");
    if (!f)
        return false;
    char line[512];
    bool found = false;
    while (!found && fgets(line, sizeof(line), f))
        found = line[0] != '#' && (strstr(line, "/usr/bin/sddm") != NULL ||
                                  strstr(line, "/usr/local/bin/avory-sddm-busybox") != NULL);
    fclose(f);
    return found;
}

static void add_user_to_group(const char *group_path, const char *group_name,
                              const char *user) {
    char line[1024];
    if (!find_colon_db_line(group_path, group_name, line, sizeof(line))) return;
    /* Format: name:x:gid:m1,m2 */
    char *c1 = strchr(line, ':');
    char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
    char *c3 = c2 ? strchr(c2 + 1, ':') : NULL;
    if (!c3) return;
    const char *members = c3 + 1;
    size_t ulen = strlen(user);
    for (const char *p = members; *p; ) {
        const char *comma = strchr(p, ',');
        size_t mlen = comma ? (size_t)(comma - p) : strlen(p);
        if (mlen == ulen && strncmp(p, user, ulen) == 0) return;
        p = comma ? (comma + 1) : (p + mlen);
    }
    char updated[1536];
    snprintf(updated, sizeof(updated), "%s%s%s", line,
             (*members != '\0') ? "," : "", user);
    update_colon_db_line(group_path, group_name, updated, 0644);
}

static void remove_tree_c(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
                continue;
            char child[512];
            snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
            remove_tree_c(child);
        }
        closedir(d);
    }
    rmdir(path);
}

static void chown_tree_c(const char *path, uid_t uid, gid_t gid) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    lchown(path, uid, gid);
    if (!S_ISDIR(st.st_mode)) return;
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        char child[512];
        snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        chown_tree_c(child, uid, gid);
    }
    closedir(d);
}

static int write_xinitrc(const char *path, const char *xinit_cmd, const char *xkb_layout) {
    const char *xdg_env =
        "_avory_home=\"${HOME:-/}\"\n"
        "_avory_home=\"${_avory_home%/}\"\n"
        "export XDG_CONFIG_HOME=\"${XDG_CONFIG_HOME:-${_avory_home}/.config}\"\n"
        "export XDG_CACHE_HOME=\"${XDG_CACHE_HOME:-${_avory_home}/.cache}\"\n"
        "export XDG_DATA_HOME=\"${XDG_DATA_HOME:-${_avory_home}/.local/share}\"\n"
        "export XDG_STATE_HOME=\"${XDG_STATE_HOME:-${_avory_home}/.local/state}\"\n"
        "unset _avory_home\n"
        "export GLYCIN_DISABLE_SANDBOX=i-know-the-risks\n";

    FILE *f = fopen(path, "w");
    if (!f) return -1;
    fputs("#!/bin/sh\n", f);
    fputs(xdg_env, f);
    if (xkb_layout && xkb_layout[0]) {
        fprintf(f, "command -v setxkbmap >/dev/null 2>&1 && setxkbmap %s 2>/dev/null || true\n", xkb_layout);
    }
    fputs("_xfce_log=\"/tmp/xfce4-session-$(id -u).log\"\n"
          "if [ -n \"${DBUS_SESSION_BUS_ADDRESS:-}\" ] && command -v dbus-update-activation-environment >/dev/null 2>&1; then\n"
          "    dbus-update-activation-environment --all 2>/dev/null || true\n"
          "fi\n", f);
    if (strcmp(xinit_cmd, "exec startxfce4") == 0) {
        fputs("if [ -z \"${DBUS_SESSION_BUS_ADDRESS:-}\" ] && command -v dbus-run-session >/dev/null 2>&1; then\n"
              "    exec dbus-run-session -- startxfce4 >>\"$_xfce_log\" 2>&1\n"
              "fi\n"
              "exec startxfce4 >>\"$_xfce_log\" 2>&1\n", f);
    } else {
        fprintf(f, "%s\n", xinit_cmd);
    }
    fclose(f);
    chmod(path, 0755);
    return 0;
}

/* Write the target's settings, accounts and session files, then unmount it. */
int configure_target(const installer_cfg_t *cfg, const part_entry_t *parts,
                            int part_count, const int *extra_idx, int n_extra,
                            const char *esp_dev, const char *root_dev,
                            install_progress_fn cb,
                            void *ctx, char *err_buf, size_t err_sz) {
    const bool has_sddm = (cfg->desktop != DE_CONSOLE) &&
                          (access(TARGET_MOUNT "/usr/bin/sddm", X_OK) == 0);
    const bool has_systemd = (access(TARGET_MOUNT "/usr/lib/systemd/systemd", X_OK) == 0);

    /* fstab with UUIDs */
    if (cb) cb(88, "Generating /etc/fstab, hostname, timezone, and keymap...", NULL, ctx);
    char root_spec[96], esp_spec[96], uuid[64];
    if (disks_get_uuid(root_dev, uuid, sizeof(uuid))) {
        snprintf(root_spec, sizeof(root_spec), "UUID=%s", uuid);
    } else {
        snprintf(root_spec, sizeof(root_spec), "%s", root_dev);
    }
    if (disks_get_uuid(esp_dev, uuid, sizeof(uuid))) {
        snprintf(esp_spec, sizeof(esp_spec), "UUID=%s", uuid);
    } else {
        snprintf(esp_spec, sizeof(esp_spec), "%s", esp_dev);
    }

    FILE *fstab = fopen(TARGET_MOUNT "/etc/fstab", "w");
    if (fstab) {
        fprintf(fstab,
                "# /etc/fstab: static file system information\n"
                "%-42s %-10s ext4   noatime,rw   0 1\n",
                root_spec, "/");

        for (int k = 0; k < n_extra; k++) {
            const part_entry_t *p = &parts[extra_idx[k]];
            char spec[96];
            if (disks_get_uuid(p->dev_path, uuid, sizeof(uuid))) {
                snprintf(spec, sizeof(spec), "UUID=%s", uuid);
            } else {
                snprintf(spec, sizeof(spec), "%s", p->dev_path);
            }
            fprintf(fstab, "%-42s %-10s ext4   noatime,rw   0 2\n", spec, p->mountpoint);
        }

        for (int i = 0; i < part_count; i++) {
            if (parts[i].is_free || parts[i].role == PART_NONE) continue;
            if (parts[i].fs == FS_SWAP) {
                char spec[96];
                if (disks_get_uuid(parts[i].dev_path, uuid, sizeof(uuid))) {
                    snprintf(spec, sizeof(spec), "UUID=%s", uuid);
                } else {
                    snprintf(spec, sizeof(spec), "%s", parts[i].dev_path);
                }
                fprintf(fstab, "%-42s %-10s swap   sw           0 0\n", spec, "none");
            }
        }

        fprintf(fstab,
                "%-42s %-10s vfat   defaults,nofail,x-systemd.device-timeout=10s 0 0\n"
                "%-42s %-10s proc   defaults     0 0\n"
                "%-42s %-10s sysfs  defaults     0 0\n",
                esp_spec, "/boot/efi",
                "proc", "/proc",
                "sysfs", "/sys");
        fclose(fstab);
    }

    /* Hostname & hosts */
    FILE *hn = fopen(TARGET_MOUNT "/etc/hostname", "w");
    if (hn) {
        fprintf(hn, "%s\n", cfg->hostname);
        fclose(hn);
    }
    FILE *hosts = fopen(TARGET_MOUNT "/etc/hosts", "w");
    if (hosts) {
        fprintf(hosts,
                "127.0.0.1   localhost %s\n"
                "::1         localhost ip6-localhost ip6-loopback\n",
                cfg->hostname);
        fclose(hosts);
    }

    if (access(TARGET_MOUNT "/etc/locale.conf", F_OK) != 0) {
        FILE *lf = fopen(TARGET_MOUNT "/etc/locale.conf", "w");
        if (lf) {
            fputs("LANG=C.UTF-8\n", lf);
            fclose(lf);
        }
    }

    /* Timezone (/etc/localtime + /etc/timezone) */
    const char *tz = cfg->timezone[0] ? cfg->timezone : "UTC";
    char tz_target[160], tz_check[256];
    snprintf(tz_target, sizeof(tz_target), "/usr/share/zoneinfo/%s", tz);
    snprintf(tz_check, sizeof(tz_check), TARGET_MOUNT "%s", tz_target);
    if (access(tz_check, F_OK) == 0) {
        unlink(TARGET_MOUNT "/etc/localtime");
        if (symlink(tz_target, TARGET_MOUNT "/etc/localtime") != 0) {
            copy_file(tz_check, TARGET_MOUNT "/etc/localtime", 0644);
        }
    }
    FILE *tzf = fopen(TARGET_MOUNT "/etc/timezone", "w");
    if (tzf) {
        fprintf(tzf, "%s\n", tz);
        fclose(tzf);
    }

    /* Keymap (TTY vconsole + Xorg XKB) */
    const char *xkb_layout = (strcmp(cfg->keymap, "uk") == 0) ? "gb" : cfg->keymap;
    FILE *vcon = fopen(TARGET_MOUNT "/etc/vconsole.conf", "w");
    if (vcon) {
        fprintf(vcon, "KEYMAP=%s\n", cfg->keymap);
        fclose(vcon);
    }
    ensure_dir(TARGET_MOUNT "/etc/X11/xorg.conf.d", 0755);
    FILE *xkb = fopen(TARGET_MOUNT "/etc/X11/xorg.conf.d/90-keyboard.conf", "w");
    if (xkb) {
        fprintf(xkb,
                "Section \"InputClass\"\n"
                "    Identifier \"system-keyboard\"\n"
                "    MatchIsKeyboard \"on\"\n"
                "    Option \"XkbLayout\" \"%s\"\n"
                "EndSection\n",
                xkb_layout);
        fclose(xkb);
    }
    if (access(TARGET_MOUNT "/usr/share/sddm/scripts/Xsetup", F_OK) == 0) {
        FILE *xs = fopen(TARGET_MOUNT "/usr/share/sddm/scripts/Xsetup", "a");
        if (xs) {
            fprintf(xs, "\ncommand -v setxkbmap >/dev/null 2>&1 && setxkbmap %s 2>/dev/null || true\n", xkb_layout);
            fclose(xs);
        }
    }

    /* Network DHCP preference */
    if (cfg->enable_dhcp) {
        unlink(TARGET_MOUNT "/etc/avory-no-dhcp");
        ensure_dir(TARGET_MOUNT "/etc/systemd/network", 0755);
        FILE *net = fopen(TARGET_MOUNT "/etc/systemd/network/20-wired.network", "w");
        if (net) {
            fputs("[Match]\nName=en* eth*\n\n[Network]\nDHCP=yes\n", net);
            fclose(net);
        }
    } else {
        FILE *nodhcp = fopen(TARGET_MOUNT "/etc/avory-no-dhcp", "w");
        if (nodhcp) fclose(nodhcp);
    }

    /* Passwords & user account */
    if (cb) cb(92, "Configuring root and user accounts...", NULL, ctx);
    if (cfg->root_password[0]) {
        set_account_password("root", cfg->root_password, cb, 93, "Setting root password...", ctx);
    }

    if (cfg->username[0]) {
        /* Remove the pre-seeded live user ("avory") when installing under a
         * different username so the chosen user gets UID 1000 and is the
         * primary account in SDDM. */
        if (strcmp(cfg->username, "avory") != 0) {
            if (cb) cb(94, "Removing live default user...", NULL, ctx);
            update_colon_db_line(TARGET_MOUNT "/etc/passwd", "avory", NULL, 0644);
            update_colon_db_line(TARGET_MOUNT "/etc/shadow", "avory", NULL, 0000);
            update_colon_db_line(TARGET_MOUNT "/etc/group", "avory", NULL, 0644);
            remove_tree_c(TARGET_MOUNT "/home/avory");
        }

        if (cb) cb(95, "Creating user account...", cfg->username, ctx);
        const char *comment = cfg->fullname[0] ? cfg->fullname : cfg->username;
        char existing[1024];
        if (!find_colon_db_line(TARGET_MOUNT "/etc/passwd", cfg->username, existing, sizeof(existing))) {
            uid_t uid = 1000;
            FILE *pf = fopen(TARGET_MOUNT "/etc/passwd", "r");
            if (pf) {
                char line[1024];
                while (fgets(line, sizeof(line), pf)) {
                    char *c1 = strchr(line, ':');
                    char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
                    if (c2) {
                        unsigned long v = strtoul(c2 + 1, NULL, 10);
                        if (v >= uid && v < 60000) uid = (uid_t)(v + 1);
                    }
                }
                fclose(pf);
            }
            gid_t gid = uid;
            char grp_line[1024];
            if (find_colon_db_line(TARGET_MOUNT "/etc/group", cfg->username, grp_line, sizeof(grp_line))) {
                char *c1 = strchr(grp_line, ':');
                char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
                if (c2) gid = (gid_t)strtoul(c2 + 1, NULL, 10);
            } else {
                char new_grp[256];
                snprintf(new_grp, sizeof(new_grp), "%s:x:%lu:", cfg->username, (unsigned long)gid);
                update_colon_db_line(TARGET_MOUNT "/etc/group", cfg->username, new_grp, 0644);
            }

            char new_pw[512];
            snprintf(new_pw, sizeof(new_pw), "%s:x:%lu:%lu:%s:/home/%s:/bin/bash",
                     cfg->username, (unsigned long)uid, (unsigned long)gid, comment, cfg->username);
            if (update_colon_db_line(TARGET_MOUNT "/etc/passwd", cfg->username, new_pw, 0644) != 0) {
                snprintf(err_buf, err_sz, "Failed to create user account '%s'. See %s", cfg->username, LOG_PATH);
                install_unmount_target();
                return -1;
            }

            if (access(TARGET_MOUNT "/etc/shadow", F_OK) == 0 &&
                !find_colon_db_line(TARGET_MOUNT "/etc/shadow", cfg->username, existing, sizeof(existing))) {
                char new_sh[256];
                snprintf(new_sh, sizeof(new_sh), "%s:!:19000:0:99999:7:::", cfg->username);
                update_colon_db_line(TARGET_MOUNT "/etc/shadow", cfg->username, new_sh, 0000);
            }

            const char *groups[] = {"wheel", "audio", "video", "input", NULL};
            for (int g = 0; groups[g]; g++) {
                add_user_to_group(TARGET_MOUNT "/etc/group", groups[g], cfg->username);
            }
        }

        if (ensure_dir(TARGET_MOUNT "/etc/sudoers.d", 0750) == 0) {
            chmod(TARGET_MOUNT "/etc/sudoers.d", 0750);
            if (access(TARGET_MOUNT "/etc/sudoers.d/10-wheel", F_OK) != 0) {
                FILE *sf = fopen(TARGET_MOUNT "/etc/sudoers.d/10-wheel", "w");
                if (sf) {
                    fputs("%wheel ALL=(ALL:ALL) ALL\n", sf);
                    fclose(sf);
                    chmod(TARGET_MOUNT "/etc/sudoers.d/10-wheel", 0440);
                }
            }
        }
        if (ensure_dir(TARGET_MOUNT "/etc/systemd", 0755) == 0 &&
            access(TARGET_MOUNT "/etc/systemd/do-not-udevadm-trigger-on-update", F_OK) != 0) {
            FILE *uf = fopen(TARGET_MOUNT "/etc/systemd/do-not-udevadm-trigger-on-update", "w");
            if (uf)
                fclose(uf);
        }
        if (ensure_dir(TARGET_MOUNT "/etc/pacman.d/hooks", 0755) == 0) {
            symlink("/dev/null", TARGET_MOUNT "/etc/pacman.d/hooks/30-systemd-daemon-reload-user.hook");
        }

        if (cb) cb(95, "Preparing user home directory...", cfg->username, ctx);
        char uid_s[32], gid_s[32];
        lookup_target_ugid(cfg->username, uid_s, sizeof(uid_s), gid_s, sizeof(gid_s));
        uid_t uid = (uid_t)strtoul(uid_s, NULL, 10);
        gid_t gid = (gid_t)strtoul(gid_s, NULL, 10);
        char home_dir[256];
        snprintf(home_dir, sizeof(home_dir), TARGET_MOUNT "/home/%s", cfg->username);
        if (ensure_dir(home_dir, 0700) != 0 ||
            chown(home_dir, uid, gid) != 0 || chmod(home_dir, 0700) != 0) {
            snprintf(err_buf, err_sz, "Cannot prepare home directory for %s: %s",
                     cfg->username, strerror(errno));
            install_unmount_target();
            return -1;
        }
        copy_tree_chown_c(TARGET_MOUNT "/etc/skel", home_dir, uid, gid);

        if (cfg->user_password[0]) {
            set_account_password(cfg->username, cfg->user_password, cb, 96, "Setting user password...", ctx);
        } else {
            if (cb) cb(96, "Configuring passwordless user...", cfg->username, ctx);
            char pw_line[1024];
            if (find_colon_db_line(TARGET_MOUNT "/etc/passwd", cfg->username, pw_line, sizeof(pw_line))) {
                char *c1 = strchr(pw_line, ':');
                char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
                if (c1 && c2) {
                    char updated[1536];
                    *c1 = '\0';
                    snprintf(updated, sizeof(updated), "%s::%s", pw_line, c2 + 1);
                    update_colon_db_line(TARGET_MOUNT "/etc/passwd", cfg->username, updated, 0644);
                }
            }
            char sh_line[1024];
            if (find_colon_db_line(TARGET_MOUNT "/etc/shadow", cfg->username, sh_line, sizeof(sh_line))) {
                char *c1 = strchr(sh_line, ':');
                char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
                if (c1 && c2) {
                    char updated[1536];
                    *c1 = '\0';
                    snprintf(updated, sizeof(updated), "%s::%s", sh_line, c2 + 1);
                    update_colon_db_line(TARGET_MOUNT "/etc/shadow", cfg->username, updated, 0000);
                }
            }
        }
    }

    /* Desktop session & display manager */
    const char *xinit_cmd = NULL;
    if (cfg->desktop == DE_PLASMA) xinit_cmd = "exec startplasma-x11";
    else if (cfg->desktop == DE_XFCE4) xinit_cmd = "exec startxfce4";
    else if (cfg->desktop == DE_CINNAMON) xinit_cmd = "exec cinnamon-session-cinnamon";
    else if (cfg->desktop == DE_ICEWM) xinit_cmd = "exec icewm-session";

    if (xinit_cmd) {
        write_xinitrc(TARGET_MOUNT "/root/.xinitrc", xinit_cmd, xkb_layout);
        if (cfg->username[0]) {
            char u_xinit[256];
            snprintf(u_xinit, sizeof(u_xinit), TARGET_MOUNT "/home/%s/.xinitrc", cfg->username);
            write_xinitrc(u_xinit, xinit_cmd, xkb_layout);
            char uid_s[32], gid_s[32];
            lookup_target_ugid(cfg->username, uid_s, sizeof(uid_s), gid_s, sizeof(gid_s));
            chown(u_xinit, (uid_t)strtoul(uid_s, NULL, 10), (gid_t)strtoul(gid_s, NULL, 10));
        }
    }

    /* Ensure PAM/auth/mount helpers keep setuid root (04755) on target */
    static const char *const suid_helpers[] = {
        TARGET_MOUNT "/usr/bin/sudo",
        TARGET_MOUNT "/usr/bin/su",
        TARGET_MOUNT "/usr/bin/unix_chkpwd",
        TARGET_MOUNT "/usr/sbin/unix_chkpwd",
        TARGET_MOUNT "/usr/bin/fusermount3",
        TARGET_MOUNT "/usr/bin/fusermount",
        TARGET_MOUNT "/usr/bin/passwd",
        TARGET_MOUNT "/usr/bin/chsh",
        TARGET_MOUNT "/usr/bin/chfn",
        TARGET_MOUNT "/usr/bin/newgrp",
        TARGET_MOUNT "/usr/bin/gpasswd",
        TARGET_MOUNT "/usr/bin/mount",
        TARGET_MOUNT "/usr/bin/umount",
        TARGET_MOUNT "/usr/bin/pkexec",
        TARGET_MOUNT "/usr/lib/polkit-1/polkit-agent-helper-1",
    };
    for (size_t i = 0; i < sizeof(suid_helpers) / sizeof(suid_helpers[0]); i++) {
        struct stat st;
        if (lstat(suid_helpers[i], &st) == 0 && !S_ISLNK(st.st_mode)) {
            chown(suid_helpers[i], 0, 0);
            chmod(suid_helpers[i], 04755);
        }
    }

    /* AvoryOS Minimal has no /etc/init.d/rcS: its inittab mounts the
     * pseudo-filesystems and sets up dbus, sddm-owned dirs and XDG runtime
     * dirs before starting SDDM. Keep the inittab copied from the
     * live image instead of the full image's rcS + bare sddm one. */
    const bool minimal_sddm = target_is_minimal();
    if (has_sddm) {
        FILE *inittab = minimal_sddm ? NULL : fopen(TARGET_MOUNT "/etc/inittab", "w");
        if (inittab) {
            fputs("# AvoryOS installed desktop: run services once, then launch SDDM on tty1.\n"
                  "# Unset BusyBox init's HOME=/ and XDG_* so sddm-helper resolves each user's home.\n"
                  "::sysinit:/etc/init.d/rcS\n"
                  "tty1::respawn:/usr/bin/env -u HOME -u XDG_DATA_HOME -u XDG_CONFIG_HOME -u XDG_CACHE_HOME -u XDG_STATE_HOME /usr/bin/sddm\n"
                  "\n"
                  "::ctrlaltdel:/usr/bin/busybox reboot\n"
                  "::shutdown:/usr/bin/busybox umount -a -r\n",
                  inittab);
            fclose(inittab);
        }

        if (cb) cb(97, "Configuring display manager...", NULL, ctx);
        if (minimal_sddm && cfg->desktop == DE_CINNAMON && cfg->username[0]) {
            FILE *state = fopen(TARGET_MOUNT "/var/lib/sddm/state.conf", "w");
            if (state) {
                fprintf(state, "[Last]\nSession=/usr/share/xsessions/cinnamon.desktop\nUser=%s\n",
                        cfg->username);
                fclose(state);
            }
        }
        char sddm_uid[32], sddm_gid[32];
        lookup_target_ugid("sddm", sddm_uid, sizeof(sddm_uid), sddm_gid, sizeof(sddm_gid));
        chown_tree_c(TARGET_MOUNT "/var/lib/sddm",
                     (uid_t)strtoul(sddm_uid, NULL, 10),
                     (gid_t)strtoul(sddm_gid, NULL, 10));

        ensure_dir(TARGET_MOUNT "/etc/sddm.conf.d", 0755);
        ensure_dir(TARGET_MOUNT "/etc/sddm", 0755);
        FILE *dsetup = fopen(TARGET_MOUNT "/etc/sddm/display-setup.sh", "w");
        if (dsetup) {
            fprintf(dsetup,
                    "#!/bin/sh\n"
                    "[ -x /usr/bin/avory-prime-display ] && /usr/bin/avory-prime-display || true\n"
                    "[ -x /usr/local/bin/avory-sddm-display ] && /usr/local/bin/avory-sddm-display || true\n"
                    "command -v setxkbmap >/dev/null 2>&1 && setxkbmap %s 2>/dev/null || true\n",
                    xkb_layout);
            fclose(dsetup);
            chmod(TARGET_MOUNT "/etc/sddm/display-setup.sh", 0755);
        }
        FILE *vtconf = fopen(TARGET_MOUNT "/etc/sddm.conf.d/99-avory.conf", "w");
        if (vtconf) {
            fputs("[X11]\nMinimumVT=1\nSessionLogFile=.local/share/sddm/xorg-session.log\n"
                  "DisplayCommand=/etc/sddm/display-setup.sh\n", vtconf);
            fclose(vtconf);
        }
        if (access(TARGET_MOUNT "/usr/share/sddm/themes/breeze", F_OK) != 0) {
            unlink(TARGET_MOUNT "/etc/sddm.conf.d/10-theme.conf");
        }

        if (access(TARGET_MOUNT "/usr/lib/systemd/system/sddm.service", F_OK) == 0) {
            ensure_dir(TARGET_MOUNT "/etc/systemd/system", 0755);
            unlink(TARGET_MOUNT "/etc/systemd/system/multi-user.target.wants/avory-login.service");
            unlink(TARGET_MOUNT "/etc/systemd/system/display-manager.service");
            if (symlink("/usr/lib/systemd/system/sddm.service",
                        TARGET_MOUNT "/etc/systemd/system/display-manager.service") != 0) {
                install_log("Warning: failed to enable systemd display-manager.service");
            }
        }
        if (has_systemd) {
            ensure_dir(TARGET_MOUNT "/etc/systemd/user/xdg-user-dirs.service.d", 0755);
            FILE *xud = fopen(TARGET_MOUNT "/etc/systemd/user/xdg-user-dirs.service.d/avoryos.conf", "w");
            if (xud) {
                fputs("[Service]\n"
                      "# Refresh user directories in the background so graphical-session-pre.target\n"
                      "# and D-Bus/portal activation (e.g. gnome-terminal) do not stall.\n"
                      "Type=simple\n",
                      xud);
                fclose(xud);
            }
        }
    } else if (has_systemd &&
               ((cfg->desktop == DE_XFCE4 &&
                 access(TARGET_MOUNT "/usr/local/bin/startx-xfce4", X_OK) == 0) ||
                (cfg->desktop == DE_ICEWM &&
                 access(TARGET_MOUNT "/usr/local/bin/startx-icewm", X_OK) == 0))) {
        /* Desktop without a display manager.  The live system starts it from
         * BusyBox inittab, but the install boots systemd, which ignores
         * inittab and would leave a bare getty on tty1.  Run the same
         * startx-* launcher (glamor fallback, rescue shell) as a tty1 unit. */
        const char *launcher = cfg->desktop == DE_XFCE4 ? "/usr/local/bin/startx-xfce4"
                                                        : "/usr/local/bin/startx-icewm";
        ensure_dir(TARGET_MOUNT "/etc/systemd/system", 0755);
        FILE *unit = fopen(TARGET_MOUNT "/etc/systemd/system/avory-desktop.service", "w");
        if (unit) {
            fprintf(unit,
                    "[Unit]\n"
                    "Description=AvoryOS desktop on tty1\n"
                    "After=avory-early-init.service systemd-user-sessions.service "
                    "systemd-logind.service dbus.service\n"
                    "Wants=dbus.service\n"
                    "Conflicts=getty@tty1.service\n"
                    "ConditionPathExists=/dev/tty1\n"
                    "\n"
                    "[Service]\n"
                    "Type=simple\n"
                    "ExecStart=%s\n"
                    "StandardInput=tty\n"
                    "StandardOutput=tty\n"
                    "StandardError=tty\n"
                    "TTYPath=/dev/tty1\n"
                    "TTYReset=yes\n"
                    "TTYVHangup=yes\n"
                    "Restart=always\n"
                    "RestartSec=1\n"
                    "\n"
                    "[Install]\n"
                    "WantedBy=multi-user.target\n",
                    launcher);
            fclose(unit);
        }
        const char *wants = TARGET_MOUNT "/etc/systemd/system/multi-user.target.wants";
        ensure_dir(wants, 0755);
        unlink(TARGET_MOUNT "/etc/systemd/system/multi-user.target.wants/avory-login.service");
        unlink(TARGET_MOUNT "/etc/systemd/system/multi-user.target.wants/avory-desktop.service");
        if (symlink("../avory-desktop.service",
                    TARGET_MOUNT "/etc/systemd/system/multi-user.target.wants/avory-desktop.service") != 0) {
            install_log("Warning: failed to enable avory-desktop.service");
        }
        unlink(TARGET_MOUNT "/etc/systemd/system/getty@tty1.service");
        if (symlink("/dev/null", TARGET_MOUNT "/etc/systemd/system/getty@tty1.service") != 0) {
            install_log("Warning: failed to mask getty@tty1.service");
        }
    } else if (cfg->desktop == DE_CONSOLE &&
               (target_is_minimal() ||
                access(TARGET_MOUNT "/usr/local/bin/startx-xfce4", F_OK) == 0 ||
                access(TARGET_MOUNT "/usr/local/bin/startx-icewm", F_OK) == 0)) {
        /* With systemd as PID 1, tty1 belongs to avory-login.service, not
         * inittab. Enable it explicitly and mask the stock getty. The inittab
         * below stays for the BusyBox rescue entry. */
        /* Minimal's rootfs boots systemd straight into SDDM on tty1. A
         * console install wants the text login instead: drop the display
         * manager, boot multi-user, and unmask the tty1 getty. */
        if (target_is_minimal() &&
            access(TARGET_MOUNT "/usr/lib/systemd/systemd", X_OK) == 0) {
            unlink(TARGET_MOUNT "/etc/systemd/system/display-manager.service");
            unlink(TARGET_MOUNT "/etc/systemd/system/default.target");
            if (symlink("/usr/lib/systemd/system/multi-user.target",
                        TARGET_MOUNT "/etc/systemd/system/default.target") != 0)
                install_log("Warning: failed to set multi-user.target as default");
            unlink(TARGET_MOUNT "/etc/systemd/system/getty@tty1.service");
        }
        /* Minimal ships no avory-login.service: keep the stock getty there
         * rather than masking it behind a dangling unit link. */
        if (access(TARGET_MOUNT "/usr/lib/systemd/systemd", X_OK) == 0 &&
            access(TARGET_MOUNT "/etc/systemd/system/avory-login.service", F_OK) == 0) {
            const char *wants = TARGET_MOUNT "/etc/systemd/system/multi-user.target.wants";
            ensure_dir(wants, 0755);
            char link_path[512];
            snprintf(link_path, sizeof(link_path), "%s/avory-login.service", wants);
            unlink(link_path);
            if (symlink("../avory-login.service", link_path) != 0) {
                install_log("Warning: failed to enable avory-login.service");
            }
            unlink(TARGET_MOUNT "/etc/systemd/system/getty@tty1.service");
            if (symlink("/dev/null", TARGET_MOUNT "/etc/systemd/system/getty@tty1.service") != 0) {
                install_log("Warning: failed to mask getty@tty1.service");
            }
        }
        FILE *inittab = fopen(TARGET_MOUNT "/etc/inittab", "w");
        if (inittab) {
            const char *tty1_cmd = access(TARGET_MOUNT "/bin/avory-login", X_OK) == 0
                ? "/bin/avory-login" : "/bin/bash -l";
            fprintf(inittab,
                    "::sysinit:/bin/mount -t proc proc /proc\n"
                    "::sysinit:/bin/mount -t sysfs sysfs /sys\n"
                    "::sysinit:/bin/mount -t tmpfs -o rw,nosuid,nodev,mode=1777 tmpfs /tmp\n"
                    "::sysinit:/bin/mount -t tmpfs -o rw,nosuid,nodev,mode=0755 tmpfs /run\n"
                    "::sysinit:/bin/mkdir -p /run/dbus /run/user/0 /tmp/.X11-unix\n");
            if (access(TARGET_MOUNT "/usr/local/bin/avory-net-init", X_OK) == 0) {
                fputs("::sysinit:/usr/local/bin/avory-net-init\n", inittab);
            }
            fprintf(inittab,
                    "tty1::respawn:%s\n"
                    "::shutdown:/bin/umount -a -r\n"
                    "::ctrlaltdel:/sbin/reboot\n",
                    tty1_cmd);
            fclose(inittab);
        }
    }

    install_mark_updates_done();

    if (cb) cb(98, "Syncing disks...", NULL, ctx);
    sync();
    if (cb) cb(100, "Installation complete.", NULL, ctx);
    return 0;
}
