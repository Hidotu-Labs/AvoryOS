#include "procfs_global_internal.h"

uint32_t procfs_stat_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                          uint8_t *buffer) {
  char *buf = kmalloc(2048);
  if (!buf)
    return 0;

  uint32_t ncpus = cpu_get_count();
  if (ncpus == 0)
    ncpus = 1;

  /* Snapshot scheduler-accounted time per CPU. USER_HZ=100, so one jiffy is
   * 10 ms. Aggregate by summing the real CPU-local counters below. */
  uint64_t total_user_ms = 0, total_system_ms = 0, total_idle_ms = 0;
  uint64_t cpu_user_ms[MAX_CPUS] = {0};
  uint64_t cpu_system_ms[MAX_CPUS] = {0};
  uint64_t cpu_idle_ms[MAX_CPUS] = {0};
  if (ncpus > MAX_CPUS)
    ncpus = MAX_CPUS;
  for (uint32_t i = 0; i < ncpus; i++) {
    sched_get_cpu_times(i, &cpu_user_ms[i], &cpu_system_ms[i],
                        &cpu_idle_ms[i]);
    total_user_ms += cpu_user_ms[i];
    total_system_ms += cpu_system_ms[i];
    total_idle_ms += cpu_idle_ms[i];
  }

  uint64_t user_jiffies = total_user_ms / 10;
  uint64_t system_jiffies = total_system_ms / 10;
  uint64_t idle_jiffies = total_idle_ms / 10;

  /* "cpu" aggregate line: fields are user nice system idle iowait irq softirq */
  int pos = snprintf(buf, 2048,
      "cpu  %llu 0 %llu %llu 0 0 0 0 0 0\n",
      (unsigned long long)user_jiffies,
      (unsigned long long)system_jiffies,
      (unsigned long long)idle_jiffies);

  for (uint32_t i = 0; i < ncpus; i++) {
    pos += snprintf(buf + pos, 2048 - pos,
        "cpu%u %llu 0 %llu %llu 0 0 0 0 0 0\n",
        i,
        (unsigned long long)(cpu_user_ms[i] / 10),
        (unsigned long long)(cpu_system_ms[i] / 10),
        (unsigned long long)(cpu_idle_ms[i] / 10));
  }

  uint16_t nthreads = sched_get_thread_count();
  pos += snprintf(buf + pos, 2048 - pos,
      "intr 0\n"
      "ctxt 0\n"
      "btime %llu\n"
      "processes %u\n"
      "procs_running %u\n"
      "procs_blocked 0\n",
      (unsigned long long)rtc_get_boot_timestamp(),
      (unsigned int)nthreads,
      (unsigned int)sched_get_runnable_thread_count());

  node->length = (uint32_t)pos;
  if (offset >= (uint32_t)pos) {
    kfree(buf);
    return 0;
  }
  if (offset + size > (uint32_t)pos)
    size = (uint32_t)pos - offset;
  memcpy(buffer, buf + offset, size);
  kfree(buf);
  return size;
}

// /proc/loadavg — "load1 load5 load15 running/total last_pid\n"
uint32_t procfs_loadavg_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
  char buf[128];

  uint16_t nthreads = sched_get_thread_count();

  uint32_t running = sched_get_runnable_thread_count();
  if (running == 0)
    running = 1;

  uint64_t load[3], cent[3]; /* hundredths, rounded */
  sched_get_load(load);
  for (int i = 0; i < 3; i++)
    cent[i] = (load[i] * 100 + (1u << (SCHED_LOAD_SHIFT - 1))) >>
              SCHED_LOAD_SHIFT;

  int len = snprintf(buf, sizeof(buf),
      "%llu.%02llu %llu.%02llu %llu.%02llu %u/%u 1\n",
      (unsigned long long)(cent[0] / 100), (unsigned long long)(cent[0] % 100),
      (unsigned long long)(cent[1] / 100), (unsigned long long)(cent[1] % 100),
      (unsigned long long)(cent[2] / 100), (unsigned long long)(cent[2] % 100),
      running, (unsigned int)nthreads);

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

uint32_t procfs_heapinfo_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                              uint8_t *buffer) {
  // 4KB should be plenty for heap info
  char *buf = kmalloc_fallback(4096);
  if (!buf)
    return 0;

  heap_get_info(buf, 4096);

  uint32_t len = strlen(buf);
  node->length = len;

  if (offset >= len) {
    kfree(buf);
    return 0;
  }
  if (offset + size > len) {
    size = len - offset;
  }
  memcpy(buffer, buf + offset, size);
  kfree(buf);
  return size;
}

uint32_t procfs_version_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
  char buf[256];
  int len = snprintf(buf, sizeof(buf),
      "%s version %s (gcc) #1 SMP %s %s\n",
      AVORY_BUILD_NAME, AVORY_BUILD_VERSION, AVORY_BUILD_TAG, avory_build_id);

  node->length = (uint32_t)len;
  if (offset >= (uint32_t)len)
    return 0;
  if (offset + size > (uint32_t)len)
    size = (uint32_t)len - offset;
  memcpy(buffer, buf + offset, size);
  return size;
}

uint32_t procfs_filesystems_read(vfs_node_t *node, uint32_t offset,
                                 uint32_t size, uint8_t *buffer) {
  // List the filesystem types the kernel supports.
  // "nodev" prefix means the fs doesn't require a block device.
  // Unified-only: advertise cgroup2, not v1. Hybrid submounts still succeed
  // if attempted (harmless), but root validity (controllers content) decides.
  // NOTE: hybrid v1 lines in pid/cgroup + /proc/cgroups cover elogind's own
  // legacy controller lookup; filesystems list stays v2-only so OpenRC
  // defaults to unified root.
  const char *fs =
      "nodev\tsysfs\n"
      "nodev\ttmpfs\n"
      "nodev\tdevtmpfs\n"
      "nodev\tproc\n"
      "nodev\tdevfs\n"
      "nodev\tdevpts\n"
      "nodev\tramfs\n"
      "nodev\tfuse\n"
      "nodev\tcgroup\n"
      "nodev\tcgroup2\n"
      "\text2\n"
      "\text3\n"
      "\text4\n"
      "\tvfat\n"
      "\texfat\n";

  uint32_t len = (uint32_t)strlen(fs);
  node->length = len;
  if (offset >= len)
    return 0;
  if (offset + size > len)
    size = len - offset;
  memcpy(buffer, fs + offset, size);
  return size;
}

/* /proc/cgroups — v1 hierarchy table matching pid/cgroup stub lines.
 * Header + single elogind controller (hierarchy 2, enabled). */
uint32_t procfs_cgroups_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
  static const char cgroups_text[] =
      "#subsys_name\thierarchy\tnum_cgroups\tenabled\n"
      "elogind\t2\t1\t1\n";
  uint32_t len = (uint32_t)(sizeof(cgroups_text) - 1);
  if (node)
    node->length = len;
  if (offset >= len)
    return 0;
  if (offset + size > len)
    size = len - offset;
  memcpy(buffer, cgroups_text + offset, size);
  return size;
}

/* /proc/klog — the persistent boot-log ring (console/klog.c).  Reading from
 * offset 0 rewinds to the oldest retained byte. */
uint32_t procfs_klog_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                          uint8_t *buffer) {
  uint32_t total = klog_ring_length();
  node->length = total;
  return klog_ring_read(offset, size, buffer);
}

/* /proc/bootlog — frozen boot-log snapshot (console/klog.c). */
uint32_t procfs_bootlog_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
  uint32_t total = klog_bootlog_length();
  node->length = total;
  return klog_bootlog_read(offset, size, buffer);
}

/* /proc/boot_kernel — the kernel file this boot was loaded from (kernel.c). */
uint32_t procfs_boot_kernel_read(vfs_node_t *node, uint32_t offset,
                                 uint32_t size, uint8_t *buffer) {
  extern const uint8_t *kernel_boot_image;
  extern uint64_t kernel_boot_image_size;
  node->length = (uint32_t)kernel_boot_image_size;
  if (!kernel_boot_image || offset >= kernel_boot_image_size)
    return 0;
  if (size > kernel_boot_image_size - offset)
    size = (uint32_t)(kernel_boot_image_size - offset);
  memcpy(buffer, kernel_boot_image + offset, size);
  return size;
}

/* /proc/usb — USB controller/device/HID-driver diagnostics (drivers/usb). */
uint32_t procfs_usb_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                         uint8_t *buffer) {
  (void)node;
  return usb_diag_read(offset, size, buffer);
}

/* /proc/sysrq-trigger, only the "c" command: crash the kernel on purpose, to
 * check that the panic screen can be seen on this machine. */
uint32_t procfs_sysrq_write(vfs_node_t *node, uint32_t offset, uint32_t size,
                            uint8_t *buffer) {
  (void)node; (void)offset;
  if (!capability_has_init_ns(sched_get_current(), CAP_SYS_ADMIN))
    return (uint32_t)-1;
  if (size && buffer[0] == 'c') {
    kprintf("sysrq: Trigger a crash\n");
    __asm__ volatile("ud2");
  }
  return size;
}

uint32_t procfs_gpu_frames_read(vfs_node_t *node, uint32_t offset,
                                uint32_t size, uint8_t *buffer) {
  (void)node;
  return linuxkpi_gpu_frames_read
             ? linuxkpi_gpu_frames_read(offset, size, buffer) : 0;
}
uint32_t procfs_gpu_frames_write(vfs_node_t *node, uint32_t offset,
                                 uint32_t size, uint8_t *buffer) {
  (void)node; (void)offset;
  return linuxkpi_gpu_frames_write
             ? linuxkpi_gpu_frames_write(size, buffer) : size;
}
uint32_t procfs_kworkers_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                              uint8_t *buffer) {
  (void)node;
  return linuxkpi_kworkers_read ? linuxkpi_kworkers_read(offset, size, buffer)
                                : 0;
}

uint32_t procfs_gpu_debug_read(vfs_node_t *node, uint32_t offset,
                                     uint32_t size, uint8_t *buffer) {
  (void)node; return gpu_diag_read(offset,size,buffer);
}
uint32_t procfs_gpu_debug_write(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer) {
  (void)node; (void)offset; return gpu_diag_control(size,buffer);
}

/* /proc/usb_mouse, /proc/usb_xhci — short per-subsystem views so a single
 * `cat` on a console without scrollback shows the failing pipe. */
uint32_t procfs_usb_mouse_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                               uint8_t *buffer) {
  (void)node;
  return usb_mouse_diag_read(offset, size, buffer);
}

uint32_t procfs_usb_xhci_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                              uint8_t *buffer) {
  (void)node;
  return usb_xhci_diag_read(offset, size, buffer);
}

uint32_t procfs_cmdline_read(vfs_node_t *node, uint32_t offset, uint32_t size,
                             uint8_t *buffer) {
  (void)node;
  const char *cmd = kernel_boot_cmdline ? kernel_boot_cmdline : "";
  uint32_t len = (uint32_t)strlen(cmd);
  uint32_t total = len + 1; /* upstream prints the cmdline plus '\n' */

  if (offset >= total)
    return 0;
  if (offset + size > total)
    size = total - offset;
  for (uint32_t i = 0; i < size; i++) {
    uint32_t pos = offset + i;
    buffer[i] = (pos < len) ? (uint8_t)cmd[pos] : (uint8_t)'\n';
  }
  return size;
}

// Helpers shared by per-PID readers
