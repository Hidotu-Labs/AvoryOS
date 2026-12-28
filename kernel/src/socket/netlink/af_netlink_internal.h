/* Shared by af_netlink.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SOCKET_NETLINK_AF_NETLINK_INTERNAL_H
#define SRC_SOCKET_NETLINK_AF_NETLINK_INTERNAL_H

#include <ascension/sched/net_namespace.h>
#include <ascension/sched/capability.h>
#include <ascension/socket/af_netlink.h>
#include <ascension/socket/genl_bridge.h>
#include "../../console/klog.h"
#include <ascension/fs/sysfs.h>
#include "../../lib/string.h"
#include "../../net/core.h"
#include "../../net/ipv4.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/socket/epoll.h>
#include <ascension/socket/socket.h>
#include <ascension/socket/socket_internal.h>
#include "../../include/arch/uaccess.h"
#include "../../net/ipv6.h"

struct nlmsghdr_min {
  uint32_t nlmsg_len;
  uint16_t nlmsg_type;
  uint16_t nlmsg_flags;
  uint32_t nlmsg_seq;
  uint32_t nlmsg_pid;
};
#define NLM_F_MULTI 2

#define RTM_NEWLINK 16
#define RTM_NEWADDR 20
#define RTM_DELADDR 21
#define RTM_NEWROUTE 24
#define RTM_DELROUTE 25
#define IFLA_IFNAME 3
#define IFLA_MTU 4
#define IFA_ADDRESS 1
#define IFA_LOCAL 2
#define IFA_LABEL 3
#define IFA_FLAGS 8
#define RTA_OIF 4
#define RTA_GATEWAY 5
#define RTA_TABLE 15
#define RT_TABLE_MAIN 254
#define IFF_UP 0x1
#define IFF_LOOPBACK 0x8
#define IFF_RUNNING 0x40
#define NL_ALIGN(n) (((n) + 3U) & ~3U)

struct ifinfomsg_min {
  uint8_t family, pad; uint16_t type; int32_t index;
  uint32_t flags, change;
};
struct ifaddrmsg_min {
  uint8_t family, prefixlen, flags, scope; uint32_t index;
};
struct rtmsg_min {
  uint8_t rtm_family, rtm_dst_len, rtm_src_len, rtm_tos;
  uint8_t rtm_table, rtm_protocol, rtm_scope, rtm_type;
  uint32_t rtm_flags;
};
struct rtattr_min { uint16_t len, type; };

static int route_queue(netlink_sock_t *nsk, const void *data, size_t len);

extern struct list_head netlink_sockets;
extern spinlock_t netlink_lock;
extern genl_nl80211_rx_fn genl_nl80211_handler;
size_t route_attr(uint8_t *msg, size_t pos, size_t cap, uint16_t type,
                         const void *data, size_t len);
int netlink_reply_error(netlink_sock_t *nsk,
                               const struct nlmsghdr_min *request, int error);
size_t route_build_link(uint8_t msg[512], uint32_t seq, uint32_t pid,
                               uint16_t flags, const struct net_device *dev);
size_t route_build_address(uint8_t msg[128], uint16_t type, uint16_t flags,
                                  uint32_t seq, uint32_t pid, const char *name,
                                  uint32_t address, uint32_t mask);
size_t route_build_default(uint8_t msg[128], uint16_t type, uint16_t flags,
                                  uint32_t seq, uint32_t pid,
                                  uint32_t gateway, uint32_t prefsrc);
int netlink_bind(socket_t *sock, struct sockaddr *addr, int addrlen);
int netlink_getsockname(socket_t *sock, struct sockaddr *addr,
                               int *addrlen);
int netlink_setsockopt(socket_t *sock, int level, int optname,
                              const void *optval, int optlen);

static inline int route_queue(netlink_sock_t *nsk, const void *data, size_t len) {
  sk_buff_t *skb = alloc_skb(len);
  if (!skb) return -12;
  memcpy(skb->data, data, len); skb->len = len;
  skb_queue_tail(&nsk->recv_queue, skb);
  return 0;
}

#endif
