#include "boot_prof.h"
#include "kinit.h"

#include <ascension/acpi/acpi.h>
#include "console/klog.h"
#include "drivers/gpu/virtio_gpu/virtio_gpu.h"
#include "drivers/i2c/smbus_piix4.h"
#include "drivers/pci/pci.h"
#include "drivers/storage/ahci.h"
#include "drivers/storage/ata.h"
#include "drivers/storage/block.h"
#include "drivers/storage/nvme.h"
#include "drivers/timer/hpet.h"
#include "drivers/usb/ehci.h"
#include "drivers/usb/ohci.h"
#include "drivers/usb/uhci.h"
#include "drivers/usb/usb.h"
#include "drivers/usb/usb_audio.h"
#include "drivers/usb/usb_video.h"
#include "drivers/usb/usb_mouse.h"
#include "drivers/usb/xhci.h"
#include "lib/string.h"
#include "power/hibernate.h"
#include <ascension/sched/sched.h>
#include <stddef.h>
#include <stdint.h>

extern void nvme_selftest(void);
extern void usb_mouse_selftest(void);

static bool usb_init_started = false;
static bool usb_init_done = false;
static bool storage_init_started = false;
static bool storage_init_done = false;

static void storage_init_run(void) {
  if (ahci_init() == 0 && pci_find_device(0x01, 0x01) != NULL)
    ata_init();
  __atomic_store_n(&storage_init_done, true, __ATOMIC_RELEASE);
}

static void storage_init_thread_entry(void) {
  storage_init_run();
}

bool kinit_storage_is_done(void) {
  return __atomic_load_n(&storage_init_done, __ATOMIC_ACQUIRE);
}

void kinit_wait_storage_ready(void) {
  if (!storage_init_started)
    return;
  while (!__atomic_load_n(&storage_init_done, __ATOMIC_ACQUIRE))
    sched_yield();
}

static volatile bool usb_legacy_hc_done = false;

/* EHCI plus its UHCI/OHCI companions. EHCI must hand FS/LS ports over before
 * the companions probe, so these stay ordered among themselves; they do not
 * depend on xHCI. EHCI init spends 200 ms+ per controller settling ports and
 * then walks rate-matching hubs, which used to hold xHCI (and its keyboard)
 * back by seconds on real laptops. */
static void usb_legacy_hc_run(void) {
  ehci_init();
  ehci_hand_to_companion();
  uhci_init();
  ohci_init();
  __atomic_store_n(&usb_legacy_hc_done, true, __ATOMIC_RELEASE);
}

static void usb_init_run(void) {
  usb_init();
  /* Process-context HID polling must be up before any keyboard enumerates:
   * on EHCI it is the only poller when the controller's INTx never fires,
   * and the storage/audio smoke probes below can take seconds. */
  usb_mouse_start_worker();

  struct thread *legacy_thr =
      sched_create_kernel_thread(usb_legacy_hc_run, NULL, true);
  if (legacy_thr) {
    strcpy(legacy_thr->comm, "ehci-init");
    xhci_init();
    while (!__atomic_load_n(&usb_legacy_hc_done, __ATOMIC_ACQUIRE))
      sched_yield();
  } else {
    xhci_init();
    usb_legacy_hc_run();
  }
  usb_audio_boot_smoke();
  usb_storage_boot_smoke();
#ifdef USB_MOUSE_SELFTEST
  usb_mouse_selftest();
#endif
  ehci_start_port_worker();
  usb_audio_start_worker();
  usb_video_start_worker();
  __atomic_store_n(&usb_init_done, true, __ATOMIC_RELEASE);
}

static void usb_init_thread_entry(void) {
  usb_init_run();
}

bool kinit_usb_is_done(void) {
  return __atomic_load_n(&usb_init_done, __ATOMIC_ACQUIRE);
}

void kinit_wait_usb_ready(void) {
  if (!usb_init_started)
    return;
  while (!__atomic_load_n(&usb_init_done, __ATOMIC_ACQUIRE))
    sched_yield();
}

void kinit_probe_hardware(bool dump_usb) {
  pci_init();
  boot_prof_mark("pci_init_done");
  /* uACPI namespace: AML may touch PCI config space, so after enumeration. */
  acpi_subsystem_init();
  boot_prof_mark("acpi_subsystem_done");
  smbus_piix4_init();
  if (!virtio_gpu_init()) {
    kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                           " VirtIO-GPU initialization failed; keeping GOP.\n"));
  }
  boot_prof_mark("virtio_gpu_init_done");

  usb_init_started = true;
  if (!dump_usb) {
    struct thread *usb_thr =
        sched_create_kernel_thread(usb_init_thread_entry, NULL, true);
    if (usb_thr) {
      strcpy(usb_thr->comm, "usb-init");
    } else {
      usb_init_run();
    }
  } else {
    usb_init_run();
    static char usbdump_buf[1025];
    uint32_t usbdump_off = 0;
    uint32_t usbdump_n;
    kprintf("%s", ("=== USB diagnostics ===\n"));
    while ((usbdump_n = usb_diag_read(usbdump_off, sizeof(usbdump_buf) - 1,
                                      (uint8_t *)usbdump_buf)) > 0) {
      usbdump_buf[usbdump_n] = '\0';
      kprintf("%s", (usbdump_buf));
      usbdump_off += usbdump_n;
    }
    kprintf("%s", ("=== end USB diagnostics ===\n"));
  }
  boot_prof_mark("usb_dispatch_done");

  nvme_init();
  boot_prof_mark("nvme_init_done");
#ifdef NVME_SELFTEST
  nvme_selftest();
#endif

  storage_init_started = true;
  if (block_count() > 0) {
    struct thread *stor_thr =
        sched_create_kernel_thread(storage_init_thread_entry, NULL, true);
    if (stor_thr) {
      strcpy(stor_thr->comm, "ahci-init");
    } else {
      storage_init_run();
    }
  } else {
    storage_init_run();
  }
  boot_prof_mark("ahci_ata_done");

  power_s4_try_resume();
  boot_prof_mark("probe_hardware_done");
}