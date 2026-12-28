/* Shared by install.c and the files split from it. Not for use elsewhere. */
#ifndef USERLAND_INSTALLER_INSTALL_INTERNAL_H
#define USERLAND_INSTALLER_INSTALL_INTERNAL_H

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

void install_log(const char *line);
int ensure_dir(const char *path, mode_t mode);
int copy_file(const char *src, const char *dst, mode_t mode);
void install_mark_updates_done(void);
void write_avory_limine_entries(FILE *f, const char *kernel_lpath,
                                       const char *root_arg,
                                       bool has_systemd, bool has_sddm);
int run_cmd_logged(const char *const argv[], const char *stdin_data,
                   install_progress_fn cb, int pct, const char *stage, void *ctx);
int run_cmd_capture(const char *const argv[], char *out, size_t out_sz);
void install_unmount_target(void);
int install_bootloader(const installer_cfg_t *cfg, const disk_t *disk,
                       const part_entry_t *parts, int part_count,
                       bool wipe_disk, const char *esp_dev,
                       const char *root_dev, install_progress_fn cb, void *ctx,
                       char *err_buf, size_t err_sz);
void lookup_target_ugid(const char *user, char *uid_out, size_t uid_sz,
                               char *gid_out, size_t gid_sz);
int update_colon_db_line(const char *path, const char *key,
                                const char *new_line, mode_t mode);
bool find_colon_db_line(const char *path, const char *key,
                               char *out, size_t out_sz);
void copy_tree_chown_c(const char *src, const char *dst,
                              uid_t uid, gid_t gid);
void set_account_password(const char *user, const char *password,
                                 install_progress_fn cb, int pct,
                                 const char *stage, void *ctx);
int configure_target(const installer_cfg_t *cfg, const part_entry_t *parts,
                            int part_count, const int *extra_idx, int n_extra,
                            const char *esp_dev, const char *root_dev,
                            install_progress_fn cb,
                            void *ctx, char *err_buf, size_t err_sz);

#endif
