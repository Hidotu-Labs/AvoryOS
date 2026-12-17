/* uACPI host interface for Ascension (see uacpi/include/uacpi/kernel_api.h).
 *
 * Memory:     ACPI tables sit in the HHDM; uncached MMIO pages are added at
 *             phys + hhdm on demand, like pci_map_mmio(). Unmap is a no-op.
 * Locking:    uACPI's only blocking primitive is a counting semaphore, built
 *             here on a native wait queue. A caller that cannot block (boot
 *             idle context, interrupts off, sleep-state transitions) spins.
 * Interrupts: the SCI goes through irq_install_handler().
 * Deferred work (GPE methods, Notify) runs on the "kacpid" kernel thread. */

#include "acpi/acpi_internal.h"

#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/opregion.h>
#include <uacpi/resources.h>
#include <uacpi/status.h>
#include <uacpi/types.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

#include <ascension/io/io.h>

#include "console/console.h"
#include <ascension/cpu/irq.h>
#include "drivers/pci/pci.h"
#include "hal/hal.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include "smp/smp.h"
#include "apic/lapic_timer.h"

static uint64_t acpi_host_rsdp_phys;
static bool acpi_host_vmm_ready;
static volatile bool acpi_host_atomic;

void acpi_host_set_rsdp(uint64_t phys) { acpi_host_rsdp_phys = phys; }
void acpi_host_set_vmm_ready(void) { acpi_host_vmm_ready = true; }
void acpi_host_set_atomic(bool atomic) {
  __atomic_store_n(&acpi_host_atomic, atomic, __ATOMIC_SEQ_CST);
}

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *out_rsdp_address) {
  if (!acpi_host_rsdp_phys)
    return UACPI_STATUS_NOT_FOUND;
  *out_rsdp_address = acpi_host_rsdp_phys;
  return UACPI_STATUS_OK;
}

/* ── Mapping ─────────────────────────────────────────────────────────────── */

void *uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size len) {
  uint64_t hhdm = pmm_get_hhdm_offset();
  if (!len)
    len = 1;
  if (addr + len < addr)
    return UACPI_MAP_FAILED;
  /* Before the kernel page tables exist the bootloader HHDM covers every
   * table the early stages read. */
  if (!acpi_host_vmm_ready)
    return (void *)(addr + hhdm);

  uint64_t *pml4 = vmm_get_active_pml4();
  uint64_t first = addr & ~(uint64_t)(PAGE_SIZE - 1);
  uint64_t last = (addr + len - 1) & ~(uint64_t)(PAGE_SIZE - 1);
  for (uint64_t page = first; page <= last; page += PAGE_SIZE) {
    uint64_t virt = page + hhdm;
    /* RAM (tables, NVS) keeps its existing cacheable mapping; only holes in
     * the HHDM - device MMIO - get a new uncached page. */
    if (vmm_virt_to_phys(pml4, virt))
      continue;
    if (!vmm_map_page(pml4, virt, page,
                      PAGE_FLAG_PRESENT | PAGE_FLAG_RW | PAGE_FLAG_PCD |
                          PAGE_FLAG_PWT | PAGE_FLAG_NX)) {
      kprintf("[ACPI] failed to map phys 0x%llx\n", (unsigned long long)page);
      return UACPI_MAP_FAILED;
    }
    if (page == last)
      break;
  }
  return (void *)(addr + hhdm);
}

void uacpi_kernel_unmap(void *addr, uacpi_size len) {
  /* HHDM mappings are permanent. */
  (void)addr;
  (void)len;
}

/* ── Logging ─────────────────────────────────────────────────────────────── */

void uacpi_kernel_log(uacpi_log_level level, const uacpi_char *msg) {
  const char *tag;
  switch (level) {
  case UACPI_LOG_ERROR:
    tag = "[ACPI] error: ";
    break;
  case UACPI_LOG_WARN:
    tag = "[ACPI] warning: ";
    break;
  case UACPI_LOG_INFO:
    tag = "[ACPI] ";
    break;
  default:
    tag = "[ACPI] debug: ";
    break;
  }
  kprintf("%s%s", tag, msg);
}

/* ── PCI configuration space ─────────────────────────────────────────────── */

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address address,
                                          uacpi_handle *out_handle) {
  /* pci_config_* only reach segment 0. */
  if (address.segment != 0 || address.device >= 32 || address.function >= 8)
    return UACPI_STATUS_NOT_FOUND;
  uint32_t bdf = ((uint32_t)address.bus << 16) |
                 ((uint32_t)address.device << 8) | address.function;
  /* +1 so bus 0, device 0, function 0 is not a NULL handle. */
  *out_handle = (uacpi_handle)(uintptr_t)(bdf + 1);
  return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle handle) { (void)handle; }

#define PCI_HANDLE_BUS(h) ((uint8_t)((((uintptr_t)(h)) - 1) >> 16))
#define PCI_HANDLE_DEV(h) ((uint8_t)((((uintptr_t)(h)) - 1) >> 8))
#define PCI_HANDLE_FN(h) ((uint8_t)(((uintptr_t)(h)) - 1))

static bool pci_offset_ok(uacpi_size offset, uacpi_size width) {
  return offset + width <= 4096 && !(offset & (width - 1));
}

uacpi_status uacpi_kernel_pci_read8(uacpi_handle d, uacpi_size off,
                                    uacpi_u8 *value) {
  if (!pci_offset_ok(off, 1))
    return UACPI_STATUS_INVALID_ARGUMENT;
  *value = pci_config_read8(PCI_HANDLE_BUS(d), PCI_HANDLE_DEV(d),
                            PCI_HANDLE_FN(d), (uint16_t)off);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_read16(uacpi_handle d, uacpi_size off,
                                     uacpi_u16 *value) {
  if (!pci_offset_ok(off, 2))
    return UACPI_STATUS_INVALID_ARGUMENT;
  *value = pci_config_read16(PCI_HANDLE_BUS(d), PCI_HANDLE_DEV(d),
                             PCI_HANDLE_FN(d), (uint16_t)off);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_read32(uacpi_handle d, uacpi_size off,
                                     uacpi_u32 *value) {
  if (!pci_offset_ok(off, 4))
    return UACPI_STATUS_INVALID_ARGUMENT;
  *value = pci_config_read32(PCI_HANDLE_BUS(d), PCI_HANDLE_DEV(d),
                             PCI_HANDLE_FN(d), (uint16_t)off);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write8(uacpi_handle d, uacpi_size off,
                                     uacpi_u8 value) {
  if (!pci_offset_ok(off, 1))
    return UACPI_STATUS_INVALID_ARGUMENT;
  pci_config_write8(PCI_HANDLE_BUS(d), PCI_HANDLE_DEV(d), PCI_HANDLE_FN(d),
                    (uint16_t)off, value);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write16(uacpi_handle d, uacpi_size off,
                                      uacpi_u16 value) {
  if (!pci_offset_ok(off, 2))
    return UACPI_STATUS_INVALID_ARGUMENT;
  pci_config_write16(PCI_HANDLE_BUS(d), PCI_HANDLE_DEV(d), PCI_HANDLE_FN(d),
                     (uint16_t)off, value);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write32(uacpi_handle d, uacpi_size off,
                                      uacpi_u32 value) {
  if (!pci_offset_ok(off, 4))
    return UACPI_STATUS_INVALID_ARGUMENT;
  pci_config_write32(PCI_HANDLE_BUS(d), PCI_HANDLE_DEV(d), PCI_HANDLE_FN(d),
                     (uint16_t)off, value);
  return UACPI_STATUS_OK;
}

/* ── System I/O ──────────────────────────────────────────────────────────── */

struct acpi_io_range {
  uint16_t base;
  uint32_t len;
};

uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size len,
                                 uacpi_handle *out_handle) {
  if (base > 0xFFFF || len > 0x10000 || base + len > 0x10000)
    return UACPI_STATUS_INVALID_ARGUMENT;
  struct acpi_io_range *r = kmalloc(sizeof(*r));
  if (!r)
    return UACPI_STATUS_OUT_OF_MEMORY;
  r->base = (uint16_t)base;
  r->len = (uint32_t)len;
  *out_handle = r;
  return UACPI_STATUS_OK;
}

void uacpi_kernel_io_unmap(uacpi_handle handle) { kfree(handle); }

static bool io_port(uacpi_handle h, uacpi_size off, uacpi_size width,
                    uint16_t *port) {
  struct acpi_io_range *r = h;
  if (!r || off + width > r->len)
    return false;
  *port = (uint16_t)(r->base + off);
  return true;
}

uacpi_status uacpi_kernel_io_read8(uacpi_handle h, uacpi_size off,
                                   uacpi_u8 *out) {
  uint16_t port;
  if (!io_port(h, off, 1, &port))
    return UACPI_STATUS_INVALID_ARGUMENT;
  *out = inb(port);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_read16(uacpi_handle h, uacpi_size off,
                                    uacpi_u16 *out) {
  uint16_t port;
  if (!io_port(h, off, 2, &port))
    return UACPI_STATUS_INVALID_ARGUMENT;
  *out = inw(port);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_read32(uacpi_handle h, uacpi_size off,
                                    uacpi_u32 *out) {
  uint16_t port;
  if (!io_port(h, off, 4, &port))
    return UACPI_STATUS_INVALID_ARGUMENT;
  *out = inl(port);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write8(uacpi_handle h, uacpi_size off,
                                    uacpi_u8 value) {
  uint16_t port;
  if (!io_port(h, off, 1, &port))
    return UACPI_STATUS_INVALID_ARGUMENT;
  outb(port, value);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write16(uacpi_handle h, uacpi_size off,
                                     uacpi_u16 value) {
  uint16_t port;
  if (!io_port(h, off, 2, &port))
    return UACPI_STATUS_INVALID_ARGUMENT;
  outw(port, value);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write32(uacpi_handle h, uacpi_size off,
                                     uacpi_u32 value) {
  uint16_t port;
  if (!io_port(h, off, 4, &port))
    return UACPI_STATUS_INVALID_ARGUMENT;
  outl(port, value);
  return UACPI_STATUS_OK;
}

/* ── Embedded controller (EC) ──────────────────────────────────────────────
 *
 * uACPI has no EC driver: the EmbeddedControl address space is the host's
 * job, and without a handler every EC OpRegion access on real hardware
 * fails with NO_HANDLER. That is fatal on laptops: the EC asserts the
 * (level-triggered) SCI to announce queries, the firmware _Qxx/_Lxx method
 * that should clear them reads EC registers through this space, fails, and
 * the SCI stays asserted forever - an interrupt storm that wedges the
 * machine inside ACPI bring-up. QEMU/OVMF firmware never raises an EC
 * query, which is why this only bites on real hardware.
 *
 * Polling-mode protocol (ACPI 6.5 §12.9): every wait is bounded, so a dead
 * or absent EC returns UACPI_STATUS_HARDWARE_TIMEOUT instead of hanging
 * the AML method that touched it. Burst mode is deliberately not used.
 */

#define ACPI_EC_CMD_READ 0x80
#define ACPI_EC_CMD_WRITE 0x81
#define ACPI_EC_STS_OBF 0x01 /* output buffer full: data to read */
#define ACPI_EC_STS_IBF 0x02 /* input buffer full: EC busy */
#define ACPI_EC_STS_SCI 0x20 /* EC has a query/event pending */
#define ACPI_EC_CMD_QUERY 0x84
#define ACPI_EC_POLL_MS 10
#define ACPI_EC_MAX_QUERIES_PER_PASS 64
#define ACPI_EC_POLL_ITERS 500
#define ACPI_EC_POLL_STALL_US 20 /* 500 * 20us = 10ms per wait phase */

struct acpi_ec_ports {
  uint16_t data_port; /* EC_DATA */
  uint16_t cmd_port;  /* EC_SC (status/command) */
};

struct acpi_ec_region {
  struct acpi_ec_ports ports;
  uint64_t base; /* OpRegion base; data->offset is absolute */
};

/* x86 legacy defaults, used when _CRS is missing/unparseable. */
static struct acpi_ec_ports acpi_ec_ports = {0x62, 0x66};
static uacpi_handle acpi_ec_lock; /* semaphore, 1 unit */
static uacpi_handle acpi_ec_poll_sem;
static uacpi_namespace_node *acpi_ec_node;

static bool acpi_ec_wait(struct acpi_ec_region *reg, uint8_t mask,
                         bool want_set) {
  for (uint32_t i = 0; i < ACPI_EC_POLL_ITERS; i++) {
    uint8_t sts = inb(reg->ports.cmd_port);
    if (((sts & mask) != 0) == want_set)
      return true;
    uacpi_kernel_stall(ACPI_EC_POLL_STALL_US);
  }
  return false;
}

static uacpi_status acpi_ec_read_byte(struct acpi_ec_region *reg, uint64_t addr,
                                      uint8_t *out) {
  if (addr > 0xFF)
    return UACPI_STATUS_INVALID_ARGUMENT;
  if (!acpi_ec_wait(reg, ACPI_EC_STS_IBF, false))
    return UACPI_STATUS_HARDWARE_TIMEOUT;
  outb(reg->ports.cmd_port, ACPI_EC_CMD_READ);
  if (!acpi_ec_wait(reg, ACPI_EC_STS_IBF, false))
    return UACPI_STATUS_HARDWARE_TIMEOUT;
  outb(reg->ports.data_port, (uint8_t)addr);
  if (!acpi_ec_wait(reg, ACPI_EC_STS_OBF, true))
    return UACPI_STATUS_HARDWARE_TIMEOUT;
  *out = inb(reg->ports.data_port);
  return UACPI_STATUS_OK;
}

static uacpi_status acpi_ec_write_byte(struct acpi_ec_region *reg,
                                       uint64_t addr, uint8_t value) {
  if (addr > 0xFF)
    return UACPI_STATUS_INVALID_ARGUMENT;
  if (!acpi_ec_wait(reg, ACPI_EC_STS_IBF, false))
    return UACPI_STATUS_HARDWARE_TIMEOUT;
  outb(reg->ports.cmd_port, ACPI_EC_CMD_WRITE);
  if (!acpi_ec_wait(reg, ACPI_EC_STS_IBF, false))
    return UACPI_STATUS_HARDWARE_TIMEOUT;
  outb(reg->ports.data_port, (uint8_t)addr);
  if (!acpi_ec_wait(reg, ACPI_EC_STS_IBF, false))
    return UACPI_STATUS_HARDWARE_TIMEOUT;
  outb(reg->ports.data_port, value);
  if (!acpi_ec_wait(reg, ACPI_EC_STS_IBF, false))
    return UACPI_STATUS_HARDWARE_TIMEOUT;
  return UACPI_STATUS_OK;
}

static uacpi_status acpi_ec_region_handler(uacpi_region_op op,
                                           uacpi_handle op_data) {
  switch (op) {
  case UACPI_REGION_OP_ATTACH: {
    struct uacpi_region_attach_data *data = op_data;
    struct acpi_ec_region *reg = kmalloc(sizeof(*reg));
    if (!reg)
      return UACPI_STATUS_OUT_OF_MEMORY;
    reg->ports = *(struct acpi_ec_ports *)data->handler_context;
    reg->base = data->generic_info.base;
    data->out_region_context = reg;
    return UACPI_STATUS_OK;
  }
  case UACPI_REGION_OP_DETACH: {
    struct uacpi_region_detach_data *data = op_data;
    kfree(data->region_context);
    return UACPI_STATUS_OK;
  }
  case UACPI_REGION_OP_READ:
  case UACPI_REGION_OP_WRITE: {
    struct uacpi_region_rw_data *data = op_data;
    struct acpi_ec_region *reg = data->region_context;
    uint64_t addr = data->offset >= reg->base ? data->offset - reg->base
                                              : data->offset;
    uacpi_status st = UACPI_STATUS_OK;
    if (!data->byte_width || data->byte_width > 8)
      return UACPI_STATUS_INVALID_ARGUMENT;
    /* Transactions are leaf port sequences; a semaphore (not a spinlock)
     * so the waits below may sleep/stall with interrupts on. */
    if (acpi_ec_lock)
      uacpi_kernel_wait_for_semaphore(acpi_ec_lock, 0xFFFF);
    for (uint32_t i = 0; i < data->byte_width; i++) {
      if (op == UACPI_REGION_OP_READ) {
        uint8_t byte;
        st = acpi_ec_read_byte(reg, addr + i, &byte);
        if (st == UACPI_STATUS_OK)
          data->value |= (uint64_t)byte << (i * 8);
      } else {
        st = acpi_ec_write_byte(reg, addr + i,
                                (uint8_t)(data->value >> (i * 8)));
      }
      if (st != UACPI_STATUS_OK)
        break;
    }
    if (acpi_ec_lock)
      uacpi_kernel_signal_semaphore(acpi_ec_lock);
    return st;
  }
  default:
    return UACPI_STATUS_INVALID_ARGUMENT;
  }
}

static uacpi_iteration_decision acpi_ec_find_cb(void *user,
                                                uacpi_namespace_node *node,
                                                uacpi_u32 depth) {
  static const uacpi_char *const ec_ids[] = {"PNP0C09", UACPI_NULL};
  (void)depth;
  /* matches_pnp_id, unlike uacpi_find_devices, does not evaluate _STA,
   * which may itself touch the (not yet handled) EC space. */
  if (uacpi_device_matches_pnp_id(node, ec_ids)) {
    *(uacpi_namespace_node **)user = node;
    return UACPI_ITERATION_DECISION_BREAK;
  }
  return UACPI_ITERATION_DECISION_CONTINUE;
}

struct acpi_ec_port_scan {
  uint16_t ports[4];
  uint32_t count;
};

static uacpi_iteration_decision acpi_ec_resource_cb(void *user,
                                                    uacpi_resource *res) {
  struct acpi_ec_port_scan *scan = user;
  uint16_t port = 0;
  bool have = false;
  if (res->type == UACPI_RESOURCE_TYPE_IO) {
    port = res->io.minimum;
    have = true;
  } else if (res->type == UACPI_RESOURCE_TYPE_FIXED_IO) {
    port = res->fixed_io.address;
    have = true;
  }
  if (have && scan->count < 4)
    scan->ports[scan->count++] = port;
  return UACPI_ITERATION_DECISION_CONTINUE;
}

bool acpi_host_install_ec_handler(void) {
  uacpi_namespace_node *ec_node = NULL;
  struct acpi_ec_port_scan scan = {0};

  uacpi_namespace_for_each_child(uacpi_namespace_root(), acpi_ec_find_cb,
                                 NULL, UACPI_OBJECT_DEVICE_BIT,
                                 UACPI_MAX_DEPTH_ANY, &ec_node);
  acpi_ec_node = ec_node;
  if (ec_node) {
    /* _CRS is normally a static ResourceTemplate; if evaluating it fails
     * (or it touches the EC itself) the legacy defaults below apply. */
    if (uacpi_for_each_device_resource(ec_node, "_CRS", acpi_ec_resource_cb,
                                       &scan) == UACPI_STATUS_OK &&
        scan.count) {
      bool have_data = false, have_cmd = false;
      for (uint32_t i = 0; i < scan.count; i++) {
        if (scan.ports[i] == 0x62) {
          acpi_ec_ports.data_port = scan.ports[i];
          have_data = true;
        } else if (scan.ports[i] == 0x66) {
          acpi_ec_ports.cmd_port = scan.ports[i];
          have_cmd = true;
        }
      }
      /* Anything else: firmware lists data first, then command. */
      for (uint32_t i = 0; i < scan.count; i++) {
        if (!have_data) {
          acpi_ec_ports.data_port = scan.ports[i];
          have_data = true;
        } else if (!have_cmd && scan.ports[i] != acpi_ec_ports.data_port) {
          acpi_ec_ports.cmd_port = scan.ports[i];
          have_cmd = true;
        }
      }
    }
    kprintf("[ACPI] EC (PNP0C09): data port 0x%03x, command port 0x%03x\n",
            acpi_ec_ports.data_port, acpi_ec_ports.cmd_port);
  } else {
    kprintf("[ACPI] no PNP0C09 EC device; EC handler uses legacy ports "
            "0x%03x/0x%03x (only matters if the DSDT has EC regions)\n",
            acpi_ec_ports.data_port, acpi_ec_ports.cmd_port);
  }

  acpi_ec_lock = uacpi_kernel_create_semaphore(1);
  if (!acpi_ec_lock)
    kprintf("[ACPI] EC lock unavailable; EC accesses will be unlocked\n");

  /* Installed at the root so EC regions declared outside the EC device
   * itself are covered too. At NAMESPACE_LOADED this runs the EC _REG
   * methods immediately, before any _INI/_STA touches the EC. */
  uacpi_status st = uacpi_install_address_space_handler(
      uacpi_namespace_root(), UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER,
      acpi_ec_region_handler, &acpi_ec_ports);
  if (st != UACPI_STATUS_OK) {
    kprintf("[ACPI] EC handler install failed: %s\n",
            uacpi_status_to_string(st));
    return false;
  }
  return true;
}

/* ── EC query service ──────────────────────────────────────────────────────
 *
 * Handling EC OpRegion accesses (above) is only half of EC support. When
 * the EC wants attention it asserts the SCI (EC_SC.SCI), and clearing it
 * requires the OSPM to issue a Query command (0x84) and dispatch the
 * returned event byte to the EC device's _Qnn method - the job ACPI
 * calls the EC driver (in ACPICA, a GPE handler). uACPI has no EC driver
 * and neither did we: firmware _Lxx methods vary - some issue the query
 * themselves, many just poke EC_SC and rely on the OSPM. On the latter,
 * a query pending at boot leaves the level SCI asserted forever: an
 * interrupt storm that looks exactly like a hang in kernel init, and
 * only happens when the EC happens to have an event pending - i.e.
 * sometimes.
 *
 * A tiny polling thread closes the hole without suppressing firmware
 * _Lxx methods or guessing GPE trigger modes: every few ms it checks
 * EC_SC.SCI and, while set, reads queries and runs _Qnn. If firmware
 * _Lxx services its own queries, the bit is already clear and this is a
 * single port read per pass.
 */

static uacpi_status acpi_ec_query_read(struct acpi_ec_region *reg,
                                       uint8_t *out_event) {
  /* Caller holds acpi_ec_lock. */
  if (!acpi_ec_wait(reg, ACPI_EC_STS_IBF, false))
    return UACPI_STATUS_HARDWARE_TIMEOUT;
  outb(reg->ports.cmd_port, ACPI_EC_CMD_QUERY);
  if (!acpi_ec_wait(reg, ACPI_EC_STS_OBF, true))
    return UACPI_STATUS_HARDWARE_TIMEOUT;
  *out_event = inb(reg->ports.data_port);
  return UACPI_STATUS_OK;
}

static void acpi_ec_service_queries(void) {
  static const char hexd[] = "0123456789ABCDEF";
  struct acpi_ec_region reg = {.ports = acpi_ec_ports, .base = 0};

  if (!acpi_ec_node || !acpi_ec_lock)
    return;
  for (uint32_t i = 0; i < ACPI_EC_MAX_QUERIES_PER_PASS; i++) {
    uint8_t event;
    uacpi_status st = UACPI_STATUS_OK;
    uacpi_kernel_wait_for_semaphore(acpi_ec_lock, 0xFFFF);
    bool pending = (inb(reg.ports.cmd_port) & ACPI_EC_STS_SCI) != 0;
    if (pending)
      st = acpi_ec_query_read(&reg, &event);
    uacpi_kernel_signal_semaphore(acpi_ec_lock);
    if (!pending)
      return;
    if (st != UACPI_STATUS_OK) {
      kprintf("[ACPI] EC query read failed: %s\n",
              uacpi_status_to_string(st));
      return;
    }
    /* The lock is dropped across the eval: _Qnn methods access the EC
     * through the OpRegion handler above, which takes the same lock. */
    char path[5] = {'_', 'Q', hexd[event >> 4], hexd[event & 0xF], '\0'};
    (void)uacpi_execute_simple(acpi_ec_node, path);
  }
  kprintf("[ACPI] EC still signalling after %u queries; backing off\n",
          ACPI_EC_MAX_QUERIES_PER_PASS);
}

static void acpi_ec_poll_main(void) {
  for (;;) {
    /* Service first so a query already pending when the GPEs are enabled
     * is cleared immediately, then idle on the poll semaphore. */
    acpi_ec_service_queries();
    (void)uacpi_kernel_wait_for_semaphore(acpi_ec_poll_sem, ACPI_EC_POLL_MS);
  }
}

bool acpi_host_start_ec_query(void) {
  struct thread *t;
  if (!acpi_ec_node)
    return false;
  if (!acpi_ec_poll_sem) {
    acpi_ec_poll_sem = uacpi_kernel_create_semaphore(0);
    if (!acpi_ec_poll_sem) {
      kprintf("[ACPI] EC query service unavailable (no semaphore)\n");
      return false;
    }
  }
  t = sched_create_kernel_thread(acpi_ec_poll_main, cpu_get_bsp(), false);
  if (!t) {
    kprintf("[ACPI] EC query service unavailable (no thread)\n");
    return false;
  }
  strcpy(t->comm, "kecq");
  sched_enqueue_thread(t, cpu_get_bsp());
  kprintf("[ACPI] EC query service started (poll %u ms)\n", ACPI_EC_POLL_MS);
  return true;
}

/* ── Heap ────────────────────────────────────────────────────────────────── */

void *uacpi_kernel_alloc(uacpi_size size) { return kmalloc(size ? size : 1); }

void uacpi_kernel_free(void *mem) {
  if (mem)
    kfree(mem);
}

/* ── Time ────────────────────────────────────────────────────────────────── */

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void) {
  return lapic_timer_get_ns();
}

static void acpi_spin_ns(uint64_t ns) {
  uint64_t start = lapic_timer_get_ns();
  if (!start) {
    /* No timebase yet: port 0x80 writes take roughly a microsecond. */
    for (uint64_t i = 0; i < ns / 1000 + 1; i++)
      io_wait();
    return;
  }
  while (lapic_timer_get_ns() - start < ns)
    hal_cpu_relax();
}

void uacpi_kernel_stall(uacpi_u8 usec) { acpi_spin_ns((uint64_t)usec * 1000); }

/* Whether the caller may give up the CPU: a real thread, interrupts on, and
 * not inside a sleep-state transition. */
static bool acpi_can_block(void) {
  if (__atomic_load_n(&acpi_host_atomic, __ATOMIC_ACQUIRE))
    return false;
  struct thread *t = sched_get_current();
  if (!t || t->is_idle)
    return false;
  hal_irq_state_t state = hal_irq_save();
  hal_irq_restore(state);
  return spinlock_irq_was_enabled(state);
}

/* True when the monotonic timebase is not advancing (TSC frequency never
 * calibrated: lapic_timer_get_ms/ns both stay at 0). Every deadline and
 * wakeup built on it would then wait forever, so waits fall back to
 * bounded busy loops instead. At healthy boot the counters are long past
 * 0 by the time ACPI runs, so this only fires on a dead timebase. */
static bool acpi_timebase_dead(void) {
  return lapic_timer_get_ms() == 0 && lapic_timer_get_ns() == 0;
}

static bool acpi_irqs_enabled(void) {
  hal_irq_state_t state = hal_irq_save();
  bool enabled = spinlock_irq_was_enabled(state);
  hal_irq_restore(state);
  return enabled;
}

void uacpi_kernel_sleep(uacpi_u64 msec) {
  if (!acpi_can_block() || acpi_timebase_dead()) {
    acpi_spin_ns(msec * 1000000ULL);
    return;
  }
  struct thread *t = sched_get_current();
  uint64_t target = lapic_timer_get_ticks() + msec;
  while (lapic_timer_get_ticks() < target) {
    t->wakeup_ticks = target;
    t->state = THREAD_SLEEPING;
    sched_yield();
    t->wakeup_ticks = 0;
  }
}

/* ── Semaphores ──────────────────────────────────────────────────────────── */

struct acpi_sem {
  spinlock_t lock;
  uint32_t count;
  wait_queue_t wq;
};

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial_units) {
  struct acpi_sem *s = kmalloc(sizeof(*s));
  if (!s)
    return UACPI_NULL;
  memset(s, 0, sizeof(*s));
  spinlock_init(&s->lock);
  wait_queue_init(&s->wq);
  s->count = initial_units;
  return s;
}

void uacpi_kernel_free_semaphore(uacpi_handle handle) { kfree(handle); }

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle,
                                             uacpi_u16 timeout_ms) {
  struct acpi_sem *s = handle;
  bool infinite = timeout_ms == 0xFFFF;
  uint64_t deadline = lapic_timer_get_ms() + timeout_ms;
  /* Decide before taking s->lock: spinlock_acquire_save() turns interrupts
   * off, which would make every caller look unable to block. kacpid then
   * spun forever on its empty queue and starved boot on the BSP. */
  bool can_block = acpi_can_block();
  /* With a dead timebase the deadline below never expires and a blocked
   * thread is never woken by wakeup_ticks, so spin with an iteration
   * budget instead (io_wait paces each spin iteration to ~1us). */
  bool dead = acpi_timebase_dead();
  uint64_t spin_budget =
      dead && !infinite ? (uint64_t)timeout_ms * 1000 + 10000 : 0;
  bool may_yield = !dead && acpi_irqs_enabled() &&
                   !__atomic_load_n(&acpi_host_atomic, __ATOMIC_ACQUIRE);
  if (dead)
    can_block = false;
  uint64_t spins = 0;

  for (;;) {
    uint64_t flags;
    spinlock_acquire_save(&s->lock, &flags);
    if (s->count) {
      s->count--;
      spinlock_release_restore(&s->lock, flags);
      return UACPI_STATUS_OK;
    }
    uint64_t now = lapic_timer_get_ms();
    if (!infinite && (timeout_ms == 0 || now >= deadline)) {
      spinlock_release_restore(&s->lock, flags);
      return UACPI_STATUS_TIMEOUT;
    }
    if (!can_block) {
      spinlock_release_restore(&s->lock, flags);
      hal_cpu_relax();
      if (dead) {
        io_wait();
        if (!infinite && --spin_budget == 0)
          return UACPI_STATUS_TIMEOUT;
      }
      /* The holder may be kacpid on this same CPU (caller is the boot /
       * idle thread, which cannot block). Yield periodically so it can
       * run and release the unit instead of relying on timer preemption
       * alone. Never during sleep-state transitions (atomic). */
      if (may_yield &&
          !__atomic_load_n(&acpi_host_atomic, __ATOMIC_ACQUIRE) &&
          (++spins & 1023) == 0)
        sched_yield();
      continue;
    }

    /* Queue ourselves before dropping the lock, so a signal that lands
     * between the unlock and sched_yield() finds us and wakes us. */
    struct thread *t = sched_get_current();
    wait_queue_entry_t entry = {.thread = t};
    t->wakeup_ticks = infinite ? 0 : deadline;
    t->state = THREAD_BLOCKED;
    wait_queue_add(&s->wq, &entry);
    spinlock_release_restore(&s->lock, flags);
    sched_yield();
    t->state = THREAD_RUNNING;
    t->wakeup_ticks = 0;
    wait_queue_remove(&s->wq, &entry);
  }
}

void uacpi_kernel_signal_semaphore(uacpi_handle handle) {
  struct acpi_sem *s = handle;
  uint64_t flags;
  spinlock_acquire_save(&s->lock, &flags);
  s->count++;
  spinlock_release_restore(&s->lock, flags);
  wait_queue_wake_one(&s->wq);
}

/* ── Threads, interrupts and spinlocks ───────────────────────────────────── */

uacpi_thread_id uacpi_kernel_get_thread_id(void) {
  struct thread *t = sched_get_current();
  if (t)
    return (uacpi_thread_id)t;
  /* Boot context without a thread: one id per CPU. */
  return (uacpi_thread_id)cpu_get_current();
}

uacpi_interrupt_state uacpi_kernel_disable_interrupts(void) {
  return (uacpi_interrupt_state)hal_irq_save();
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state state) {
  hal_irq_restore((hal_irq_state_t)state);
}

uacpi_handle uacpi_kernel_create_spinlock(void) {
  spinlock_t *lock = kmalloc(sizeof(*lock));
  if (lock)
    spinlock_init(lock);
  return lock;
}

void uacpi_kernel_free_spinlock(uacpi_handle handle) { kfree(handle); }

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle) {
  uint64_t flags;
  spinlock_acquire_save((spinlock_t *)handle, &flags);
  return (uacpi_cpu_flags)flags;
}

void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags flags) {
  spinlock_release_restore((spinlock_t *)handle, (uint64_t)flags);
}

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *req) {
  switch (req->type) {
  case UACPI_FIRMWARE_REQUEST_TYPE_BREAKPOINT:
    break;
  case UACPI_FIRMWARE_REQUEST_TYPE_FATAL:
    kprintf("[ACPI] firmware fatal error: type 0x%x code 0x%x arg 0x%llx\n",
            (unsigned)req->fatal.type, (unsigned)req->fatal.code,
            (unsigned long long)req->fatal.arg);
    break;
  }
  return UACPI_STATUS_OK;
}

/* SCI and any other uACPI interrupt: the native dispatcher has no context
 * pointer, so the IRQ number indexes this table. */
#define ACPI_MAX_IRQS 224

static struct {
  uacpi_interrupt_handler handler;
  uacpi_handle ctx;
} acpi_irqs[ACPI_MAX_IRQS];
static volatile uint32_t acpi_irq_inflight;

static void acpi_irq_trampoline(struct registers *regs) {
  uint32_t irq = (uint32_t)regs->int_no - 32;
  if (irq >= ACPI_MAX_IRQS)
    return;
  uacpi_interrupt_handler handler = acpi_irqs[irq].handler;
  if (!handler)
    return;
  __atomic_add_fetch(&acpi_irq_inflight, 1, __ATOMIC_ACQ_REL);
  handler(acpi_irqs[irq].ctx);
  __atomic_sub_fetch(&acpi_irq_inflight, 1, __ATOMIC_ACQ_REL);
}

uacpi_status uacpi_kernel_install_interrupt_handler(
    uacpi_u32 irq, uacpi_interrupt_handler handler, uacpi_handle ctx,
    uacpi_handle *out_irq_handle) {
  if (irq >= ACPI_MAX_IRQS)
    return UACPI_STATUS_INVALID_ARGUMENT;
  if (acpi_irqs[irq].handler)
    return UACPI_STATUS_ALREADY_EXISTS;

  /* The SCI is a shared, level-triggered, active-low interrupt. A MADT
   * override with explicit polarity/trigger wins (flags 0 makes
   * irq_install_handler apply it); otherwise route level/low ourselves. */
  uint32_t gsi = irq;
  uint16_t iso_flags = 0;
  uint16_t flags = 0x000F;
  if (acpi_get_irq_override((uint8_t)irq, &gsi, &iso_flags)) {
    if (iso_flags & (ACPI_MADT_POLARITY_MASK | ACPI_MADT_TRIGGERING_MASK))
      flags = 0;
    else if (gsi != irq) {
      /* irq_install_handler() only applies the GSI remap with flags 0. */
      kprintf("[ACPI] IRQ %u -> GSI %u override is conforming; routing "
              "with ISA defaults\n", (unsigned)irq, (unsigned)gsi);
      flags = 0;
    }
  }

  acpi_irqs[irq].ctx = ctx;
  __atomic_store_n(&acpi_irqs[irq].handler, handler, __ATOMIC_RELEASE);
  if (!irq_install_handler((uint8_t)irq, acpi_irq_trampoline, flags)) {
    acpi_irqs[irq].handler = UACPI_NULL;
    return UACPI_STATUS_INTERNAL_ERROR;
  }
  *out_irq_handle = (uacpi_handle)(uintptr_t)(irq + 1);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(
    uacpi_interrupt_handler handler, uacpi_handle irq_handle) {
  uint32_t irq = (uint32_t)(uintptr_t)irq_handle - 1;
  if (irq >= ACPI_MAX_IRQS || acpi_irqs[irq].handler != handler)
    return UACPI_STATUS_INVALID_ARGUMENT;
  irq_uninstall_handler((uint8_t)irq, acpi_irq_trampoline);
  __atomic_store_n(&acpi_irqs[irq].handler, UACPI_NULL, __ATOMIC_RELEASE);
  return UACPI_STATUS_OK;
}

/* ── Deferred work: the kacpid thread ────────────────────────────────────── */

struct acpi_work {
  struct acpi_work *next;
  uacpi_work_handler handler;
  uacpi_handle ctx;
};

static spinlock_t acpi_work_lock = SPINLOCK_INIT;
static struct acpi_work *acpi_work_head, *acpi_work_tail;
static uacpi_handle acpi_work_sem;
static volatile uint32_t acpi_work_pending; /* queued + running */
static struct thread *acpi_worker;

/* Pops and runs one queued item; false if the queue was empty. */
static bool acpi_run_one_work(void) {
  uint64_t flags;
  spinlock_acquire_save(&acpi_work_lock, &flags);
  struct acpi_work *w = acpi_work_head;
  if (w) {
    acpi_work_head = w->next;
    if (!acpi_work_head)
      acpi_work_tail = NULL;
  }
  spinlock_release_restore(&acpi_work_lock, flags);
  if (!w)
    return false;
  /* The handler may reschedule or free the item: take what we need first. */
  uacpi_work_handler handler = w->handler;
  uacpi_handle ctx = w->ctx;
  handler(ctx);
  __atomic_sub_fetch(&acpi_work_pending, 1, __ATOMIC_ACQ_REL);
  return true;
}

static void acpi_worker_main(void) {
  for (;;) {
    uacpi_kernel_wait_for_semaphore(acpi_work_sem, 0xFFFF);
    (void)acpi_run_one_work();
  }
}

bool acpi_host_start_worker(void) {
  if (acpi_worker)
    return true;
  acpi_work_sem = uacpi_kernel_create_semaphore(0);
  if (!acpi_work_sem)
    return false;
  /* GPE methods should run on CPU0 (firmware SMI quirks). */
  acpi_worker = sched_create_kernel_thread(acpi_worker_main, cpu_get_bsp(),
                                           false);
  if (!acpi_worker)
    return false;
  strcpy(acpi_worker->comm, "kacpid");
  sched_enqueue_thread(acpi_worker, cpu_get_bsp());
  return true;
}

uacpi_handle uacpi_kernel_create_work_item(void) {
  struct acpi_work *w = kmalloc(sizeof(*w));
  if (w)
    memset(w, 0, sizeof(*w));
  return w;
}

void uacpi_kernel_free_work_item(uacpi_handle handle) { kfree(handle); }

void uacpi_kernel_schedule_work(uacpi_work_type type, uacpi_handle work_item,
                                uacpi_work_handler handler, uacpi_handle ctx) {
  (void)type;
  struct acpi_work *w = work_item;
  w->handler = handler;
  w->ctx = ctx;
  w->next = NULL;
  __atomic_add_fetch(&acpi_work_pending, 1, __ATOMIC_ACQ_REL);
  uint64_t flags;
  spinlock_acquire_save(&acpi_work_lock, &flags);
  if (acpi_work_tail)
    acpi_work_tail->next = w;
  else
    acpi_work_head = w;
  acpi_work_tail = w;
  spinlock_release_restore(&acpi_work_lock, flags);
  uacpi_kernel_signal_semaphore(acpi_work_sem);
}

/* Upper bound for quiescing GPE/notify work. Healthy firmware drains its
 * queue in milliseconds; a wedged AML method, a dead EC or an SCI storm
 * (new work arriving as fast as it drains) must not hang boot inside
 * uACPI_finalize_gpe_initialization() for ever. Returning TIMEOUT lets
 * uACPI carry on assuming quiescence - racing a still-running GPE method
 * is survivable, a hung boot is not. */
#define ACPI_WORK_WAIT_MS 10000ULL

uacpi_status uacpi_kernel_wait_for_work_completion(void) {
  bool dead = acpi_timebase_dead();
  uint64_t deadline_ms = lapic_timer_get_ms() + ACPI_WORK_WAIT_MS;
  uint64_t guard = 0;

  while (__atomic_load_n(&acpi_irq_inflight, __ATOMIC_ACQUIRE)) {
    if ((!dead && lapic_timer_get_ms() >= deadline_ms) ||
        (dead && ++guard > 50000000ULL)) {
      kprintf("[ACPI] timed out waiting for interrupts to quiesce "
              "(pending work %u)\n",
              (unsigned)__atomic_load_n(&acpi_work_pending, __ATOMIC_ACQUIRE));
      return UACPI_STATUS_TIMEOUT;
    }
    hal_cpu_relax();
  }
  guard = 0;
  while (__atomic_load_n(&acpi_work_pending, __ATOMIC_ACQUIRE)) {
    if ((!dead && lapic_timer_get_ms() >= deadline_ms) ||
        (dead && ++guard > 10000ULL)) {
      kprintf("[ACPI] timed out waiting for deferred work to quiesce "
              "(%u items pending)\n",
              (unsigned)__atomic_load_n(&acpi_work_pending, __ATOMIC_ACQUIRE));
      return UACPI_STATUS_TIMEOUT;
    }
    /* kacpid lives on the BSP; boot code running there cannot let it in,
     * so drain the queue here. A semaphore unit left behind only makes
     * kacpid find an empty queue later. */
    if (!acpi_can_block()) {
      if (!acpi_run_one_work()) {
        hal_cpu_relax();
        if (dead)
          for (int i = 0; i < 100; i++)
            io_wait();
      }
      continue;
    }
    uacpi_kernel_sleep(1);
  }
  return UACPI_STATUS_OK;
}
