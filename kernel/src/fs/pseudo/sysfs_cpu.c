#include "sysfs_internal.h"

static void sysfs_populate_block(vfs_node_t *block_class_dir) {
  int count = block_count();
  for (int i = 0; i < count; i++) {
    struct block_device *bd = block_get(i);
    if (bd)
      sysfs_block_class_entry(block_class_dir, bd);
    block_put(bd);
  }
}

// /sys/block — Linux's top-level alias for the block class.  Tools such as
// libblkid (and therefore GIO's volume monitors) enumerate devices here and
// follow the entry to read queue/holders/dev attributes.  Entries are
// symlinks into /sys/class/block, which holds the real nodes.
static void sysfs_populate_block_alias(vfs_node_t *block_root) {
  if (!block_root)
    return;
  int count = block_count();
  for (int i = 0; i < count; i++) {
    struct block_device *bd = block_get(i);
    if (!bd)
      continue;
    char target[96];
    snprintf(target, sizeof(target), "../class/block/%s", bd->name);
    sysfs_symlink(block_root, bd->name, target);
    block_put(bd);
  }
}

// CPU devices population

static void sysfs_populate_cpus(vfs_node_t *cpu_dir) {
  uint32_t count = cpu_get_count();
  char name[16];
  for (uint32_t i = 0; i < count; i++) {
    strcpy(name, "cpu");
    u64_to_dec(i, name + 3);
    vfs_node_t *cdir = sysfs_mkdir(cpu_dir, name);
    if (!cdir)
      continue;
    sysfs_mkfile(cdir, "online", "1\n");
    /* Linux normalizes maximum CPU capacity to 1024. AvoryOS currently
     * treats every CPU equally, so expose that homogeneous capacity on
     * each CPU for Qt and other userspace topology probes. */
    sysfs_mkfile(cdir, "cpu_capacity", "1024\n");
    int node = numa_cpu_to_node(i);
    char nodename[16];
    strcpy(nodename, "node");
    u64_to_dec(node, nodename + 4);
    sysfs_mkdir(cdir, nodename);
  }
  /* Highest CPU ID supported by this kernel, independent of online count. */
  char kernel_max[16];
  u64_to_dec(MAX_CPUS - 1, kernel_max);
  strcat(kernel_max, "\n");
  sysfs_mkfile(cpu_dir, "kernel_max", kernel_max);
  // Also add a 'possible' and 'present' file at the cpu/ level
  char cpumask[16];
  strcpy(cpumask, "0-");
  u64_to_dec(count - 1, cpumask + 2);
  strcat(cpumask, "\n");
  sysfs_mkfile(cpu_dir, "possible", cpumask);
  sysfs_mkfile(cpu_dir, "present", cpumask);
  sysfs_mkfile(cpu_dir, "online", cpumask);
}

static void sysfs_populate_nodes(vfs_node_t *node_dir) {
  uint32_t count = numa_node_count();
  char nodestr[32];

  if (count > 1) {
    strcpy(nodestr, "0-");
    u64_to_dec(count - 1, nodestr + 2);
    strcat(nodestr, "\n");
  } else {
    strcpy(nodestr, "0\n");
  }

  sysfs_mkfile(node_dir, "online", nodestr);
  sysfs_mkfile(node_dir, "possible", nodestr);
  sysfs_mkfile(node_dir, "has_cpu", nodestr);
  sysfs_mkfile(node_dir, "has_normal_memory", nodestr);

  for (uint32_t i = 0; i < count; i++) {
    struct numa_node *n = numa_get_node(i);
    if (!n || !n->online)
      continue;

    char nname[16];
    strcpy(nname, "node");
    u64_to_dec(i, nname + 4);
    vfs_node_t *ndir = sysfs_mkdir(node_dir, nname);
    if (!ndir)
      continue;

    // cpumap
    char cpumap[32];
    u32_to_hex((uint32_t)n->cpu_mask, cpumap, 8);
    strcat(cpumap, "\n");
    sysfs_mkfile(ndir, "cpumap", cpumap);

    // cpulist
    char cpulist[32];
    int first_cpu = -1, last_cpu = -1;
    for (int c = 0; c < 64; c++) {
      if (n->cpu_mask & (1ULL << c)) {
        if (first_cpu < 0) first_cpu = c;
        last_cpu = c;
      }
    }
    if (first_cpu >= 0) {
      if (first_cpu == last_cpu) {
        u64_to_dec(first_cpu, cpulist);
        strcat(cpulist, "\n");
      } else {
        u64_to_dec(first_cpu, cpulist);
        strcat(cpulist, "-");
        u64_to_dec(last_cpu, cpulist + strlen(cpulist));
        strcat(cpulist, "\n");
      }
    } else {
      strcpy(cpulist, "0\n");
    }
    sysfs_mkfile(ndir, "cpulist", cpulist);

    // distance
    char distance[128] = "";
    for (uint32_t j = 0; j < count; j++) {
      char dstr[16];
      u64_to_dec(numa_distance(i, j), dstr);
      strcat(distance, dstr);
      if (j + 1 < count)
        strcat(distance, " ");
      else
        strcat(distance, "\n");
    }
    sysfs_mkfile(ndir, "distance", distance);

    // meminfo
    char meminfo[256];
    strcpy(meminfo, "Node ");
    u64_to_dec(i, meminfo + strlen(meminfo));
    strcat(meminfo, " MemTotal: ");
    u64_to_dec(n->total_memory / 1024, meminfo + strlen(meminfo));
    strcat(meminfo, " kB\nNode ");
    u64_to_dec(i, meminfo + strlen(meminfo));
    strcat(meminfo, " MemFree: ");
    u64_to_dec(n->usable_memory / 1024, meminfo + strlen(meminfo));
    strcat(meminfo, " kB\nNode ");
    u64_to_dec(i, meminfo + strlen(meminfo));
    strcat(meminfo, " MemUsed: ");
    uint64_t used = (n->total_memory > n->usable_memory) ? (n->total_memory - n->usable_memory) : 0;
    u64_to_dec(used / 1024, meminfo + strlen(meminfo));
    strcat(meminfo, " kB\n");
    sysfs_mkfile(ndir, "meminfo", meminfo);
  }
}

// True when the kernel command line asks for systemd as init (init=...systemd).
static bool sysfs_init_is_systemd(void) {
  extern const char *kernel_boot_cmdline;
  const char *p = kernel_boot_cmdline;
  while (p && (p = strstr(p, "init=")) != NULL) {
    bool key_start = p == kernel_boot_cmdline || p[-1] == ' ' || p[-1] == '\t';
    p += 5;
    if (!key_start)
      continue;
    const char *end = p;
    while (*end && *end != ' ' && *end != '\t' && *end != '\n')
      end++;
    for (const char *q = p; q + 7 <= end; q++)
      if (strncmp(q, "systemd", 7) == 0)
        return true;
    return false;
  }
  return false;
}

// Main init

static bool sysfs_efi_boot;

void sysfs_set_efi_boot(bool enabled) {
  sysfs_efi_boot = enabled;
}

void sysfs_init(void) {
  if (!fs_root)
    return;

  // Find or create the /sys directory on the root filesystem
  vfs_node_t *sys_dir = vfs_finddir(fs_root, "sys");
  if (!sys_dir && VFS_OP(fs_root, mkdir)) {
    fs_root->ops->mkdir(fs_root, "sys", 0755);
    /* The first lookup may have cached ENOENT. Publish the newly created
     * mountpoint before looking it up again. */
    vfs_dentry_invalidate(fs_root, "sys");
    sys_dir = vfs_finddir(fs_root, "sys");
  }
  if (!sys_dir) {
    kprintf("%s", ("[SYSFS] Could not find/create /sys\n"));
    return;
  }

  // Create a fresh ramfs root and mount it over /sys — same pattern as procfs
  vfs_node_t *sysfs_root = kmalloc(sizeof(vfs_node_t));
  if (!sysfs_root) {
    vfs_close(sys_dir);
    return;
  }
  vfs_node_init(sysfs_root);
  strcpy(sysfs_root->name, "sys");
  /* Every sysfs lookup traverses this root. Without search permission,
   * non-root libdrm/Mesa clients cannot discover even world-readable GPU
   * attributes, and KWin exits with "Found no render device". */
  sysfs_root->mask = 0555;
  ramfs_mount_on(sysfs_root);
  static const struct vfs_node_ops sysfs_root_ops = {
      .statfs = sysfs_statfs,
  };
  sysfs_root->ops = &sysfs_root_ops;
  uevent_root = sysfs_root;
  vfs_mount_ex(sys_dir, sysfs_root, "sysfs", "sysfs", "/sys");
  vfs_close(sys_dir);

  if (sysfs_efi_boot) {
    vfs_node_t *firmware = sysfs_mkdir(sysfs_root, "firmware");
    if (firmware)
      sysfs_mkdir(firmware, "efi");
  }

  // /sys/bus/pci/devices
  vfs_node_t *bus_dir = sysfs_mkdir(sysfs_root, "bus");
  vfs_node_t *pci_dir = sysfs_mkdir(bus_dir, "pci");

  // /sys/module/user_namespace/parameters/enable (queried by bwrap/flatpak)
  vfs_node_t *module_dir = sysfs_mkdir(sysfs_root, "module");
  if (module_dir) {
    vfs_node_t *userns_dir = sysfs_mkdir(module_dir, "user_namespace");
    if (userns_dir) {
      vfs_node_t *params_dir = sysfs_mkdir(userns_dir, "parameters");
      if (params_dir) {
        sysfs_mkfile(params_dir, "enable", "N\n");
      }
    }
  }

  // /sys/class
  vfs_node_t *class_dir = sysfs_mkdir(sysfs_root, "class");

  // /sys/devices
  // Must be created before class/drm so the symlink target dirs exist
  vfs_node_t *devices_dir = sysfs_mkdir(sysfs_root, "devices");
  sysfs_pci_init(pci_dir, devices_dir);
  vfs_node_t *system_dir = sysfs_mkdir(devices_dir, "system");
  vfs_node_t *cpu_dir = sysfs_mkdir(system_dir, "cpu");
  sysfs_populate_cpus(cpu_dir);
  vfs_node_t *node_dir = sysfs_mkdir(system_dir, "node");
  sysfs_populate_nodes(node_dir);

  // /sys/class/block
  vfs_node_t *block_class = sysfs_mkdir(class_dir, "block");
  block_class_root = block_class;
  sysfs_populate_block(block_class);

  // /sys/block — top-level alias for the block class.  Created after the
  // class so the symlink targets exist.
  vfs_node_t *block_alias = sysfs_mkdir(sysfs_root, "block");
  block_alias_root = block_alias;
  sysfs_populate_block_alias(block_alias);

  // /sys/class/net
  net_class_root = sysfs_mkdir(class_dir, "net");

  // /sys/class/power_supply
  // (filled in by acpi/power_supply.c with the devices the firmware has).
  sysfs_mkdir(class_dir, "power_supply");

  // /sys/class/drm (populated for LinuxKPI minors during initcalls, and for
  // native ascentdrm in sysfs_register_ascentdrm() once card numbering is known).
  drm_class_root = sysfs_mkdir(class_dir, "drm");
  drm_class_devices_root = drm_class_root ? sysfs_mkdir(drm_class_root, "devices") : NULL;
  sysfs_devices_root = devices_dir;

  // /sys/devices/virtual/input/input0/event0
  vfs_node_t *virtual_dir = sysfs_mkdir(devices_dir, "virtual");
  sysfs_symlink(virtual_dir, "subsystem", "../../class");
  vfs_node_t *virtual_input_dir = sysfs_mkdir(virtual_dir, "input");
  sysfs_symlink(virtual_input_dir, "subsystem", "../../../class/input");
  vfs_node_t *input0_dir = sysfs_mkdir(virtual_input_dir, "input0");
  vfs_node_t *event0_dir = sysfs_mkdir(input0_dir, "event0");

  sysfs_mkfile(event0_dir, "dev", "13:64\n");
  sysfs_mkfile(event0_dir, "uevent",
               "MAJOR=13\nMINOR=64\nDEVNAME=input/event0\n"
               "SUBSYSTEM=input\nID_INPUT=1\nID_INPUT_KEYBOARD=1\n"
               "ID_BUS=isa\n"
               "PRODUCT=3/1/1/ab41\n"
               "ID_SERIAL=ascentos_kbd\nNAME=\"AscentOS Keyboard\"\n"
               "ID_SEAT=seat0\n");
  sysfs_mkfile(input0_dir, "uevent",
               "SUBSYSTEM=input\nID_INPUT=1\nID_INPUT_KEYBOARD=1\n"
               "NAME=\"AscentOS Keyboard\"\n"
               "PRODUCT=3/1/1/ab41\n"
               "ID_SEAT=seat0\n");
  sysfs_mkfile(input0_dir, "name", "AscentOS Keyboard\n");
  vfs_node_t *id0_dir = sysfs_mkdir(input0_dir, "id");
  sysfs_mkfile(id0_dir, "bustype", "0011\n");
  sysfs_mkfile(id0_dir, "vendor", "0001\n");
  sysfs_mkfile(id0_dir, "product", "0001\n");
  sysfs_mkfile(id0_dir, "version", "ab41\n");

  sysfs_symlink(input0_dir, "subsystem", "../../../../class/input");
  sysfs_symlink(event0_dir, "subsystem", "../../../../../class/input");
  sysfs_symlink(event0_dir, "device", "..");

  // /sys/class/input/event0 symlink
  vfs_node_t *input_class = sysfs_mkdir(class_dir, "input");
  sysfs_symlink(input_class, "event0",
                "../../devices/virtual/input/input0/event0");

  // /sys/devices/virtual/input/input1/event1
  vfs_node_t *input1_dir = sysfs_mkdir(virtual_input_dir, "input1");
  vfs_node_t *event1_dir = sysfs_mkdir(input1_dir, "event1");

  sysfs_mkfile(event1_dir, "dev", "13:65\n");
  sysfs_mkfile(event1_dir, "uevent",
               "MAJOR=13\nMINOR=65\nDEVNAME=input/event1\n"
               "SUBSYSTEM=input\nID_INPUT=1\nID_INPUT_MOUSE=1\n"
               "ID_SERIAL=ascentos_mouse\nNAME=\"AscentOS Mouse\"\n"
               "ID_SEAT=seat0\n");
  sysfs_mkfile(input1_dir, "uevent",
               "SUBSYSTEM=input\nID_INPUT=1\nID_INPUT_MOUSE=1\n"
               "NAME=\"AscentOS Mouse\"\n"
               "PRODUCT=3/1/1/ab42\n"
               "ID_SEAT=seat0\n");
  sysfs_mkfile(input1_dir, "name", "AscentOS Mouse\n");
  vfs_node_t *id1_dir = sysfs_mkdir(input1_dir, "id");
  sysfs_mkfile(id1_dir, "bustype", "0011\n");
  sysfs_mkfile(id1_dir, "vendor", "0002\n");
  sysfs_mkfile(id1_dir, "product", "0005\n");
  sysfs_mkfile(id1_dir, "version", "0000\n");

  sysfs_symlink(input1_dir, "subsystem", "../../../../class/input");
  sysfs_symlink(event1_dir, "subsystem", "../../../../../class/input");
  sysfs_symlink(event1_dir, "device", "..");

  // /sys/class/input/event1 symlink
  sysfs_symlink(input_class, "event1",
                "../../devices/virtual/input/input1/event1");

  // Add devices/ directory under input_class so that
  // /sys/subsystem/input/devices/ enumeration finds input devices
  vfs_node_t *input_devices_dir = sysfs_mkdir(input_class, "devices");
  if (input_devices_dir) {
    sysfs_symlink(input_devices_dir, "event0", "../event0");
    sysfs_symlink(input_devices_dir, "event1", "../event1");
  }

  // ALSA cards are parent devices; only control/PCM children have devnums.
  // udev's sound rules write ../uevent on controlC0 to initialize its card.
  sound_class_root = sysfs_mkdir(class_dir, "sound");
  sound_virtual_root = sysfs_mkdir(virtual_dir, "sound");
  vfs_node_t *sound_card = sysfs_mkdir(sound_virtual_root, "card0");
  if (sound_class_root && sound_card) {
    sysfs_mkfile(sound_card, "number", "0\n");
    sysfs_mkfile(sound_card, "id", "HDA\n");
    /* PipeWire's ALSA monitor ignores cards until SOUND_INITIALIZED is
     * present. Linux normally gets this property from udev's sound-card
     * rule after controlC0 arrives; include it on the coldplug card event as
     * well so discovery does not depend on that sibling-event ordering. */
    sysfs_mkfile(sound_card, "uevent",
                 "SUBSYSTEM=sound\nSOUND_INITIALIZED=1\n");
    sysfs_symlink(sound_card, "subsystem", "../../../../class/sound");
    vfs_node_t *ctl = sysfs_mkdir(sound_card, "controlC0");
    sysfs_mkfile(ctl, "dev", "116:0\n");
    sysfs_mkfile(ctl, "uevent", "MAJOR=116\nMINOR=0\nDEVNAME=snd/controlC0\nSUBSYSTEM=sound\n");
    sysfs_symlink(ctl, "subsystem", "../../../../../class/sound");
    vfs_node_t *pcm = sysfs_mkdir(sound_card, "pcmC0D0p");
    sysfs_mkfile(pcm, "dev", "116:24\n");
    sysfs_mkfile(pcm, "uevent", "MAJOR=116\nMINOR=24\nDEVNAME=snd/pcmC0D0p\nSUBSYSTEM=sound\n");
    sysfs_mkfile(pcm, "pcm_class", "generic\n");
    sysfs_symlink(pcm, "subsystem", "../../../../../class/sound");
    sysfs_symlink(sound_class_root, "card0", "../../devices/virtual/sound/card0");
    sysfs_symlink(sound_class_root, "controlC0", "../../devices/virtual/sound/card0/controlC0");
    sysfs_symlink(sound_class_root, "pcmC0D0p", "../../devices/virtual/sound/card0/pcmC0D0p");
    sound_class_devices_root = sysfs_mkdir(sound_class_root, "devices");
    sysfs_symlink(sound_class_devices_root, "card0", "../../../devices/virtual/sound/card0");
    sysfs_symlink(sound_class_devices_root, "controlC0", "../../../devices/virtual/sound/card0/controlC0");
    sysfs_symlink(sound_class_devices_root, "pcmC0D0p", "../../../devices/virtual/sound/card0/pcmC0D0p");
  }

  // /sys/class/tty/tty0/active — elogind manager_connect_console() opens it
  // to watch foreground VT switches; seat_read_active_vt() parses the content
  // with vtnr_from_tty(), which expects a TTY *name* ("tty1"), not a bare
  // number ("0"/"1" fail its "tty" prefix check with EINVAL). AvoryOS has a
  // single console; report VT 1. Without the file elogind warns "System has
  // /dev/tty0 but not .../active".
  vfs_node_t *tty_class = sysfs_mkdir(class_dir, "tty");
  if (tty_class) {
    vfs_node_t *tty0_dir = sysfs_mkdir(tty_class, "tty0");
    if (tty0_dir)
      sysfs_mkfile(tty0_dir, "active", "tty1\n");
    /* Tells systemd that /dev/console is a virtual terminal. It otherwise
     * takes it for a serial line and waits 1/3 s for a terminal-name reply. */
    vfs_node_t *console_dir = sysfs_mkdir(tty_class, "console");
    if (console_dir)
      sysfs_mkfile(console_dir, "active", "tty0\n");
  }

  // /sys/dev/block  /sys/dev/char
  vfs_node_t *dev_dir = sysfs_mkdir(sysfs_root, "dev");
  vfs_node_t *dev_block_dir = sysfs_mkdir(dev_dir, "block");
  block_devnum_root = dev_block_dir;
  /* UDisks2 resolves every block device through /sys/dev/block/<major>:<minor>
   * (libudev's sysname path). Without these symlinks it sees /sys/block but
   * cannot map a /dev node back to its sysfs entry, so no StorageVolume gets
   * a Size or MountPoints and Plasma Disk Usage stays at 0 B. */
  if (dev_block_dir) {
    int bcount = block_count();
    for (int bi = 0; bi < bcount; bi++) {
      struct block_device *bd = block_get(bi);
      if (!bd)
        continue;
      if (!bd->name[0]) {
        block_put(bd);
        continue;
      }
      char link_name[32];
      char majbuf[16], minbuf[16];
      u64_to_dec(bd->linux_major, majbuf);
      u64_to_dec(bd->linux_minor, minbuf);
      strcpy(link_name, majbuf);
      strcat(link_name, ":");
      strcat(link_name, minbuf);
      char link_target[96];
      snprintf(link_target, sizeof(link_target), "../../class/block/%s",
               bd->name);
      sysfs_symlink(dev_block_dir, link_name, link_target);
      block_put(bd);
    }
  }
  vfs_node_t *char_dir = sysfs_mkdir(dev_dir, "char");
  sysfs_dev_char_root = char_dir;

  // Input char devices: /sys/dev/char/13:64 -> symlink to virtual device
  // Relative from /sys/dev/char/13:64 :
  // ../../devices/virtual/input/input0/event0
  sysfs_symlink(char_dir, "13:64", "../../devices/virtual/input/input0/event0");

  // Input char devices: /sys/dev/char/13:65 -> symlink to virtual device
  // Relative from /sys/dev/char/13:65 :
  // ../../devices/virtual/input/input1/event1
  sysfs_symlink(char_dir, "13:65", "../../devices/virtual/input/input1/event1");

  // Sound char devices (major 116, see alsa_emu.c): libudev resolves
  // /dev/snd/* back to /sys/class/sound through these.
  sysfs_symlink(char_dir, "116:0", "../../devices/virtual/sound/card0/controlC0");
  sysfs_symlink(char_dir, "116:24", "../../devices/virtual/sound/card0/pcmC0D0p");

  // /sys/subsystem
  // libinput and others expect this to exist for device discovery.
  // Modern Linux has /sys/subsystem/ where entries are symlinks to bus or
  // class.
  vfs_node_t *subsystem_dir = sysfs_mkdir(sysfs_root, "subsystem");
  if (subsystem_dir) {
    sysfs_symlink(subsystem_dir, "pci", "../bus/pci");
    sysfs_symlink(subsystem_dir, "input", "../class/input");
    sysfs_symlink(subsystem_dir, "drm", "../class/drm");
    sysfs_symlink(subsystem_dir, "sound", "../class/sound");
  }

  // /sys/kernel
  vfs_node_t *kernel_dir = sysfs_mkdir(sysfs_root, "kernel");
  sysfs_mkfile(kernel_dir, "hostname", "ascentos\n");
  vfs_node_t *thp_dir =
      sysfs_mkdir(sysfs_mkdir(kernel_dir, "mm"), "transparent_hugepage");
  sysfs_mkfile(thp_dir, "hpage_pmd_size", "2097152\n");
  sysfs_mkfile(thp_dir, "defrag", "always defer defer+madvise madvise [never]\n");
  sysfs_mkfile(thp_dir, "shmem_enabled",
               "always within_size advise [never] deny force\n");
  vfs_node_t *thp_enabled = sysfs_mkfile(thp_dir, "enabled", "");
  if (thp_enabled) {
    thp_enabled->mask = 0644;
    thp_enabled->length = 32;
    thp_enabled->read = procfs_sys_thp_enabled_read;
    thp_enabled->write = procfs_sys_thp_enabled_write;
    static const struct vfs_node_ops sysfs_power_ops = {
        .truncate = sysfs_power_state_truncate,
    };
    thp_enabled->ops = &sysfs_power_ops;
  }

  // /sys/power
  vfs_node_t *power_dir = sysfs_mkdir(sysfs_root, "power");
  static const char *const power_files[] = {"state", "disk", "resume"};
  for (int i = 0; i < 3; i++) {
    vfs_node_t *f = sysfs_mkfile(power_dir, power_files[i], "");
    if (!f)
      continue;
    f->length = 32;
    f->read = sysfs_power_read;
    if (i == 2)
      continue; /* set with resume= on the kernel command line */
    f->mask = 0644;
    static const struct vfs_node_ops sysfs_power_ops2 = {
        .truncate = sysfs_power_state_truncate,
    };
    f->ops = &sysfs_power_ops2;
    f->write = i ? sysfs_power_disk_write : sysfs_power_state_write;
  }
  /* The image always starts at a fixed place in a partition, never in a file. */
  sysfs_mkfile(power_dir, "resume_offset", "0\n");

  // /sys/fs/cgroup mountpoint for cgroup2. OpenRC/elogind mount cgroup2
  // here; without the dirs mount(2) fails with ENOENT and elogind fails
  // with "Cannot determine cgroup we are running in: No data available".
  // NOTE: dirs only, no pre-mount. Hybrid layout is tmpfs root + cgroup2/v1
  // subdirs (mounted by OpenRC/elogind). Pre-mounting cgroup2 at root breaks
  // their tmpfs-root expectation (EBUSY) and shadows the container.
  vfs_node_t *fs_dir = sysfs_mkdir(sysfs_root, "fs");
  if (fs_dir)
    sysfs_mkdir(fs_dir, "cgroup");

  // Hybrid root must be tmpfs (container), not sysfs dir: elogind stats
  // /sys/fs/cgroup expecting tmpfs (hybrid) or cgroup2 (unified); sysfs magic
  // yields ENOMEDIUM without further reads. Pre-mount tmpfs here so the first
  // statfs already sees tmpfs; submounts (unified/elogind) stack on top.
  // systemd >= 256 refuses the hybrid layout ("legacy cgroup hierarchy") and
  // mounts cgroup2 on the bare directory itself, so leave it empty there.
  if (!sysfs_init_is_systemd())
    tmpfs_mount_at("/sys/fs/cgroup");

  kprintf("%s", ("[OK] SysFS initialized at /sys\n"));
}

/* `echo value > file` opens with O_TRUNC, which must succeed and do nothing.
 * Not shared with other nodes: ramfs_mount_node() tells ops tables apart by
 * their truncate handler. */
int sysfs_dyn_truncate(vfs_node_t *node, uint32_t size) {
  (void)node;
  return size == 0 ? 0 : -22;
}

int sysfs_dyn_chmod(vfs_node_t *node, uint16_t permission) {
  node->mask = permission & 07777;
  return 0;
}

int sysfs_dyn_chown(vfs_node_t *node, uint32_t uid, uint32_t gid) {
  if (uid != UINT32_MAX)
    node->uid = uid;
  if (gid != UINT32_MAX)
    node->gid = gid;
  return 0;
}

uint32_t sysfs_dyn_attr_read(vfs_node_t *node, uint32_t offset,
                                    uint32_t size, uint8_t *buffer) {
  struct sysfs_dyn_attr *attr = node ? (struct sysfs_dyn_attr *)node->device : NULL;
  char *tmp;
  int len;
  uint32_t n;

  if (!attr || !attr->show || !size)
    return 0;

  tmp = kmalloc(PAGE_SIZE);
  if (!tmp)
    return 0;
  len = attr->show(attr->ctx, tmp, PAGE_SIZE);
  if (len == -61) { /* ENODATA: the value is currently unknown */
    kfree(tmp);
    return (uint32_t)-61;
  }
  if (len < 0)
    len = 0;
  if (offset >= (uint32_t)len) {
    kfree(tmp);
    return 0;
  }
  n = (uint32_t)len - offset;
  if (n > size)
    n = size;
  memcpy(buffer, tmp + offset, n);
  kfree(tmp);
  return n;
}

uint32_t sysfs_dyn_bin_read(vfs_node_t *node, uint32_t offset,
                                   uint32_t size, uint8_t *buffer) {
  struct sysfs_dyn_bin *bin = node ? (struct sysfs_dyn_bin *)node->device : NULL;
  int n;

  if (!bin || !bin->read || !size)
    return 0;
  n = bin->read(bin->ctx, offset, (char *)buffer, size);
  return n < 0 ? 0 : (uint32_t)n;
}

uint32_t sysfs_dyn_attr_write(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  struct sysfs_dyn_attr *attr = node ? (struct sysfs_dyn_attr *)node->device : NULL;
  char *tmp;
  int ret;

  (void)offset;
  if (!attr || !attr->store || !size)
    return 0;

  tmp = kmalloc((size_t)size + 1);
  if (!tmp)
    return 0;
  memcpy(tmp, buffer, size);
  tmp[size] = '\0';
  ret = attr->store(attr->ctx, tmp, size);
  kfree(tmp);
  /* Not 0: writers retry a write that made no progress. */
  return ret < 0 ? (uint32_t)ret : size;
}
