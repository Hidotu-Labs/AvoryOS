#include <ascension/cpu/features.h>
#include <ascension/acpi/acpi.h>
#include "apic/lapic_timer.h"
#include "console/console.h"
#include "console/klog.h"
#include <ascension/fault/fault.h>
#include <ascension/arch/x86_64/gdt.h>
#include <ascension/fault/panic_screen.h>
#include "drivers/audio/sb16.h"
#include "drivers/serial.h"
#include <ascension/drivers/cpu/cpu_drivers.h>
#include "fb/framebuffer.h"
#include "drivers/timer/rtc.h"
#include <ascension/fs/sysfs.h>
#include "hal/hal.h"
#include "kinit/boot_prof.h"
#include "kinit/kinit.h"
#include "lib/string.h"
#include <ascension/mm/dma_alloc.h>
#include <ascension/mm/numa.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include "smp/smp.h"
#include <limine.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "build_info.h"

__attribute__((used,
               section(".limine_requests_start"))) static volatile uint64_t
    limine_requests_start_marker[4] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests"))) static volatile struct
    limine_firmware_type_request firmware_type_request = {
        .id = LIMINE_FIRMWARE_TYPE_REQUEST_ID, .revision = 0};

/* Firmware wall clock at boot (UEFI GetTime / Limine's RTC parser): the
 * primary source for CLOCK_REALTIME, since raw CMOS reads must guess the
 * century register and encoding. */
__attribute__((used, section(".limine_requests"))) static volatile struct
    limine_date_at_boot_request date_at_boot_request = {
        .id = LIMINE_DATE_AT_BOOT_REQUEST_ID, .revision = 0};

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
/* Physical base of the same copy. Limine may place the executable-file
 * copy in BOOTLOADER_RECLAIMABLE memory (not EXECUTABLE_AND_MODULES), so
 * pmm_init() registers this range as protected: without that,
 * pmm_reclaim_bootloader() frees the pages and the copy is overwritten
 * long before /proc/boot_kernel can serve it to the installer, which
 * then installs a garbage kernel that Limine rejects as an unknown
 * executable format. */
uint64_t kernel_boot_image_phys;
/* Size of a copy that nothing needs; kinit_post_smp_memory() frees it. */
uint64_t kernel_boot_image_unused;

/* Kernel command line, exposed to the LinuxKPI module-parameter parser via
 * linuxkpi_boot_cmdline() (kernel/src/linuxkpi/native.c). */
const char *kernel_boot_cmdline = "";
static char kernel_boot_cmdline_buf[4096];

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

static void init_thread_entry(void) {
  boot_prof_mark("init_thread_entry");
#ifdef LINUXKPI_LINUX_IMPORTED
  if (cmdline_has("kpi_r2_bridge=1")) {
    kinit_wait_late_devices();
    extern void linuxkpi_test_r2_net_bridge(void);
    linuxkpi_test_r2_net_bridge();
  }
#endif
  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " Init thread started\n"));

  /* ── NUMA Subsystem self test ── */
  extern void test_numa(void);
  if (boot_selftests_enabled())
    test_numa();
  extern void test_cpu_drivers(void);
  if (boot_selftests_enabled() || cmdline_has("cpu_driver_selftest=1"))
    test_cpu_drivers();

  // Clear console only once when userland starts (when screenlog was off,
  // console_init already cleared the framebuffer and kernel output stayed quiet).
  if (!cmdline_has("screenlog")) {
    console_set_kernel_quiet(true);
    boot_prof_mark("console_clear_done");
    kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                             " Console cleared, starting session...\n"));
  } else {
    kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                             " screenlog: keeping boot log on screen.\n"));
  }

  /* `bootpause=N` holds the boot log on screen for N seconds so a machine
   * without serial can be photographed before userland takes over. */
  {
    uint32_t pause_s = cmdline_uint("bootpause=", 0);
    if (pause_s > 600)
      pause_s = 600;
    if (pause_s) {
      kprintf("%s", ("[BOOT] holding boot log for "));
      kprintf("%llu", (unsigned long long)(pause_s));
      kprintf("%s", (" s (bootpause)\n"));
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
      kprintf("%s", ("[ INIT ] Executing requested init: "));
      kprintf("%s", (custom_init));
      kprintf("%s", ("\n"));
      klog_freeze_boot_log();
      if (process_exec_argv(custom_argv)) {
        continue;
      }
      kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                             " Failed to start requested init. Falling back...\n"));
    }

    // Primary: systemd. Fall back to the BusyBox rescue init (/sbin/init),
    // then /sbin/openrc-init.
    klog_freeze_boot_log();
    const char *systemd_argv[] = {"/usr/lib/systemd/systemd", NULL};
    if (process_exec_argv(systemd_argv)) {
      continue;
    }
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
      kprintf("%s", ("\n" KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                " No userspace init could be started; halting.\n"));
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
  boot_prof_mark("kmain_start");
  stack_chk_init();

  if (!hal_init())
    halt();

  if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision)) {
    halt();
  }

  if (date_at_boot_request.response &&
      date_at_boot_request.response->timestamp > 0)
    rtc_set_firmware_boot_time(
        (uint64_t)date_at_boot_request.response->timestamp);

  if (firmware_type_request.response) {
    uint64_t type = firmware_type_request.response->firmware_type;
    sysfs_set_efi_boot(type == LIMINE_FIRMWARE_TYPE_EFI32 ||
                       type == LIMINE_FIRMWARE_TYPE_EFI64);
  }

  if (executable_cmdline_request.response &&
      executable_cmdline_request.response->cmdline) {
    size_t cmdlen = strlen(executable_cmdline_request.response->cmdline);
    if (cmdlen >= sizeof(kernel_boot_cmdline_buf))
      cmdlen = sizeof(kernel_boot_cmdline_buf) - 1;
    memcpy(kernel_boot_cmdline_buf, executable_cmdline_request.response->cmdline,
           cmdlen);
    kernel_boot_cmdline_buf[cmdlen] = '\0';
    kernel_boot_cmdline = kernel_boot_cmdline_buf;
    cpu_ibpb_always = cmdline_has("spectre_v2_user=on");
    cpu_smt_aware = !cmdline_has("sched_smt=off");
  }
  if (executable_file_request.response &&
      executable_file_request.response->executable_file) {
    struct limine_file *f = executable_file_request.response->executable_file;
    kernel_boot_image = (const uint8_t *)f->address;
    kernel_boot_image_size = f->size;
    {
      uint64_t img = (uint64_t)(uintptr_t)f->address;
      uint64_t off = hhdm_request.response ? hhdm_request.response->offset : 0;
      kernel_boot_image_phys = (off && img >= off) ? img - off : img;
    }
    /* Only the installer reads the copy. Live media carry a root image as a
     * module; an installed system has none and gets the memory back. */
    bool live = module_request.response && module_request.response->module_count;
    if (!live && !cmdline_has("avory_installer")) {
      kernel_boot_image_unused = kernel_boot_image_size;
      kernel_boot_image = NULL;
      kernel_boot_image_size = 0;
    }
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
  bool screenlog = cmdline_has("screenlog");
  klog_set_screen_logging(screenlog);
  if (!screenlog)
    console_set_kernel_quiet(true);

  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " "
            AVORY_BUILD_NAME " " AVORY_BUILD_VERSION " build "
            AVORY_BUILD_TAG " Kernel Booting...\n"));
  kprintf("[  OK  ] Build ID: %s\n", avory_build_id);
  kprintf("%s", ("     HAL architecture: "));
  kprintf("%s", (hal_arch_name()));
  kprintf("%s", ("\n"));

  if (paging_mode_request.response != NULL) {
    if (paging_mode_request.response->mode == LIMINE_PAGING_MODE_X86_64_4LVL) {
      kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                               " Limine Paging Mode: 4-level (x86_64)\n"));
    } else if (paging_mode_request.response->mode ==
               LIMINE_PAGING_MODE_X86_64_5LVL) {
      kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                               " Limine Paging Mode: 5-level (x86_64)\n"));
    } else {
      kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                               " Limine Paging Mode: Unknown\n"));
    }
  } else {
    kprintf("%s", (KLOG_CLR_YELLOW
              "[ WARN ]" KLOG_CLR_RESET
              " Paging mode response not provided by Limine.\n"));
  }

  if (memmap_request.response == NULL || hhdm_request.response == NULL) {
    kprintf("%s", (KLOG_CLR_RED
              "[ FAIL ]" KLOG_CLR_RESET
              " Missing Limine memory map or HHDM responses. Halting.\n"));
    halt();
  }

  /* uACPI early table access: SRAT/SLIT for NUMA before the PMM exists. */
  acpi_tables_init(rsdp_request.response);
  numa_init(rsdp_request.response, hhdm_request.response->offset);
  pmm_init(memmap_request.response, hhdm_request.response->offset);
  boot_prof_mark("pmm_init_done");

  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Physical Memory Manager (PMM) Initialized.\n"));
  kprintf("%s", ("     Total RAM:  "));
  kprintf("%llu", (unsigned long long)(pmm_get_total_memory() / (1024 * 1024)));
  kprintf("%s", (" MB\n"));

  kprintf("%s", ("     Usable RAM: "));
  kprintf("%llu", (unsigned long long)(pmm_get_usable_memory() / (1024 * 1024)));
  kprintf("%s", (" MB\n\n"));

  kinit_early_cpu_interrupts();
  boot_prof_mark("early_cpu_interrupts_done");

  kinit_virtual_memory(boot_selftests_enabled());
  boot_prof_mark("virtual_memory_done");

  dma_alloc_init();
  sb16_reserve_dma();
  boot_prof_mark("sb16_reserve_dma_done");
  kinit_platform_init(fb, dtb_request.response, rsdp_request.response,
                      cmdline_has("screenlog"));
  boot_prof_mark("platform_init_done");
  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Transitioning to kernel-allocated stack...\n"));
  cpu_jump_to_stack(cpu_get_bsp()->stack_top, kmain_high_half);
}

void kmain_high_half(void) {
  bool net_core_initialized = false;
  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Switched to kernel-allocated stack.\n"));

  uint32_t lapic_base = acpi_get_lapic_base();
  uint32_t ioapic_base = acpi_get_ioapic_base();

  kinit_scheduler_and_apic(lapic_base, ioapic_base, boot_selftests_enabled());

  uint64_t k_phys = 0;
  if (executable_address_request.response) {
    k_phys = executable_address_request.response->physical_base;
  }

  kinit_post_smp_memory(k_phys, module_request.response,
                        boot_selftests_enabled());

  kinit_probe_hardware(cmdline_has("usbdump"));

  if (!kinit_mount_root())
    goto mount_fail;

  kinit_root_services(boot_selftests_enabled());
  net_core_initialized = true;

mount_fail:

  kinit_late_devices(net_core_initialized,
                     !cmdline_has("kpi_r2_bridge=1") &&
                         !boot_selftests_enabled() &&
                         !cmdline_has("cpu_driver_selftest=1"));

#if LOCKDIAG_SELFTEST
  /* Renders a full hang report on a healthy machine, so the report itself is
   * tested somewhere other than an actual hang. */
  extern void test_lockdiag_selftest(void);
  test_lockdiag_selftest();
#endif

  struct thread *init_thread =
      sched_create_kernel_thread(init_thread_entry, cpu_get_bsp(), true);
  if (!init_thread) {
    kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                           " Failed to create init thread!\n"));
    halt();
  }
  if (!sched_start_reaper()) {
    kprintf("%s", ("[ FAIL ] Failed to create task reaper.\n"));
    halt();
  }
  kprintf("%s", ("[KERNEL] init thread queued\n"));
  boot_prof_mark("before_sched_yield");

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
    if (console_has_pending_swap())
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
    if (pmm_zero_pool_needs_refill())
      pmm_zero_pool_refill(32);
    bool zero_refill = pmm_zero_pool_needs_refill();
    uint64_t idle_ms =
        (serial_pending_bytes() || defer_pending || zero_refill ||
         console_has_pending_swap())
            ? 1
            : 2000;
    /* Phase 8G: same recovery fix as the AP idle loop (smp/smp.c) - when
     * the timer deadline is stale after a dropped tick, rearming at
     * now+2000 would stall an overdue sleeper for the full slow tick. */
    uint64_t arm_ms = lapic_timer_get_ms() + idle_ms;
    {
        struct cpu_info *bsp = cpu_get_current();
        struct rb_node *due_node =
            bsp ? __atomic_load_n(&bsp->deadline_leftmost, __ATOMIC_ACQUIRE) : NULL;
        if (due_node) {
            uint64_t due =
                rb_entry(due_node, struct thread, deadline_node)->deadline_ns / 1000000ULL + 1;
            if (due < arm_ms)
                arm_ms = due;
        }
    }
    lapic_timer_rearm_if_earlier(arm_ms);
    sched_try_idle_steal();
    cpu_power_idle();
  }
}
