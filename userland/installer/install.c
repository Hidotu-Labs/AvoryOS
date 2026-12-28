#include "install_internal.h"

void install_log(const char *line) {
    FILE *f = fopen(LOG_PATH, "a");
    if (!f) return;
    fputs(line, f);
    size_t len = strlen(line);
    if (len == 0 || line[len - 1] != '\n') fputc('\n', f);
    fclose(f);
}

int ensure_dir(const char *path, mode_t mode) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, mode);
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
    return 0;
}

int copy_file(const char *src, const char *dst, mode_t mode) {
    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0) return -1;
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out_fd < 0) {
        close(in_fd);
        return -1;
    }
    char buf[65536];
    ssize_t n;
    while ((n = read(in_fd, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out_fd, buf + off, (size_t)(n - off));
            if (w <= 0) {
                close(in_fd);
                close(out_fd);
                return -1;
            }
            off += w;
        }
    }
    close(in_fd);
    close(out_fd);
    return n < 0 ? -1 : 0;
}

/* Mark the copied /etc and /var as current for the copied /usr.
 *
 * The copy keeps file mtimes but not directory mtimes, so /usr on the target
 * is stamped with the install time.  systemd's ConditionNeedsUpdate=/etc|/var
 * compares that with TIMESTAMP_NSEC in /etc/.updated and /var/.updated and,
 * seeing /usr "newer", reruns systemd-hwdb-update, ldconfig and the journal
 * catalog rebuild on first boot -- minutes on AvoryOS.  The live root's
 * generated files are already current, so carry them over and record the
 * target /usr mtime.  Must run after the last write into /usr. */
void install_mark_updates_done(void) {
    static const char *generated[] = {"/etc/udev/hwdb.bin", "/etc/ld.so.cache", NULL};
    for (int i = 0; generated[i]; i++) {
        char dst[256];
        snprintf(dst, sizeof(dst), TARGET_MOUNT "%s", generated[i]);
        if (access(generated[i], R_OK) == 0 && access(dst, F_OK) != 0)
            copy_file(generated[i], dst, 0644);
    }

    struct stat st;
    if (stat(TARGET_MOUNT "/usr", &st) != 0) return;
    unsigned long long nsec = (unsigned long long)st.st_mtim.tv_sec * 1000000000ULL +
                              (unsigned long long)st.st_mtim.tv_nsec;
    static const char *stamps[] = {TARGET_MOUNT "/etc/.updated", TARGET_MOUNT "/var/.updated", NULL};
    for (int i = 0; stamps[i]; i++) {
        FILE *f = fopen(stamps[i], "w");
        if (!f) continue;
        fprintf(f,
                "# This file was created by systemd-update-done. The timestamp below is the\n"
                "# modification time of /usr for which the most recent updates of /etc and\n"
                "# /var have been applied. See man:systemd-update-done.service(8) for details.\n"
                "TIMESTAMP_NSEC=%llu\n", nsec);
        fclose(f);
        /* systemd also accepts the file's own mtime when it matches /usr's. */
        struct timespec ts[2] = {st.st_mtim, st.st_mtim};
        utimensat(AT_FDCWD, stamps[i], ts, 0);
    }
}

static bool read_sysfs_hex(const char *dir, const char *attr, unsigned long *out) {
    char path[320], buf[32];
    snprintf(path, sizeof(path), "%s/%s", dir, attr);
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    bool ok = fgets(buf, sizeof(buf), f) != NULL;
    fclose(f);
    if (ok)
        *out = strtoul(buf, NULL, 16);
    return ok;
}

/* Find the first Intel display controller (BDF into intel_bdf) and whether an
 * AMD/NVIDIA display controller sits next to it. */
static void scan_display_gpus(char *intel_bdf, size_t intel_sz, bool *has_dgpu) {
    static const char base[] = "/sys/bus/pci/devices";
    intel_bdf[0] = '\0';
    *has_dgpu = false;

    DIR *d = opendir(base);
    if (!d)
        return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.' || strlen(de->d_name) != 12)
            continue;
        char dir[300];
        unsigned long vendor = 0, cls = 0;
        snprintf(dir, sizeof(dir), "%s/%s", base, de->d_name);
        if (!read_sysfs_hex(dir, "vendor", &vendor) ||
            !read_sysfs_hex(dir, "class", &cls) || (cls >> 16) != 0x03)
            continue;
        if (vendor == 0x8086 && !intel_bdf[0])
            snprintf(intel_bdf, intel_sz, "%s", de->d_name);
        else if (vendor == 0x1002 || vendor == 0x10de)
            *has_dgpu = true;
    }
    closedir(d);
}

/* Kernel GPU arguments for the installed default entry, matching the live
 * "Intel i915" entry: an Intel display controller gets i915 pinned to its
 * BDF plus the OpRegion VBT (LVDS panels need it). A discrete AMD/NVIDIA GPU
 * next to it stays enabled for PRIME render offload. */
static void detect_gpu_kernel_args(char *out, size_t out_sz) {
    char intel_bdf[32];
    bool has_dgpu;
    out[0] = '\0';
    scan_display_gpus(intel_bdf, sizeof(intel_bdf), &has_dgpu);
    if (!intel_bdf[0])
        return;
    snprintf(out, out_sz,
             " kpi_i915=1 kpi_i915_bdf=%s i915.vbt_firmware=avoryos/i915-opregion-vbt.bin",
             intel_bdf);
}

void write_avory_limine_entries(FILE *f, const char *kernel_lpath,
                                       const char *root_arg,
                                       bool has_systemd, bool has_sddm) {
    /* systemd is the default entry (first in the menu) when installed. The
     * BusyBox rcS entry is labelled "Rcs"; older installs used "OpenRC", which
     * append_avory_to_limine_conf() still recognises. */
    char gpu_args[192];
    detect_gpu_kernel_args(gpu_args, sizeof(gpu_args));
    if (has_systemd) {
        fprintf(f,
                "\n/AvoryOS (systemd)\n"
                "    protocol: limine\n"
                "    path: %s\n"
                "    cmdline: %s init=/usr/lib/systemd/systemd systemd.unit=%s systemd.log_target=console plymouth.enable=0%s\n"
                "    resolution: 1280x800\n",
                kernel_lpath,
                root_arg,
                has_sddm ? "graphical.target" : "multi-user.target",
                gpu_args);
    }
    fprintf(f,
            "\n/AvoryOS (Rcs)\n"
            "    protocol: limine\n"
            "    path: %s\n"
            "    cmdline: %s init=/sbin/init splash quiet%s\n"
            "    resolution: 1280x800\n",
            kernel_lpath, root_arg, gpu_args);
    fprintf(f,
            "\n/AvoryOS (Rescue Shell)\n"
            "    protocol: limine\n"
            "    path: %s\n"
            "    cmdline: %s init=/bin/bash screenlog\n"
            "    resolution: 1280x800\n",
            kernel_lpath, root_arg);
}

/* Apply \b and \r the way a terminal would, so progress counters such as
 * mke2fs's "0/261\b\b\b\b\b" end up as their final text. */
static void flatten_progress(char *s) {
    size_t out = 0;
    for (size_t i = 0; s[i]; i++) {
        if (s[i] == '\r') out = 0;
        else if (s[i] == '\b') { if (out > 0) out--; }
        else s[out++] = s[i];
    }
    s[out] = '\0';
}

int run_cmd_logged(const char *const argv[], const char *stdin_data,
                   install_progress_fn cb, int pct, const char *stage, void *ctx) {
    /* Log command */
    char cmdline[512] = "$";
    for (int i = 0; argv[i]; i++) {
        strncat(cmdline, " ", sizeof(cmdline) - strlen(cmdline) - 1);
        strncat(cmdline, argv[i], sizeof(cmdline) - strlen(cmdline) - 1);
    }
    install_log(cmdline);
    if (cb) cb(pct, stage, cmdline, ctx);

    int out_pipe[2];
    int in_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0) return -1;
    if (stdin_data && pipe(in_pipe) != 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        return -1;
    }

    pid_t pid = fork();
    if (pid == 0) {
        close(out_pipe[0]);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(out_pipe[1], STDERR_FILENO);
        close(out_pipe[1]);

        if (stdin_data) {
            close(in_pipe[1]);
            dup2(in_pipe[0], STDIN_FILENO);
            close(in_pipe[0]);
        } else {
            int devnull = open("/dev/null", O_RDONLY);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                close(devnull);
            }
        }

        setenv("DM_DISABLE_UDEV", "1", 1);
        execvp(argv[0], (char *const *)argv);
        fprintf(stderr, "execvp(%s) failed: %s\n", argv[0], strerror(errno));
        _exit(127);
    }

    close(out_pipe[1]);
    if (stdin_data) {
        close(in_pipe[0]);
        size_t len = strlen(stdin_data);
        size_t off = 0;
        while (off < len) {
            ssize_t w = write(in_pipe[1], stdin_data + off, len - off);
            if (w <= 0) break;
            off += (size_t)w;
        }
        close(in_pipe[1]);
    }

    FILE *fp = fdopen(out_pipe[0], "r");
    if (fp) {
        char line[512];
        while (fgets(line, sizeof(line), fp)) {
            size_t l = strlen(line);
            while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) {
                line[--l] = '\0';
            }
            flatten_progress(line);
            l = strlen(line);
            if (l > 0) {
                install_log(line);
                if (cb) cb(pct, stage, line, ctx);
            }
        }
        fclose(fp);
    } else {
        close(out_pipe[0]);
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    /* Shell convention: a child killed by signal N reports 128 + N, so
     * callers can tell a crashed tool from a tool that reported failure. */
    int rc = WIFEXITED(status) ? WEXITSTATUS(status)
           : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1;
    if (rc != 0) {
        char err[128];
        if (WIFSIGNALED(status)) {
            snprintf(err, sizeof(err), "[signal %d] %s", WTERMSIG(status), argv[0]);
        } else {
            snprintf(err, sizeof(err), "[exit %d] %s", rc, argv[0]);
        }
        install_log(err);
        if (cb) cb(pct, stage, err, ctx);
    }
    return rc;
}

int run_cmd_capture(const char *const argv[], char *out, size_t out_sz) {
    if (!out || out_sz == 0) return -1;
    out[0] = '\0';

    int p[2];
    if (pipe(p) != 0) return -1;

    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        dup2(p[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(p[1]);
        setenv("DM_DISABLE_UDEV", "1", 1);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(p[1]);

    size_t total = 0;
    while (total + 1 < out_sz) {
        ssize_t n = read(p[0], out + total, out_sz - 1 - total);
        if (n <= 0) break;
        total += (size_t)n;
    }
    out[total] = '\0';
    close(p[0]);

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

void install_unmount_target(void) {
    sync();
    umount2(TARGET_MOUNT "/dev", 2);
    umount2(TARGET_MOUNT "/proc", 2);
    umount2(TARGET_MOUNT "/sys", 2);

    /* Unmount any nested mountpoints under TARGET_MOUNT deepest-first */
    char submounts[16][128];
    int n_sub = 0;
    size_t base_len = strlen(TARGET_MOUNT);
    FILE *m = fopen("/proc/mounts", "r");
    if (m) {
        char line[512];
        while (fgets(line, sizeof(line), m) && n_sub < 16) {
            char mdev[128] = {0}, mp[128] = {0};
            if (sscanf(line, "%127s %127s", mdev, mp) == 2) {
                if (strncmp(mp, TARGET_MOUNT "/", base_len + 1) == 0) {
                    snprintf(submounts[n_sub++], sizeof(submounts[0]), "%s", mp);
                }
            }
        }
        fclose(m);
    }
    for (int i = 0; i < n_sub - 1; i++) {
        for (int j = i + 1; j < n_sub; j++) {
            if (strlen(submounts[j]) > strlen(submounts[i])) {
                char tmp[128];
                memcpy(tmp, submounts[i], sizeof(tmp));
                memcpy(submounts[i], submounts[j], sizeof(submounts[i]));
                memcpy(submounts[j], tmp, sizeof(submounts[j]));
            }
        }
    }
    for (int i = 0; i < n_sub; i++) {
        umount2(submounts[i], 2);
    }

    umount2(TARGET_MOUNT "/boot/efi", 2);
    umount2(TARGET_MOUNT, 2);
}
