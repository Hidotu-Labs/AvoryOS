#include "usb_internal.h"

static uint8_t usb_bus_number(const struct usb_hcd *hcd) {
  spinlock_acquire(&topo_lock);
  uint8_t bus = usb_bus_number_locked(hcd, false);
  spinlock_release(&topo_lock);
  return bus;
}

/* First connected device below `parent` in table[0..capacity), or NULL. */
static struct usb_device *usb_topo_next_child(struct usb_device **table,
                                              int capacity,
                                              struct usb_device *parent) {
  spinlock_acquire(&topo_lock);
  struct usb_device *found = NULL;
  for (int i = 0; i < capacity && !found; i++) {
    struct usb_device *d = table[i];
    if (d && d->parent == parent && d->connected)
      found = d;
  }
  spinlock_release(&topo_lock);
  return found;
}

/* Remove dev and every device below it.  Children are removed first, so each
 * device's hook runs after all of its descendants' hooks: deepest first, and
 * the subtree root last.  topo_lock is never held across `hook`. */
static void usb_topo_remove_tree(struct usb_device **table, int capacity,
                                 struct usb_device *dev,
                                 void (*hook)(struct usb_device *dev)) {
  struct usb_device *child;
  while ((child = usb_topo_next_child(table, capacity, dev)) != NULL)
    usb_topo_remove_tree(table, capacity, child, hook);

  spinlock_acquire(&topo_lock);
  bool was_connected = dev->connected;
  dev->connected = false;
  spinlock_release(&topo_lock);
  if (was_connected)
    hook(dev);
}

/* Driver and HCD teardown for one device whose connected flag is already
 * cleared. */
static void usb_topo_device_gone(struct usb_device *dev) {
  struct usb_hcd *hcd = dev->hcd;
  hcd->stats.devices_removed++;
  /* Before the HCD teardown: the hub driver must stop polling and cancel its
   * interrupt pipe first.  Children were already removed (deepest first). */
  if (dev->is_hub)
    rust_usb_hub_removed(dev);
  rust_usb_storage_removed(dev);
  usb_kbd_disconnect(dev);
  usb_mouse_disconnect(dev);
  if (hcd->device_removed)
    hcd->device_removed(hcd, dev);
  /* The HCD has revoked endpoint DMA by this point. ALSA node removal runs
   * later in the audio worker, outside this IRQ/watchdog context. */
  usb_audio_device_removed(dev);
  usb_video_device_removed(dev);
  if (dev->depth == 0) {
    kprintf("%s", ("[USB] Device removed from port "));
    kprintf("%llu", (unsigned long long)(dev->port + 1));
    kprintf("%s", ("\n"));
  } else {
    char path[32];
    usb_topo_format_path(path, usb_bus_number(hcd), dev);
    kprintf("%s", ("[USB] Device removed from "));
    kprintf("%s", (path));
    kprintf("%s", ("\n"));
  }
}

static struct usb_device *usb_topo_find_connected_locked(
    struct usb_hcd *hcd, struct usb_device *parent, uint8_t port) {
  for (int i = 0; i < MAX_USB_DEVICES; i++) {
    struct usb_device *d = usb_devices[i];
    if (!d || !d->connected || d->hcd != hcd || d->parent != parent)
      continue;
    if (parent ? d->parent_port == port : d->port == port)
      return d;
  }
  return NULL;
}

void usb_hub_child_removed(struct usb_device *hub, uint8_t port) {
  if (!hub)
    return;
  spinlock_acquire(&topo_lock);
  struct usb_device *dev =
      usb_topo_find_connected_locked(hub->hcd, hub, port);
  spinlock_release(&topo_lock);
  if (dev)
    usb_topo_remove_tree(usb_devices, MAX_USB_DEVICES, dev, usb_topo_device_gone);
}

void usb_device_removed(struct usb_hcd *hcd, uint8_t port) {
  spinlock_acquire(&topo_lock);
  struct usb_device *dev = usb_topo_find_connected_locked(hcd, NULL, port);
  spinlock_release(&topo_lock);
  if (dev)
    usb_topo_remove_tree(usb_devices, MAX_USB_DEVICES, dev, usb_topo_device_gone);
}

/* ---- Topology self-test ----
 * Builds trees on a private table with a mock HCD.  Nothing here touches
 * devices[] or any controller.  Runs only with usb_topology_selftest=1. */
#define ST_CAP 16

static struct usb_device *st_table[ST_CAP];
static struct usb_device st_nodes[ST_CAP];
static int st_used;
static struct usb_device *st_removed[ST_CAP];
static int st_removed_count;
static int st_hcd_removed_calls;
static const char *st_fail;

static void st_mock_device_removed(struct usb_hcd *hcd, struct usb_device *dev) {
  (void)hcd;
  (void)dev;
  st_hcd_removed_calls++;
}

static struct usb_hcd st_hcd = {.name = "selftest",
                                .device_removed = st_mock_device_removed};

#define ST_CHECK(cond, why)                                                    \
  do {                                                                         \
    if (!(cond) && !st_fail)                                                   \
      st_fail = (why);                                                         \
  } while (0)

static void st_reset(void) {
  for (int i = 0; i < ST_CAP; i++) {
    st_table[i] = NULL;
    memset(&st_nodes[i], 0, sizeof(st_nodes[i]));
  }
  st_used = 0;
  st_removed_count = 0;
  st_hcd_removed_calls = 0;
}

/* Add a device below `parent` (or on root port root_port0 when parent is
 * NULL).  Returns NULL when the topology is rejected, as the real attach does. */
static struct usb_device *st_add(struct usb_device *parent, uint8_t parent_port,
                                 uint8_t root_port0, enum usb_speed speed,
                                 bool hub, uint8_t num_ports) {
  if (st_used >= ST_CAP)
    return NULL;
  struct usb_device *dev = &st_nodes[st_used];
  memset(dev, 0, sizeof(*dev));
  if (usb_topo_fill(dev, &st_hcd, parent, parent_port, root_port0, speed) < 0)
    return NULL;
  dev->connected = true;
  dev->is_hub = hub;
  dev->num_ports = num_ports;
  st_table[st_used++] = dev;
  return dev;
}

/* Removal hook for the test: the same ordering as the real teardown, but it
 * records the device and calls only the mock HCD callback. */
static void st_remove_hook(struct usb_device *dev) {
  if (st_removed_count < ST_CAP)
    st_removed[st_removed_count++] = dev;
  if (dev->hcd && dev->hcd->device_removed)
    dev->hcd->device_removed(dev->hcd, dev);
}

static void st_check_routes(void) {
  st_reset();
  /* Path 1-3.2.4: root port 3 (0-based 2), hub port 2, then hub port 4. */
  struct usb_device *hub_a = st_add(NULL, 0, 2, USB_SPEED_HIGH, true, 8);
  struct usb_device *hub_b = st_add(hub_a, 2, 0, USB_SPEED_HIGH, true, 8);
  struct usb_device *leaf = st_add(hub_b, 4, 0, USB_SPEED_HIGH, false, 0);
  ST_CHECK(hub_a && hub_b && leaf, "route: tree construction failed");
  if (!leaf)
    return;
  ST_CHECK(hub_a->route == 0 && hub_a->depth == 0, "route: root device not depth 0 route 0");
  ST_CHECK(hub_b->route == 0x2 && hub_b->depth == 1, "route: tier-1 nibble not 2");
  ST_CHECK(leaf->route == 0x42 && leaf->depth == 2, "route: 1-3.2.4 not route 0x42");
  ST_CHECK(leaf->root_port == 3 && leaf->port == 2, "route: root port not inherited");
  ST_CHECK(leaf->parent == hub_b && leaf->parent_port == 4, "route: parent link wrong");

  char path[32];
  usb_topo_format_path(path, 1, leaf);
  ST_CHECK(strcmp(path, "1-3.2.4") == 0, "route: path string is not 1-3.2.4");

  /* Five tiers are the limit.  Chain root hub -> 5 more hubs (depths 1..5),
   * all on port 1, so route nibbles are 1,1,1,1,1. */
  st_reset();
  struct usb_device *top = st_add(NULL, 0, 0, USB_SPEED_HIGH, true, 4);
  struct usb_device *tier = top;
  for (int depth = 1; depth <= USB_MAX_DEPTH && tier; depth++)
    tier = st_add(tier, 1, 0, USB_SPEED_HIGH, true, 4);
  ST_CHECK(tier && tier->depth == USB_MAX_DEPTH, "tier: depth-5 device rejected");
  ST_CHECK(tier && tier->route == 0x11111, "tier: five-tier route not 0x11111");
  if (tier) {
    int before = st_used;
    ST_CHECK(st_add(tier, 1, 0, USB_SPEED_HIGH, false, 0) == NULL,
             "tier: depth-6 device was accepted");
    ST_CHECK(st_used == before, "tier: rejected device left a table entry");
  }
  /* Port range is checked on a shallow hub, so depth does not mask it. */
  if (top) {
    ST_CHECK(st_add(top, 0, 0, USB_SPEED_HIGH, false, 0) == NULL,
             "port: port 0 was accepted");
    ST_CHECK(st_add(top, 5, 0, USB_SPEED_HIGH, false, 0) == NULL,
             "port: port beyond num_ports was accepted");
  }
}

static void st_check_tt(void) {
  st_reset();
  struct usb_device *hs_hub = st_add(NULL, 0, 0, USB_SPEED_HIGH, true, 4);
  struct usb_device *fs_dev = st_add(hs_hub, 3, 0, USB_SPEED_FULL, false, 0);
  struct usb_device *fs_hub = st_add(hs_hub, 2, 0, USB_SPEED_FULL, true, 4);
  struct usb_device *ls_dev = st_add(fs_hub, 1, 0, USB_SPEED_LOW, false, 0);
  struct usb_device *hs_dev = st_add(hs_hub, 1, 0, USB_SPEED_HIGH, false, 0);
  struct usb_device *root_fs = st_add(NULL, 0, 1, USB_SPEED_FULL, false, 0);
  ST_CHECK(hs_hub && fs_dev && fs_hub && ls_dev && hs_dev && root_fs,
           "tt: tree construction failed");
  if (!(hs_hub && fs_dev && fs_hub && ls_dev && hs_dev && root_fs))
    return;
  ST_CHECK(fs_dev->tt_hub == hs_hub && fs_dev->tt_port == 3,
           "tt: FS device under HS hub has wrong TT");
  ST_CHECK(ls_dev->tt_hub == hs_hub && ls_dev->tt_port == 2,
           "tt: LS device behind FS hub must use the HS hub's TT on port 2");
  ST_CHECK(hs_dev->tt_hub == NULL, "tt: HS device got a TT");
  ST_CHECK(root_fs->tt_hub == NULL, "tt: root-port FS device got a TT");
  ST_CHECK(hs_hub->tt_hub == NULL, "tt: HS hub got a TT");
}

static void st_check_removal(void) {
  st_reset();
  /* A (root, hub) -> B (hub, port 2) -> C (port 4 of B); A -> D (port 1);
   * E is an unrelated root device that must survive. */
  struct usb_device *a = st_add(NULL, 0, 0, USB_SPEED_HIGH, true, 4);
  struct usb_device *b = st_add(a, 2, 0, USB_SPEED_HIGH, true, 4);
  struct usb_device *c = st_add(b, 4, 0, USB_SPEED_HIGH, false, 0);
  struct usb_device *d = st_add(a, 1, 0, USB_SPEED_FULL, false, 0);
  struct usb_device *e = st_add(NULL, 0, 1, USB_SPEED_HIGH, false, 0);
  ST_CHECK(a && b && c && d && e, "removal: tree construction failed");
  if (!(a && b && c && d && e))
    return;
  usb_topo_remove_tree(st_table, ST_CAP, a, st_remove_hook);
  ST_CHECK(st_removed_count == 4, "removal: wrong number of devices removed");
  ST_CHECK(st_hcd_removed_calls == 4, "removal: mock device_removed not called per device");
  if (st_removed_count == 4) {
    ST_CHECK(st_removed[0] == c && st_removed[1] == b &&
                 st_removed[2] == d && st_removed[3] == a,
             "removal: order is not deepest first");
  }
  ST_CHECK(!a->connected && !b->connected && !c->connected && !d->connected,
           "removal: subtree device still connected");
  ST_CHECK(e->connected, "removal: unrelated device was removed");
}

void usb_topology_selftest(void) {
  st_fail = NULL;
  st_check_routes();
  st_check_tt();
  st_check_removal();
  st_reset();
  if (st_fail)
    kprintf("USB topology selftest: FAIL %s\n", st_fail);
  else
    kprintf("USB topology selftest: PASS\n");
}

/* HID polling runs from interrupts on any CPU, while teardown runs in a
 * thread. Teardown clears pipe pointers the poll dereferences, so it must hold
 * the poll gate. The holder may be a preempted thread in a control transfer:
 * yield instead of spinning, and bound the wait so a frozen holder cannot hang
 * S3 recovery. */
bool usb_hid_gate_acquire(volatile uint8_t *gate) {
  uint64_t deadline = lapic_timer_get_ms() + 3000;
  while (__atomic_test_and_set(gate, __ATOMIC_ACQUIRE)) {
    if (!hal_irq_enabled() || lapic_timer_get_ms() >= deadline)
      return false;
    sched_yield();
  }
  return true;
}

void usb_retry_failed_enumerations(void) {
  for (int i = 0; i < usb_device_count; i++) {
    struct usb_device *dev = usb_devices[i];
    if (!dev || !dev->connected || !dev->enumerate_failed || dev->parent)
      continue; /* hub children: see usb_device_attach() */
    if (dev->enumerate_attempts >= 4) {
      /* Give up loudly once so /proc/usb's boot excerpt explains why a port
       * shows a device that never got claimed. */
      if (dev->enumerate_attempts == 4) {
        dev->enumerate_attempts = 5;
        kprintf("[USB] giving up on port=%u after %u enumeration attempts\n",
              dev->port + 1, dev->enumerate_attempts - 1);
      }
      continue;
    }
    kprintf("[USB] retrying enumeration port=%u hcd=%s attempt=%u\n",
          dev->port + 1, dev->hcd && dev->hcd->name ? dev->hcd->name : "?",
          dev->enumerate_attempts + 1);
    usb_enumerate_device(dev);
  }
}

// Diagnostics (/proc/usb)

void usb_diag_printf(struct usb_diag *d, const char *fmt, ...) {
  if (!d || !d->data || d->len >= d->cap)
    return;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(d->data + d->len, d->cap - d->len, fmt, ap);
  va_end(ap);
  if (n < 0)
    return;
  if ((uint32_t)n >= d->cap - d->len)
    d->len = d->cap;
  else
    d->len += (uint32_t)n;
}

static void usb_core_diag_node(struct usb_diag *d, const struct usb_device *dev,
                               uint8_t bus) {
  char path[32];
  usb_topo_format_path(path, bus, dev);
  const char *driver = "none";
  if (dev->claimed_by & USB_CLAIM_HUB)
    driver = "hub";
  else if (dev->claimed_by & (USB_CLAIM_KBD | USB_CLAIM_MOUSE))
    driver = (dev->claimed_by & (USB_CLAIM_KBD | USB_CLAIM_MOUSE)) ==
                     (USB_CLAIM_KBD | USB_CLAIM_MOUSE)
                 ? "kbd+mouse"
             : (dev->claimed_by & USB_CLAIM_KBD) ? "keyboard"
                                                 : "mouse";

  /* Children are indented two spaces per tier under their parent. */
  usb_diag_printf(d, "  ");
  for (uint8_t k = 0; k < dev->depth; k++)
    usb_diag_printf(d, "  ");
  usb_diag_printf(d,
                  "path=%s depth=%u addr=%u port=%u speed=%s connected=%u "
                  "configured=%u vid=0x%04X pid=0x%04X class=0x%02X "
                  "driver=%s\n",
                  path, dev->depth, dev->address, dev->root_port,
                  usb_speed_name(dev->speed), dev->connected ? 1 : 0,
                  dev->configured ? 1 : 0, dev->desc.vendor_id,
                  dev->desc.product_id, dev->desc.device_class, driver);
  if (dev->is_hub)
    usb_diag_printf(d, "    hub: ports=%u multi_tt=%u\n", dev->num_ports,
                    dev->multi_tt ? 1 : 0);
  if (dev->tt_hub) {
    char tt_path[32];
    usb_topo_format_path(tt_path, bus, dev->tt_hub);
    usb_diag_printf(d, "    tt: hub=%s port=%u\n", tt_path, dev->tt_port);
  }
  if (dev->enumerate_failed || dev->enumerate_attempts > 1)
    usb_diag_printf(d,
                    "    enumeration: attempts=%u failed=%u (watchdog "
                    "retries up to 4)\n",
                    dev->enumerate_attempts, dev->enumerate_failed ? 1 : 0);
  if (dev->hcd)
    usb_diag_printf(d,
                    "    hcd=%s stats: ctl=%llu/%llu fail=%llu "
                    "int_completed=%llu cancel=%llu connected=%llu "
                    "removed=%llu\n",
                    dev->hcd->name ? dev->hcd->name : "?",
                    (unsigned long long)dev->hcd->stats.control_completed,
                    (unsigned long long)dev->hcd->stats.control_submitted,
                    (unsigned long long)dev->hcd->stats.control_failed,
                    (unsigned long long)dev->hcd->stats.interrupt_completed,
                    (unsigned long long)dev->hcd->stats.cancellations,
                    (unsigned long long)dev->hcd->stats.devices_connected,
                    (unsigned long long)dev->hcd->stats.devices_removed);

  /* Depth is bounded by USB_MAX_DEPTH, so this recursion is too. */
  if (dev->depth >= USB_MAX_DEPTH)
    return;
  for (int i = 0; i < MAX_USB_DEVICES; i++) {
    const struct usb_device *child = usb_devices[i];
    if (child && child->parent == dev)
      usb_core_diag_node(d, child, bus);
  }
}

void usb_core_diag(struct usb_diag *d) {
  usb_diag_printf(d, "USB core build: %s %s\n", __DATE__, __TIME__);
  usb_diag_printf(d, "USB devices (core, tree by topology path):\n");
  if (!usb_device_count) {
    usb_diag_printf(d, "  none enumerated\n");
    return;
  }
  for (int i = 0; i < MAX_USB_DEVICES; i++) {
    const struct usb_device *dev = usb_devices[i];
    if (!dev || dev->parent)
      continue;
    usb_core_diag_node(d, dev, usb_bus_number(dev->hcd));
  }
  rust_usb_diag(d);
}

// Append the USB/XHCI lines from the frozen boot log.  This makes `cat
// /proc/usb` self-contained: the probe decisions and the structured state
// arrive in one command, with no shell pipeline (some keyboard layouts have
// no pipe key) and no serial capture.
static void usb_diag_boot_lines(struct usb_diag *d) {
  /* Heap, not static: this only runs when /proc/usb is read, and a static
   * copy of the whole boot log sat in .bss for the kernel's lifetime. */
  enum { USB_DIAG_LOGBUF = 256 * 1024 };
  char *logbuf = kmalloc(USB_DIAG_LOGBUF);
  if (!logbuf)
    return;
  uint32_t n = klog_bootlog_read(0, USB_DIAG_LOGBUF - 1, (uint8_t *)logbuf);
  if (!n) {
    kfree(logbuf);
    return;
  }
  logbuf[n] = '\0';

  /* Keep the last 256 matching lines.  The earliest mouse-probe decisions are
   * exactly what a failing real machine needs; 48 lines used to drop them.
   * The arrays are static because
   * this runs on a 16 KiB kernel stack: 256 pointers + 256 lengths + a line
   * buffer used to be ~3.5 KiB of stack per read.  The cache lock serializes
   * the build, so static storage is safe. */
  enum { USB_DIAG_LINES = 256 };
  static const char *lines[USB_DIAG_LINES];
  static uint32_t lens[USB_DIAG_LINES];
  int count = 0;
  int head = 0;

  const char *p = logbuf;
  const char *end = logbuf + n;
  while (p < end) {
    const char *nl = p;
    while (nl < end && *nl != '\n')
      nl++;
    uint32_t len = (uint32_t)(nl - p);
    if (len) {
      static char line[512];
      uint32_t copy = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
      memcpy(line, p, copy);
      line[copy] = '\0';
      bool match = strstr(line, "[USB") || strstr(line, "[XHCI") ||
                   strstr(line, "[MOUSE") || strstr(line, "USB:") ||
                   strstr(line, "EHCI") || strstr(line, "UHCI") ||
                   strstr(line, "OHCI") || strstr(line, "Hub detected");
      if (match) {
        lines[head] = p;
        lens[head] = len + (nl < end ? 1 : 0);
        head = (head + 1) % USB_DIAG_LINES;
        if (count < USB_DIAG_LINES)
          count++;
      }
    }
    p = nl < end ? nl + 1 : end;
  }

  if (!count) {
    kfree(logbuf);
    return;
  }
  usb_diag_printf(d, "USB-related boot log (oldest first, last %d lines):\n",
                  count);
  int start = (head - count + USB_DIAG_LINES) % USB_DIAG_LINES;
  for (int i = 0; i < count; i++) {
    int idx = (start + i) % USB_DIAG_LINES;
    static char line[512];
    uint32_t copy = lens[idx] < sizeof(line) - 1 ? lens[idx]
                                                 : sizeof(line) - 1;
    memcpy(line, lines[idx], copy);
    line[copy] = '\0';
    usb_diag_printf(d, "  %s", line);
    if (line[copy ? copy - 1 : 0] != '\n')
      usb_diag_printf(d, "\n");
  }
  kfree(logbuf);
}

uint32_t usb_diag_read(uint32_t offset, uint32_t size, uint8_t *buffer) {
  static char cache[65536];
  static uint32_t cache_len;
  static spinlock_t cache_lock = SPINLOCK_INIT;

  if (offset == 0 && spinlock_try_acquire(&cache_lock)) {
    struct usb_diag d = {cache, sizeof(cache), 0};
    usb_core_diag(&d);
    xhci_diag(&d);
    ehci_diag(&d);
    usb_kbd_diag(&d);
    usb_mouse_diag(&d);
    usb_audio_diag(&d);
    usb_video_diag(&d);
    usb_diag_boot_lines(&d);
    cache_len = d.len;
    spinlock_release(&cache_lock);
  }

  if (offset >= cache_len || !buffer)
    return 0;
  uint32_t n = cache_len - offset;
  if (n > size)
    n = size;
  for (uint32_t i = 0; i < n; i++)
    buffer[i] = (uint8_t)cache[offset + i];
  return n;
}

static uint32_t usb_diag_copy_out(const char *cache, uint32_t cache_len,
                                  uint32_t offset, uint32_t size,
                                  uint8_t *buffer) {
  if (offset >= cache_len || !buffer)
    return 0;
  uint32_t n = cache_len - offset;
  if (n > size)
    n = size;
  for (uint32_t i = 0; i < n; i++)
    buffer[i] = (uint8_t)cache[offset + i];
  return n;
}

uint32_t usb_mouse_diag_read(uint32_t offset, uint32_t size, uint8_t *buffer) {
  static char cache[16384];
  static uint32_t cache_len;
  static spinlock_t cache_lock = SPINLOCK_INIT;

  if (offset == 0 && spinlock_try_acquire(&cache_lock)) {
    struct usb_diag d = {cache, sizeof(cache), 0};
    usb_mouse_diag(&d);
    cache_len = d.len;
    spinlock_release(&cache_lock);
  }
  return usb_diag_copy_out(cache, cache_len, offset, size, buffer);
}

uint32_t usb_xhci_diag_read(uint32_t offset, uint32_t size, uint8_t *buffer) {
  static char cache[32768];
  static uint32_t cache_len;
  static spinlock_t cache_lock = SPINLOCK_INIT;

  if (offset == 0 && spinlock_try_acquire(&cache_lock)) {
    struct usb_diag d = {cache, sizeof(cache), 0};
    xhci_diag(&d);
    cache_len = d.len;
    spinlock_release(&cache_lock);
  }
  return usb_diag_copy_out(cache, cache_len, offset, size, buffer);
}
