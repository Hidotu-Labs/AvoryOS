/* Shared by main.c and the files split from it. Not for use elsewhere. */
#ifndef USERLAND_INSTALLER_MAIN_INTERNAL_H
#define USERLAND_INSTALLER_MAIN_INTERNAL_H

#include "disks.h"
#include "install.h"
#include "installer.h"
#include "tui.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void pick_keymap(installer_cfg_t *cfg);
void pick_network(installer_cfg_t *cfg);
void pick_timezone(installer_cfg_t *cfg);
bool parse_size_mib(const char *s, uint64_t *out_mib);
void edit_partitions(installer_cfg_t *cfg, const disk_t *d);
void open_disk_partitions(installer_cfg_t *cfg, const disk_t *d, bool rescan);

#endif
