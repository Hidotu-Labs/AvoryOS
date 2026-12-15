#include "boot_prof.h"
#include "kinit.h"

#include "apic/lapic_timer.h"
#include "console/klog.h"
#include "drivers/storage/block.h"
#include <ascension/fs/ext2.h>
#include <ascension/fs/ext4.h>
#include "lib/string.h"

extern const char *kernel_boot_cmdline;

static bool cmdline_extract_arg(const char *prefix, char *out, size_t out_cap) {
  if (!kernel_boot_cmdline || !prefix || !out || out_cap == 0)
    return false;
  size_t prefix_len = strlen(prefix);
  const char *position = kernel_boot_cmdline;
  while (*position) {
    while (*position && strchr(" \t\r\n", *position))
      position++;
    const char *start = position;
    while (*position && !strchr(" \t\r\n", *position))
      position++;
    size_t token_len = (size_t)(position - start);
    if (token_len > prefix_len && strncmp(start, prefix, prefix_len) == 0) {
      size_t value_len = token_len - prefix_len;
      if (value_len >= out_cap)
        value_len = out_cap - 1;
      memcpy(out, start + prefix_len, value_len);
      out[value_len] = '\0';
      return value_len > 0;
    }
  }
  return false;
}

static struct block_device *find_requested_root(const char *spec) {
  if (strncmp(spec, "PARTUUID=", 9) == 0 ||
      strncmp(spec, "partuuid:", 9) == 0)
    return block_find_by_partuuid(spec + 9);
  if (strncmp(spec, "PARTLABEL=", 10) == 0 ||
      strncmp(spec, "partlabel:", 10) == 0)
    return block_find_by_partlabel(spec + 10);
  return block_get_by_name(spec);
}

bool kinit_mount_root(void) {
  bool waited_storage = false;
  bool waited_usb = false;
  bool waited_root = false;

retry_mount:
  ;
  struct block_device *boot_dev = NULL;
  struct block_device *ramdisk = block_get_by_name("ram0");
  if (ramdisk) {
    boot_dev = block_find_partition(ramdisk, 1);
    if (boot_dev &&
        (ext4_mount_root(boot_dev) == 0 || ext2_mount_root(boot_dev) == 0)) {
      block_put(ramdisk);
      goto mount_success;
    }
    block_put(boot_dev);

    boot_dev = ramdisk;
    if (ext4_mount_root(boot_dev) == 0 || ext2_mount_root(boot_dev) == 0)
      goto mount_success;
    block_put(boot_dev);
  }

  char root_spec[128];
  if (cmdline_extract_arg("root=", root_spec, sizeof(root_spec))) {
    boot_dev = find_requested_root(root_spec);
    if (!boot_dev && !waited_root) {
      /* USB mass storage publishes its partitions from a separate worker
       * after controller discovery. Give an explicit root time to appear. */
      waited_root = true;
      for (unsigned attempt = 0; !boot_dev && attempt < 200; attempt++) {
        lapic_timer_sleep(25);
        boot_dev = find_requested_root(root_spec);
      }
    }
    if (boot_dev) {
      kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                               " Mounting requested root=: "));
      kprintf("%s", (boot_dev->name));
      kprintf("%s", ("...\n"));
      if (ext4_mount_root(boot_dev) == 0 || ext2_mount_root(boot_dev) == 0)
        goto mount_success;
      block_put(boot_dev);
    } else {
      kprintf("%s", (KLOG_CLR_YELLOW "[ WARN ]" KLOG_CLR_RESET
                                " Requested root= device not found: "));
      kprintf("%s", (root_spec));
      kprintf("%s", ("\n"));
    }
  }

  boot_dev = block_find_by_partlabel("AvoryOS-Root");
  if (!boot_dev)
    boot_dev = block_find_by_partlabel("rootfs");
  if (!boot_dev)
    boot_dev = block_find_by_type(PART_TYPE_LINUX_ROOT);

  if (boot_dev) {
    kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                             " Identified root partition: "));
    kprintf("%s", (boot_dev->name));
    if (boot_dev->partlabel[0]) {
      kprintf("%s", (" (\""));
      kprintf("%s", (boot_dev->partlabel));
      kprintf("%s", ("\")"));
    }
    kprintf("%s", ("...\n"));
    if (ext4_mount_root(boot_dev) == 0 || ext2_mount_root(boot_dev) == 0)
      goto mount_success;
    block_put(boot_dev);
  }

  for (int i = 1; i < block_count(); i++) {
    boot_dev = block_get(i);
    if (!boot_dev)
      continue;
    kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                             " Attempting to mount root from partition: "));
    kprintf("%s", (boot_dev->name));
    kprintf("%s", ("...\n"));
    if (ext4_mount_root(boot_dev) == 0 || ext2_mount_root(boot_dev) == 0)
      goto mount_success;
    block_put(boot_dev);
  }

  boot_dev = block_get(0);
  if (boot_dev) {
    kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                             " Attempting to mount root from raw device: "));
    kprintf("%s", (boot_dev->name));
    kprintf("%s", ("...\n"));
    if (ext4_mount_root(boot_dev) == 0 || ext2_mount_root(boot_dev) == 0)
      goto mount_success;
    block_put(boot_dev);
  }

  if (!waited_storage && !kinit_storage_is_done()) {
    waited_storage = true;
    kinit_wait_storage_ready();
    goto retry_mount;
  }

  if (!waited_usb && !kinit_usb_is_done()) {
    waited_usb = true;
    kinit_wait_usb_ready();
    goto retry_mount;
  }

  kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                         " Failed to mount root filesystem on any device.\n"));
  return false;

mount_success:
  boot_prof_mark("mount_root_done");
  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Root filesystem mounted successfully.\n"));
  return true;
}
