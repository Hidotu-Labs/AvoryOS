#ifndef FS_SYSFS_H
#define FS_SYSFS_H
#include <stdbool.h>
#include <stdint.h>

struct vfs_node;
struct block_device;
void sysfs_init(void);
void sysfs_set_efi_boot(bool enabled);
void sysfs_register_ascentdrm(int card_minor);
// Block hot-plug: publish a disk/partition with an "add" uevent, or remove it
// with a "remove" uevent.  No-ops before sysfs_init() has built /sys/block.
void sysfs_block_device_added(struct block_device *bd);
void sysfs_block_device_removed(struct block_device *bd);
void sysfs_enable_uevent(struct vfs_node *node, struct vfs_node *parent);
void sysfs_populate_network(void);
void sysfs_gpu_update_connector(uint32_t scanout, bool connected, const char *modes);

// Publish/remove an ALSA sound card and its control/playback sysfs devices.
// ALSA owns the corresponding /dev character nodes.
bool sysfs_sound_card_register(uint32_t card, const char *id,
                               bool playback_pcm);
void sysfs_sound_card_unregister(uint32_t card);

// GPU device path for netlink uevents (e.g. "/devices/pci0000:00/0000:00:02.0/drm/card0")
extern char sysfs_gpu_devpath[128];
extern char sysfs_gpu_connector_devpath[128];
// Phase 6 C7: amdgpu's card (minor 2) path for netlink uevents; Weston's
// --drm-device/udev lookup and the session helpers need it in the fake sysfs.
extern char sysfs_gpu2_devpath[128];

#endif
