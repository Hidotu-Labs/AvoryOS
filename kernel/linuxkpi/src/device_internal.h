/* Shared by device.c and the files split from it. Not for use elsewhere. */
#ifndef LINUXKPI_SRC_DEVICE_INTERNAL_H
#define LINUXKPI_SRC_DEVICE_INTERNAL_H

#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/driver.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/ioport.h>
#include <linux/kdev_t.h>
#include <linux/of.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linuxkpi/log.h>
#include <linuxkpi/native_sysfs.h>

/* DRM minor devnodes (linuxkpi/src/drm_file.c): a class devnode name of the
 * form "dri/cardN" or "dri/renderD128" becomes a native devfs node. */
int linuxkpi_drm_devnode_register(struct device *dev, const char *path);
void linuxkpi_drm_devnode_unregister(const char *path);

void devres_release_all(struct device *dev);

#endif
