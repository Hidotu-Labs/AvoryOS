/* Shared by ipv4.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_NET_IPV4_INTERNAL_H
#define SRC_NET_IPV4_INTERNAL_H

#include "net/ipv4.h"
#include "apic/lapic_timer.h"
#include "console/klog.h"
#include "hal/hal.h"
#include "lib/string.h"
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>
#include "net/core.h"
#include "net/ipv6.h"
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <ascension/socket/af_netlink.h>
#include <stddef.h>
#include <stdint.h>
#define ARP_OP_REQUEST 1
#define ARP_CACHE_SIZE 64
#define ARP_WAIT_BUCKETS 16

struct eth_header {
  uint8_t destination[6];
  uint8_t source[6];
  uint16_t type;
} __attribute__((packed));

struct ipv4_header {
  uint8_t version_ihl;
  uint8_t dscp_ecn;
  uint16_t total_length;
  uint16_t identification;
  uint16_t flags_fragment;
  uint8_t ttl;
  uint8_t protocol;
  uint16_t checksum;
  uint8_t source[4];
  uint8_t destination[4];
} __attribute__((packed));

enum arp_state { ARP_FREE, ARP_INCOMPLETE, ARP_REACHABLE };
struct arp_entry {
  uint32_t ip;
  uint8_t mac[6];
  enum arp_state state;
  uint8_t retries;
  uint64_t updated;
};

struct rust_udp_header {
  uint16_t src_port;
  uint16_t dst_port;
  uint16_t udp_len;
  uint16_t payload_len;
};

struct rust_arp_parsed {
  uint16_t operation;
  uint8_t sender_mac[6];
  uint32_t sender_ip;
  uint32_t target_ip;
  bool address_conflict;
};

struct rust_ipv4_parsed {
  uint32_t src_ip;
  uint32_t dst_ip;
  size_t header_len;
  size_t total_len;
  uint16_t frag;
  uint8_t protocol;
  bool is_fragment;
};

struct rust_eth_ingress {
  int kind;
  uint8_t eth_src_mac[6];
  size_t payload_offset;
  size_t payload_len;
  struct rust_arp_parsed arp;
  struct rust_ipv4_parsed ipv4;
};

extern bool rust_udp_parse_v4(uint32_t src_ip, uint32_t dst_ip,
                              const uint8_t *seg, size_t len,
                              struct rust_udp_header *out);

extern int rust_net_parse_ethernet_frame(const uint8_t *frame, size_t len,
                                         const uint8_t device_mac[6],
                                         uint32_t local_ip,
                                         struct rust_eth_ingress *out);

extern struct ipv4_config ipv4_config;
extern struct arp_entry arp_cache[ARP_CACHE_SIZE];
extern spinlock_t arp_lock;
extern wait_queue_t arp_wait[ARP_WAIT_BUCKETS];
extern volatile bool address_conflict;
uint16_t ipv4_checksum(const void *data, size_t length);
struct arp_entry *arp_get_slot_locked(uint32_t ip);
int arp_send(uint16_t operation, const uint8_t destination_mac[6],
                    uint32_t target_ip, const uint8_t target_mac[6]);
int ipv4_send_tos(uint32_t destination, uint8_t protocol, uint8_t tos,
                         const void *payload, size_t payload_length);

static inline uint16_t be16(uint16_t value) {
  return (uint16_t)((value << 8) | (value >> 8));
}
static inline void put_ip(uint8_t out[4], uint32_t ip) {
  out[0] = (uint8_t)(ip >> 24);
  out[1] = (uint8_t)(ip >> 16);
  out[2] = (uint8_t)(ip >> 8);
  out[3] = (uint8_t)ip;
}

static inline wait_queue_t *arp_wait_queue(uint32_t ip) {
  return &arp_wait[ip & (ARP_WAIT_BUCKETS - 1)];
}

#endif
