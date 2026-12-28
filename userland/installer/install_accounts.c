#include "install_internal.h"

void lookup_target_ugid(const char *user, char *uid_out, size_t uid_sz,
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
int update_colon_db_line(const char *path, const char *key,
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

bool find_colon_db_line(const char *path, const char *key,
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

void copy_tree_chown_c(const char *src, const char *dst,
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

void set_account_password(const char *user, const char *password,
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
