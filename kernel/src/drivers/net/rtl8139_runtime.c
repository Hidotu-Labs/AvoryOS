#include "drivers/net/rtl8139.h"
#include "apic/lapic_timer.h"
#include "console/klog.h"
#include <ascension/cpu/irq.h>
#include "drivers/pci/pci.h"
#include <ascension/io/io.h>
#include "lib/string.h"
#include "lock/spinlock.h"
#include <ascension/mm/pmm.h>
#include "net/core.h"
#include <ascension/sched/sched.h>
#include <ascension/socket/af_netlink.h>
#include "smp/smp.h"

#include <stddef.h>
#include <stdint.h>

#define RTL_TSD0 0x10
#define RTL_TSAD0 0x20
#define RTL_RBSTART 0x30
#define RTL_CR 0x37
#define RTL_CAPR 0x38
#define RTL_CBR 0x3A
#define RTL_IMR 0x3C
#define RTL_ISR 0x3E
#define RTL_TCR 0x40
#define RTL_RCR 0x44
#define RTL_CONFIG1 0x52

#define CR_BUFFER_EMPTY 0x01
#define CR_TX_ENABLE 0x04
#define CR_RX_ENABLE 0x08
#define CR_RESET 0x10

#define INT_RX_OK 0x0001
#define INT_RX_ERROR 0x0002
#define INT_TX_OK 0x0004
#define INT_TX_ERROR 0x0008
#define INT_RX_OVERFLOW 0x0010
#define INT_LINK_CHANGE 0x0020
#define INT_TIMEOUT 0x4000
#define INT_KNOWN (INT_RX_OK | INT_RX_ERROR | INT_TX_OK | INT_TX_ERROR | \
                   INT_RX_OVERFLOW | INT_LINK_CHANGE | INT_TIMEOUT)
#define INT_RX_MASK (INT_RX_OK | INT_RX_ERROR | INT_RX_OVERFLOW)
#define RTL_INT_MASK (INT_RX_OK | INT_RX_ERROR | INT_TX_OK | INT_TX_ERROR | \
                      INT_RX_OVERFLOW | INT_LINK_CHANGE)

#define TSD_OWN (1u << 13)
#define TSD_UNDERRUN (1u << 14)
#define TSD_OK (1u << 15)
#define TSD_ABORT (1u << 30)

#define RCR_ACCEPT_PHYSICAL (1u << 1)
#define RCR_ACCEPT_MULTICAST (1u << 2)
#define RCR_ACCEPT_BROADCAST (1u << 3)
#define RCR_WRAP (1u << 7)
#define RCR_MAX_DMA (7u << 8)
#define RCR_RBLEN_64K (3u << 11)
#define RCR_NO_THRESHOLD (7u << 13)
#define TCR_MAX_DMA (7u << 8)
#define TCR_IFG96 (3u << 24)

#define RX_RING_SIZE 65536u
#define RX_PAGES 18u
#define TX_PAGES 2u
#define TX_COUNT 4u
#define TX_BUFFER_SIZE 2048u
#define ETH_HEADER_SIZE 14u
#define ETH_MIN_NO_FCS 60u

static spinlock_t tx_lock = SPINLOCK_INIT;
static spinlock_t rx_lock = SPINLOCK_INIT;
static spinlock_t service_lock = SPINLOCK_INIT;
static bool tx_busy[TX_COUNT];
static uint8_t tx_next;
static uint32_t rx_offset;
static bool phase2_ready;
static bool phase3_ready;
static bool service_started;
static volatile bool pm_quiescing;
static bool pm_suspended;
static bool pm_was_running;
static bool pm_saved_bus_master;
static volatile uint32_t pm_activity;
#define SERVICE_INTERVAL_MS 20u
#define RX_POLL_BUDGET 64u

static bool rtl8139_service(bool poll_rx);
static bool rtl8139_service_inner(bool poll_rx);
static int rtl8139_transmit_inner(struct net_device *dev, const void *frame,
                                  size_t length);

/* Set from IRQ/service context; netlink is published from the worker only. */
static bool link_notify_pending;

static void rtl8139_service_worker(void) {
  struct thread *self = sched_get_current();
  for (;;) {
    bool more_rx = rtl8139_service(true);
    if (__atomic_exchange_n(&link_notify_pending, false, __ATOMIC_ACQ_REL)) {
      struct net_device *dev = rtl8139_netdev();
      if (dev) {
        kprintf("[RTL8139] %s link %s\n", dev->name,
                dev->ops && dev->ops->link_up && dev->ops->link_up(dev)
                    ? "up" : "down");
        if (net_device_is_default(dev))
          netlink_notify_link(dev);
      }
    }
    if (more_rx) {
      sched_yield();
      continue;
    }
    self->wakeup_ticks = lapic_timer_get_ticks() + SERVICE_INTERVAL_MS;
    self->state = THREAD_SLEEPING;
    sched_yield();
    self->wakeup_ticks = 0;
  }
}

static bool ensure_service_worker(void) {
  if (service_started)
    return true;
  struct thread *worker =
      sched_create_kernel_thread(rtl8139_service_worker, cpu_get_current(), false);
  if (!worker)
    return false;
  strcpy(worker->comm, "rtl8139-service");
  sched_set_priority(worker, 0, -10);
  service_started = true;
  sched_enqueue_thread(worker, cpu_get_current());
  return true;
}

static uint8_t *tx_virt(void) {
  return (uint8_t *)((uint64_t)rtl8139_tx_phys() + pmm_get_hhdm_offset());
}

static uint8_t *rx_virt(void) {
  return (uint8_t *)((uint64_t)rtl8139_rx_phys() + pmm_get_hhdm_offset());
}

static void reclaim_tx_locked(void) {
  struct net_device *dev = rtl8139_netdev();
  uint16_t io = rtl8139_io_base();
  if (!dev)
    return;
  for (uint32_t i = 0; i < TX_COUNT; i++) {
    if (!tx_busy[i])
      continue;
    uint32_t status = inl(io + RTL_TSD0 + i * 4);
    if (!(status & (TSD_OWN | TSD_OK | TSD_ABORT | TSD_UNDERRUN)))
      continue;
    tx_busy[i] = false;
    if (status & TSD_OK)
      dev->stats.tx_packets++;
    else
      dev->stats.tx_errors++;
  }
}

static int rtl8139_transmit_inner(struct net_device *dev, const void *frame,
                                  size_t length) {
  if (!phase2_ready || dev != rtl8139_netdev() || !frame ||
      length < ETH_HEADER_SIZE || length > NET_FRAME_MAX - 4) {
    if (dev)
      dev->stats.tx_errors++;
    return -1;
  }

  spinlock_acquire(&tx_lock);
  uint8_t slot = tx_next;
  bool found = false;
  for (int attempt = 0; attempt < 32 && !found; attempt++) {
    reclaim_tx_locked();
    for (uint32_t i = 0; i < TX_COUNT; i++) {
      slot = (uint8_t)((tx_next + i) % TX_COUNT);
      if (!tx_busy[slot]) {
        found = true;
        break;
      }
    }
    if (found)
      break;
    /* All four descriptors are in flight.  Drop the lock and let the
     * scheduler (and the TX-complete IRQ) make progress instead of spinning
     * with interrupts disabled. */
    spinlock_release(&tx_lock);
    sched_yield();
    spinlock_acquire(&tx_lock);
  }
  if (!found) {
    dev->stats.tx_dropped++;
    dev->stats.queue_full++;
    spinlock_release(&tx_lock);
    return -1;
  }

  size_t wire_length = length < ETH_MIN_NO_FCS ? ETH_MIN_NO_FCS : length;
  uint8_t *buffer = tx_virt() + slot * TX_BUFFER_SIZE;
  memcpy(buffer, frame, length);
  if (wire_length > length)
    memset(buffer + length, 0, wire_length - length);

  tx_busy[slot] = true;
  tx_next = (uint8_t)((slot + 1) % TX_COUNT);
  dev->stats.tx_bytes += wire_length;
  outl(rtl8139_io_base() + RTL_TSD0 + slot * 4, (uint32_t)wire_length);
  reclaim_tx_locked();
  spinlock_release(&tx_lock);
  return 0;
}

int rtl8139_transmit(struct net_device *dev, const void *frame, size_t length) {
  if (__atomic_load_n(&pm_quiescing, __ATOMIC_ACQUIRE))
    return -1;
  __atomic_add_fetch(&pm_activity, 1, __ATOMIC_ACQ_REL);
  if (__atomic_load_n(&pm_quiescing, __ATOMIC_ACQUIRE)) {
    __atomic_sub_fetch(&pm_activity, 1, __ATOMIC_ACQ_REL);
    return -1;
  }
  int result = rtl8139_transmit_inner(dev, frame, length);
  __atomic_sub_fetch(&pm_activity, 1, __ATOMIC_ACQ_REL);
  return result;
}

bool rtl8139_phase2_init(void) {
  if (!rtl8139_present())
    return false;
  spinlock_init(&tx_lock);
  spinlock_init(&rx_lock);
  spinlock_init(&service_lock);
  memset(tx_busy, 0, sizeof(tx_busy));
  tx_next = 0;
  uint16_t io = rtl8139_io_base();
  outl(io + RTL_TCR, TCR_IFG96 | TCR_MAX_DMA);
  outb(io + RTL_CR, CR_TX_ENABLE);
  phase2_ready = true;
  kprintf("%s", ("[RTL8139] transmit path enabled\n"));
  return true;
}

static bool rx_record_valid(uint16_t status, uint16_t dma_length,
                            uint16_t *frame_length) {
  if (!(status & 1) || dma_length < 8 || dma_length > NET_FRAME_MAX + 4)
    return false;
  *frame_length = (uint16_t)(dma_length - 4);
  return *frame_length >= ETH_HEADER_SIZE && *frame_length <= NET_FRAME_MAX;
}

static inline uint16_t rtl8139_capr(uint32_t offset) {
  return (uint16_t)(offset - 16u);
}

static inline bool rx_ring_nonempty(uint16_t io) {
  return (rx_offset % RX_RING_SIZE) !=
         (inw(io + RTL_CBR) % RX_RING_SIZE);
}

static void recover_rx_overflow(void) {
  uint16_t io = rtl8139_io_base();
  rx_offset = inw(io + RTL_CBR) % RX_RING_SIZE;
  outw(io + RTL_CAPR, rtl8139_capr(rx_offset));
}

/* Process a bounded number of records. CAPR advances once per batch, after
 * the ring bytes have been copied into owned RX buffers. */
static bool drain_rx(void) {
  struct net_device *dev = rtl8139_netdev();
  if (!dev)
    return false;
  spinlock_acquire(&rx_lock);
  uint16_t io = rtl8139_io_base();
  uint8_t *ring = rx_virt();
  struct net_rx_frame frames[RX_POLL_BUDGET];
  size_t frame_count = 0;
  uint32_t consumed = 0;
  while (consumed < RX_POLL_BUDGET && rx_ring_nonempty(io)) {
    uint32_t offset = rx_offset % RX_RING_SIZE;
    uint16_t status = *(volatile uint16_t *)(ring + offset);
    uint16_t dma_length = *(volatile uint16_t *)(ring + offset + 2);
    uint16_t frame_length = 0;
    if (!rx_record_valid(status, dma_length, &frame_length)) {
      if (frame_count)
        (void)net_rx_submit_batch_irq(dev, frames, frame_count);
      dev->stats.rx_errors++;
      recover_rx_overflow();
      spinlock_release(&rx_lock);
      return false;
    }
    frames[frame_count++] = (struct net_rx_frame){
        .data = ring + offset + 4,
        .length = frame_length,
    };
    rx_offset = (offset + 4u + dma_length + 3u) & ~3u;
    rx_offset %= RX_RING_SIZE;
    consumed++;
  }
  if (frame_count)
    (void)net_rx_submit_batch_irq(dev, frames, frame_count);
  if (consumed)
    outw(io + RTL_CAPR, rtl8139_capr(rx_offset));
  bool more = rx_ring_nonempty(io);
  spinlock_release(&rx_lock);
  return more;
}

/* IRQ service handles RX in bounded batches; periodic service catches a lost
 * completion and drains remaining records without monopolizing the CPU. */
static bool rtl8139_service_inner(bool poll_rx) {
  struct net_device *dev = rtl8139_netdev();
  if (!phase3_ready || !dev)
    return false;
  spinlock_acquire(&service_lock);
  uint16_t io = rtl8139_io_base();
  int loop_limit = 32;
  bool more_rx = false;
  bool rx_seen = false;
  bool overflow_seen = false;
  while (loop_limit-- > 0) {
    uint16_t status = inw(io + RTL_ISR);
    if (!status || status == 0xffff || !(status & INT_KNOWN))
      break;
    dev->stats.interrupts++;
    outw(io + RTL_ISR, status & INT_KNOWN);
    if (status & INT_RX_MASK) {
      rx_seen = true;
    }
    if (status & INT_RX_OVERFLOW) {
      dev->stats.rx_overflows++;
      overflow_seen = true;
    }
    if (status & INT_RX_ERROR) {
      dev->stats.rx_errors++;
      spinlock_acquire(&rx_lock);
      recover_rx_overflow();
      spinlock_release(&rx_lock);
    }
    if (status & INT_LINK_CHANGE) {
      dev->stats.link_changes++;
      __atomic_store_n(&link_notify_pending, true, __ATOMIC_RELEASE);
    }
    if (status & INT_TIMEOUT)
      dev->stats.rx_errors++;
  }

  /* Ring state is authoritative even if the RX cause was lost. */
  bool ring_nonempty = rx_ring_nonempty(io);
  if (rx_seen || ring_nonempty) {
    unsigned rounds = (poll_rx && !overflow_seen) ? 1 : (4096u / RX_POLL_BUDGET);
    do {
      more_rx = drain_rx();
    } while (more_rx && --rounds);
    if (overflow_seen && more_rx) {
      spinlock_acquire(&rx_lock);
      recover_rx_overflow();
      spinlock_release(&rx_lock);
      more_rx = false;
    }
  }
  spinlock_acquire(&tx_lock);
  reclaim_tx_locked();
  spinlock_release(&tx_lock);
  spinlock_release(&service_lock);
  return more_rx;
}

static bool rtl8139_service(bool poll_rx) {
  if (__atomic_load_n(&pm_quiescing, __ATOMIC_ACQUIRE))
    return false;
  __atomic_add_fetch(&pm_activity, 1, __ATOMIC_ACQ_REL);
  if (__atomic_load_n(&pm_quiescing, __ATOMIC_ACQUIRE)) {
    __atomic_sub_fetch(&pm_activity, 1, __ATOMIC_ACQ_REL);
    return false;
  }
  bool more_rx = rtl8139_service_inner(poll_rx);
  __atomic_sub_fetch(&pm_activity, 1, __ATOMIC_ACQ_REL);
  return more_rx;
}

static void rtl8139_irq(struct registers *regs) {
  (void)regs;
  (void)rtl8139_service(false);
}

bool rtl8139_phase3_init(void) {
  if (!phase2_ready || !rtl8139_present())
    return false;
  uint16_t io = rtl8139_io_base();
  outw(io + RTL_IMR, 0);
  if (!irq_install_handler(rtl8139_irq_line(), rtl8139_irq, 0x000f)) {
    kprintf("%s", ("[RTL8139] IRQ registration failed\n"));
    return false;
  }
  if (!ensure_service_worker()) {
    kprintf("%s", ("[RTL8139] service worker creation failed\n"));
    return false;
  }
  rx_offset = 0;
  outl(io + RTL_RCR, RCR_ACCEPT_PHYSICAL | RCR_ACCEPT_MULTICAST |
                         RCR_ACCEPT_BROADCAST | RCR_WRAP |
                         RCR_RBLEN_64K |
                         RCR_MAX_DMA | RCR_NO_THRESHOLD);
  outw(io + RTL_CAPR, rtl8139_capr(rx_offset));
  outw(io + RTL_ISR, 0xffff);
  /* The IRQ handler may run as soon as RX/TX and their causes are enabled. */
  phase3_ready = true;
  outb(io + RTL_CR, CR_RX_ENABLE | CR_TX_ENABLE);
  outw(io + RTL_IMR, RTL_INT_MASK);
  struct pci_device *pci = rtl8139_pci();
  uint16_t command =
      pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
  pci_config_write16(pci->bus, pci->slot, pci->func, 0x04,
                     command & ~(1u << 10));
  kprintf("%s", ("[RTL8139] receive and interrupt paths enabled\n"));
  return true;
}

int rtl8139_pm_suspend(void) {
  struct pci_device *pci = rtl8139_pci();
  if (!pci || pm_suspended)
    return pci ? 0 : -95;

  uint16_t command =
      pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
  pm_saved_bus_master = (command & (1u << 2)) != 0;
  pm_was_running = phase2_ready && phase3_ready;
  __atomic_store_n(&pm_quiescing, true, __ATOMIC_RELEASE);
  outw(rtl8139_io_base() + RTL_IMR, 0);

  uint64_t deadline = lapic_timer_get_ms() + 500;
  while (__atomic_load_n(&pm_activity, __ATOMIC_ACQUIRE) &&
         lapic_timer_get_ms() < deadline)
    hal_cpu_relax();
  if (__atomic_load_n(&pm_activity, __ATOMIC_ACQUIRE)) {
    __atomic_store_n(&pm_quiescing, false, __ATOMIC_RELEASE);
    if (phase3_ready)
      outw(rtl8139_io_base() + RTL_IMR, RTL_INT_MASK);
    return -16;
  }

  outb(rtl8139_io_base() + RTL_CR, 0);
  pci_set_bus_mastering(pci, false);
  phase2_ready = false;
  phase3_ready = false;
  pm_suspended = true;
  return 0;
}

int rtl8139_pm_resume(void) {
  struct pci_device *pci = rtl8139_pci();
  if (!pci || !pm_suspended)
    return pci ? 0 : -95;
  if (!pci_restore_bars(pci))
    return -5;

  uint16_t command =
      pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
  command |= 1u; /* I/O space */
  if (pm_was_running)
    command |= 1u << 2;
  else if (pm_saved_bus_master)
    command |= 1u << 2;
  else
    command &= ~(1u << 2);
  pci_config_write16(pci->bus, pci->slot, pci->func, 0x04, command);

  if (pm_was_running) {
    uint16_t io = rtl8139_io_base();
    outw(io + RTL_IMR, 0);
    outw(io + RTL_ISR, 0xffff);
    outb(io + RTL_CONFIG1, 0);
    outb(io + RTL_CR, CR_RESET);
    uint32_t timeout = 1000000;
    while ((inb(io + RTL_CR) & CR_RESET) && --timeout)
      hal_cpu_relax();
    if (!timeout) {
      pci_set_bus_mastering(pci, false);
      return -5;
    }

    memset((void *)((uint64_t)rtl8139_rx_phys() + pmm_get_hhdm_offset()), 0,
           RX_PAGES * PAGE_SIZE);
    memset((void *)((uint64_t)rtl8139_tx_phys() + pmm_get_hhdm_offset()), 0,
           TX_PAGES * PAGE_SIZE);
    outl(io + RTL_RBSTART, (uint32_t)(uint64_t)rtl8139_rx_phys());
    for (uint32_t i = 0; i < TX_COUNT; i++)
      outl(io + RTL_TSAD0 + i * 4,
           (uint32_t)(uint64_t)rtl8139_tx_phys() + i * TX_BUFFER_SIZE);
    outl(io + RTL_TCR, TCR_IFG96 | TCR_MAX_DMA);
    outl(io + RTL_RCR, RCR_ACCEPT_PHYSICAL | RCR_ACCEPT_MULTICAST |
                           RCR_ACCEPT_BROADCAST | RCR_WRAP | RCR_RBLEN_64K |
                           RCR_MAX_DMA | RCR_NO_THRESHOLD);
    memset(tx_busy, 0, sizeof(tx_busy));
    tx_next = 0;
    rx_offset = 0;
    outw(io + RTL_CAPR, rtl8139_capr(rx_offset));
    outw(io + RTL_ISR, 0xffff);
    phase2_ready = true;
    phase3_ready = true;
    outb(io + RTL_CR, CR_RX_ENABLE | CR_TX_ENABLE);
    outw(io + RTL_IMR, RTL_INT_MASK);
    command = pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
    pci_config_write16(pci->bus, pci->slot, pci->func, 0x04,
                       command & ~(1u << 10));
  }

  pm_suspended = false;
  __atomic_store_n(&pm_quiescing, false, __ATOMIC_RELEASE);
  return 0;
}
