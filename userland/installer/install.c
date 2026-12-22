#include "install.h"
#include "disks.h"
#include "packages.h"
#include "tui.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

void install_log(const char *line) {
    FILE *f = fopen(LOG_PATH, "a");
    if (!f) return;
    fputs(line, f);
    size_t len = strlen(line);
    if (len == 0 || line[len - 1] != '\n') fputc('\n', f);
    fclose(f);
}

static int ensure_dir(const char *path, mode_t mode) {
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

static int copy_file(const char *src, const char *dst, mode_t mode) {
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
static void install_mark_updates_done(void) {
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

static void write_avory_limine_entries(FILE *f, const char *kernel_lpath,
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

static void lookup_target_ugid(const char *user, char *uid_out, size_t uid_sz,
                               char *gid_out, size_t gid_sz) {
    snprintf(uid_out, uid_sz, "1000");
    snprintf(gid_out, gid_sz, "1000");
    FILE *f = fopen(TARGET_MOUNT "/etc/passwd", "r");
    if (!f) return;
    char line[512];
    size_t ulen = strlen(user);
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, user, ulen) == 0 && line[ulen] == ':') {
            char *p = line + ulen + 1;
            char *c1 = strchr(p, ':');
            if (!c1) break;
            char *u_start = c1 + 1;
            char *c2 = strchr(u_start, ':');
            if (!c2) break;
            char *g_start = c2 + 1;
            char *c3 = strchr(g_start, ':');
            if (!c3) break;
            *c2 = '\0';
            *c3 = '\0';
            snprintf(uid_out, uid_sz, "%s", u_start);
            snprintf(gid_out, gid_sz, "%s", g_start);
            break;
        }
    }
    fclose(f);
}

/* Update or delete an entry keyed by `key:` in a colon-delimited /etc file.
 * If `new_line` is NULL, the matching line is removed; otherwise it replaces
 * the existing line or is appended if not found. */
static int update_colon_db_line(const char *path, const char *key,
                                const char *new_line, mode_t mode) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    FILE *in = fopen(path, "r");
    FILE *out = fopen(tmp, "w");
    if (!out) {
        if (in) fclose(in);
        return -1;
    }

    size_t klen = strlen(key);
    bool replaced = false;
    if (in) {
        char line[1024];
        while (fgets(line, sizeof(line), in)) {
            if (strncmp(line, key, klen) == 0 && line[klen] == ':') {
                if (new_line) {
                    fputs(new_line, out);
                    size_t nl = strlen(new_line);
                    if (nl == 0 || new_line[nl - 1] != '\n') fputc('\n', out);
                }
                replaced = true;
            } else {
                fputs(line, out);
            }
        }
        fclose(in);
    }

    if (!replaced && new_line) {
        fputs(new_line, out);
        size_t nl = strlen(new_line);
        if (nl == 0 || new_line[nl - 1] != '\n') fputc('\n', out);
    }

    fclose(out);
    chmod(tmp, mode);
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static bool find_colon_db_line(const char *path, const char *key,
                               char *out, size_t out_sz) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    size_t klen = strlen(key);
    char line[1024];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, klen) == 0 && line[klen] == ':') {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
                line[--len] = '\0';
            snprintf(out, out_sz, "%s", line);
            found = true;
            break;
        }
    }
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

static void copy_tree_chown_c(const char *src, const char *dst,
                              uid_t uid, gid_t gid) {
    DIR *d = opendir(src);
    if (!d) return;
    ensure_dir(dst, 0755);
    chown(dst, uid, gid);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        char s[512], t[512];
        snprintf(s, sizeof(s), "%s/%s", src, ent->d_name);
        snprintf(t, sizeof(t), "%s/%s", dst, ent->d_name);
        struct stat st;
        if (lstat(s, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            copy_tree_chown_c(s, t, uid, gid);
        } else if (S_ISLNK(st.st_mode)) {
            char lbuf[512];
            ssize_t ln = readlink(s, lbuf, sizeof(lbuf) - 1);
            if (ln >= 0) {
                lbuf[ln] = '\0';
                unlink(t);
                if (symlink(lbuf, t) == 0) lchown(t, uid, gid);
            }
        } else if (S_ISREG(st.st_mode)) {
            if (copy_file(s, t, st.st_mode & 0777) == 0) {
                chown(t, uid, gid);
            }
        }
    }
    closedir(d);
}

static int hash_password_sha512(const char *password, char *out, size_t out_sz) {
    int in_p[2], out_p[2];
    if (pipe(in_p) != 0) return -1;
    if (pipe(out_p) != 0) {
        close(in_p[0]); close(in_p[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(in_p[1]);
        close(out_p[0]);
        dup2(in_p[0], STDIN_FILENO);
        dup2(out_p[1], STDOUT_FILENO);
        close(in_p[0]);
        close(out_p[1]);
        const char *argv[] = {"/usr/bin/openssl", "passwd", "-6", "-stdin", NULL};
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(in_p[0]);
    close(out_p[1]);
    if (pid < 0) {
        close(in_p[1]); close(out_p[0]);
        return -1;
    }
    size_t plen = strlen(password);
    write(in_p[1], password, plen);
    write(in_p[1], "\n", 1);
    close(in_p[1]);

    size_t total = 0;
    while (total + 1 < out_sz) {
        ssize_t r = read(out_p[0], out + total, out_sz - 1 - total);
        if (r <= 0) break;
        total += (size_t)r;
    }
    out[total] = '\0';
    close(out_p[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    while (total > 0 && (out[total - 1] == '\n' || out[total - 1] == '\r'))
        out[--total] = '\0';
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0 && out[0] == '$') ? 0 : -1;
}

static void set_account_password(const char *user, const char *password,
                                 install_progress_fn cb, int pct,
                                 const char *stage, void *ctx) {
    if (cb) cb(pct, stage, user, ctx);

    char hash[256];
    if (hash_password_sha512(password, hash, sizeof(hash)) == 0) {
        char pw_line[1024];
        if (find_colon_db_line(TARGET_MOUNT "/etc/passwd", user, pw_line, sizeof(pw_line))) {
            char *c1 = strchr(pw_line, ':');
            char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
            if (c1 && c2) {
                char updated[1536];
                *c1 = '\0';
                snprintf(updated, sizeof(updated), "%s:x:%s", pw_line, c2 + 1);
                update_colon_db_line(TARGET_MOUNT "/etc/passwd", user, updated, 0644);
            }
        }
        char sh_line[1024];
        if (find_colon_db_line(TARGET_MOUNT "/etc/shadow", user, sh_line, sizeof(sh_line))) {
            char *c1 = strchr(sh_line, ':');
            char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
            if (c1 && c2) {
                char updated[1536];
                *c1 = '\0';
                snprintf(updated, sizeof(updated), "%s:%s:%s", sh_line, hash, c2 + 1);
                update_colon_db_line(TARGET_MOUNT "/etc/shadow", user, updated, 0000);
            }
        } else {
            char created[512];
            snprintf(created, sizeof(created), "%s:%s:19000:0:99999:7:::", user, hash);
            update_colon_db_line(TARGET_MOUNT "/etc/shadow", user, created, 0000);
        }
        return;
    }

    char pw_in[128];
    snprintf(pw_in, sizeof(pw_in), "%s:%s\n", user, password);
    const char *root_chpw[] = {"chpasswd", "--root", TARGET_MOUNT, NULL};
    run_cmd_logged(root_chpw, pw_in, cb, pct, stage, ctx);
}

void install_enter_chroot(void) {
    ensure_dir(TARGET_MOUNT "/dev", 0755);
    ensure_dir(TARGET_MOUNT "/proc", 0755);
    ensure_dir(TARGET_MOUNT "/sys", 0755);

    mount("/dev", TARGET_MOUNT "/dev", NULL, MS_BIND, NULL);
    mount("/proc", TARGET_MOUNT "/proc", "proc", 0, NULL);
    mount("/sys", TARGET_MOUNT "/sys", "sysfs", 0, NULL);

    pid_t pid = fork();
    if (pid == 0) {
        const char *sh = access(TARGET_MOUNT "/bin/bash", X_OK) == 0 ? "/bin/bash" : "/bin/sh";
        const char *argv[] = {"chroot", TARGET_MOUNT, sh, NULL};
        execvp("chroot", (char *const *)argv);
        _exit(127);
    }
    if (pid > 0) {
        int st = 0;
        waitpid(pid, &st, 0);
    }

    umount2(TARGET_MOUNT "/sys", 2);
    umount2(TARGET_MOUNT "/proc", 2);
    umount2(TARGET_MOUNT "/dev", 2);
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
