#include "af_netlink_internal.h"

struct list_head netlink_sockets;
spinlock_t netlink_lock;
static uint64_t uevent_seqnum;
genl_nl80211_rx_fn genl_nl80211_handler;

void netlink_genl_register_nl80211(genl_nl80211_rx_fn handler) {
  __atomic_store_n(&genl_nl80211_handler, handler, __ATOMIC_RELEASE);
}

int netlink_genl_unicast(void *nsk_ptr, const void *msg, size_t len) {
  netlink_sock_t *nsk = (netlink_sock_t *)nsk_ptr;
  if (!nsk || !msg || !len)
    return -22;
  int err = route_queue(nsk, msg, len);
  if (err)
    return err;
  socket_wake(nsk->parent);
  if (nsk->parent->node)
    epoll_notify_event(nsk->parent->node, EPOLLIN);
  return 0;
}

void netlink_genl_multicast(uint32_t group_id, const void *msg, size_t len) {
  if (group_id < 1 || group_id > 32 || !msg || !len)
    return;
  uint32_t group_mask = 1u << (group_id - 1);
  spinlock_acquire(&netlink_lock);
  netlink_sock_t *receiver;
  list_for_each_entry(receiver, &netlink_sockets, list) {
    if (receiver->protocol != NETLINK_GENERIC)
      continue;
    if (!(receiver->groups & group_mask))
      continue;
    sk_buff_t *skb = alloc_skb(len);
    if (!skb)
      continue;
    memcpy(skb->data, msg, len);
    skb->len = len;
    skb->nl_portid = 0;
    skb->nl_groups = group_mask;
    skb_queue_tail(&receiver->recv_queue, skb);
    socket_wake(receiver->parent);
    if (receiver->parent->node)
      epoll_notify_event(receiver->parent->node, EPOLLIN);
  }
  spinlock_release(&netlink_lock);
}
uint64_t netlink_uevent_next_seqnum(void) {
  return __atomic_add_fetch(&uevent_seqnum, 1, __ATOMIC_RELAXED);
}

#define NLMSG_ERROR 2
#define NLM_F_CAPPED 0x100
#define RTMGRP_IPV4_IFADDR 0x10
#define RTMGRP_IPV4_ROUTE 0x40
#define IFLA_ADDRESS 1
#define IFLA_BROADCAST 2
#define IFLA_OPERSTATE 16
#define IFLA_STATS64 23
#define IFLA_CARRIER 33
#define IFA_BROADCAST 4
#define RTA_DST 1
#define RTA_SRC 2
#define RTA_PRIORITY 6
#define RTA_PREFSRC 7
#define IFF_BROADCAST 0x2
#define IFF_MULTICAST 0x1000
#define IFF_LOWER_UP 0x10000
#define ARPHRD_ETHER 1

/* Linux rtnl_link_stats64 order, including fields not tracked by our driver. */
struct rtnl_link_stats64_min {
  uint64_t rx_packets, tx_packets, rx_bytes, tx_bytes;
  uint64_t rx_errors, tx_errors, rx_dropped, tx_dropped;
  uint64_t multicast, collisions;
  uint64_t rx_length_errors, rx_over_errors, rx_crc_errors, rx_frame_errors;
  uint64_t rx_fifo_errors, rx_missed_errors;
  uint64_t tx_aborted_errors, tx_carrier_errors, tx_fifo_errors;
  uint64_t tx_heartbeat_errors, tx_window_errors;
  uint64_t rx_compressed, tx_compressed, rx_nohandler, rx_otherhost_dropped;
};

size_t route_attr(uint8_t *msg, size_t pos, size_t cap, uint16_t type,
                         const void *data, size_t len) {
  size_t total = sizeof(struct rtattr_min) + len, aligned = NL_ALIGN(total);
  if (pos + aligned > cap) return pos;
  struct rtattr_min *a = (struct rtattr_min *)(msg + pos);
  a->len = (uint16_t)total; a->type = type;
  memcpy(a + 1, data, len);
  if (aligned > total) memset(msg + pos + total, 0, aligned - total);
  return pos + aligned;
}

int netlink_reply_error(netlink_sock_t *nsk,
                               const struct nlmsghdr_min *request, int error) {
  struct {
    struct nlmsghdr_min header;
    int32_t error;
    struct nlmsghdr_min request;
  } reply = {
    .header = {
      .nlmsg_len = sizeof(reply),
      .nlmsg_type = NLMSG_ERROR,
      .nlmsg_flags = NLM_F_CAPPED,
      .nlmsg_seq = request->nlmsg_seq,
      .nlmsg_pid = (uint32_t)nsk->portid,
    },
    .error = error,
    .request = *request,
  };
  int result = route_queue(nsk, &reply, sizeof(reply));
  if (result)
    return result;
  socket_wake(nsk->parent);
  if (nsk->parent->node)
    epoll_notify_event(nsk->parent->node, EPOLLIN);
  return 0;
}

static uint8_t ipv4_prefix(uint32_t mask) {
  uint8_t bits = 0;
  while (mask & 0x80000000U) { bits++; mask <<= 1; }
  return bits;
}

static void ipv4_bytes(uint8_t out[4], uint32_t ip) {
  out[0] = ip >> 24; out[1] = ip >> 16; out[2] = ip >> 8; out[3] = ip;
}

size_t route_build_link(uint8_t msg[512], uint32_t seq, uint32_t pid,
                               uint16_t flags, const struct net_device *dev) {
  memset(msg, 0, 512);
  struct nlmsghdr_min *h = (struct nlmsghdr_min *)msg;
  struct ifinfomsg_min *i = (struct ifinfomsg_min *)(h + 1);
  h->nlmsg_type = RTM_NEWLINK; h->nlmsg_flags = flags; h->nlmsg_seq = seq; h->nlmsg_pid = pid;
  i->type = ARPHRD_ETHER;
  uint8_t carrier = dev->ops && dev->ops->link_up && dev->ops->link_up((struct net_device *)dev);
  i->index = 2; i->flags = IFF_UP | IFF_BROADCAST | IFF_MULTICAST;
  if (carrier)
    i->flags |= IFF_RUNNING | IFF_LOWER_UP;
  i->change = 0xffffffffU;
  size_t pos = sizeof(*h) + sizeof(*i);
  pos = route_attr(msg, pos, 512, IFLA_IFNAME, dev->name, strlen(dev->name) + 1);
  uint32_t mtu = dev->mtu; /* IFLA_MTU is u32 even though the NIC stores u16. */
  pos = route_attr(msg, pos, 512, IFLA_MTU, &mtu, sizeof(mtu));
  pos = route_attr(msg, pos, 512, IFLA_ADDRESS, dev->mac, 6);
  const uint8_t broadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  pos = route_attr(msg, pos, 512, IFLA_BROADCAST, broadcast, sizeof(broadcast));
  pos = route_attr(msg, pos, 512, IFLA_CARRIER, &carrier, sizeof(carrier));
  uint8_t operstate = carrier ? 6 /* IF_OPER_UP */ : 2 /* IF_OPER_DOWN */;
  pos = route_attr(msg, pos, 512, IFLA_OPERSTATE, &operstate, sizeof(operstate));
  struct rtnl_link_stats64_min stats = {0};
  /* Take fresh counters for every request. NetworkManager polls these to
   * publish Device.Statistics; sysfs's boot-time snapshot cannot serve it. */
#define COPY_STAT(field) stats.field = __atomic_load_n(&dev->stats.field, __ATOMIC_RELAXED)
  COPY_STAT(rx_packets); COPY_STAT(tx_packets);
  COPY_STAT(rx_bytes); COPY_STAT(tx_bytes);
  COPY_STAT(rx_errors); COPY_STAT(tx_errors);
  COPY_STAT(rx_dropped); COPY_STAT(tx_dropped);
#undef COPY_STAT
  pos = route_attr(msg, pos, 512, IFLA_STATS64, &stats, sizeof(stats));
  h->nlmsg_len = pos; return pos;
}

void netlink_notify_link(struct net_device *dev) {
  /* Routing/netlink currently exports only the one configured default NIC. */
  struct net_device *current = net_device_default_acquire();
  if (!dev || dev != current || !dev->registered) {
    net_device_put(current);
    return;
  }
  uint8_t msg[512];
  size_t len = route_build_link(msg, 0, 0, 0, dev);
  net_device_put(current);
  netlink_broadcast(NETLINK_ROUTE, 1 /* RTMGRP_LINK */, msg, len);
}

size_t route_build_address(uint8_t msg[128], uint16_t type, uint16_t flags,
                                  uint32_t seq, uint32_t pid, const char *name,
                                  uint32_t address, uint32_t mask) {
  uint8_t ip[4], broadcast[4];
  memset(msg, 0, 128);
  ipv4_bytes(ip, address); ipv4_bytes(broadcast, address | ~mask);
  struct nlmsghdr_min *h = (struct nlmsghdr_min *)msg;
  struct ifaddrmsg_min *i = (struct ifaddrmsg_min *)(h + 1);
  h->nlmsg_type = type; h->nlmsg_flags = flags; h->nlmsg_seq = seq; h->nlmsg_pid = pid;
  i->family = 2; i->prefixlen = ipv4_prefix(mask); i->index = 2;
  size_t pos = sizeof(*h) + sizeof(*i);
  pos = route_attr(msg, pos, 128, IFA_ADDRESS, ip, 4);
  pos = route_attr(msg, pos, 128, IFA_LOCAL, ip, 4);
  pos = route_attr(msg, pos, 128, IFA_LABEL, name, strlen(name) + 1);
  pos = route_attr(msg, pos, 128, IFA_BROADCAST, broadcast, 4);
  uint32_t address_flags = i->flags;
  pos = route_attr(msg, pos, 128, IFA_FLAGS, &address_flags, sizeof(address_flags));
  h->nlmsg_len = pos;
  return pos;
}

size_t route_build_default(uint8_t msg[128], uint16_t type, uint16_t flags,
                                  uint32_t seq, uint32_t pid,
                                  uint32_t gateway, uint32_t prefsrc) {
  uint8_t gw[4], src[4];
  memset(msg, 0, 128);
  ipv4_bytes(gw, gateway); ipv4_bytes(src, prefsrc);
  struct nlmsghdr_min *h = (struct nlmsghdr_min *)msg;
  struct rtmsg_min *r = (struct rtmsg_min *)(h + 1);
  h->nlmsg_type = type; h->nlmsg_flags = flags; h->nlmsg_seq = seq; h->nlmsg_pid = pid;
  r->rtm_family = 2; // AF_INET
  r->rtm_dst_len = 0; // Default route 0.0.0.0/0
  r->rtm_table = RT_TABLE_MAIN;
  r->rtm_protocol = 3; // RTPROT_BOOT
  r->rtm_scope = 0; // RT_SCOPE_UNIVERSE
  r->rtm_type = 1; // RTN_UNICAST
  uint32_t oif = 2;
  uint32_t table = RT_TABLE_MAIN;
  size_t pos = sizeof(*h) + sizeof(*r);
  pos = route_attr(msg, pos, 128, RTA_GATEWAY, gw, 4);
  pos = route_attr(msg, pos, 128, RTA_OIF, &oif, sizeof(oif));
  if (prefsrc)
    pos = route_attr(msg, pos, 128, RTA_PREFSRC, src, 4);
  pos = route_attr(msg, pos, 128, RTA_TABLE, &table, sizeof(table));
  h->nlmsg_len = pos;
  return pos;
}

void netlink_notify_ipv4_config(const struct ipv4_config *before,
                                const struct ipv4_config *after) {
  bool address_changed = before->address != after->address ||
                         before->netmask != after->netmask;
  bool route_changed = before->gateway != after->gateway ||
                       before->address != after->address;
  if (!address_changed && !route_changed)
    return;
  struct net_device *dev = net_device_default_acquire();
  if (!dev)
    return;
  char name[sizeof(dev->name)];
  memcpy(name, dev->name, sizeof(name));
  net_device_put(dev);

  uint8_t msg[128];
  if (route_changed && before->gateway) {
    size_t len = route_build_default(msg, RTM_DELROUTE, 0, 0, 0,
                                     before->gateway, before->address);
    netlink_broadcast(NETLINK_ROUTE, RTMGRP_IPV4_ROUTE, msg, len);
  }
  if (address_changed && before->address) {
    size_t len = route_build_address(msg, RTM_DELADDR, 0, 0, 0, name,
                                     before->address, before->netmask);
    netlink_broadcast(NETLINK_ROUTE, RTMGRP_IPV4_IFADDR, msg, len);
  }
  if (address_changed && after->address) {
    size_t len = route_build_address(msg, RTM_NEWADDR, 0, 0, 0, name,
                                     after->address, after->netmask);
    netlink_broadcast(NETLINK_ROUTE, RTMGRP_IPV4_IFADDR, msg, len);
  }
  if (route_changed && after->gateway) {
    size_t len = route_build_default(msg, RTM_NEWROUTE, 0, 0, 0,
                                     after->gateway, after->address);
    netlink_broadcast(NETLINK_ROUTE, RTMGRP_IPV4_ROUTE, msg, len);
  }
}

// Append a null-terminated field to uevent buffer, return new position
static size_t ue_append(char *buf, size_t pos, const char *str) {
  size_t len = strlen(str);
  memcpy(buf + pos, str, len + 1); // copy including null
  return pos + len + 1;
}

void netlink_broadcast(int protocol, uint32_t group, const void *data,
                       size_t len) {
  spinlock_acquire(&netlink_lock);
  netlink_sock_t *nsk;
  list_for_each_entry(nsk, &netlink_sockets, list) {
    if (!nsk->parent->net_ns && nsk->protocol == protocol && (nsk->groups & group)) {
      sk_buff_t *skb = alloc_skb(len);
      if (skb) {
        memcpy(skb->data, data, len);
        skb->len = len;
        skb->nl_groups = group;
        skb_queue_tail(&nsk->recv_queue, skb);
        socket_wake(nsk->parent);
        if (nsk->parent->node)
          epoll_notify_event(nsk->parent->node, EPOLLIN);
      }
    }
  }
  spinlock_release(&netlink_lock);
}

void netlink_broadcast_drm_hotplug(const char *devpath, uint32_t connector) {
  if (!devpath || strlen(devpath) > 160) return;
  char event[512], field[192];
  size_t pos = 0;
  snprintf(field, sizeof(field), "change@%s", devpath);
  pos = ue_append(event, pos, field);
  pos = ue_append(event, pos, "ACTION=change");
  snprintf(field, sizeof(field), "DEVPATH=%s", devpath);
  pos = ue_append(event, pos, field);
  pos = ue_append(event, pos, "SUBSYSTEM=drm");
  pos = ue_append(event, pos, "DEVTYPE=drm_connector");
  pos = ue_append(event, pos, "HOTPLUG=1");
  snprintf(field, sizeof(field), "CONNECTOR=HDMI-A-%u", connector);
  pos = ue_append(event, pos, field);
  snprintf(field, sizeof(field), "SEQNUM=%llu",
           (unsigned long long)netlink_uevent_next_seqnum());
  pos = ue_append(event, pos, field);
  netlink_broadcast(NETLINK_KOBJECT_UEVENT, 1, event, pos);
}

// AF_NETLINK Operations

int netlink_bind(socket_t *sock, struct sockaddr *addr, int addrlen) {
  if (addrlen < (int)sizeof(struct sockaddr_nl))
    return -22; // EINVAL
  struct sockaddr_nl *nl = (struct sockaddr_nl *)addr;
  if (nl->nl_family != AF_NETLINK)
    return -97; // EAFNOSUPPORT

  netlink_sock_t *nsk = (netlink_sock_t *)sock->sk;
  static uint32_t next_auto_portid = UINT32_MAX;
  struct thread *t = sched_get_current();
  uint32_t candidate = nl->nl_pid ? nl->nl_pid :
      nsk->portid ? (uint32_t)nsk->portid : t ? (t->tgid ? t->tgid : t->tid) : 1;
  spinlock_acquire(&netlink_lock);
  for (;;) {
    bool collision = false;
    netlink_sock_t *other;
    list_for_each_entry(other, &netlink_sockets, list) {
      if (other != nsk && other->parent->net_ns == sock->net_ns && other->protocol == nsk->protocol &&
          other->portid == candidate) { collision = true; break; }
    }
    if (!collision) break;
    if (nl->nl_pid) { spinlock_release(&netlink_lock); return -98; }
    candidate = next_auto_portid--;
    if (!candidate) { spinlock_release(&netlink_lock); return -98; }
  }
  nsk->portid = candidate;
  nsk->groups = nl->nl_groups;
  spinlock_release(&netlink_lock);

  klog_debugf("[NETLINK] bind port=%llu groups=%u\n",
        (unsigned long long)nsk->portid, nsk->groups);

  return 0;
}

int netlink_getsockname(socket_t *sock, struct sockaddr *addr,
                               int *addrlen) {
  if (*addrlen < (int)sizeof(struct sockaddr_nl))
    return -22;
  netlink_sock_t *nsk = (netlink_sock_t *)sock->sk;

  struct sockaddr_nl nl;
  memset(&nl, 0, sizeof(nl));
  nl.nl_family = AF_NETLINK;
  nl.nl_pid = (uint32_t)nsk->portid;
  nl.nl_groups = nsk->groups;

  memcpy(addr, &nl, sizeof(nl));
  *addrlen = sizeof(nl);
  return 0;
}

int netlink_setsockopt(socket_t *sock, int level, int optname,
                              const void *optval, int optlen) {
  if (!sock || !sock->sk)
    return -22;
  netlink_sock_t *nsk = (netlink_sock_t *)sock->sk;

  if (level == SOL_NETLINK) {
    switch (optname) {
    case NETLINK_PKTINFO: {
      int enabled;
      if (optlen < (int)sizeof(enabled)) return -22;
      if (copy_from_user(&enabled, optval, sizeof(enabled))) return -14;
      nsk->pktinfo = enabled != 0;
      return 0;
    }
    case NETLINK_EXT_ACK: {
      int enabled;
      if (optlen < (int)sizeof(enabled)) return -22;
      if (copy_from_user(&enabled, optval, sizeof(enabled))) return -14;
      nsk->ext_ack = enabled != 0;
      return 0;
    }
    case NETLINK_NO_ENOBUFS: {
      int enabled;
      if (optlen < (int)sizeof(enabled)) return -22;
      if (copy_from_user(&enabled, optval, sizeof(enabled))) return -14;
      nsk->no_enobufs = enabled != 0;
      return 0;
    }
    case NETLINK_ADD_MEMBERSHIP: {
      int group = 0;
      if (optlen < (int)sizeof(group))
        return -22;
      if (copy_from_user(&group, optval, sizeof(group)))
        return -14;

      if (group < 1 || group > 32) return -22;
      uint32_t group_mask = (1u << (group - 1));
      nsk->groups |= group_mask;

      return 0;
    }
    case NETLINK_DROP_MEMBERSHIP: {
      int group = 0;
      if (optlen < (int)sizeof(group))
        return -22;
      if (copy_from_user(&group, optval, sizeof(group)))
        return -14;
      if (group < 1 || group > 32) return -22;
      uint32_t group_mask = (1u << (group - 1));
      nsk->groups &= ~group_mask;
      return 0;
    }
    }
  } else if (level == SOL_SOCKET) {
    switch (optname) {
    case SO_KEEPALIVE: {
      int enabled;
      if (optlen < (int)sizeof(enabled)) return -22;
      if (copy_from_user(&enabled, optval, sizeof(enabled))) return -14;
      nsk->keepalive = enabled != 0;
      return 0;
    }
    case SO_PASSCRED:
      if (optlen >= (int)sizeof(int)) {
        int enabled = 0;
        if (copy_from_user(&enabled, optval, sizeof(enabled)))
          return -14;
        nsk->passcred = (enabled != 0);
      } else {
        nsk->passcred = true;
      }
      return 0;
    case 26: // SO_ATTACH_FILTER

      return 0; // Stub success
    case 2:     // SO_REUSEADDR
      return 0;
    case 7:     // SO_SNDBUF
    case 8:     // SO_RCVBUF
    case 32:    // SO_SNDBUFFORCE
    case 33:    // SO_RCVBUFFORCE
      return 0;
    }
  }

  return -92; // ENOPROTOOPT
}
