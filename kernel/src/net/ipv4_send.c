#include "ipv4_internal.h"
#define ARP_OP_REPLY 2
#define IP_PROTO_ICMP 1
#define IP_PROTO_UDP  17
#define IP_PROTO_TCP  6
#define ICMP_ECHO_REPLY 0
#define ICMP_ECHO_REQUEST 8
#define ICMP_PORT_UNREACHABLE_TYPE 3
#define ICMP_PORT_UNREACHABLE_CODE 3

typedef void (*udp_handler_t)(uint32_t, uint16_t, uint16_t,
                               const uint8_t *, uint16_t);

struct icmp_echo {
  uint8_t type;
  uint8_t code;
  uint16_t checksum;
  uint16_t identifier;
  uint16_t sequence;
} __attribute__((packed));
static udp_handler_t udp_handler;
static void (*tcp_handler)(uint32_t, uint32_t, const uint8_t *, size_t);
static void (*icmp_handler)(uint32_t, uint32_t, const uint8_t *, size_t);
volatile bool address_conflict;
static uint32_t get_ip(const uint8_t in[4]) {
  return ((uint32_t)in[0] << 24) | ((uint32_t)in[1] << 16) |
         ((uint32_t)in[2] << 8) | in[3];
}

static void arp_learn(uint32_t ip, const uint8_t mac[6]) {
  spinlock_acquire(&arp_lock);
  struct arp_entry *entry = arp_get_slot_locked(ip);
  entry->ip = ip;
  memcpy(entry->mac, mac, 6);
  entry->state = ARP_REACHABLE;
  entry->retries = 0;
  entry->updated = lapic_timer_get_ticks();
  spinlock_release(&arp_lock);
  wait_queue_wake_all(arp_wait_queue(ip));
}

static int ipv4_send(uint32_t destination, uint8_t protocol,
                     const void *payload, size_t payload_length) {
  return ipv4_send_tos(destination, protocol, 0, payload, payload_length);
}

static void handle_icmp(uint32_t source, const uint8_t *payload, size_t length) {
  uint8_t reply[NET_MTU_ETHERNET - sizeof(struct ipv4_header)];
  /* A reassembled datagram can be up to IP_REASM_MAX_BYTES long, far
   * larger than reply[]. ipv4_send_tos() rejects payloads over one MTU
   * anyway, so drop oversized echo requests instead of copying them. */
  if (length < sizeof(struct icmp_echo) || length > sizeof(reply) ||
      ipv4_checksum(payload, length) != 0)
    return;
  const struct icmp_echo *echo = (const struct icmp_echo *)payload;
  if (echo->type == ICMP_ECHO_REPLY)
    return;
  if (echo->type != ICMP_ECHO_REQUEST || echo->code != 0)
    return;
  memcpy(reply, payload, length);
  struct icmp_echo *reply_echo = (struct icmp_echo *)reply;
  reply_echo->type = ICMP_ECHO_REPLY;
  reply_echo->checksum = 0;
  reply_echo->checksum = be16(ipv4_checksum(reply, length));
  ipv4_send(source, IP_PROTO_ICMP, reply, length);
}

static void send_icmp_port_unreachable(uint32_t src_ip,
                                       const uint8_t *orig_ip_hdr,
                                       size_t orig_ip_len) {
  size_t copy_len = orig_ip_len > 28 ? 28 : orig_ip_len;
  uint8_t icmp_buf[4 + 28];
  icmp_buf[0] = ICMP_PORT_UNREACHABLE_TYPE;
  icmp_buf[1] = ICMP_PORT_UNREACHABLE_CODE;
  icmp_buf[2] = 0; icmp_buf[3] = 0;
  icmp_buf[4] = 0; icmp_buf[5] = 0; icmp_buf[6] = 0; icmp_buf[7] = 0;
  memcpy(icmp_buf + 4, orig_ip_hdr, copy_len);
  size_t total = 4 + copy_len;
  uint16_t cs = ipv4_checksum(icmp_buf, total);
  icmp_buf[2] = (uint8_t)(cs >> 8);
  icmp_buf[3] = (uint8_t)cs;
  ipv4_send(src_ip, IP_PROTO_ICMP, icmp_buf, total);
}

static void handle_udp(uint32_t src_ip, uint32_t dst_ip, const uint8_t *ip_hdr,
                        const uint8_t *seg, size_t seg_len) {
  struct rust_udp_header uh;
  if (!rust_udp_parse_v4(src_ip, dst_ip, seg, seg_len, &uh))
    return;
  if (udp_handler) {
    udp_handler(src_ip, uh.src_port, uh.dst_port, seg + 8, uh.payload_len);
  } else if (ip_hdr) {
    send_icmp_port_unreachable(src_ip, ip_hdr,
                               sizeof(struct ipv4_header) + uh.udp_len);
  }
}

/* ---- IPv4 fragment reassembly ------------------------------------------- */

#define IP_REASM_SLOTS 4
#define IP_REASM_MAX_BYTES 65535
#define IP_REASM_BITMAP_BYTES ((IP_REASM_MAX_BYTES + 7) / 8)
#define IP_REASM_TIMEOUT_MS 10000

struct ip_reasm {
  bool used;
  uint32_t src, dst;
  uint16_t id;
  uint8_t proto;
  uint16_t total_len;   /* known once the final fragment arrives */
  size_t received;
  uint8_t *data;
  uint8_t *bitmap;      /* one bit per received byte */
  uint64_t last;
};

static struct ip_reasm reasm[IP_REASM_SLOTS];
static spinlock_t reasm_lock = SPINLOCK_INIT;

static void reasm_release_locked(struct ip_reasm *r) {
  kfree(r->data);
  kfree(r->bitmap);
  memset(r, 0, sizeof(*r));
}

static struct ip_reasm *reasm_get_locked(uint32_t src, uint32_t dst,
                                         uint16_t id, uint8_t proto,
                                         uint64_t now) {
  for (uint32_t i = 0; i < IP_REASM_SLOTS; i++) {
    struct ip_reasm *r = &reasm[i];
    if (r->used && now - r->last > IP_REASM_TIMEOUT_MS)
      reasm_release_locked(r);
  }
  for (uint32_t i = 0; i < IP_REASM_SLOTS; i++) {
    struct ip_reasm *r = &reasm[i];
    if (r->used && r->src == src && r->dst == dst && r->id == id &&
        r->proto == proto)
      return r;
  }
  for (uint32_t i = 0; i < IP_REASM_SLOTS; i++) {
    struct ip_reasm *r = &reasm[i];
    if (r->used)
      continue;
    r->data = kmalloc(IP_REASM_MAX_BYTES);
    r->bitmap = kmalloc(IP_REASM_BITMAP_BYTES);
    if (!r->data || !r->bitmap) {
      kfree(r->data);
      kfree(r->bitmap);
      memset(r, 0, sizeof(*r));
      return NULL;
    }
    memset(r->bitmap, 0, IP_REASM_BITMAP_BYTES);
    r->used = true;
    r->src = src;
    r->dst = dst;
    r->id = id;
    r->proto = proto;
    r->last = now;
    return r;
  }
  return NULL;
}

static void handle_ipv4_fragment(const uint8_t *packet,
                                 const struct ipv4_header *hdr,
                                 size_t header_len, uint16_t frag) {
  uint16_t offset = (uint16_t)((frag & 0x1fff) * 8);
  bool more = (frag & 0x2000) != 0;
  uint16_t total = be16(hdr->total_length);
  if (total < header_len)
    return;
  size_t plen = total - header_len;
  if ((size_t)offset + plen > IP_REASM_MAX_BYTES)
    return;

  uint32_t src = get_ip(hdr->source);
  uint32_t dst = get_ip(hdr->destination);
  uint16_t id = be16(hdr->identification);
  uint64_t now = lapic_timer_get_ticks();

  spinlock_acquire(&reasm_lock);
  struct ip_reasm *r = reasm_get_locked(src, dst, id, hdr->protocol, now);
  if (!r) {
    spinlock_release(&reasm_lock);
    return;
  }

  const uint8_t *payload = packet + header_len;
  memcpy(r->data + offset, payload, plen);
  for (size_t i = 0; i < plen; i++) {
    size_t b = (size_t)offset + i;
    uint8_t mask = (uint8_t)(1u << (b & 7));
    if (!(r->bitmap[b >> 3] & mask)) {
      r->bitmap[b >> 3] |= mask;
      r->received++;
    }
  }
  r->last = now;
  if (!more)
    r->total_len = (uint16_t)(offset + plen);

  if (r->total_len && r->received >= r->total_len) {
    uint8_t *data = r->data;
    uint8_t proto = r->proto;
    size_t len = r->total_len;
    r->data = NULL; /* handed over; the bitmap is freed with the slot */
    reasm_release_locked(r);
    spinlock_release(&reasm_lock);

    if (proto == IP_PROTO_UDP)
      handle_udp(src, dst, NULL, data, len);
    else if (proto == IP_PROTO_TCP && tcp_handler)
      tcp_handler(src, dst, data, len);
    else if (proto == IP_PROTO_ICMP)
      handle_icmp(src, data, len);
    kfree(data);
    return;
  }
  spinlock_release(&reasm_lock);
}

static void handle_ipv4(const uint8_t *packet, size_t length, bool loopback) {
  if (length < sizeof(struct ipv4_header))
    return;
  const struct ipv4_header *header = (const struct ipv4_header *)packet;
  uint8_t version = header->version_ihl >> 4;
  size_t header_length = (header->version_ihl & 0x0f) * 4u;
  uint16_t total_length = be16(header->total_length);
  if (version != 4 || header_length < sizeof(*header) ||
      header_length > length || total_length < header_length ||
      total_length > length || ipv4_checksum(packet, header_length) != 0)
    return;
  uint32_t source = get_ip(header->source);
  uint32_t destination = get_ip(header->destination);
  if (ipv4_is_loopback(source) != loopback ||
      ipv4_is_loopback(destination) != loopback)
    return;
  uint16_t frag = be16(header->flags_fragment);
  if (frag & 0x3fff) { /* MF set or non-zero offset (DF is 0x4000) */
    handle_ipv4_fragment(packet, header, header_length, frag);
    return;
  }
  if (!loopback && destination != ipv4_config.address && destination != 0xffffffff)
    return;
  if (header->protocol == IP_PROTO_ICMP) {
    if (icmp_handler)
      icmp_handler(source, destination, packet, total_length);
    handle_icmp(source, packet + header_length,
                total_length - header_length);
  }
  else if (header->protocol == IP_PROTO_UDP)
    handle_udp(source, destination, packet, packet + header_length,
               total_length - header_length);
  else if (header->protocol == IP_PROTO_TCP && tcp_handler)
    tcp_handler(source, destination, packet + header_length,
                total_length - header_length);
}

#define RUST_ETH_INGRESS_IGNORE 0
#define RUST_ETH_INGRESS_ARP    1
#define RUST_ETH_INGRESS_IPV4   2
#define RUST_ETH_INGRESS_IPV6   3

static void ethernet_receive(struct net_packet *packet) {
  if (!packet)
    return;
  if (!packet->device) {
    if (packet->length && packet->data[0] >> 4 == 6)
      ipv6_receive_loopback(packet->data, packet->length);
    else
      handle_ipv4(packet->data, packet->length, true);
    return;
  }
  if (packet->length < sizeof(struct eth_header))
    return;
  struct net_device *dev = net_device_default_acquire();
  if (!dev)
    return;
  uint8_t device_mac[6];
  memcpy(device_mac, dev->mac, sizeof(device_mac));
  bool default_packet = packet->device == dev;
  net_device_put(dev);
  /* Protocol configuration and routes are currently global. Traffic from a
   * secondary NIC must not update the default interface's ARP/DHCP/NDP state. */
  if (!default_packet)
    return;

  struct rust_eth_ingress ing;
  int kind = rust_net_parse_ethernet_frame(packet->data, packet->length,
                                           device_mac, ipv4_config.address, &ing);
  if (kind == RUST_ETH_INGRESS_ARP) {
    if (ing.arp.address_conflict) {
      address_conflict = true;
      return;
    }
    arp_learn(ing.arp.sender_ip, ing.arp.sender_mac);
    if (ing.arp.operation == ARP_OP_REQUEST &&
        ing.arp.target_ip == ipv4_config.address) {
      arp_send(ARP_OP_REPLY, ing.arp.sender_mac, ing.arp.sender_ip,
               ing.arp.sender_mac);
    }
  } else if (kind == RUST_ETH_INGRESS_IPV4) {
    if (ipv4_is_loopback(ing.ipv4.src_ip) || ipv4_is_loopback(ing.ipv4.dst_ip))
      return;
    const uint8_t *ip_pkt = packet->data + ing.payload_offset;
    if (ing.ipv4.is_fragment) {
      handle_ipv4_fragment(ip_pkt, (const struct ipv4_header *)ip_pkt,
                           ing.ipv4.header_len, ing.ipv4.frag);
      return;
    }
    const uint8_t *l4 = ip_pkt + ing.ipv4.header_len;
    size_t l4_len = ing.ipv4.total_len - ing.ipv4.header_len;
    if (ing.ipv4.protocol == IP_PROTO_ICMP) {
      if (icmp_handler)
        icmp_handler(ing.ipv4.src_ip, ing.ipv4.dst_ip, ip_pkt,
                     ing.ipv4.total_len);
      handle_icmp(ing.ipv4.src_ip, l4, l4_len);
    } else if (ing.ipv4.protocol == IP_PROTO_UDP) {
      handle_udp(ing.ipv4.src_ip, ing.ipv4.dst_ip, ip_pkt, l4, l4_len);
    } else if (ing.ipv4.protocol == IP_PROTO_TCP && tcp_handler) {
      tcp_handler(ing.ipv4.src_ip, ing.ipv4.dst_ip, l4, l4_len);
    }
  } else if (kind == RUST_ETH_INGRESS_IPV6) {
    ipv6_receive(ing.eth_src_mac, packet->data + ing.payload_offset,
                 ing.payload_len);
  }
}

bool net_phase4_init(void) {
  spinlock_init(&arp_lock);
  memset(arp_cache, 0, sizeof(arp_cache));
  for (uint32_t i = 0; i < ARP_WAIT_BUCKETS; i++)
    wait_queue_init(&arp_wait[i]);
  spinlock_init(&reasm_lock);
  memset(reasm, 0, sizeof(reasm));
  /* Leave the interface unconfigured until DHCP or an administrator
   * assigns an address. Network managers otherwise assume this address
   * belongs to an externally configured connection. */
  ipv4_config = (struct ipv4_config){0};
  address_conflict = false;
  net_set_rx_handler(ethernet_receive);
  kprintf("%s", ("[NET] Ethernet, ARP and IPv4 initialized\n"));
  return true;
}

const struct ipv4_config *ipv4_get_config(void) { return &ipv4_config; }

void ipv4_arp_flush(void) {
  spinlock_acquire(&arp_lock);
  memset(arp_cache, 0, sizeof(arp_cache));
  spinlock_release(&arp_lock);
}

void ipv4_apply_config(const struct ipv4_config *cfg) {
  if (!cfg) return;
  spinlock_acquire(&arp_lock);
  struct ipv4_config next = *cfg;
  if (!next.netmask)
    next.netmask = 0xffffff00u;
  struct ipv4_config previous = ipv4_config;
  memset(arp_cache, 0, sizeof(arp_cache));
  ipv4_config = next;
  address_conflict = false;
  /* Publish updates in the same order in which they were installed. */
  netlink_notify_ipv4_config(&previous, &next);
  spinlock_release(&arp_lock);
}

int ipv4_send_raw(uint32_t dst_ip, uint8_t proto,
                  const void *payload, size_t payload_len) {
  return ipv4_send(dst_ip, proto, payload, payload_len);
}

int ipv4_send_loopback(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                       const void *payload, size_t payload_len) {
  if (!ipv4_is_loopback(src_ip) || !ipv4_is_loopback(dst_ip))
    return -101;
  uint8_t packet[NET_MTU_ETHERNET];
  struct ipv4_header *header = (struct ipv4_header *)packet;
  if (payload_len > sizeof(packet) - sizeof(*header))
    return -90;
  size_t length = sizeof(*header) + payload_len;
  memset(header, 0, sizeof(*header));
  header->version_ihl = 0x45;
  header->total_length = be16((uint16_t)length);
  header->flags_fragment = be16(0x4000);
  header->ttl = 64;
  header->protocol = proto;
  put_ip(header->source, src_ip);
  put_ip(header->destination, dst_ip);
  header->checksum = be16(ipv4_checksum(header, sizeof(*header)));
  memcpy(packet + sizeof(*header), payload, payload_len);
  return net_rx_submit_loopback(packet, length) ? 0 : -105; /* ENOBUFS */
}

int ipv4_send_raw_tos(uint32_t dst_ip, uint8_t proto, uint8_t tos,
                      const void *payload, size_t payload_len) {
  return ipv4_send_tos(dst_ip, proto, tos, payload, payload_len);
}

void ipv4_set_udp_handler(void (*handler)(uint32_t, uint16_t, uint16_t,
                                          const uint8_t *, uint16_t)) {
  udp_handler = handler;
}

void ipv4_set_tcp_handler(void (*handler)(uint32_t, uint32_t,
                                          const uint8_t *, size_t)) {
  tcp_handler = handler;
}

void ipv4_set_icmp_handler(void (*handler)(uint32_t, uint32_t,
                                           const uint8_t *, size_t)) {
  icmp_handler = handler;
}
