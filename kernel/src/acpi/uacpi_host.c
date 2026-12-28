/* uACPI host interface for Ascension (see uacpi/include/uacpi/kernel_api.h).
 *
 * Memory:     ACPI tables sit in the HHDM; uncached MMIO pages are added at
 *             phys + hhdm on demand, like pci_map_mmio(). Unmap is a no-op.
 * Locking:    uACPI's only blocking primitive is a counting semaphore, built
 *             here on a native wait queue. A caller that cannot block (boot
 *             idle context, interrupts off, sleep-state transitions) spins.
 * Interrupts: the SCI goes through irq_install_handler().
 * Deferred work (GPE methods, Notify) runs on the "kacpid" kernel thread. */

#include "uacpi_host_internal.h"

static uint64_t acpi_host_rsdp_phys;
static bool acpi_host_vmm_ready;
volatile bool acpi_host_atomic;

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
    /* uACPI already added the region base: this is the EC address. */
    uint64_t addr = data->offset;
    uacpi_status st = UACPI_STATUS_OK;
    if (!data->byte_width || data->byte_width > 8)
      return UACPI_STATUS_INVALID_ARGUMENT;
    /* Transactions are leaf port sequences; a semaphore (not a spinlock)
     * so the waits below may sleep/stall with interrupts on. */
    if (acpi_ec_lock)
      uacpi_kernel_wait_for_semaphore(acpi_ec_lock, 0xFFFF);
    /* On a read, value arrives holding whatever the caller's variable did
     * (uninitialized, or the previous chunk of a wide field), and the loop
     * below ORs bytes into it. */
    if (op == UACPI_REGION_OP_READ)
      data->value = 0;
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
  struct acpi_ec_region reg = {.ports = acpi_ec_ports};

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
