#include "ipv4_internal.h"

#define ETH_TYPE_IPV4 0x0800
#define ETH_TYPE_ARP 0x0806
#define ETH_TYPE_IPV6 0x86dd
#define ARP_HTYPE_ETHERNET 1
#define ARP_REACHABLE_MS 60000
#define ARP_RESOLVE_WAIT_MS 50

struct arp_packet {
  uint16_t hardware_type;
  uint16_t protocol_type;
  uint8_t hardware_length;
  uint8_t protocol_length;
  uint16_t operation;
  uint8_t sender_mac[6];
  uint8_t sender_ip[4];
  uint8_t target_mac[6];
  uint8_t target_ip[4];
} __attribute__((packed));

struct ipv4_config ipv4_config;
struct arp_entry arp_cache[ARP_CACHE_SIZE];
spinlock_t arp_lock = SPINLOCK_INIT;
wait_queue_t arp_wait[ARP_WAIT_BUCKETS];
static uint16_t next_ip_id = 1;
static bool mac_equal(const uint8_t a[6], const uint8_t b[6]) {
  return memcmp(a, b, 6) == 0;
}

uint16_t ipv4_checksum(const void *data, size_t length) {
  const uint8_t *bytes = data;
  uint32_t sum = 0;
  while (length > 1) {
    sum += ((uint16_t)bytes[0] << 8) | bytes[1];
    bytes += 2;
    length -= 2;
  }
  if (length)
    sum += (uint16_t)bytes[0] << 8;
  while (sum >> 16)
    sum = (sum & 0xffff) + (sum >> 16);
  return (uint16_t)~sum;
}

static struct arp_entry *arp_find_locked(uint32_t ip) {
  for (uint32_t i = 0; i < ARP_CACHE_SIZE; i++)
    if (arp_cache[i].state != ARP_FREE && arp_cache[i].ip == ip)
      return &arp_cache[i];
  return NULL;
}

struct arp_entry *arp_get_slot_locked(uint32_t ip) {
  struct arp_entry *entry = arp_find_locked(ip);
  if (entry)
    return entry;
  uint64_t oldest = UINT64_MAX;
  uint32_t slot = 0;
  for (uint32_t i = 0; i < ARP_CACHE_SIZE; i++) {
    if (arp_cache[i].state == ARP_FREE)
      return &arp_cache[i];
    if (arp_cache[i].updated < oldest) {
      oldest = arp_cache[i].updated;
      slot = i;
    }
  }
  return &arp_cache[slot];
}

static bool arp_lookup(uint32_t ip, uint8_t mac[6]) {
  bool found = false;
  spinlock_acquire(&arp_lock);
  struct arp_entry *entry = arp_find_locked(ip);
  /* Keep learned entries usable until an explicit cache/config flush.
   * Expiring one synchronously from the RX worker would make TCP ACK output
   * enter arp_resolve() and wait for a reply that only this worker can process. */
  if (entry && entry->state == ARP_REACHABLE) {
    memcpy(mac, entry->mac, 6);
    found = true;
  }
  spinlock_release(&arp_lock);
  return found;
}

int arp_send(uint16_t operation, const uint8_t destination_mac[6],
                    uint32_t target_ip, const uint8_t target_mac[6]) {
  struct net_device *dev = net_device_default_acquire();
  if (!dev)
    return -1;
  struct arp_packet packet;
  memset(&packet, 0, sizeof(packet));
  packet.hardware_type = be16(ARP_HTYPE_ETHERNET);
  packet.protocol_type = be16(ETH_TYPE_IPV4);
  packet.hardware_length = 6;
  packet.protocol_length = 4;
  packet.operation = be16(operation);
  memcpy(packet.sender_mac, dev->mac, 6);
  put_ip(packet.sender_ip, ipv4_config.address);
  if (target_mac)
    memcpy(packet.target_mac, target_mac, 6);
  put_ip(packet.target_ip, target_ip);
  uint8_t frame[NET_FRAME_MAX - 4];
  struct eth_header *header = (struct eth_header *)frame;
  memcpy(header->destination, destination_mac, 6);
  memcpy(header->source, dev->mac, 6);
  header->type = be16(ETH_TYPE_ARP);
  memcpy(frame + sizeof(*header), &packet, sizeof(packet));
  int ret = dev->ops && dev->ops->transmit
                ? dev->ops->transmit(dev, frame, sizeof(*header) + sizeof(packet))
                : -1;
  net_device_put(dev);
  return ret;
}

static bool in_net_worker_thread(void) {
  struct thread *cur = sched_get_current();
  return cur && cur->is_net_worker;
}

static bool arp_wait_for_reply(uint32_t ip, uint8_t mac[6],
                               uint64_t deadline) {
  struct thread *self = sched_get_current();
  if (!self)
    return arp_lookup(ip, mac);

  wait_queue_t *wq = arp_wait_queue(ip);
  wait_queue_entry_t entry = {.thread = self};
  for (;;) {
    if (arp_lookup(ip, mac))
      return true;
    if (lapic_timer_get_ticks() >= deadline)
      return arp_lookup(ip, mac);

    /* Link before rechecking the cache so an ARP reply can't fall between
     * the lookup and the sleep. The deadline is the retry boundary, not a
     * polling interval. */
    hal_irq_state_t flags = hal_irq_save();
    self->wakeup_ticks = deadline;
    self->state = THREAD_BLOCKED;
    wait_queue_add(wq, &entry);
    bool found = arp_lookup(ip, mac);
    if (found) {
      self->state = THREAD_RUNNING;
      self->wakeup_ticks = 0;
    }
    hal_irq_restore(flags);

    if (!found)
      sched_yield();

    flags = hal_irq_save();
    self->state = THREAD_RUNNING;
    self->wakeup_ticks = 0;
    wait_queue_remove(wq, &entry);
    hal_irq_restore(flags);
    if (found)
      return true;
  }
}

static bool arp_resolve(uint32_t ip, uint8_t mac[6]) {
  static const uint8_t broadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  static const uint8_t zero[6] = {0};
  if (arp_lookup(ip, mac))
    return true;

  /* A worker thread cannot wait for an ARP reply because it is also the
   * thread that would process it.  From other contexts a short wait keeps
   * the first packet of a connection from being dropped. */
  struct thread *current = sched_get_current();
  bool can_wait = current && !in_net_worker_thread();
  uint8_t attempts = can_wait ? 2 : 1;

  for (uint8_t attempt = 0; attempt < attempts; attempt++) {
    spinlock_acquire(&arp_lock);
    struct arp_entry *entry = arp_get_slot_locked(ip);
    entry->ip = ip;
    entry->state = ARP_INCOMPLETE;
    entry->retries = (uint8_t)(attempt + 1);
    entry->updated = lapic_timer_get_ticks();
    spinlock_release(&arp_lock);
    if (arp_send(ARP_OP_REQUEST, broadcast, ip, zero) != 0)
      return false;

    if (can_wait && arp_wait_for_reply(
                        ip, mac,
                        lapic_timer_get_ticks() + ARP_RESOLVE_WAIT_MS))
      return true;
  }
  return false;
}

#define IPV4_MTU_PAYLOAD (NET_MTU_ETHERNET - sizeof(struct ipv4_header))
#define IPV4_TX_RETRY_MS 50

int ipv4_send_tos(uint32_t destination, uint8_t protocol, uint8_t tos,
                         const void *payload, size_t payload_length) {
  if (ipv4_is_loopback(destination))
    return -101; /* A loopback datagram must never be sent over Ethernet. */
  if (payload_length > 65535 - sizeof(struct ipv4_header))
    return -90; /* EMSGSIZE */

  uint8_t source_mac[6];
  struct net_device *initial_dev = net_device_default_acquire();
  if (!initial_dev)
    return -100; /* ENETDOWN */
  memcpy(source_mac, initial_dev->mac, sizeof(source_mac));
  net_device_put(initial_dev);

  uint8_t destination_mac[6];
  bool broadcast = destination == 0xffffffffU ||
      (ipv4_config.netmask && ipv4_config.netmask != 0xffffffffU &&
       destination == (ipv4_config.address | ~ipv4_config.netmask));
  if (broadcast) {
    memset(destination_mac, 0xff, sizeof(destination_mac));
  } else if ((destination & 0xf0000000U) == 0xe0000000U) {
    destination_mac[0]=0x01; destination_mac[1]=0x00; destination_mac[2]=0x5e;
    destination_mac[3]=(destination >> 16) & 0x7f;
    destination_mac[4]=(destination >> 8) & 0xff;
    destination_mac[5]=destination & 0xff;
  } else {
    uint32_t next_hop =
        ((destination & ipv4_config.netmask) == (ipv4_config.address & ipv4_config.netmask))
            ? destination : ipv4_config.gateway;
    if (!next_hop) return -101; /* ENETUNREACH */
    if (!arp_resolve(next_hop, destination_mac))
      return -113; /* EHOSTUNREACH, not a permission failure */
  }

  struct net_device *dev = net_device_default_acquire();
  if (!dev)
    return -100; /* ENETDOWN */
  if (memcmp(source_mac, dev->mac, sizeof(source_mac)) != 0) {
    net_device_put(dev);
    return -100; /* default interface changed during neighbor resolution */
  }

  /* Build the whole Ethernet frame in one buffer: no intermediate packet
   * copy beyond the payload itself. A payload over one MTU goes out as
   * fragments; every fragment but the last holds a multiple of 8 bytes. */
  uint8_t frame[NET_FRAME_MAX - 4];
  struct eth_header *eth = (struct eth_header *)frame;
  struct ipv4_header *header = (struct ipv4_header *)(frame + sizeof(*eth));
  memcpy(eth->destination, destination_mac, 6);
  memcpy(eth->source, dev->mac, 6);
  eth->type = be16(ETH_TYPE_IPV4);
  bool fragmented = payload_length > IPV4_MTU_PAYLOAD;
  uint16_t id = __atomic_fetch_add(&next_ip_id, 1, __ATOMIC_RELAXED);
  uint64_t give_up = lapic_timer_get_ticks() + IPV4_TX_RETRY_MS;
  size_t offset = 0;
  int ret;
  do {
    size_t chunk = payload_length - offset;
    uint16_t flags = 0x4000; /* DF */
    if (chunk > IPV4_MTU_PAYLOAD)
      chunk = IPV4_MTU_PAYLOAD;
    if (fragmented)
      flags = (uint16_t)(offset / 8) |
              (offset + chunk < payload_length ? 0x2000 : 0); /* MF */
    memset(header, 0, sizeof(*header));
    header->version_ihl = 0x45;
    header->dscp_ecn = tos;
    header->total_length = be16((uint16_t)(sizeof(*header) + chunk));
    header->identification = be16(id);
    header->flags_fragment = be16(flags);
    header->ttl = 64;
    header->protocol = protocol;
    put_ip(header->source, ipv4_config.address);
    put_ip(header->destination, destination);
    header->checksum = be16(ipv4_checksum(header, sizeof(*header)));
    memcpy(frame + sizeof(*eth) + sizeof(*header),
           (const uint8_t *)payload + offset, chunk);
    /* One lost fragment loses the datagram, and 45 of them can fill a small
     * transmit ring. Give the card a moment to empty it. */
    for (;;) {
      ret = dev->ops && dev->ops->transmit
                ? dev->ops->transmit(dev, frame,
                                     sizeof(*eth) + sizeof(*header) + chunk)
                : -1;
      if (ret >= 0 || !fragmented || lapic_timer_get_ticks() >= give_up)
        break;
      sched_yield();
    }
    offset += chunk;
  } while (ret >= 0 && offset < payload_length);
  net_device_put(dev);
  return ret;
}
