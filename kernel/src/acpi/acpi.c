/* Ascension ACPI layer on top of uACPI. See acpi.h for the bring-up stages
 * and uacpi_host.c for the host interface. */

#include "acpi/acpi_internal.h"

#include <uacpi/event.h>
#include <uacpi/namespace.h>
#include <uacpi/sleep.h>
#include <uacpi/uacpi.h>

#include <ascension/io/io.h>

#include <ascension/acpi/hotkeys.h>
#include <ascension/acpi/lid.h>
#include <ascension/acpi/power_supply.h>
#include <ascension/acpi/thermal_zone.h>
#include <ascension/acpi/video.h>
#include "drivers/input/evdev.h"
#include "drivers/manager/device.h"
#include "drivers/serial.h"
#include "hal/hal.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include <ascension/mm/pmm.h>

extern const char *kernel_boot_cmdline;

static bool tables_ready;
static bool core_ready; /* uacpi_initialize() succeeded */
static bool aml_ready;  /* namespace loaded and initialized */

/* Early table access runs before the heap; uACPI moves to a heap buffer in
 * uacpi_initialize(). 4 KiB holds about 70 table descriptors. */
static uint8_t early_table_buf[4096] __attribute__((aligned(16)));

// Parsed MADT data
static uint32_t lapic_base_address;
static uint32_t ioapic_address;
static uint32_t ioapic_gsi;

#define MAX_ISOS 24
static struct {
  uint8_t irq_source;
  uint32_t gsi;
  uint16_t flags;
} iso_entries[MAX_ISOS];
static uint32_t iso_count;

#define MAX_CPUS_ACPI 64
static uint32_t cpu_apic_ids[MAX_CPUS_ACPI];
static uint32_t cpu_count;

static bool cmdline_option(const char *option) {
  const char *p = kernel_boot_cmdline;
  size_t len = strlen(option);
  if (!p)
    return false;
  while ((p = strstr(p, option)) != NULL) {
    bool start = p == kernel_boot_cmdline || p[-1] == ' ' || p[-1] == '\t';
    char end = p[len];
    if (start && (end == '\0' || end == ' ' || end == '\t' || end == '\n'))
      return true;
    p += len;
  }
  return false;
}

/* ── Tables ──────────────────────────────────────────────────────────────── */

bool acpi_tables_init(struct limine_rsdp_response *response) {
  if (tables_ready)
    return true;
  if (!response || !response->address) {
    kprintf("[ACPI] RSDP not provided by bootloader\n");
    return false;
  }
  /* Depending on the Limine base revision the RSDP comes as an HHDM pointer
   * or as a physical address; uACPI wants the physical one. */
  uint64_t rsdp = (uint64_t)(uintptr_t)response->address;
  uint64_t hhdm = pmm_get_hhdm_offset();
  if (hhdm && rsdp >= hhdm)
    rsdp -= hhdm;
  acpi_host_set_rsdp(rsdp);

  uacpi_status st =
      uacpi_setup_early_table_access(early_table_buf, sizeof(early_table_buf));
  if (uacpi_unlikely_error(st)) {
    kprintf("[ACPI] early table access failed: %s\n",
            uacpi_status_to_string(st));
    return false;
  }
  tables_ready = true;
  return true;
}

void *acpi_find_table(const char *signature) {
  if (!tables_ready || !signature)
    return NULL;
  uacpi_table table;
  if (uacpi_table_find_by_signature(signature, &table) != UACPI_STATUS_OK)
    return NULL;
  /* uacpi_kernel_unmap is a no-op, so the HHDM pointer outlives the ref. */
  void *ptr = table.ptr;
  uacpi_table_unref(&table);
  return ptr;
}

void acpi_format_table_signatures(char *buf, size_t buf_size) {
  if (!buf || !buf_size)
    return;
  buf[0] = '\0';
  if (!tables_ready) {
    strncpy(buf, "(none)", buf_size - 1);
    buf[buf_size - 1] = '\0';
    return;
  }
  size_t pos = 0;
  uacpi_size count = uacpi_table_count();
  for (uacpi_size i = 0; i < count && pos + 6 < buf_size; i++) {
    uacpi_table table;
    if (uacpi_table_get_by_index(i, &table) != UACPI_STATUS_OK)
      continue;
    if (pos)
      buf[pos++] = ' ';
    for (int j = 0; j < 4; j++) {
      char c = table.hdr->signature[j];
      buf[pos++] = (c >= 0x20 && c < 0x7f) ? c : '?';
    }
    uacpi_table_unref(&table);
  }
  buf[pos] = '\0';
}

struct acpi_mcfg *acpi_get_mcfg(void) {
  return (struct acpi_mcfg *)acpi_find_table(ACPI_MCFG_SIGNATURE);
}

struct acpi_fadt *acpi_get_fadt(void) {
  struct acpi_fadt *fadt = NULL;
  if (!tables_ready || uacpi_table_fadt(&fadt) != UACPI_STATUS_OK)
    return NULL;
  return fadt;
}

/* ── MADT ────────────────────────────────────────────────────────────────── */

uint32_t acpi_get_lapic_base(void) { return lapic_base_address; }
uint32_t acpi_get_ioapic_base(void) { return ioapic_address; }
uint32_t acpi_get_ioapic_gsi_base(void) { return ioapic_gsi; }
uint32_t acpi_get_cpu_count(void) { return cpu_count; }
const uint32_t *acpi_get_cpu_apic_ids(void) { return cpu_apic_ids; }

bool acpi_get_irq_override(uint8_t irq, uint32_t *gsi, uint16_t *flags) {
  for (uint32_t i = 0; i < iso_count; i++) {
    if (iso_entries[i].irq_source == irq) {
      if (gsi)
        *gsi = iso_entries[i].gsi;
      if (flags)
        *flags = iso_entries[i].flags;
      return true;
    }
  }
  return false;
}

static void madt_add_cpu(uint32_t id) {
  uint32_t limit = cpu_count < MAX_CPUS_ACPI ? cpu_count : MAX_CPUS_ACPI;
  for (uint32_t j = 0; j < limit; j++)
    if (cpu_apic_ids[j] == id)
      return;
  if (cpu_count < MAX_CPUS_ACPI)
    cpu_apic_ids[cpu_count] = id;
  cpu_count++;
}

static uacpi_iteration_decision madt_entry(uacpi_handle user,
                                           struct acpi_entry_hdr *hdr) {
  (void)user;
  switch (hdr->type) {
  case ACPI_MADT_ENTRY_TYPE_LAPIC: {
    struct acpi_madt_lapic *lapic = (struct acpi_madt_lapic *)hdr;
    if (hdr->length >= sizeof(*lapic) && (lapic->flags & ACPI_PIC_ENABLED))
      madt_add_cpu(lapic->id);
    break;
  }
  case ACPI_MADT_ENTRY_TYPE_LOCAL_X2APIC: {
    struct acpi_madt_x2apic *x2 = (struct acpi_madt_x2apic *)hdr;
    if (hdr->length >= sizeof(*x2) && (x2->flags & ACPI_PIC_ENABLED) &&
        x2->id != 0xFFFFFFFFu)
      madt_add_cpu(x2->id);
    break;
  }
  case ACPI_MADT_ENTRY_TYPE_IOAPIC: {
    struct acpi_madt_ioapic *io = (struct acpi_madt_ioapic *)hdr;
    if (hdr->length < sizeof(*io) || ioapic_address)
      break; // The kernel drives the first I/O APIC only.
    ioapic_address = io->address;
    ioapic_gsi = io->gsi_base;
    struct device *ioapic_dev =
        device_create(device_find_by_path("/sys"), "ioapic0");
    if (ioapic_dev)
      ioapic_dev->pm_managed_by_core = true;
    device_add_resource(ioapic_dev, RES_MEM, "regs", ioapic_address,
                        ioapic_address + 0x20);
    device_add_resource(ioapic_dev, RES_IRQ, "gsi_base", ioapic_gsi,
                        ioapic_gsi);
    kprintf("     I/O APIC: 0x%08x (GSI base %u)\n", ioapic_address,
            ioapic_gsi);
    break;
  }
  case ACPI_MADT_ENTRY_TYPE_INTERRUPT_SOURCE_OVERRIDE: {
    struct acpi_madt_interrupt_source_override *iso =
        (struct acpi_madt_interrupt_source_override *)hdr;
    if (hdr->length < sizeof(*iso) || iso_count >= MAX_ISOS)
      break;
    iso_entries[iso_count].irq_source = iso->source;
    iso_entries[iso_count].gsi = iso->gsi;
    iso_entries[iso_count].flags = iso->flags;
    iso_count++;
    kprintf("     ISO: IRQ%u -> GSI %u (flags=0x%04x)\n", iso->source,
            iso->gsi, iso->flags);
    break;
  }
  case ACPI_MADT_ENTRY_TYPE_LAPIC_ADDRESS_OVERRIDE: {
    struct acpi_madt_lapic_address_override *ovr =
        (struct acpi_madt_lapic_address_override *)hdr;
    if (hdr->length >= sizeof(*ovr) && ovr->address <= 0xFFFFFFFFull)
      lapic_base_address = (uint32_t)ovr->address;
    break;
  }
  default:
    break;
  }
  return UACPI_ITERATION_DECISION_CONTINUE;
}

void acpi_init(struct limine_rsdp_response *response) {
  kprintf("[INFO] Initializing ACPI (uACPI)...\n");
  /* acpi_init runs after kinit_virtual_memory(). */
  acpi_host_set_vmm_ready();
  if (!acpi_tables_init(response))
    return;

  struct acpi_madt *madt = acpi_find_table(ACPI_MADT_SIGNATURE);
  if (!madt) {
    kprintf("[ERR] No MADT (APIC table) found.\n");
    return;
  }
  lapic_base_address = madt->local_interrupt_controller_address;
  uacpi_for_each_subtable(&madt->hdr, sizeof(*madt), madt_entry, NULL);

  kprintf("     Local APIC Base: 0x%08x\n", lapic_base_address);
  struct device *lapic_dev =
      device_create(device_find_by_path("/sys"), "lapic");
  if (lapic_dev)
    lapic_dev->pm_managed_by_core = true;
  device_add_resource(lapic_dev, RES_MEM, "regs", lapic_base_address,
                      lapic_base_address + 0x400);
  kprintf("     CPU Cores active: %u\n", cpu_count);
}

static const char *pm_profile_name(uint8_t profile) {
  static const char *const names[] = {
      "Unspecified", "Desktop",     "Mobile",       "Workstation",
      "Enterprise Server", "SOHO Server", "Appliance PC",
      "Performance Server", "Tablet"};
  return profile < sizeof(names) / sizeof(names[0]) ? names[profile]
                                                    : "Unknown";
}

bool acpi_parse_fadt(void) {
  struct acpi_fadt *fadt = acpi_get_fadt();
  if (!fadt) {
    kprintf("[WARN] No FADT (FACP) table found.\n");
    return false;
  }
  kprintf("[OK] FADT rev %u.%u, PM profile %s, SCI IRQ %u, flags 0x%08x%s\n",
          fadt->hdr.revision, fadt->fadt_minor_verison,
          pm_profile_name(fadt->preferred_pm_profile), fadt->sci_int,
          fadt->flags,
          (fadt->flags & ACPI_HW_REDUCED_ACPI) ? " (hardware-reduced)" : "");
  return true;
}

/* ── Full subsystem ──────────────────────────────────────────────────────── */

static uacpi_interrupt_ret acpi_power_button(uacpi_handle ctx) {
  (void)ctx;
  /* Report it like a keyboard power key; systemd-logind acts on it. */
  kprintf("[ACPI] power button pressed\n");
  evdev_tap_key(evdev_get_keyboard(), KEY_POWER);
  return UACPI_INTERRUPT_HANDLED;
}

static bool acpi_step(uacpi_status st, const char *what) {
  if (uacpi_likely_success(st))
    return true;
  kprintf("[ACPI] %s failed: %s\n", what, uacpi_status_to_string(st));
  return false;
}

void acpi_subsystem_init(void) {
  if (!tables_ready || core_ready)
    return;
  if (cmdline_option("acpi=tables")) {
    kprintf("[ACPI] acpi=tables: AML interpreter disabled\n");
    return;
  }
  if (!acpi_host_start_worker()) {
    kprintf("[ACPI] cannot start kacpid; AML interpreter disabled\n");
    return;
  }
  kprintf("[ACPI] initializing uACPI core...\n");
  if (!acpi_step(uacpi_initialize(0), "uacpi_initialize"))
    return;
  core_ready = true;
  kprintf("[ACPI] loading AML namespace...\n");
  if (!acpi_step(uacpi_namespace_load(), "namespace load"))
    return;
  /* The EC handler must exist before _INI/_STA run: firmware methods
   * routinely read EC registers during device init, and an unhandled EC
   * space leaves EC queries (and the level SCI announcing them) stuck
   * asserted on real hardware. */
  (void)acpi_host_install_ec_handler();
  if (!acpi_step(uacpi_namespace_initialize(), "namespace initialize"))
    return;
  aml_ready = true;
  /* Service EC queries before the EC GPE is enabled below: a query
   * already pending must be cleared by the 0x84 query command, or the
   * level SCI stays asserted and storms. The poller also handles
   * queries for the rest of the boot. */
  (void)acpi_host_start_ec_query();
  kprintf("[ACPI] enabling GPEs...\n");
  (void)acpi_step(uacpi_finalize_gpe_initialization(),
                  "GPE initialization");
  kprintf("[ACPI] GPEs enabled\n");
  struct acpi_fadt *fadt = acpi_get_fadt();
  if (fadt && !(fadt->flags & ACPI_HW_REDUCED_ACPI))
    (void)acpi_step(uacpi_install_fixed_event_handler(
                        UACPI_FIXED_EVENT_POWER_BUTTON, acpi_power_button,
                        UACPI_NULL),
                    "power button handler");

  /* Namespace is initialized and the EC query service is running, so
   * probing zones and their _TMP methods is safe. Sysfs publishing is
   * deferred to kinit_root_services(), after sysfs_init(). */
  acpi_thermal_init();
  if (cmdline_option("acpi_battery=0"))
    kprintf("[ACPI] battery and AC adapter support disabled by acpi_battery=0\n");
  else
    acpi_power_supply_init();
  if (cmdline_option("acpi_lid=0"))
    kprintf("[ACPI] lid switch support disabled by acpi_lid=0\n");
  else
    acpi_lid_init();
  if (cmdline_option("acpi_video=0"))
    kprintf("[ACPI] brightness keys disabled by acpi_video=0\n");
  else
    acpi_video_init();
  if (cmdline_option("acpi_hotkeys=0"))
    kprintf("[ACPI] hotkeys disabled by acpi_hotkeys=0\n");
  else
    acpi_hotkeys_init();

  char states[16];
  size_t pos = 0;
  for (uint8_t s = 1; s <= 5; s++) {
    if (acpi_sleep_state_supported(s)) {
      states[pos++] = ' ';
      states[pos++] = 'S';
      states[pos++] = (char)('0' + s);
    }
  }
  states[pos] = '\0';
  kprintf("[OK] ACPI namespace initialized; sleep states:%s\n",
          pos ? states : " none");
}

bool acpi_aml_ready(void) { return aml_ready; }

/* ── Sleep and power ─────────────────────────────────────────────────────── */

bool acpi_sleep_state_supported(uint8_t state) {
  if (!aml_ready || state > 5)
    return false;
  char path[] = "\\_S0_";
  path[3] = (char)('0' + state);
  uacpi_namespace_node *node;
  return uacpi_namespace_node_find(UACPI_NULL, path, &node) ==
         UACPI_STATUS_OK;
}

static bool acpi_has_facs(void) {
  struct acpi_fadt *fadt = acpi_get_fadt();
  return fadt && (fadt->x_firmware_ctrl || fadt->firmware_ctrl);
}

bool acpi_s3_supported(void) {
  return acpi_sleep_state_supported(3) && acpi_has_facs();
}

bool acpi_s4_supported(void) { return acpi_sleep_state_supported(4); }

bool acpi_set_waking_vector(uint32_t physical_address) {
  // The real-mode vector must be below 1 MiB on IA-PC systems.
  if (!physical_address || physical_address >= 0x100000 || !core_ready ||
      !acpi_has_facs())
    return false;
  /* No 64-bit vector: the trampoline is a real-mode entry, and firmware
   * would otherwise jump there in long mode. */
  if (uacpi_set_waking_vector(physical_address, 0) != UACPI_STATUS_OK)
    return false;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  return true;
}

void acpi_clear_waking_vector(void) {
  if (core_ready)
    (void)uacpi_set_waking_vector(0, 0);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

bool acpi_prepare_s3(void) {
  if (!acpi_s3_supported())
    return false;
  acpi_host_set_atomic(true);
  if (!acpi_step(uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S3),
                 "S3 prepare")) {
    acpi_host_set_atomic(false);
    return false;
  }
  return true;
}

bool acpi_enter_s3(void) {
  kprintf("[ACPI] Initiating system suspend (S3)...\n");
  serial_flush_sync();
  return uacpi_enter_sleep_state(UACPI_SLEEP_STATE_S3) == UACPI_STATUS_OK;
}

void acpi_leave_s3(void) {
  if (!aml_ready)
    return;
  (void)acpi_step(
      uacpi_prepare_for_wake_from_sleep_state(UACPI_SLEEP_STATE_S3),
      "S3 wake prepare");
  (void)acpi_step(uacpi_wake_from_sleep_state(UACPI_SLEEP_STATE_S3),
                  "S3 wake");
  acpi_video_resume();
  acpi_host_set_atomic(false);
}

bool acpi_enter_s4(void) {
  if (!acpi_s4_supported())
    return false;
  acpi_host_set_atomic(true);
  if (!acpi_step(uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S4),
                 "S4 prepare")) {
    acpi_host_set_atomic(false);
    return false;
  }
  kprintf("[ACPI] Initiating system hibernate (S4)...\n");
  serial_flush_sync();
  hal_irq_state_t irq = hal_irq_save();
  uacpi_status st = uacpi_enter_sleep_state(UACPI_SLEEP_STATE_S4);
  hal_irq_restore(irq);
  kprintf("[ACPI] S4 entry failed: %s\n", uacpi_status_to_string(st));
  (void)uacpi_prepare_for_wake_from_sleep_state(UACPI_SLEEP_STATE_S4);
  (void)uacpi_wake_from_sleep_state(UACPI_SLEEP_STATE_S4);
  acpi_host_set_atomic(false);
  return false;
}

void acpi_poweroff(void) {
  kprintf("[ACPI] Initiating system power-off (S5)...\n");
  if (!acpi_sleep_state_supported(5)) {
    kprintf("[ACPI] No \\_S5 object (AML %s); power-off unavailable.\n",
            aml_ready ? "loaded" : "not loaded");
  } else {
    acpi_host_set_atomic(true);
    (void)acpi_step(uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S5),
                    "S5 prepare");
    serial_flush_sync();
    hal_irq_disable();
    (void)acpi_step(uacpi_enter_sleep_state(UACPI_SLEEP_STATE_S5),
                    "S5 entry");
  }
  hal_irq_disable();
  for (;;)
    hal_cpu_halt();
}

void acpi_reboot(void) {
  kprintf("[ACPI] Initiating system reboot...\n");
  serial_flush_sync();

  /* Method 1: the FADT reset register. The watchdog reboots from interrupt
   * context, where uacpi_reboot() must not run for System I/O (it allocates
   * an I/O handle), so that case is written directly; it also covers resets
   * before uacpi_initialize(). */
  struct acpi_fadt *fadt = acpi_get_fadt();
  if (fadt && (fadt->flags & ACPI_RESET_REG_SUP) && fadt->reset_reg.address) {
    if (fadt->reset_reg.address_space_id == UACPI_ADDRESS_SPACE_SYSTEM_IO) {
      if (fadt->reset_reg.address <= 0xFFFF)
        outb((uint16_t)fadt->reset_reg.address, fadt->reset_value);
    } else if (core_ready) {
      (void)uacpi_reboot();
    }
  }
  for (int i = 0; i < 0x1000; i++)
    io_wait();

  // Method 2: PS/2 keyboard controller reset pulse.
  int timeout = 0x10000;
  while ((inb(0x64) & 0x02) && --timeout > 0)
    io_wait();
  outb(0x64, 0xFE);
  for (int i = 0; i < 0x10000; i++)
    io_wait();

  // Last resort: triple fault through an empty IDT.
  struct {
    uint16_t limit;
    uint64_t base;
  } __attribute__((packed)) idtr = {0, 0};
  __asm__ volatile("cli; lidt %0; ud2" ::"m"(idtr));
  for (;;)
    hal_cpu_halt();
}
