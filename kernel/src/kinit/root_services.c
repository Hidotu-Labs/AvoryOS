#include "boot_prof.h"
#include "kinit.h"

#include <ascension/acpi/lid.h>
#include <ascension/acpi/power_supply.h>
#include <ascension/acpi/thermal_zone.h>
#include <ascension/drivers/cpu/cpu_drivers.h>
#include "console/klog.h"
#include <ascension/fault/fault.h>
#include "drivers/gpu/drm/drm.h"
#include "drivers/gpu/virtio_gpu/virtio_gpu.h"
#include "drivers/input/evdev.h"
#include "drivers/input/mouse.h"
#include "drivers/manager/udriver.h"
#include "drivers/storage/block.h"
#include "drivers/storage/loop.h"
#include "fb/framebuffer.h"
#include <ascension/fs/procfs.h>
#include <ascension/fs/ramfs.h>
#include <ascension/fs/random.h>
#include <ascension/fs/sysfs.h>
#include <ascension/fs/tmpfs.h>
#include <ascension/fs/vfs.h>
#include <ascension/mm/pmm.h>
#include "net/core.h"

extern void devfs_init(void);
extern void zram_init(void);
extern void pty_register_devices(void);
extern void watchdog_init(void);
extern void rfkill_init(void);
extern void avm_init(void);
extern void ascentdrm_damage_selftest(void);
extern void ascentdrm_damage_bench(void);
extern void linuxkpi_test_phase0(void);
extern void linuxkpi_run_initcalls(void);

#ifdef LINUXKPI_LINUX_IMPORTED
extern void linuxkpi_radix_init(void);
extern void linuxkpi_time_init(void);
extern void linuxkpi_workqueue_init(void);
extern void linuxkpi_rcu_init(void);
extern void linuxkpi_x86_cpu_init(void);
extern void linuxkpi_run_boot_tests(void);
extern void linuxkpi_param_init(void);
extern void linuxkpi_page_init(void);
extern void linuxkpi_vmalloc_init(void);
extern void linuxkpi_irq_work_init(void);
extern void linuxkpi_percpu_init(void);
extern void rcu_bench_maybe_run(void);
#endif

void kinit_root_services(bool run_selftests) {
  /* systemd >= 258 (dev_is_devtmpfs) checks /proc/self/mountinfo for fstype
   * "devtmpfs" on /dev before enabling PID 1's udev device monitor. */
  ramfs_mount_at_type("/dev", "devtmpfs", "devtmpfs");
  tmpfs_mount_at_sized("/tmp", 256ULL * 1024 * 1024, TMPFS_DEFAULT_MAX_INODES);
  ramfs_mount_at("/run");

  vfs_node_t *run_dir = vfs_resolve_path("/run");
  if (run_dir) {
    vfs_create(run_dir, "utmp", 0664);
    vfs_close(run_dir);
  }

  vfs_node_t *dev_dir = vfs_resolve_path("/dev");
  if (dev_dir) {
    if (VFS_OP(dev_dir, mkdir))
      dev_dir->ops->mkdir(dev_dir, "shm", 01777);
    vfs_close(dev_dir);
  }
  uint64_t shm_bytes = pmm_get_total_memory() / 2;
  if (shm_bytes < TMPFS_SHM_MAX_BYTES)
    shm_bytes = TMPFS_SHM_MAX_BYTES;
  tmpfs_mount_at_sized("/dev/shm", shm_bytes, TMPFS_SHM_MAX_INODES);

  devfs_init();
  cpu_devfs_init();
  fault_init();
  sysfs_init();
  /* Zones were probed during ACPI bring-up, before /sys existed. */
  acpi_thermal_publish_sysfs();
  acpi_power_supply_publish_sysfs();
  cpu_temp_init();
  cpu_power_init();
  udriver_init();
  evdev_init();
  acpi_lid_publish();

  block_repopulate_devices();
  loop_init();
  fb_register_vfs();
  boot_prof_mark("root_devfs_sysfs_evdev_done");
  ascentdrm_init();
  if (virtio_gpu_is_initialized()) {
    if (!virtio_gpu_phase4_bind_drm()) {
      kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                             " VirtIO-GPU DRM backend binding failed.\n"));
    } else if (!virtio_gpu_phase6_start()) {
      kprintf("%s", (KLOG_CLR_YELLOW "[ WARN ]" KLOG_CLR_RESET
                                " VirtIO-GPU Phase 6 unavailable; using synchronous presentation.\n"));
    } else {
      if (!virtio_gpu_phase7_start())
        kprintf("%s", (KLOG_CLR_YELLOW "[ WARN ]" KLOG_CLR_RESET
                                  " VirtIO-GPU Phase 7 hardware cursor unavailable.\n"));
      if (!virtio_gpu_phase8_start())
        kprintf("%s", (KLOG_CLR_YELLOW "[ WARN ]" KLOG_CLR_RESET
                                  " VirtIO-GPU Phase 8 display management unavailable.\n"));
    }
  }
  if (run_selftests && virtio_gpu_is_initialized())
    (void)virtio_gpu_venus_wire_selftest();
  fb_detect_drm_backend();
  boot_prof_mark("drm_virtio_gpu_phases_done");

  ascentdrm_damage_selftest();
  ascentdrm_damage_bench();
  vfs_selftest_maybe_run();
  vfs_bench_maybe_run();
  if (run_selftests)
    vfs_cache_fill_selftest();
  boot_prof_mark("vfs_cache_fill_selftest_done");

  mouse_register_vfs();
  random_register_vfs();
  pty_register_devices();
  watchdog_init();
  rfkill_init();
  avm_init();
  procfs_init();
  vfs_procfs_selftest();
  boot_prof_mark("procfs_avm_done");

  net_core_init();
  if (run_selftests)
    linuxkpi_test_phase0();
#ifdef LINUXKPI_LINUX_IMPORTED
  linuxkpi_percpu_init();
  linuxkpi_radix_init();
  linuxkpi_page_init();
  linuxkpi_vmalloc_init();
  linuxkpi_irq_work_init();
  linuxkpi_time_init();
  linuxkpi_workqueue_init();
  linuxkpi_rcu_init();
  linuxkpi_x86_cpu_init();
  linuxkpi_param_init();
  boot_prof_mark("linuxkpi_subsys_init_done");
  linuxkpi_run_initcalls();
  boot_prof_mark("linuxkpi_initcalls_done");
  ascentdrm_register_vfs();
  /* Skipped when a hardware DRM device suppressed the firmware card. */
  if (ascentdrm_is_card_registered())
    sysfs_register_ascentdrm(ascentdrm_get_card_minor());
  ascentdrm_register_render_vfs();
  if (run_selftests)
    linuxkpi_run_boot_tests();
  rcu_bench_maybe_run();
#else
  ascentdrm_register_vfs();
  if (ascentdrm_is_card_registered())
    sysfs_register_ascentdrm(ascentdrm_get_card_minor());
#endif
  boot_prof_mark("root_services_done");
}