#include "net/ipv6.h"
#include "console/klog.h"
#include "hal/hal.h"
#include "lib/string.h"
#include "lock/spinlock.h"
#include "net/core.h"
#include "apic/lapic_timer.h"
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>

#define ETH_TYPE_IPV6 0x86dd
#define IPV6_NEXT_ICMP 58
#define IPV6_NEXT_TCP 6
#define IPV6_NEXT_UDP 17
#define ICMP6_RS 133
#define ICMP6_RA 134
#define ICMP6_NS 135
#define ICMP6_NA 136
#define ICMP6_ECHO_REQUEST 128
#define ICMP6_ECHO_REPLY 129
#define NEIGHBOR_COUNT 16
#define NEIGHBOR_WAIT_BUCKETS 16

struct ipv6_header {
  uint32_t version_flow;
  uint16_t payload_length;
  uint8_t next_header;
  uint8_t hop_limit;
  uint8_t source[16];
  uint8_t destination[16];
} __attribute__((packed));

struct neighbor {
  uint8_t address[16];
  uint8_t mac[6];
  bool used;
};

static struct ipv6_config config;
static struct neighbor neighbors[NEIGHBOR_COUNT];
static spinlock_t neighbor_lock = SPINLOCK_INIT;
static wait_queue_t neighbor_wait[NEIGHBOR_WAIT_BUCKETS];
static uint32_t next_neighbor;
static void (*udp_handler)(const uint8_t[16], const uint8_t[16],
                           const uint8_t *, size_t);
static void (*tcp_handler)(const uint8_t[16], const uint8_t[16],
                           const uint8_t *, size_t);

static uint16_t be16(uint16_t v) { return (uint16_t)(v << 8 | v >> 8); }
static bool addr_equal(const uint8_t a[16], const uint8_t b[16]) {
  return memcmp(a, b, 16) == 0;
}
static bool addr_zero(const uint8_t a[16]) {
  static const uint8_t zero[16];
  return addr_equal(a, zero);
}
static bool addr_multicast(const uint8_t a[16]) { return a[0] == 0xff; }
static bool addr_loopback(const uint8_t a[16]) {
  static const uint8_t lo[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                                 0, 0, 0, 0, 0, 0, 0, 1};
  return addr_equal(a, lo);
}

static uint32_t checksum_add(uint32_t sum, const uint8_t *p, size_t n) {
  while (n > 1) {
    sum += ((uint16_t)p[0] << 8) | p[1];
    p += 2;
    n -= 2;
  }
  if (n)
    sum += (uint16_t)p[0] << 8;
  return sum;
}

static uint16_t icmp6_checksum(const uint8_t source[16],
                               const uint8_t destination[16],
                               const uint8_t *payload, size_t length) {
  uint32_t sum = checksum_add(0, source, 16);
  sum = checksum_add(sum, destination, 16);
  sum += (uint32_t)(length >> 16) + (uint16_t)length + IPV6_NEXT_ICMP;
  sum = checksum_add(sum, payload, length);
  while (sum >> 16)
    sum = (sum & 0xffff) + (sum >> 16);
  return (uint16_t)~sum;
}

static int ethernet_send(const uint8_t expected_mac[6],
                         const uint8_t mac[6], const void *payload,
                         size_t length) {
  struct net_device *dev = net_device_default_acquire();
  if (!dev || length + 14 > NET_FRAME_MAX - 4)
    goto send_fail;
  if (expected_mac && memcmp(expected_mac, dev->mac, 6) != 0)
    goto send_fail;
  uint8_t frame[NET_FRAME_MAX - 4];
  memcpy(frame, mac, 6);
  memcpy(frame + 6, dev->mac, 6);
  frame[12] = (uint8_t)(ETH_TYPE_IPV6 >> 8);
  frame[13] = (uint8_t)ETH_TYPE_IPV6;
  memcpy(frame + 14, payload, length);
  int ret = dev->ops && dev->ops->transmit
                ? dev->ops->transmit(dev, frame, length + 14)
                : -1;
  net_device_put(dev);
  return ret;
send_fail:
  net_device_put(dev);
  return -1;
}

static void multicast_mac(const uint8_t address[16], uint8_t mac[6]) {
  mac[0] = 0x33; mac[1] = 0x33;
  memcpy(mac + 2, address + 12, 4);
}

static wait_queue_t *neighbor_wait_queue(const uint8_t address[16]) {
  uint32_t hash = 0;
  for (uint32_t i = 0; i < 16; i++)
    hash = (hash << 5) - hash + address[i];
  return &neighbor_wait[hash & (NEIGHBOR_WAIT_BUCKETS - 1)];
}

static void neighbor_learn(const uint8_t address[16], const uint8_t mac[6]) {
  if (addr_zero(address) || addr_multicast(address))
    return;
  spinlock_acquire(&neighbor_lock);
  for (uint32_t i = 0; i < NEIGHBOR_COUNT; i++) {
    if (neighbors[i].used && addr_equal(neighbors[i].address, address)) {
      memcpy(neighbors[i].mac, mac, 6);
      spinlock_release(&neighbor_lock);
      wait_queue_wake_all(neighbor_wait_queue(address));
      return;
    }
  }
  struct neighbor *n = &neighbors[next_neighbor++ % NEIGHBOR_COUNT];
  memcpy(n->address, address, 16);
  memcpy(n->mac, mac, 6);
  n->used = true;
  spinlock_release(&neighbor_lock);
  wait_queue_wake_all(neighbor_wait_queue(address));
}

static bool neighbor_lookup(const uint8_t address[16], uint8_t mac[6]) {
  bool found = false;
  spinlock_acquire(&neighbor_lock);
  for (uint32_t i = 0; i < NEIGHBOR_COUNT; i++) {
    if (neighbors[i].used && addr_equal(neighbors[i].address, address)) {
      memcpy(mac, neighbors[i].mac, 6);
      found = true;
      break;
    }
  }
  spinlock_release(&neighbor_lock);
  return found;
}

static int ipv6_send_to(const uint8_t expected_mac[6],
                        const uint8_t source[16], const uint8_t destination[16],
                        const uint8_t mac[6], uint8_t next_header,
                        uint8_t *payload, size_t length) {
  if (length + sizeof(struct ipv6_header) > NET_MTU_ETHERNET)
    return -1;
  uint8_t packet[NET_MTU_ETHERNET];
  struct ipv6_header *h = (struct ipv6_header *)packet;
  memset(h, 0, sizeof(*h));
  packet[0] = 0x60;
  h->payload_length = be16((uint16_t)length);
  h->next_header = next_header;
  h->hop_limit = next_header == IPV6_NEXT_ICMP ? 255 : 64;
  memcpy(h->source, source, 16);
  memcpy(h->destination, destination, 16);
  if (next_header == IPV6_NEXT_ICMP && length >= 4) {
    payload[2] = payload[3] = 0;
    uint16_t csum = icmp6_checksum(source, destination, payload, length);
    payload[2] = (uint8_t)(csum >> 8);
    payload[3] = (uint8_t)csum;
  }
  memcpy(packet + sizeof(*h), payload, length);
  return ethernet_send(expected_mac, mac, packet, sizeof(*h) + length);
}

static bool local_address(const uint8_t address[16]) {
  return addr_equal(address, config.link_local) ||
         (config.global_valid && addr_equal(address, config.global));
}

static void send_na(const uint8_t destination[16], const uint8_t mac[6],
                    const uint8_t target[16]) {
  struct net_device *dev = net_device_default_acquire();
  if (!dev)
    return;
  uint8_t device_mac[6];
  memcpy(device_mac, dev->mac, sizeof(device_mac));
  net_device_put(dev);
  uint8_t na[32];
  memset(na, 0, sizeof(na));
  na[0] = ICMP6_NA;
  na[4] = 0x60; /* solicited + override */
  memcpy(na + 8, target, 16);
  na[24] = 2; na[25] = 1;
  memcpy(na + 26, device_mac, 6);
  ipv6_send_to(device_mac, target, destination, mac, IPV6_NEXT_ICMP, na,
               sizeof(na));
}

static bool in_net_worker_thread(void) {
  struct thread *cur = sched_get_current();
  return cur && strcmp(cur->comm, "net-worker") == 0;
}

static bool neighbor_wait_for_reply(const uint8_t target[16], uint8_t mac[6],
                                    uint64_t deadline) {
  struct thread *self = sched_get_current();
  if (!self)
    return neighbor_lookup(target, mac);

  wait_queue_t *wq = neighbor_wait_queue(target);
  wait_queue_entry_t entry = {.thread = self};
  for (;;) {
    if (neighbor_lookup(target, mac))
      return true;
    if (lapic_timer_get_ticks() >= deadline)
      return neighbor_lookup(target, mac);

    /* Enqueue before the cache recheck so an NA/RA cannot be lost between
     * observing the miss and parking this thread. */
    hal_irq_state_t flags = hal_irq_save();
    self->wakeup_ticks = deadline;
    self->state = THREAD_BLOCKED;
    wait_queue_add(wq, &entry);
    bool found = neighbor_lookup(target, mac);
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

static bool resolve_neighbor(const uint8_t target[16], uint8_t mac[6],
                             const uint8_t device_mac[6]) {
  if (addr_multicast(target)) {
    multicast_mac(target, mac);
    return true;
  }
  if (neighbor_lookup(target, mac))
    return true;

  uint8_t solicited[16] = {0xff, 0x02};
  solicited[11] = 0x01;
  solicited[12] = 0xff;
  memcpy(solicited + 13, target + 13, 3);
  uint8_t multicast[6], ns[32];
  multicast_mac(solicited, multicast);
  memset(ns, 0, sizeof(ns));
  ns[0] = ICMP6_NS;
  memcpy(ns + 8, target, 16);
  ns[24] = 1; ns[25] = 1;
  memcpy(ns + 26, device_mac, 6);
  struct thread *current = sched_get_current();
  bool can_wait = current && !in_net_worker_thread();
  int attempts = can_wait ? 3 : 1;
  for (int attempt = 0; attempt < attempts; attempt++) {
    if (ipv6_send_to(device_mac, config.link_local, solicited, multicast,
                     IPV6_NEXT_ICMP, ns, sizeof(ns)) != 0)
      return false;
    if (!can_wait)
      return neighbor_lookup(target, mac);
    if (neighbor_wait_for_reply(target, mac,
                                lapic_timer_get_ticks() + 500))
      return true;
  }
  return false;
}

int ipv6_send_raw(const uint8_t destination[16], uint8_t next_header,
                  const void *payload, size_t length) {
  if (!destination || !payload)
    return -22;
  if (addr_loopback(destination)) {
    if (next_header == 17 && udp_handler) {
      udp_handler(destination, destination, payload, length);
      return 0;
    }
    if (next_header == 6 && tcp_handler) {
      tcp_handler(destination, destination, payload, length);
      return 0;
    }
    return -101;
  }
  struct net_device *dev = net_device_default_acquire();
  if (!dev)
    return -100;
  uint8_t device_mac[6];
  memcpy(device_mac, dev->mac, sizeof(device_mac));
  net_device_put(dev);
  const uint8_t *source = config.link_local;
  const uint8_t *next_hop = destination;
  bool link_local = destination[0] == 0xfe &&
                    (destination[1] & 0xc0) == 0x80;
  if (!link_local && !addr_multicast(destination)) {
    bool dest_global = (destination[0] & 0xe0) == 0x20;
    bool cfg_global = config.global_valid && ((config.global[0] & 0xe0) == 0x20);
    if (dest_global && !cfg_global)
      return -101; // ENETUNREACH
    if (!config.global_valid)
      return -101;
    source = config.global;
    if (memcmp(destination, config.global, 8) != 0 && !addr_zero(config.router))
      next_hop = config.router;
  }
  uint8_t mac[6];
  if (!resolve_neighbor(next_hop, mac, device_mac))
    return -113;
  uint8_t copy[NET_MTU_ETHERNET - sizeof(struct ipv6_header)];
  if (length > sizeof(copy))
    return -90;
  memcpy(copy, payload, length);
  return ipv6_send_to(device_mac, source, destination, mac, next_header,
                      copy, length);
}

static void handle_ra(const uint8_t source[16], const uint8_t source_mac[6],
                      const uint8_t *icmp, size_t length) {
  if (length < 16)
    return;
  neighbor_learn(source, source_mac);
  memcpy(config.router, source, 16);
  size_t offset = 16;
  while (offset + 2 <= length) {
    size_t option_length = (size_t)icmp[offset + 1] * 8;
    if (!option_length || offset + option_length > length)
      return;
    if (icmp[offset] == 3 && option_length == 32 && icmp[offset + 2] == 64 &&
        (icmp[offset + 3] & 0x40)) {
      const uint8_t *prefix = icmp + offset + 16;
      // Only 2000::/3 addresses are global unicast routable to the internet (RFC 4291)
      if ((prefix[0] & 0xe0) == 0x20) {
        memcpy(config.global, prefix, 8);
        memcpy(config.global + 8, config.link_local + 8, 8);
        config.prefix_length = 64;
        config.global_valid = true;
      }
    }
    offset += option_length;
  }
}

#ifdef USE_RUST_NET
struct rust_ipv6_ingress {
  int kind;
  uint8_t src_ip[16];
  uint8_t dst_ip[16];
  uint8_t nd_target[16];
  uint8_t ra_prefix[8];
  bool has_ra_prefix;
  uint8_t hop_limit;
  size_t payload_offset;
  size_t payload_len;
};

#define RUST_IPV6_INGRESS_IGNORE       0
#define RUST_IPV6_INGRESS_UDP          1
#define RUST_IPV6_INGRESS_TCP          2
#define RUST_IPV6_INGRESS_ICMP_ECHO    3
#define RUST_IPV6_INGRESS_ICMP_NS      4
#define RUST_IPV6_INGRESS_ICMP_NA      5
#define RUST_IPV6_INGRESS_ICMP_RA      6

extern int rust_ipv6_parse_packet(const uint8_t *packet, size_t len,
                                  struct rust_ipv6_ingress *out);
#endif

void ipv6_receive(const uint8_t source_mac[6], const uint8_t *packet,
                  size_t length) {
#ifdef USE_RUST_NET
  struct rust_ipv6_ingress ing;
  int kind = rust_ipv6_parse_packet(packet, length, &ing);
  if (kind == RUST_IPV6_INGRESS_IGNORE)
    return;
  if (!local_address(ing.dst_ip) && !addr_multicast(ing.dst_ip))
    return;
  const uint8_t *payload = packet + ing.payload_offset;
  neighbor_learn(ing.src_ip, source_mac);

  if (kind == RUST_IPV6_INGRESS_UDP) {
    if (udp_handler)
      udp_handler(ing.src_ip, ing.dst_ip, payload, ing.payload_len);
  } else if (kind == RUST_IPV6_INGRESS_TCP) {
    if (tcp_handler)
      tcp_handler(ing.src_ip, ing.dst_ip, payload, ing.payload_len);
  } else if (kind == RUST_IPV6_INGRESS_ICMP_ECHO && local_address(ing.dst_ip)) {
    uint8_t reply[NET_MTU_ETHERNET - sizeof(struct ipv6_header)];
    memcpy(reply, payload, ing.payload_len);
    reply[0] = ICMP6_ECHO_REPLY;
    ipv6_send_to(NULL, ing.dst_ip, ing.src_ip, source_mac, IPV6_NEXT_ICMP,
                 reply, ing.payload_len);
  } else if (kind == RUST_IPV6_INGRESS_ICMP_NS && local_address(ing.nd_target)) {
    send_na(ing.src_ip, source_mac, ing.nd_target);
  } else if (kind == RUST_IPV6_INGRESS_ICMP_NA) {
    neighbor_learn(ing.nd_target, source_mac);
  } else if (kind == RUST_IPV6_INGRESS_ICMP_RA) {
    memcpy(config.router, ing.src_ip, 16);
    if (ing.has_ra_prefix) {
      memcpy(config.global, ing.ra_prefix, 8);
      memcpy(config.global + 8, config.link_local + 8, 8);
      config.prefix_length = 64;
      config.global_valid = true;
    }
  }
#else
  if (!packet || length < sizeof(struct ipv6_header) || packet[0] >> 4 != 6)
    return;
  const struct ipv6_header *h = (const struct ipv6_header *)packet;
  size_t payload_length = be16(h->payload_length);
  if (payload_length > length - sizeof(*h))
    return;
  if (!local_address(h->destination) && !addr_multicast(h->destination))
    return;
  const uint8_t *icmp = packet + sizeof(*h);
  neighbor_learn(h->source, source_mac);
  if (h->next_header == IPV6_NEXT_UDP) {
    if (udp_handler)
      udp_handler(h->source, h->destination, icmp, payload_length);
    return;
  }
  if (h->next_header == IPV6_NEXT_TCP) {
    if (tcp_handler)
      tcp_handler(h->source, h->destination, icmp, payload_length);
    return;
  }
  if (h->next_header != IPV6_NEXT_ICMP)
    return;
  if (payload_length < 4 ||
      icmp6_checksum(h->source, h->destination, icmp, payload_length) != 0)
    return;

  if (icmp[0] == ICMP6_ECHO_REQUEST && local_address(h->destination)) {
    uint8_t reply[NET_MTU_ETHERNET - sizeof(*h)];
    memcpy(reply, icmp, payload_length);
    reply[0] = ICMP6_ECHO_REPLY;
    ipv6_send_to(NULL, h->destination, h->source, source_mac, IPV6_NEXT_ICMP,
                 reply, payload_length);
  } else if (icmp[0] == ICMP6_NS && payload_length >= 24 &&
             local_address(icmp + 8)) {
    send_na(h->source, source_mac, icmp + 8);
  } else if (icmp[0] == ICMP6_NA && payload_length >= 24) {
    neighbor_learn(icmp + 8, source_mac);
  } else if (icmp[0] == ICMP6_RA && h->hop_limit == 255) {
    handle_ra(h->source, source_mac, icmp, payload_length);
  }
#endif
}

static void send_router_solicitation(void) {
  struct net_device *dev = net_device_default_acquire();
  if (!dev)
    return;
  uint8_t device_mac[6];
  memcpy(device_mac, dev->mac, sizeof(device_mac));
  net_device_put(dev);
  static const uint8_t all_routers[16] =
      {0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};
  uint8_t mac[6], rs[16];
  multicast_mac(all_routers, mac);
  memset(rs, 0, sizeof(rs));
  rs[0] = ICMP6_RS;
  rs[8] = 1; rs[9] = 1;
  memcpy(rs + 10, device_mac, 6);
  ipv6_send_to(device_mac, config.link_local, all_routers, mac,
               IPV6_NEXT_ICMP, rs, sizeof(rs));
}

bool net_phase11_init(void) {
  struct net_device *dev = net_device_default_acquire();
  if (!dev)
    return false;
  uint8_t device_mac[6];
  memcpy(device_mac, dev->mac, sizeof(device_mac));
  net_device_put(dev);
  memset(&config, 0, sizeof(config));
  spinlock_init(&neighbor_lock);
  memset(neighbors, 0, sizeof(neighbors));
  next_neighbor = 0;
  for (uint32_t i = 0; i < NEIGHBOR_WAIT_BUCKETS; i++)
    wait_queue_init(&neighbor_wait[i]);
  config.link_local[0] = 0xfe;
  config.link_local[1] = 0x80;
  config.link_local[8] = device_mac[0] ^ 0x02;
  config.link_local[9] = device_mac[1];
  config.link_local[10] = device_mac[2];
  config.link_local[11] = 0xff;
  config.link_local[12] = 0xfe;
  config.link_local[13] = device_mac[3];
  config.link_local[14] = device_mac[4];
  config.link_local[15] = device_mac[5];

  send_router_solicitation();
  kprintf("%s", ("[NET] IPv6 link-local, NDP and SLAAC initialized\n"));
  return true;
}

const struct ipv6_config *ipv6_get_config(void) { return &config; }

void ipv6_set_udp_handler(void (*handler)(const uint8_t[16], const uint8_t[16],
                                          const uint8_t *, size_t)) {
  udp_handler = handler;
}

void ipv6_set_tcp_handler(void (*handler)(const uint8_t[16], const uint8_t[16],
                                          const uint8_t *, size_t)) {
  tcp_handler = handler;
}
