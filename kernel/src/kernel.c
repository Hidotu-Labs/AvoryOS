#include "acpi/acpi.h"
#include "apic/ioapic.h"
#include "apic/lapic.h"
#include "apic/lapic_timer.h"
#include "console/console.h"
#include "console/debug.h"
#include "console/klog.h"
#include "cpu/fault.h"
#include "cpu/features.h"
#include "cpu/gdt.h"
#include "cpu/idt.h"
#include "cpu/irq.h"
#include "cpu/isr.h"
#include "cpu/panic_screen.h"
#include "cpu/pic.h"
#include "cpu/tsc.h"
#include "lock/lockdiag.h"
#include "drivers/audio/ac97.h"
#include "drivers/audio/alsa_emu.h"
#include "drivers/audio/audio_dsp.h"
#include "drivers/audio/hda.h"
#include "drivers/audio/sb16.h"
#include "drivers/gpu/drm/drm.h"
#include "drivers/i2c/smbus_piix4.h"
#include "drivers/input/evdev.h"
#include "drivers/input/keyboard.h"
#include "drivers/input/mouse.h"
#include "drivers/manager/device.h"
#include "drivers/manager/dtb.h"
#include "drivers/manager/udriver.h"
#include "drivers/net/rtl8139.h"
#include "drivers/net/e1000.h"
#include "drivers/pci/pci.h"
#include "drivers/serial.h"
#include "drivers/storage/ahci.h"
#include "drivers/storage/ata.h"
#include "drivers/storage/block.h"
#include "drivers/storage/nvme.h"
#include "drivers/storage/ramdisk.h"
#include "drivers/timer/hpet.h"
#include "drivers/timer/pit.h"
#include "drivers/timer/rtc.h"

#include "drivers/usb/ehci.h"
#include "drivers/usb/ohci.h"
#include "drivers/usb/uhci.h"
#include "drivers/usb/usb.h"
#include "drivers/usb/usb_audio.h"
#include "drivers/usb/usb_mouse.h"
#include "drivers/usb/xhci.h"
#include "drivers/virtio/virtio.h"
#include "drivers/gpu/virtio_gpu/virtio_gpu.h"

#include "fb/framebuffer.h"
#include "fs/ext2.h"
#include "fs/ext4.h"
#include "fs/fat32.h"
#include "fs/procfs.h"
#include "fs/ramfs.h"
#include "fs/random.h"
#include "fs/tmpfs.h"
#include "fs/vfs.h"
#include "fs/vfs_rcu.h"
#include "hal/hal.h"
#include "io/io.h"
#include "power/hibernate.h"
#include "lib/radix_tree.h"
#include "lib/string.h"
#include "mm/dma_alloc.h"
#include "mm/heap.h"
#include "mm/pcid.h"
#include "mm/pmm.h"
#include "mm/numa.h"
#include "mm/shm.h"
#include "mm/slab_cache.h"
#include "mm/tlb_shootdown.h"
#include "mm/vmm.h"

#include "net/core.h"
#include "net/dhcp.h"
#include "net/ipv4.h"
#include "net/ipv6.h"
#include "fs/sysfs.h"
#include "net/udp.h"
#include "net/tcp.h"
#include "sched/sched.h"
#include "smp/cpu.h"
#include "socket/epoll.h"
#include "socket/socket.h"
#include "syscalls/syscall.h"
#include <limine.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

__attribute__((used,
               section(".limine_requests_start"))) static volatile uint64_t
    limine_requests_start_marker[4] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests"))) static volatile uint64_t
    limine_base_revision[3] = LIMINE_BASE_REVISION(0);

__attribute__((
    used,
    section(
        ".limine_requests"))) static volatile struct limine_framebuffer_request
    framebuffer_request = {.id = LIMINE_FRAMEBUFFER_REQUEST_ID, .revision = 0};

__attribute__((
    used,
    section(
        ".limine_requests"))) static volatile struct limine_paging_mode_request
    paging_mode_request = {.id = LIMINE_PAGING_MODE_REQUEST_ID,
                           .revision = 0,
                           .mode = LIMINE_PAGING_MODE_X86_64_4LVL,
                           .max_mode = 0,
                           .min_mode = 0};

__attribute__((
    used,
    section(".limine_requests"))) static volatile struct limine_memmap_request
    memmap_request = {.id = LIMINE_MEMMAP_REQUEST_ID, .revision = 0};

__attribute__((
    used,
    section(".limine_requests"))) static volatile struct limine_hhdm_request
    hhdm_request = {.id = LIMINE_HHDM_REQUEST_ID, .revision = 0};

__attribute__((
    used,
    section(".limine_requests"))) static volatile struct limine_rsdp_request
    rsdp_request = {.id = LIMINE_RSDP_REQUEST_ID, .revision = 0};

__attribute__((used, section(".limine_requests"))) static volatile struct
    limine_executable_address_request executable_address_request = {
        .id = LIMINE_EXECUTABLE_ADDRESS_REQUEST_ID, .revision = 0};

__attribute__((
    used,
    section(".limine_requests"))) static volatile struct limine_dtb_request
    dtb_request = {.id = LIMINE_DTB_REQUEST_ID, .revision = 0};

__attribute__((used, section(".limine_requests"))) static volatile struct
    limine_module_request module_request = {
        .id = LIMINE_MODULE_REQUEST_ID, .revision = 0};

__attribute__((used, section(".limine_requests"))) static volatile struct
    limine_executable_cmdline_request executable_cmdline_request = {
        .id = LIMINE_EXECUTABLE_CMDLINE_REQUEST_ID, .revision = 0};

__attribute__((used, section(".limine_requests"))) static volatile struct
    limine_executable_file_request executable_file_request = {
        .id = LIMINE_EXECUTABLE_FILE_REQUEST_ID, .revision = 0};

/* The kernel file as Limine loaded it from the boot medium.  It lives in
 * EXECUTABLE_AND_MODULES memory, which is never reclaimed, so the pointer
 * stays valid; the response struct around it does not.  /proc/boot_kernel
 * serves it so the installer can copy the running kernel to the target. */
const uint8_t *kernel_boot_image;
uint64_t kernel_boot_image_size;

/* Kernel command line, exposed to the LinuxKPI module-parameter parser via
 * linuxkpi_boot_cmdline() (kernel/src/linuxkpi/native.c). */
const char *kernel_boot_cmdline = "";

__attribute__((used, section(".limine_requests_end"))) static volatile uint64_t
    limine_requests_end_marker[2] = LIMINE_REQUESTS_END_MARKER;

static void halt(void) {
  for (;;) {
    hal_cpu_halt();
  }
}

/* Kernel-cmdline helpers for diagnostic boot options. */
static bool cmdline_has(const char *name) {
  return kernel_boot_cmdline && strstr(kernel_boot_cmdline, name) != NULL;
}

/* Match a complete option so unrelated parameter values cannot enable tests. */
static bool boot_selftests_enabled(void) {
  const char *p = kernel_boot_cmdline;
  const char option[] = "boot_selftest=1";
  if (!p)
    return false;
  while (*p) {
    while (*p && strchr(" \t\r\n", *p))
      p++;
    size_t len = 0;
    while (p[len] && !strchr(" \t\r\n", p[len]))
      len++;
    if (len == sizeof(option) - 1 && !memcmp(p, option, len))
      return true;
    p += len;
  }
  return false;
}

static uint32_t cmdline_uint(const char *name, uint32_t fallback) {
  if (!kernel_boot_cmdline)
    return fallback;
  const char *p = strstr(kernel_boot_cmdline, name);
  if (!p)
    return fallback;
  p += strlen(name);
  uint32_t value = 0;
  bool any = false;
  while (*p >= '0' && *p <= '9' && value < 1000000) {
    value = value * 10 + (uint32_t)(*p++ - '0');
    any = true;
  }
  return any ? value : fallback;
}

static bool cmdline_extract_arg(const char *prefix, char *out, size_t out_cap) {
  if (!kernel_boot_cmdline || !prefix || !out || out_cap == 0)
    return false;
  size_t plen = strlen(prefix);
  const char *p = kernel_boot_cmdline;
  while (*p) {
    while (*p && strchr(" \t\r\n", *p))
      p++;
    const char *start = p;
    while (*p && !strchr(" \t\r\n", *p))
      p++;
    size_t tok_len = (size_t)(p - start);
    if (tok_len > plen && strncmp(start, prefix, plen) == 0) {
      size_t val_len = tok_len - plen;
      if (val_len >= out_cap)
        val_len = out_cap - 1;
      memcpy(out, start + plen, val_len);
      out[val_len] = '\0';
      return val_len > 0;
    }
  }
  return false;
}

static void init_thread_entry(void);
void kmain_high_half(void);

void restart_main_session(void) __attribute__((noreturn));
void restart_main_session(void) {
  // Restore kernel data segments since we are coming from a syscall
  __asm__ volatile("mov $0x10, %%ax\n"
                   "mov %%ax, %%ds\n"
                   "mov %%ax, %%es\n" ::
                       : "eax");
  hal_irq_enable();

  struct thread *current = sched_get_current();
  uint64_t stack_top = current->stack_base + current->stack_size;
  stack_top &= ~0xFULL; // Maintain 16-byte alignment

  __asm__ volatile("mov %0, %%rsp\n"
                   "mov %0, %%rbp\n"
                   "jmp init_thread_entry\n" ::"r"(stack_top)
                   : "memory");
  while (1)
    ;
}

static void network_start(void) {
  static bool initialized;
  if (initialized)
    return;
  initialized = true;
  net_core_start_worker();
  if (net_devices_start()) {
    /* The stack currently has one IPv4/IPv6 configuration. Allow either NIC
     * to carry traffic in mixed-driver boots without changing probe order. */
    const char *option = strstr(kernel_boot_cmdline, "net_default=");
    if (option && (option == kernel_boot_cmdline || option[-1] == ' ')) {
      option += strlen("net_default=");
      char name[16];
      size_t i = 0;
      while (option[i] && option[i] != ' ' && i < sizeof(name) - 1) {
        name[i] = option[i];
        i++;
      }
      name[i] = 0;
      if (!net_device_set_default(name))
        klogf("[NET] requested default %s unavailable; keeping working NIC\n", name);
    }
    struct net_device *default_netdev = net_device_default_acquire();
    if (default_netdev) {
      klogf("[NET] default interface: %s\n", default_netdev->name);
      net_device_put(default_netdev);
    }
    net_phase4_init();
    if (cmdline_has("kernel_dhcp=1"))
      net_phase5_init();
    net_phase6_init();
    ipv4_set_tcp_handler(tcp_input_ipv4);
    net_phase8_init();
    net_phase11_init();
    sysfs_populate_network();
  } else {
    klog_puts("[NET] no usable network device; protocol startup skipped\n");
  }
}

static void init_thread_entry(void) {
  network_start();
#ifdef LINUXKPI_LINUX_IMPORTED
  if (cmdline_has("kpi_r2_bridge=1")) {
    extern void linuxkpi_test_r2_net_bridge(void);
    linuxkpi_test_r2_net_bridge();
  }
#endif
  klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " Init thread started\n");

  /* ── NUMA Subsystem self test ── */
  extern void test_numa(void);
  if (boot_selftests_enabled())
    test_numa();

  // Clear console only once when userland starts
  if (!cmdline_has("screenlog")) {
    console_clear();
    console_set_kernel_quiet(true);
    klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                             " Console cleared, starting session...\n");
  } else {
    klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                             " screenlog: keeping boot log on screen.\n");
  }

  /* `bootpause=N` holds the boot log on screen for N seconds so a machine
   * without serial can be photographed before userland takes over. */
  {
    uint32_t pause_s = cmdline_uint("bootpause=", 0);
    if (pause_s > 600)
      pause_s = 600;
    if (pause_s) {
      klog_puts("[BOOT] holding boot log for ");
      klog_uint64(pause_s);
      klog_puts(" s (bootpause)\n");
      lapic_timer_sleep(pause_s * 1000U);
    }
  }

  char custom_init[128] = {0};
  if (kernel_boot_cmdline) {
    const char *p = strstr(kernel_boot_cmdline, "init=");
    /* Match a complete argument key, not e.g. kpi_amdgpu_psp_reinit=1. */
    while (p && p != kernel_boot_cmdline &&
           p[-1] != ' ' && p[-1] != '\t' && p[-1] != '\r' && p[-1] != '\n')
      p = strstr(p + 1, "init=");
    if (p) {
      p += 5;
      size_t i = 0;
      while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' &&
             i < sizeof(custom_init) - 1) {
        custom_init[i++] = *p++;
      }
      custom_init[i] = '\0';
    }
  }

  while (1) {
    struct thread *current = sched_get_current();
    if (current) {
      current->is_main_session = true;
      extern spinlock_t tid_lock;
      spinlock_acquire(&tid_lock);
      sched_assume_init_tid_locked(current);
      current->tgid = 1;
      current->pgid = 1;
      current->sid = 1;
      spinlock_release(&tid_lock);
    }

    if (custom_init[0]) {
      const char *custom_argv[] = {custom_init, NULL};
      klog_puts("[ INIT ] Executing requested init: ");
      klog_puts(custom_init);
      klog_puts("\n");
      klog_freeze_boot_log();
      if (process_exec_argv(custom_argv)) {
        continue;
      }
      klog_puts(KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                             " Failed to start requested init. Falling back...\n");
    }

    // Primary: OpenRC or SysV init (/sbin/init, /sbin/openrc-init)
    klog_freeze_boot_log();
    const char *init_argv[] = {"/sbin/init", NULL};
    if (process_exec_argv(init_argv)) {
      continue;
    }
    const char *openrc_argv[] = {"/sbin/openrc-init", NULL};
    if (process_exec_argv(openrc_argv)) {
      continue;
    }

    // Last userland fallback: try Bash directly.
    const char *bash_argv[] = {"/bin/bash", NULL};
    if (!process_exec_argv(bash_argv)) {
      klog_puts("\n" KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                " No userspace init could be started; halting.\n");
      halt();
    }
  }
}

__attribute__((no_stack_protector)) void kernel_set_boot_responses(
    struct limine_hhdm_response *hhdm,
    struct limine_paging_mode_response *paging,
    struct limine_memmap_response *memmap,
    struct limine_framebuffer_response *fb,
    struct limine_rsdp_response *rsdp,
    struct limine_executable_address_response *exec_addr,
    struct limine_executable_cmdline_response *cmdline,
    struct limine_module_response *modules) {
  limine_base_revision[2] = 0;
  hhdm_request.response = hhdm;
  paging_mode_request.response = paging;
  memmap_request.response = memmap;
  framebuffer_request.response = fb;
  rsdp_request.response = rsdp;
  executable_address_request.response = exec_addr;
  executable_cmdline_request.response = cmdline;
  module_request.response = modules;
}

__attribute__((no_stack_protector)) void kmain(void) {
  stack_chk_init();

  if (!hal_init())
    halt();

  if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision)) {
    halt();
  }

  if (executable_cmdline_request.response &&
      executable_cmdline_request.response->cmdline) {
    kernel_boot_cmdline = executable_cmdline_request.response->cmdline;
  }
  if (executable_file_request.response &&
      executable_file_request.response->executable_file) {
    struct limine_file *f = executable_file_request.response->executable_file;
    kernel_boot_image = (const uint8_t *)f->address;
    kernel_boot_image_size = f->size;
  }

  if (framebuffer_request.response == NULL ||
      framebuffer_request.response->framebuffer_count < 1) {
    halt();
  }

  struct limine_framebuffer *fb = framebuffer_request.response->framebuffers[0];
  serial_init();

  // Initialize basic PMM state (hhdm offset) so fb_init can work
  pmm_init_early(hhdm_request.response->offset);
  fb_init(fb);
  panic_screen_init(fb);
  klog_set_screen_logging(true);

  klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " "
            AVORY_BUILD_NAME " " AVORY_BUILD_VERSION " build "
            AVORY_BUILD_TAG " Kernel Booting...\n");
  klog_puts("     HAL architecture: ");
  klog_puts(hal_arch_name());
  klog_puts("\n");

  if (paging_mode_request.response != NULL) {
    if (paging_mode_request.response->mode == LIMINE_PAGING_MODE_X86_64_4LVL) {
      klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                               " Limine Paging Mode: 4-level (x86_64)\n");
    } else if (paging_mode_request.response->mode ==
               LIMINE_PAGING_MODE_X86_64_5LVL) {
      klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                               " Limine Paging Mode: 5-level (x86_64)\n");
    } else {
      klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                               " Limine Paging Mode: Unknown\n");
    }
  } else {
    klog_puts(KLOG_CLR_YELLOW
              "[ WARN ]" KLOG_CLR_RESET
              " Paging mode response not provided by Limine.\n");
  }

  if (memmap_request.response == NULL || hhdm_request.response == NULL) {
    klog_puts(KLOG_CLR_RED
              "[ FAIL ]" KLOG_CLR_RESET
              " Missing Limine memory map or HHDM responses. Halting.\n");
    halt();
  }

  numa_init(rsdp_request.response, hhdm_request.response->offset);
  pmm_init(memmap_request.response, hhdm_request.response->offset);

  klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Physical Memory Manager (PMM) Initialized.\n");
  klog_puts("     Total RAM:  ");
  klog_uint64(pmm_get_total_memory() / (1024 * 1024));
  klog_puts(" MB\n");

  klog_puts("     Usable RAM: ");
  klog_uint64(pmm_get_usable_memory() / (1024 * 1024));
  klog_puts(" MB\n\n");

  gdt_init();
  cpu_features_init();
  extern void page_ops_init(void);
  page_ops_init();
  tsc_init();
  idt_init();
  syscall_init();
  socket_init();
  epoll_init();
  isr_init_exceptions();

  pic_remap(32, 40);
  outb(0x21, 0xF8); // unmask IRQ0 (PIT), IRQ1 (Keyboard), and IRQ2 (Slave PIC)
  outb(0xA1, 0xEF); // unmask IRQ12 (Mouse)

  pit_init(100);
  rtc_init();
  klog_puts(KLOG_CLR_GREEN
            "[  OK  ]" KLOG_CLR_RESET
            " Legacy PIC Remapped, PIT 100Hz and RTC started.\n");

  keyboard_init();
  mouse_init();
  hal_irq_enable();

  klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Initializing Virtual Memory Manager (VMM)...\n");
  vmm_init();
  vmm_init_vsyscall_page();
  klog_puts("     Active CR3 Page Map hooked.\n");
  pcid_init();

  /* Re-type the framebuffer aperture as write-combining before the boot log
   * and the console start blitting through it.  Idempotent; also called from
   * fb_init() if this ordering ever changes. */
  fb_map_wc();

  heap_init();

  /* Explicit diagnostics only: benchmarks must not delay normal boots. */
  if (boot_selftests_enabled()) {
    /* ── LinuxKPI Phase 1a stress test ── */
    extern void linuxkpi_test_1a(void);
    linuxkpi_test_1a();

    /* ── LinuxKPI Phase 1b stress test ── */
    extern void linuxkpi_test_1b(void);
    linuxkpi_test_1b();

    /* ── PCID Hardware Tagging & Benchmark test ── */
    extern void test_pcid(void);
    test_pcid();

    /* ── Batched TLB Shootdown Clone test ── */
    extern void test_vmm_clone(void);
    test_vmm_clone();

    /* ── Zero-Fill Neighbor Alias test (gdb us SIGSEGV regression: a present
     * anonymous data page must never read back zero after zero-page installs
     * in neighboring holes) ── */
    extern void test_zero_alias(void);
    test_zero_alias();

    /* ── Fast Word-at-a-time uaccess test ── */
    extern void test_uaccess(void);
    test_uaccess();

    /* ── Hardware-Accelerated Page Operations test ── */
    extern void test_page_ops(void);
    test_page_ops();
  }

  slab_cache_init();




  extern kmem_cache_t *vma_cache;
  vma_cache = kmem_cache_create("vma", sizeof(struct vma), 8, NULL, NULL);

  extern void tmpfs_test(void);
  if (boot_selftests_enabled())
    tmpfs_test();

  dma_alloc_init();
  sb16_reserve_dma();
  console_init(fb);
  /* Diagnostic boot (`screenlog`): keep the kernel log on the framebuffer,
   * paired with the Limine Rescue Shell entry, on a machine without serial.
   * Normal boots give the console the screen and send klog to serial only. */
  if (cmdline_has("screenlog"))
    klog_set_console_sink(true);
  else
    klog_set_screen_logging(false);

  /* `fb_bench=1` measures the damage/swap path before any boot output exists
   * and blanks the screen again when it is done. */
  extern void fb_bench_maybe_run(void);
  fb_bench_maybe_run();

  /* `serial_bench=1` measures the COM1 drain paths (tick, console mirror,
   * synchronous klog burst) before the boot log pushes anything through them. */
  extern void serial_bench_maybe_run(void);
  serial_bench_maybe_run();

  dm_init();

  console_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                              " Checking for platform DTB...\n");
  if (dtb_request.response && dtb_request.response->dtb_ptr) {
    dm_parse_dtb(dtb_request.response->dtb_ptr);
  } else {
    console_puts("      No platform DTB provided (standard for x86/ACPI).\n");
  }

  acpi_init(rsdp_request.response);

  hpet_init();

  acpi_parse_fadt();

  cpu_init();
  extern void fred_init_cpu(void);
  fred_init_cpu();
  klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Transitioning to kernel-allocated stack...\n");
  cpu_jump_to_stack(cpu_get_bsp()->stack_top, kmain_high_half);
}

void kmain_high_half(void) {
  bool net_core_initialized = false;
  klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Switched to kernel-allocated stack.\n");

  uint32_t lapic_base = acpi_get_lapic_base();
  uint32_t ioapic_base = acpi_get_ioapic_base();

  klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Initializing Scheduler...\n");
  sched_init();

  /* ── SMEP/SMAP hardware test ──
   * Runs after sched_init(): the test deliberately takes page faults, and the
   * #PF path needs a valid current thread (cpu_init() has already set GS). */
  extern void test_smep_smap(void);
  if (boot_selftests_enabled())
    test_smep_smap();

  if (lapic_base && ioapic_base) {
    klog_puts("\n" KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
              " Switching to APIC interrupt mode...\n");

    hal_irq_disable();

    pic_disable();
    klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                             " Legacy 8259 PIC disabled.\n");

    lapic_init((uint64_t)lapic_base);

    ioapic_init((uint64_t)ioapic_base, acpi_get_ioapic_gsi_base());

    irq_manager_sync();

    isr_set_apic_mode(true);

    hal_irq_enable();

    extern void test_fred(void);
    if (boot_selftests_enabled() || cpu_has_fred_flag)
      test_fred();

    klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                             " APIC interrupt mode ACTIVE.\n\n");

    /* The PIT-based TSC calibration ran before ACPI brought the HPET up.
     * Re-derive the rate from the HPET so a broken PIT latch cannot poison
     * monotonic_ms() (timeouts, sleeps, console frame pacing). */
    tsc_recalibrate_hpet();

    lapic_timer_init();
    DBG("[BOOT] LAPIC timer init done\n");

    if (hpet_is_backup_available()) {
      klog_puts(KLOG_CLR_BLUE "[ INFO ]" KLOG_CLR_RESET
                              " HPET available as backup timer.\n");
    }

    tlb_shootdown_init();
    DBG("[BOOT] TLB shootdown init done\n");

    /* Hang/deadlock report.  Registered before the APs are brought online so
     * every core can already answer the liveness probe, and the heartbeat
     * grace period is measured from here. */
    lockdiag_init();
    DBG("[BOOT] lockdiag init done\n");

    cpu_init_aps();
    DBG("[BOOT] cpu_init_aps done\n");
  } else {
    klog_puts(KLOG_CLR_YELLOW
              "[ WARN ]" KLOG_CLR_RESET
              " APIC hardware not detected — staying with legacy PIC.\n\n");
  }

  uint64_t k_phys = 0;
  if (executable_address_request.response) {
    k_phys = executable_address_request.response->physical_base;
  }

  // Register an embedded disk.img before probing hardware-backed storage.
  // Its pages remain reserved by PMM for as long as ram0 uses them.
  ramdisk_init(module_request.response);

  pmm_reclaim_bootloader(k_phys);

  /* Initialize Per-CPU Page Allocator (PCP) now that APs are online and boot memory is reclaimed */
  pmm_pcp_init();

  /* ── Per-CPU Page Allocator (PCP) self-test ── */
  extern void test_pmm_pcp(void);
  if (boot_selftests_enabled())
    test_pmm_pcp();
  extern void test_dma_cache(void);
  if (boot_selftests_enabled())
    test_dma_cache();

  /* `tlb_bench=1` measures the single-page shootdown path once the APs are
   * online and can answer IPIs.  Run after the APs' own boot prints so the
   * results are not interleaved with them. */
  extern void tlb_bench_maybe_run(void);
  tlb_bench_maybe_run();

  // Initialize Virtual Filesystem and Ramfs
  klog_puts(KLOG_CLR_GREEN
            "[  OK  ]" KLOG_CLR_RESET
            " Initializing RamFS & Virtual Filesystem (VFS)...\n");
  ramfs_init();

  extern kmem_cache_t *vfs_node_cache;
  vfs_node_cache =
      kmem_cache_create("vfs_node", sizeof(vfs_node_t), 8, NULL, NULL);

  /* Deferred node reclamation for the lockless dentry/path-cache lookups.
   * Must be up before any node can be freed: the lookups gate their lockless
   * fast path on it, and every last-close routes its kfree through it. */
  vfs_rcu_init();
  vfs_pc_trim_init();
  vfs_pc_kswapd_init();

  shm_init();

  pci_init();
  smbus_piix4_init();
  if (!virtio_gpu_init()) {
    klog_puts(KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                           " VirtIO-GPU initialization failed; keeping GOP.\n");
  }
  usb_init();

  ehci_init();
  ehci_hand_to_companion();
  xhci_init();
  uhci_init();
  ohci_init();
  usb_audio_boot_smoke();
  usb_storage_boot_smoke();

  /* `usbdump` in the kernel cmdline prints the USB diagnostics at boot.
   * /proc/usb has the same content after boot; this variant exists for
   * rescue boots and for machines where only the serial log is captured. */
  if (cmdline_has("usbdump")) {
    static char usbdump_buf[1025];
    uint32_t usbdump_off = 0;
    uint32_t usbdump_n;
    klog_puts("=== USB diagnostics ===\n");
    while ((usbdump_n = usb_diag_read(usbdump_off, sizeof(usbdump_buf) - 1,
                                      (uint8_t *)usbdump_buf)) > 0) {
      usbdump_buf[usbdump_n] = '\0';
      klog_puts(usbdump_buf);
      usbdump_off += usbdump_n;
    }
    klog_puts("=== end USB diagnostics ===\n");
  }

  // Storage controllers.  NVMe probes before AHCI so a machine with both
  // prefers the NVMe namespace for the root filesystem.
  nvme_init();
#ifdef NVME_SELFTEST
  {
    extern void nvme_selftest(void);
    nvme_selftest();
  }
#endif
#ifdef USB_MOUSE_SELFTEST
  {
    extern void usb_mouse_selftest(void);
    usb_mouse_selftest();
  }
#endif

  if (ahci_init() == 0) {
    ata_init();
  }

  // Probe for a valid S4 hibernation image before mounting filesystems R/W.
  power_s4_try_resume();

  // Mount root filesystem.  Lookups return a reference; the device that ends
  // up as root keeps it for good, every rejected candidate drops it.
  struct block_device *boot_dev = NULL;

  // Live media supplies disk.img as ram0. Its first partition is the live
  // root, even when an attached disk has an existing AvoryOS root partition.
  struct block_device *ramdisk = block_get_by_name("ram0");
  if (ramdisk) {
    boot_dev = block_find_partition(ramdisk, 1);
    if (boot_dev &&
        (ext4_mount_root(boot_dev) == 0 || ext2_mount_root(boot_dev) == 0)) {
      block_put(ramdisk);
      goto mount_success;
    }
    block_put(boot_dev);

    // Also accept a module containing a filesystem without a partition table.
    boot_dev = ramdisk;
    if (ext4_mount_root(boot_dev) == 0 || ext2_mount_root(boot_dev) == 0)
      goto mount_success;
    block_put(boot_dev);
  }

  // 1. Explicit root= command-line override (PARTUUID=..., PARTLABEL=..., or dev name)
  char root_spec[128];
  if (cmdline_extract_arg("root=", root_spec, sizeof(root_spec))) {
    if (strncmp(root_spec, "PARTUUID=", 9) == 0 ||
        strncmp(root_spec, "partuuid:", 9) == 0) {
      boot_dev = block_find_by_partuuid(root_spec + 9);
    } else if (strncmp(root_spec, "PARTLABEL=", 10) == 0 ||
               strncmp(root_spec, "partlabel:", 10) == 0) {
      boot_dev = block_find_by_partlabel(root_spec + 10);
    } else {
      boot_dev = block_get_by_name(root_spec);
    }
    if (boot_dev) {
      klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                               " Mounting requested root=: ");
      klog_puts(boot_dev->name);
      klog_puts("...\n");
      if (ext4_mount_root(boot_dev) == 0 || ext2_mount_root(boot_dev) == 0) {
        goto mount_success;
      }
      block_put(boot_dev);
      boot_dev = NULL;
    } else {
      klog_puts(KLOG_CLR_YELLOW "[ WARN ]" KLOG_CLR_RESET
                                " Requested root= device not found: ");
      klog_puts(root_spec);
      klog_puts("\n");
    }
  }

  // 2. Smart discovery: prefer AvoryOS labels over generic Linux root type
  //    so dual-boot Linux partitions are not selected ahead of AvoryOS.
  boot_dev = block_find_by_partlabel("AvoryOS-Root");
  if (!boot_dev)
    boot_dev = block_find_by_partlabel("rootfs");
  if (!boot_dev)
    boot_dev = block_find_by_type(PART_TYPE_LINUX_ROOT);

  if (boot_dev) {
    klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                             " Identified root partition: ");
    klog_puts(boot_dev->name);
    if (boot_dev->partlabel[0]) {
      klog_puts(" (\"");
      klog_puts(boot_dev->partlabel);
      klog_puts("\")");
    }
    klog_puts("...\n");
    if (ext4_mount_root(boot_dev) == 0) {
      goto mount_success;
    }
    if (ext2_mount_root(boot_dev) == 0) {
      goto mount_success;
    }
    block_put(boot_dev);
  }

  // 2. Sequential fallback across all partitions
  for (int i = 1; i < block_count(); i++) {
    boot_dev = block_get(i);
    if (boot_dev) {
      klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                               " Attempting to mount root from partition: ");
      klog_puts(boot_dev->name);
      klog_puts("...\n");
      if (ext4_mount_root(boot_dev) == 0) {
        goto mount_success;
      }
      if (ext2_mount_root(boot_dev) == 0) {
        goto mount_success;
      }
      block_put(boot_dev);
    }
  }

  // Fallback to raw disk
  boot_dev = block_get(0);
  if (boot_dev) {
    klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                             " Attempting to mount root from raw device: ");
    klog_puts(boot_dev->name);
    klog_puts("...\n");
    if (ext4_mount_root(boot_dev) == 0) {
      goto mount_success;
    }
    if (ext2_mount_root(boot_dev) == 0) {
      goto mount_success;
    }
    block_put(boot_dev);
  }

  klog_puts(KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                         " Failed to mount root filesystem on any device.\n");
  goto mount_fail;

mount_success:
  klog_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Root filesystem mounted successfully.\n");
  ramfs_mount_at("/dev");
  /* /tmp holds apm's download workspace (APK + decompressed tar + staging
   * copy concurrently, i.e. ~3x the package size). The 64MB default filled
   * after a few packages and surfaced as [WRITEV] zero-write ENOSPC on
   * *.apk; give it headroom matching typical package sets. */
  tmpfs_mount_at_sized("/tmp", 256ULL * 1024 * 1024, TMPFS_DEFAULT_MAX_INODES);
  ramfs_mount_at("/run");
  /* Login records: elogind falls back to the /dev/null/utmp dummy (and warns
   * "Failed to set utmp path") when /run/utmp is missing. OpenRC bootmisc
   * normally creates it, but it is skipped when fsck fails, so create the
   * empty database here on the fresh ramfs before any userspace starts. */
  {
    vfs_node_t *run_dir = vfs_resolve_path("/run");
    if (run_dir) {
      vfs_create(run_dir, "utmp", 0664);
      vfs_close(run_dir);
    }
  }


  /* POSIX shared memory.  shm_open(), X11 MIT-SHM, Qt's QSharedMemory and
   * Mesa's shared caches all expect a real memory-backed filesystem here;
   * without it, window pixel data falls back to travelling through AF_UNIX
   * socket buffers one copy at a time.  The directory has to exist inside the
   * freshly mounted /dev first, because tmpfs_mount_at() can only create a
   * single path component and would otherwise mkdir "/shm" at the root. */
  {
    vfs_node_t *dev_dir = vfs_resolve_path("/dev");
    if (dev_dir) {
      if (dev_dir->mkdir)
        dev_dir->mkdir(dev_dir, "shm", 01777);
      vfs_close(dev_dir);
    }
    uint64_t shm_bytes = pmm_get_total_memory() / 2;
    if (shm_bytes < TMPFS_SHM_MAX_BYTES)
      shm_bytes = TMPFS_SHM_MAX_BYTES;
    tmpfs_mount_at_sized("/dev/shm", shm_bytes, TMPFS_SHM_MAX_INODES);
  }
  extern void devfs_init(void);
  devfs_init();
  fault_init();

  extern void zram_init(void);
  zram_init();

  extern void sysfs_init(void);
  sysfs_init();
  udriver_init();
  evdev_init();

  block_repopulate_devices();
  fb_register_vfs();
  ascentdrm_init();
  if (virtio_gpu_is_initialized()) {
    if (!virtio_gpu_phase4_bind_drm()) {
      klog_puts(KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                " VirtIO-GPU DRM backend binding failed.\n");
    } else if (!virtio_gpu_phase6_start()) {
      klog_puts(KLOG_CLR_YELLOW "[ WARN ]" KLOG_CLR_RESET
                " VirtIO-GPU Phase 6 unavailable; using synchronous presentation.\n");
    } else {
      if (!virtio_gpu_phase7_start())
        klog_puts(KLOG_CLR_YELLOW "[ WARN ]" KLOG_CLR_RESET
                  " VirtIO-GPU Phase 7 hardware cursor unavailable.\n");
      if (!virtio_gpu_phase8_start())
        klog_puts(KLOG_CLR_YELLOW "[ WARN ]" KLOG_CLR_RESET
                  " VirtIO-GPU Phase 8 display management unavailable.\n");
    }
  }
  /* `boot_selftest=1` checks the Venus wire protocol (context-init, host
   * blobs, shm offsets) against the host when the device exposes capset 4.
   * It is skipped, and logs why, on a plain virtio-gpu. */
  if (boot_selftests_enabled() && virtio_gpu_is_initialized())
    (void)virtio_gpu_venus_wire_selftest();
  fb_detect_drm_backend();

  /* `drm_selftest=1` verifies the DIRTYFB damage planner (rect union and the
   * multi-clip fast paths) before userland can present anything. */
  extern void ascentdrm_damage_selftest(void);
  extern void ascentdrm_damage_bench(void);
  ascentdrm_damage_selftest();
  ascentdrm_damage_bench();

  /* `vfs_selftest=1` checks the lazy path-cache invalidation and the packed
   * page-cache references, and `vfs_bench=1` measures the old and new hot
   * paths back to back.  Both need the mounted root, so they run here. */
  vfs_selftest_maybe_run();
  vfs_bench_maybe_run();
  /* Always-on fill-integrity check (see page_cache.c): compares the bytes a
   * bulk readahead window publishes against independent single-page reads
   * of the same range. A mismatch is the only in-kernel explanation for
   * userspace seeing different bytes than the disk holds. */
  vfs_cache_fill_selftest();

  mouse_register_vfs();
  random_register_vfs();
  extern void pty_register_devices(void);
  pty_register_devices();
  extern void watchdog_init(void);
  watchdog_init();
  extern void rfkill_init(void);
  rfkill_init();
  extern void avm_init(void);
  avm_init();
  procfs_init();

  /* `vfs_selftest=1` additionally proves that no /proc resolution is entered
   * into the full-path cache: procfs nodes are generated per lookup and die
   * with their task, and /proc/self is caller-dependent.  It needs the
   * mounted /proc, so it runs here rather than with the VFS checks above. */
  vfs_procfs_selftest();

  /* LinuxKPI network drivers register from initcalls. Prepare the native
   * network queues before those callbacks can register/probe an interface. */
  net_core_init();
  net_core_initialized = true;

  /* LinuxKPI bring-up: run the Phase 0 self-test, then every registered
   * initcall (module_init-style drivers bind here once they are imported). */
  extern void linuxkpi_test_phase0(void);
  extern void linuxkpi_run_initcalls(void);
  if (boot_selftests_enabled())
    linuxkpi_test_phase0();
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
  linuxkpi_percpu_init();
  linuxkpi_radix_init();
  linuxkpi_page_init();
  linuxkpi_vmalloc_init();
  linuxkpi_irq_work_init();
  linuxkpi_time_init();
  linuxkpi_workqueue_init();
  linuxkpi_rcu_init();
  /* Fill boot_cpu_data.x86_capability before any driver reads boot_cpu_has()
   * (amdgpu's passthrough detection depends on it; see x86_stubs.c). */
  linuxkpi_x86_cpu_init();
  /* Apply kernel command-line module parameters, then run module_init-style
   * drivers (dma-buf among them) from a kthread, matching Linux kernel_init.
   * The suites exercise those drivers, so the order matters. */
  linuxkpi_param_init();
  linuxkpi_run_initcalls();
  ascentdrm_register_vfs();
  sysfs_register_ascentdrm(ascentdrm_get_card_minor());
  ascentdrm_register_render_vfs();
  /* The Phase 1 suites sleep too; they get their own kthread instead of the
   * idle context kmain_high_half runs in. */
  if (boot_selftests_enabled())
    linuxkpi_run_boot_tests();
  /* `rcu_bench=1` measures the KPI RCU read side and grace-period latency
   * (spawns its own kthread). */
  extern void rcu_bench_maybe_run(void);
  rcu_bench_maybe_run();
#else
  ascentdrm_register_vfs();
  sysfs_register_ascentdrm(ascentdrm_get_card_minor());
#endif

mount_fail:

  sb16_init();
  ac97_init();
  hda_init();

  sb16_register_vfs();
  ac97_register_vfs();
  hda_register_vfs();
  audio_dsp_register_vfs();
  alsa_emu_register_vfs();
  usb_audio_start_worker();
  usb_mouse_start_worker();

  /* The no-root-filesystem path jumps directly here and skips initcalls.
   * Keep the native core initialized exactly once on both boot paths. */
  if (!net_core_initialized)
    net_core_init();
  rtl8139_phase1_init();
  e1000_init();

  extern void ksm_init(void);
  ksm_init();

#if LOCKDIAG_SELFTEST
  /* Renders a full hang report on a healthy machine, so the report itself is
   * tested somewhere other than an actual hang. */
  extern void test_lockdiag_selftest(void);
  test_lockdiag_selftest();
#endif

  struct thread *init_thread =
      sched_create_kernel_thread(init_thread_entry, cpu_get_bsp(), true);
  if (!init_thread) {
    klog_puts(KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                           " Failed to create init thread!\n");
    halt();
  }
  klog_puts("[KERNEL] init thread queued\n");

  /* Perform the boot-to-init handoff synchronously.  Relying on the first
   * one-shot LAPIC deadline here can leave the BSP halted forever on KVM if
   * that initial edge is lost while interrupt routing is settling. */
  sched_yield();

  for (;;) {
    /* Fallback idle tick.  This loop is the BSP's idle context, and the BSP
     * tick is what drains the serial ring (serial_flush), drives
     * watchdog_tick()/xhci_msix_watchdog() and processes ITIMER_REAL.  Without
     * a timer armed here the BSP stops taking ticks the moment it goes idle:
     * lockdiag then sees a stale heartbeat, and every BSP-only service above
     * goes silent.  rearm_if_earlier() - not arm_at() - so a scheduler
     * deadline armed just before the switch to idle is never pushed out.
     *
     * Serial mirror bytes are queued without blocking their writer, so while
     * any are pending the idle tick runs at 1 ms to push them out at roughly
     * line rate instead of one FIFO per second.  The pump below moves a slice
     * of the backlog per idle iteration using CPU that would otherwise halt,
     * so the mirror keeps up with the framebuffer console at the UART's own
     * pace; the tick only drains while the BSP is busy.  A deferred console
     * frame is flushed here too: the frontbuffer copy is far too slow to run
     * in the timer ISR. */
    console_tick();
    sched_reap_orphaned_zombies();
    /* serial_flush_idle() early-outs on an empty ring, but check first so a
     * quiet desktop does not pay the lock attempt on every wake. The idle
     * drain budget (SERIAL_IDLE_DRAIN_BYTES) clears backlogs in fewer 1 ms
     * iterations, returning to the slow tick sooner. */
    if (serial_pending_bytes())
      serial_flush_idle();
    /* Deferred address-space teardown drains on the idle BSP too (APs do the
     * same in ap_main): this core is halted anyway, so drain all pending nodes
     * immediately to prevent repeated 1 ms idle timer wakeups. Skip the
     * spinlock entirely when the queue is empty. Slow tick at 2 s to match
     * the AP idle loop (lockdiag hang threshold is 3 s). */
    bool defer_pending = vmm_defer_pending() != 0;
    if (defer_pending)
      vmm_defer_drain(VMM_DEFER_IDLE_NODES);
    /* Pre-zero pool refill on otherwise-dead CPU time: keeps the 1 ms tick
     * while the local pool is low (same trick as the teardown backlog above)
     * so fault paths find zeroed frames without paying memset. */
    bool zero_refill = pmm_zero_pool_needs_refill();
    if (zero_refill)
      pmm_zero_pool_refill(32);
    uint64_t idle_ms =
        (serial_pending_bytes() || defer_pending || zero_refill ||
         console_has_pending_swap())
            ? 1
            : 16;
    lapic_timer_rearm_if_earlier(lapic_timer_get_ms() + idle_ms);
    hal_cpu_halt();
  }
}
