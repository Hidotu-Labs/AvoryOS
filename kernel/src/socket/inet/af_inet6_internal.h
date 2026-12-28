/* Shared by af_inet6.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SOCKET_INET_AF_INET6_INTERNAL_H
#define SRC_SOCKET_INET_AF_INET6_INTERNAL_H

#include <ascension/socket/af_inet6.h>
#include "apic/lapic_timer.h"
#include "lib/string.h"
#include "lock/spinlock.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vmm.h>
#include "net/ipv6.h"
#include "net/tcp.h"
#include "net/udp.h"
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <ascension/socket/epoll.h>
#include <ascension/socket/socket.h>
#include <ascension/socket/socket_internal.h>
#include "arch/uaccess.h"

#define UDP6_MAX 16
#define UDP6_QUEUE 64
#define UDP6_PAYLOAD 65527

struct udp6_packet {
  uint8_t source[16];
  uint16_t port, length;
  uint8_t data[];
};

struct inet6_sock {
  socket_t *parent;
  bool used, bound, connected;
  bool v6only;
  int rcvtimeo_ms;     /* SO_RCVTIMEO */
  int sndtimeo_ms;     /* SO_SNDTIMEO, TCP */
  bool dont_fragment;  /* IPV6_DONTFRAG, or IPV6_MTU_DISCOVER */
  bool dont_fragment4; /* IP_MTU_DISCOVER, for IPv4-mapped destinations */
  struct udp_socket *udp4;
  uint8_t local[16], remote[16];
  uint16_t local_port, remote_port;
  uint32_t scope_id;
  struct udp6_packet *queue[UDP6_QUEUE];
  uint32_t head, tail;
  size_t queued_bytes;
  wait_queue_t wait;
  struct tcp_tcb *tcp;
  bool heap_allocated;
  /* TCP options */
  bool tcp_nodelay;
  bool tcp_keepalive;
  int keepidle_s, keepintvl_s, keepcnt;
  int linger_seconds;
  bool shut_wr;
};

extern struct inet6_sock *af_inet6_udp6[UDP6_MAX];
extern spinlock_t udp6_lock;
bool zero_addr(const uint8_t a[16]);
int inet6_bind(socket_t *sock, struct sockaddr *addr, int len);
int inet6_connect(socket_t *sock, struct sockaddr *addr, int len);
ssize_t inet6_sendto(socket_t *sock, const void *buf, size_t len,
                            int flags, struct sockaddr *dest, int addrlen);
void udp4_input(struct udp_socket *u, uint32_t ip, uint16_t port,
                        const uint8_t *payload, uint16_t length);

static inline uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline bool same_addr(const uint8_t a[16], const uint8_t b[16]) {
  return memcmp(a, b, 16) == 0;
}
static inline uint32_t sum_bytes(uint32_t sum, const uint8_t *p, size_t n) {
  while (n > 1) { sum += get16(p); p += 2; n -= 2; }
  if (n) sum += (uint16_t)p[0] << 8;
  return sum;
}
static inline uint16_t udp6_checksum(const uint8_t src[16], const uint8_t dst[16],
                              const uint8_t *segment, size_t length) {
  uint32_t sum = sum_bytes(0, src, 16);
  sum = sum_bytes(sum, dst, 16);
  sum += (uint32_t)(length >> 16) + (uint16_t)length + IPPROTO_UDP;
  sum = sum_bytes(sum, segment, length);
  while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
  return (uint16_t)~sum;
}

#endif
