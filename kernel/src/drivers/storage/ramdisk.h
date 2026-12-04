#ifndef DRIVERS_STORAGE_RAMDISK_H
#define DRIVERS_STORAGE_RAMDISK_H

#include <limine.h>

// Called early in kmain_high_half, before the root filesystem mount loop.
// Iterates over Limine modules, finds the one named "disk.img", and registers
// it as a RAM-backed block device ("ram0") so the normal ext4/ext2 mount
// path can find and mount it as root.
void ramdisk_init(struct limine_module_response *modules);

#include <stddef.h>
// Drop clean decoded LZ4 chunks (re-decoded on demand). Allocation-free and
// lock-free; safe from OOM reclaim. Returns pages released.
size_t ramdisk_reclaim_pages(size_t target_pages);

#endif
