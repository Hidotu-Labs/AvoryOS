#include "net/ipv6.h"
#include "console/klog.h"
#include "hal/hal.h"
#include "lib/csprng.h"
#include "lib/string.h"
#include "lock/spinlock.h"
#include "net/core.h"
#include "apic/lapic_timer.h"
#include <ascension/mm/heap.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>

#define ETH_TYPE_IPV6 0x86dd
#define IPV6_NEXT_ICMP 58
#define IPV6_NEXT_TCP 6
#define IPV6_NEXT_UDP 17
#define IPV6_NEXT_FRAGMENT 44
#define IPV6_MTU_PAYLOAD (NET_MTU_ETHERNET - sizeof(struct ipv6_header))
/* Every fragment but the last holds a multiple of 8 bytes. */
#define IPV6_FRAGMENT_DATA                                                     \
  ((IPV6_MTU_PAYLOAD - sizeof(struct ipv6_fragment)) & ~(size_t)7)
#define IPV6_PAYLOAD_LIMIT 65535
#define IPV6_TX_RETRY_MS 50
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

struct ipv6_fragment {
  uint8_t next_header;
  uint8_t reserved;
  uint16_t offset_flags; /* offset in 8-byte units << 3, bit 0: more follow */
  uint32_t id;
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
static uint32_t next_fragment_id;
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

/* The checksum covers the whole message, so it is set before fragmentation. */
static void icmp6_set_checksum(const uint8_t source[16],
                               const uint8_t destination[16], uint8_t *message,
                               size_t length) {
  message[2] = message[3] = 0;
  uint16_t csum = icmp6_checksum(source, destination, message, length);
  message[2] = (uint8_t)(csum >> 8);
  message[3] = (uint8_t)csum;
}

static int ipv6_send_to(const uint8_t expected_mac[6],
                        const uint8_t source[16], const uint8_t destination[16],
                        const uint8_t mac[6], uint8_t next_header,
                        const void *data, size_t length) {
  const uint8_t *payload = data;
  if (length > IPV6_PAYLOAD_LIMIT)
    return -90;
  bool fragmented = length > IPV6_MTU_PAYLOAD;
  uint8_t packet[NET_MTU_ETHERNET];
  struct ipv6_header *h = (struct ipv6_header *)packet;
  memset(h, 0, sizeof(*h));
  packet[0] = 0x60;
  h->next_header = fragmented ? IPV6_NEXT_FRAGMENT : next_header;
  h->hop_limit = next_header == IPV6_NEXT_ICMP ? 255 : 64;
  memcpy(h->source, source, 16);
  memcpy(h->destination, destination, 16);
  if (!fragmented) {
    h->payload_length = be16((uint16_t)length);
    memcpy(packet + sizeof(*h), payload, length);
    return ethernet_send(expected_mac, mac, packet, sizeof(*h) + length);
  }

  struct ipv6_fragment *f = (struct ipv6_fragment *)(packet + sizeof(*h));
  memset(f, 0, sizeof(*f));
  f->next_header = next_header;
  f->id = __atomic_fetch_add(&next_fragment_id, 1, __ATOMIC_RELAXED);
  uint64_t give_up = lapic_timer_get_ticks() + IPV6_TX_RETRY_MS;
  int ret = 0;
  for (size_t offset = 0; ret >= 0 && offset < length;) {
    size_t chunk = length - offset;
    if (chunk > IPV6_FRAGMENT_DATA)
      chunk = IPV6_FRAGMENT_DATA;
    f->offset_flags = be16((uint16_t)(offset | (offset + chunk < length)));
    h->payload_length = be16((uint16_t)(sizeof(*f) + chunk));
    memcpy(packet + sizeof(*h) + sizeof(*f), payload + offset, chunk);
    /* One lost fragment loses the datagram, and 46 of them can fill a small
     * transmit ring. Give the card a moment to empty it. */
    while ((ret = ethernet_send(expected_mac, mac, packet,
                                sizeof(*h) + sizeof(*f) + chunk)) < 0 &&
           lapic_timer_get_ticks() < give_up)
      sched_yield();
    offset += chunk;
  }
  return ret;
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
  icmp6_set_checksum(target, destination, na, sizeof(na));
  ipv6_send_to(device_mac, target, destination, mac, IPV6_NEXT_ICMP, na,
               sizeof(na));
}

static bool in_net_worker_thread(void) {
  struct thread *cur = sched_get_current();
  return cur && cur->is_net_worker;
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
  icmp6_set_checksum(config.link_local, solicited, ns, sizeof(ns));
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

/* TCP answers a segment with segments. Calling its input directly would nest
 * one inside the other on the kernel stack, so go through the receive queue. */
static int send_loopback(const uint8_t address[16], uint8_t next_header,
                         const void *payload, size_t length) {
  uint8_t packet[NET_MTU_ETHERNET];
  struct ipv6_header *header = (struct ipv6_header *)packet;
  if (length > sizeof(packet) - sizeof(*header))
    return -90;
  memset(header, 0, sizeof(*header));
  packet[0] = 0x60;
  header->payload_length = be16((uint16_t)length);
  header->next_header = next_header;
  header->hop_limit = 64;
  memcpy(header->source, address, 16);
  memcpy(header->destination, address, 16);
  memcpy(packet + sizeof(*header), payload, length);
  return net_rx_submit_loopback(packet, sizeof(*header) + length) ? 0 : -105;
}

void ipv6_receive_loopback(const uint8_t *packet, size_t length) {
  const struct ipv6_header *header = (const struct ipv6_header *)packet;
  if (length < sizeof(*header) || header->next_header != IPV6_NEXT_TCP ||
      be16(header->payload_length) != length - sizeof(*header))
    return;
  if (tcp_handler)
    tcp_handler(header->source, header->destination, packet + sizeof(*header),
                length - sizeof(*header));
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
    if (next_header == IPV6_NEXT_TCP)
      return send_loopback(destination, next_header, payload, length);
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
  /* TCP chooses its own segment size and is never fragmented. */
  if (length > IPV6_MTU_PAYLOAD && next_header != IPV6_NEXT_UDP)
    return -90;
  return ipv6_send_to(device_mac, source, destination, mac, next_header,
                      payload, length);
}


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

/* ---- Fragment reassembly ------------------------------------------------ */

#define REASM_SLOTS 4
#define REASM_TIMEOUT_MS 60000
#define REASM_UNITS ((IPV6_PAYLOAD_LIMIT + 7) / 8)

struct ipv6_reasm {
  uint8_t *packet;   /* IPv6 header and payload; NULL: slot is free */
  uint32_t id;
  uint32_t received; /* 8-byte units */
  size_t total;      /* 0 until the last fragment arrives */
  size_t end;        /* highest byte seen */
  uint64_t started;
  uint8_t bitmap[(REASM_UNITS + 7) / 8]; /* one bit per 8-byte unit */
};

static struct ipv6_reasm reasm[REASM_SLOTS];
static spinlock_t reasm_lock = SPINLOCK_INIT;

static void ipv6_deliver(const uint8_t source_mac[6], const uint8_t *packet,
                         size_t length, bool reassembled);

/* The datagram this fragment belongs to. A new one takes a free slot, or the
 * oldest, so that incomplete datagrams cannot block the others. */
static struct ipv6_reasm *reasm_get_locked(const struct ipv6_header *h,
                                           uint32_t id) {
  uint64_t now = lapic_timer_get_ticks();
  struct ipv6_reasm *slot = NULL;
  for (uint32_t i = 0; i < REASM_SLOTS; i++) {
    struct ipv6_reasm *r = &reasm[i];
    if (r->packet && now - r->started > REASM_TIMEOUT_MS) {
      kfree(r->packet);
      r->packet = NULL;
    }
    if (r->packet && r->id == id &&
        !memcmp(r->packet + offsetof(struct ipv6_header, source), h->source,
                32))
      return r;
    if (!slot || (slot->packet && (!r->packet || r->started < slot->started)))
      slot = r;
  }
  kfree(slot->packet);
  memset(slot, 0, sizeof(*slot));
  slot->packet = kmalloc(sizeof(*h) + IPV6_PAYLOAD_LIMIT);
  if (!slot->packet)
    return NULL;
  memcpy(slot->packet, h, sizeof(*h));
  slot->id = id;
  slot->started = now;
  return slot;
}

static void receive_fragment(const uint8_t source_mac[6],
                             const uint8_t *packet, size_t length) {
  const struct ipv6_header *h = (const struct ipv6_header *)packet;
  const struct ipv6_fragment *f =
      (const struct ipv6_fragment *)(packet + sizeof(*h));
  size_t size = be16(h->payload_length);
  if (size <= sizeof(*f) || size > length - sizeof(*h))
    return;
  size -= sizeof(*f);
  size_t offset = be16(f->offset_flags) & ~7u;
  bool more = be16(f->offset_flags) & 1;
  if ((more && (size & 7)) || offset + size > IPV6_PAYLOAD_LIMIT)
    return;

  spinlock_acquire(&reasm_lock);
  struct ipv6_reasm *r = reasm_get_locked(h, f->id);
  if (!r) {
    spinlock_release(&reasm_lock);
    return;
  }
  uint32_t first = offset / 8, units = (size + 7) / 8, seen = 0;
  for (uint32_t i = first; i < first + units; i++)
    seen += (r->bitmap[i / 8] >> (i % 8)) & 1;
  uint8_t *done = NULL;
  size_t total = 0;
  if (seen == units) {
    /* A repeated fragment. */
  } else if (seen || (r->total && (!more || offset + size > r->total)) ||
             (!more && offset + size < r->end)) {
    /* Overlapping fragments are only sent to get past filters. Drop the whole
     * datagram (RFC 8200, section 4.5). */
    kfree(r->packet);
    r->packet = NULL;
  } else {
    memcpy(r->packet + sizeof(*h) + offset, f + 1, size);
    for (uint32_t i = first; i < first + units; i++)
      r->bitmap[i / 8] |= (uint8_t)(1u << (i % 8));
    r->received += units;
    if (offset + size > r->end)
      r->end = offset + size;
    if (!more)
      r->total = offset + size;
    if (!offset)
      ((struct ipv6_header *)r->packet)->next_header = f->next_header;
    if (r->total && r->received == (r->total + 7) / 8) {
      done = r->packet;
      total = r->total;
      r->packet = NULL;
    }
  }
  spinlock_release(&reasm_lock);
  if (!done)
    return;
  ((struct ipv6_header *)done)->payload_length = be16((uint16_t)total);
  ipv6_deliver(source_mac, done, sizeof(*h) + total, true);
  kfree(done);
}

void ipv6_receive(const uint8_t source_mac[6], const uint8_t *packet,
                  size_t length) {
  const struct ipv6_header *h = (const struct ipv6_header *)packet;
  if (length >= sizeof(*h) + sizeof(struct ipv6_fragment) &&
      packet[0] >> 4 == 6 && h->next_header == IPV6_NEXT_FRAGMENT) {
    if (local_address(h->destination) || addr_multicast(h->destination))
      receive_fragment(source_mac, packet, length);
    return;
  }
  ipv6_deliver(source_mac, packet, length, false);
}

static void ipv6_deliver(const uint8_t source_mac[6], const uint8_t *packet,
                         size_t length, bool reassembled) {
  struct rust_ipv6_ingress ing;
  int kind = rust_ipv6_parse_packet(packet, length, &ing);
  if (kind == RUST_IPV6_INGRESS_IGNORE)
    return;
  if (!local_address(ing.dst_ip) && !addr_multicast(ing.dst_ip))
    return;
  /* Neighbor discovery must not arrive in fragments (RFC 6980). */
  if (reassembled && kind != RUST_IPV6_INGRESS_UDP &&
      kind != RUST_IPV6_INGRESS_TCP && kind != RUST_IPV6_INGRESS_ICMP_ECHO)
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
    uint8_t *reply = kmalloc_fallback(ing.payload_len);
    if (reply) {
      memcpy(reply, payload, ing.payload_len);
      reply[0] = ICMP6_ECHO_REPLY;
      icmp6_set_checksum(ing.dst_ip, ing.src_ip, reply, ing.payload_len);
      ipv6_send_to(NULL, ing.dst_ip, ing.src_ip, source_mac, IPV6_NEXT_ICMP,
                   reply, ing.payload_len);
      kfree(reply);
    }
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
  icmp6_set_checksum(config.link_local, all_routers, rs, sizeof(rs));
  ipv6_send_to(device_mac, config.link_local, all_routers, mac,
               IPV6_NEXT_ICMP, rs, sizeof(rs));
}

void ipv6_init(void) {
  memset(&config, 0, sizeof(config));
  spinlock_init(&neighbor_lock);
  memset(neighbors, 0, sizeof(neighbors));
  next_neighbor = 0;
  csprng_get_bytes(&next_fragment_id, sizeof(next_fragment_id));
  for (uint32_t i = 0; i < NEIGHBOR_WAIT_BUCKETS; i++)
    wait_queue_init(&neighbor_wait[i]);
}

/* Needs the network card's address. Programs already run. */
bool net_phase11_init(void) {
  struct net_device *dev = net_device_default_acquire();
  if (!dev)
    return false;
  uint8_t device_mac[6];
  memcpy(device_mac, dev->mac, sizeof(device_mac));
  net_device_put(dev);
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
