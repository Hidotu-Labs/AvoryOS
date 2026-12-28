/* Shared by sysfs.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_FS_PSEUDO_SYSFS_INTERNAL_H
#define SRC_FS_PSEUDO_SYSFS_INTERNAL_H

#include "procfs_internal.h"
#include <ascension/mm/zram.h>
#include <ascension/fs/sysfs.h>
#include <ascension/fs/sysfs_pci.h>
#include <ascension/fs/tmpfs.h>
#include "console/klog.h"
#include "acpi/acpi.h"
#include "drivers/pci/pci.h"
#include "drivers/gpu/virtio_gpu/virtio_gpu.h"
#include "drivers/storage/block.h"
#include "fb/framebuffer.h"
#include <ascension/fs/ramfs.h>
#include <ascension/fs/vfs.h>
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/numa.h>
#include "net/core.h"
#include "net/ipv4.h"
#include "net/ipv6.h"
#include "smp/smp.h"
#include <ascension/socket/af_netlink.h>
#include "power/hibernate.h"
#include "power/suspend.h"
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <linuxkpi/native_sysfs.h>

struct sysfs_dyn_attr {
  void *ctx;
  int (*show)(void *ctx, char *buf, unsigned int size);
  int (*store)(void *ctx, const char *buf, unsigned int size);
  void (*release)(void *ctx);
};

struct sysfs_dyn_bin {
  void *ctx;
  int (*read)(void *ctx, unsigned int offset, char *buf, unsigned int size);
  int (*write)(void *ctx, unsigned int offset, const char *buf,
               unsigned int size);
  void (*release)(void *ctx);
};

int sysfs_statfs(vfs_node_t *node, struct statfs_buf *buf);
extern char sysfs_gpu_devpath[128];
extern char sysfs_gpu_connector_devpath[128];
extern vfs_node_t *net_class_root;
extern vfs_node_t *gpu_status_nodes[VIRTIO_GPU_MAX_SCANOUTS];
extern vfs_node_t *gpu_enabled_nodes[VIRTIO_GPU_MAX_SCANOUTS];
extern vfs_node_t *gpu_modes_nodes[VIRTIO_GPU_MAX_SCANOUTS];
extern vfs_node_t *gpu_dpms_nodes[VIRTIO_GPU_MAX_SCANOUTS];
extern vfs_node_t *sound_class_root;
extern vfs_node_t *sound_virtual_root;
extern vfs_node_t *sound_class_devices_root;
extern vfs_node_t *sysfs_dev_char_root;
extern vfs_node_t *sysfs_devices_root;
extern vfs_node_t *drm_class_root;
extern vfs_node_t *drm_class_devices_root;
extern vfs_node_t *block_class_root;
extern vfs_node_t *block_alias_root;
extern vfs_node_t *block_devnum_root;
uint32_t sysfs_power_state_write(vfs_node_t *node, uint32_t offset,
                                        uint32_t size, uint8_t *buffer);
int sysfs_power_state_truncate(vfs_node_t *node, uint32_t size);
uint32_t sysfs_power_read(vfs_node_t *node, uint32_t offset,
                                 uint32_t size, uint8_t *buffer);
uint32_t sysfs_power_disk_write(vfs_node_t *node, uint32_t offset,
                                       uint32_t size, uint8_t *buffer);
void u64_to_dec(uint64_t val, char *buf);
vfs_node_t *sysfs_mkdir(vfs_node_t *parent, const char *name);
int sysfs_readlink_cb(vfs_node_t *node, char *buf, uint32_t size);
void sysfs_symlink(vfs_node_t *parent, const char *name,
                          const char *target);
extern vfs_node_t *uevent_root;
uint32_t sysfs_uevent_write(vfs_node_t *node, uint32_t offset,
                                    uint32_t size, uint8_t *buffer);
void sysfs_enable_uevent(vfs_node_t *node, vfs_node_t *parent);
vfs_node_t *sysfs_mkfile(vfs_node_t *parent, const char *name,
                         const char *content);
void sysfs_block_class_entry(vfs_node_t *block_class_dir,
                                    struct block_device *bd);
int sysfs_dyn_truncate(vfs_node_t *node, uint32_t size);
int sysfs_dyn_chmod(vfs_node_t *node, uint16_t permission);
int sysfs_dyn_chown(vfs_node_t *node, uint32_t uid, uint32_t gid);
uint32_t sysfs_dyn_attr_read(vfs_node_t *node, uint32_t offset,
                                    uint32_t size, uint8_t *buffer);
uint32_t sysfs_dyn_bin_read(vfs_node_t *node, uint32_t offset,
                                   uint32_t size, uint8_t *buffer);
uint32_t sysfs_dyn_attr_write(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer);
void asc_sysfs_remove(void *dir, const char *name);
int asc_sysfs_attr_file(void *dir, const char *name, unsigned int mode,
                        void *ctx,
                        int (*show)(void *ctx, char *buf, unsigned int size),
                        int (*store)(void *ctx, const char *buf,
                                     unsigned int size),
                        void (*release)(void *ctx));

static inline void u32_to_hex(uint32_t val, char *buf, int width) {
  const char *hex = "0123456789abcdef";
  buf[width] = '\0';
  for (int i = width - 1; i >= 0; i--) {
    buf[i] = hex[val & 0xF];
    val >>= 4;
  }
}

#endif
