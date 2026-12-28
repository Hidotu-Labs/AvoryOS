#include "af_netlink_internal.h"
#define NLMSG_DONE 3

#define GENL_ID_CTRL 16
#define CTRL_CMD_GETFAMILY 3
#define RTM_GETLINK 18
#define RTM_SETLINK 19
#define RTM_GETADDR 22
#define RTM_GETROUTE 26
#define ARPHRD_LOOPBACK 772

static int route_loopback_link(netlink_sock_t *nsk, uint32_t seq, uint32_t pid) {
  uint8_t msg[128]; memset(msg, 0, sizeof(msg));
  struct nlmsghdr_min *h = (struct nlmsghdr_min *)msg;
  struct ifinfomsg_min *i = (struct ifinfomsg_min *)(h + 1);
  h->nlmsg_type = RTM_NEWLINK; h->nlmsg_flags = NLM_F_MULTI; h->nlmsg_seq = seq; h->nlmsg_pid = pid;
  i->type = ARPHRD_LOOPBACK;
  i->index = 1; i->flags = nsk->parent->net_ns ? __atomic_load_n(&nsk->parent->net_ns->loopback_flags, __ATOMIC_ACQUIRE) : IFF_UP | IFF_LOOPBACK | IFF_RUNNING;
  i->change = 0xffffffffU;
  size_t pos = sizeof(*h) + sizeof(*i);
  pos = route_attr(msg, pos, sizeof(msg), IFLA_IFNAME, "lo", 3);
  uint32_t mtu = 65536;
  pos = route_attr(msg, pos, sizeof(msg), IFLA_MTU, &mtu, sizeof(mtu));
  h->nlmsg_len = pos; return route_queue(nsk, msg, pos);
}

static int route_loopback_addr(netlink_sock_t *nsk, uint32_t seq, uint32_t pid) {
  uint8_t msg[128], ip[4] = {127, 0, 0, 1}; memset(msg, 0, sizeof(msg));
  struct nlmsghdr_min *h = (struct nlmsghdr_min *)msg;
  struct ifaddrmsg_min *i = (struct ifaddrmsg_min *)(h + 1);
  h->nlmsg_type = RTM_NEWADDR; h->nlmsg_flags = NLM_F_MULTI; h->nlmsg_seq = seq; h->nlmsg_pid = pid;
  i->family = 2; i->prefixlen = 8; i->index = 1; i->scope = 254; // RT_SCOPE_HOST
  size_t pos = sizeof(*h) + sizeof(*i);
  pos = route_attr(msg, pos, sizeof(msg), IFA_ADDRESS, ip, 4);
  pos = route_attr(msg, pos, sizeof(msg), IFA_LOCAL, ip, 4);
  pos = route_attr(msg, pos, sizeof(msg), IFA_LABEL, "lo", 3);
  uint32_t address_flags = i->flags;
  pos = route_attr(msg, pos, sizeof(msg), IFA_FLAGS, &address_flags, sizeof(address_flags));
  h->nlmsg_len = pos; return route_queue(nsk, msg, pos);
}

static int route_address6(netlink_sock_t *nsk, uint32_t seq, uint32_t pid, const uint8_t ip[16]) {
  uint8_t msg[128]; memset(msg, 0, sizeof(msg));
  struct nlmsghdr_min *h = (struct nlmsghdr_min *)msg;
  struct ifaddrmsg_min *i = (struct ifaddrmsg_min *)(h + 1);
  h->nlmsg_type = RTM_NEWADDR; h->nlmsg_flags = NLM_F_MULTI; h->nlmsg_seq = seq; h->nlmsg_pid = pid;
  i->family = 10; // AF_INET6
  i->prefixlen = 64; i->index = 2; i->scope = 253; // RT_SCOPE_LINK
  size_t pos = sizeof(*h) + sizeof(*i);
  pos = route_attr(msg, pos, sizeof(msg), IFA_ADDRESS, ip, 16);
  pos = route_attr(msg, pos, sizeof(msg), IFA_LOCAL, ip, 16);
  uint32_t address_flags = i->flags;
  pos = route_attr(msg, pos, sizeof(msg), IFA_FLAGS, &address_flags, sizeof(address_flags));
  h->nlmsg_len = pos; return route_queue(nsk, msg, pos);
}

static int netlink_getsockopt(socket_t *sock, int level, int optname,
                              void *optval, int *optlen) {
  if (!sock || !sock->sk) return -22;
  netlink_sock_t *nsk = (netlink_sock_t *)sock->sk;
  int value;
  if (level == SOL_NETLINK && optname == NETLINK_LIST_MEMBERSHIPS) {
    int length;
    if (copy_from_user(&length, optlen, sizeof(length))) return -14;
    if (length < 0) return -22;
    if (length >= (int)sizeof(nsk->groups) &&
        copy_to_user(optval, &nsk->groups, sizeof(nsk->groups))) return -14;
    length = sizeof(nsk->groups);
    return copy_to_user(optlen, &length, sizeof(length)) ? -14 : 0;
  }
  if (level == SOL_NETLINK && optname == NETLINK_EXT_ACK) {
    value = nsk->ext_ack;
  } else if (level == SOL_NETLINK && optname == NETLINK_PKTINFO) {
    value = nsk->pktinfo;
  } else if (level == SOL_NETLINK && optname == NETLINK_NO_ENOBUFS) {
    value = nsk->no_enobufs;
  } else if (level == SOL_SOCKET) {
    switch (optname) {
    case SO_KEEPALIVE: value = nsk->keepalive; break;
    case SO_PASSCRED: value = nsk->passcred; break;
    default: return -92;
    }
  } else {
    return -92;
  }
  int len;
  if (copy_from_user(&len, optlen, sizeof(len))) return -14;
  if (len < 0) return -22;
  if (len > (int)sizeof(value)) len = sizeof(value);
  if (len && copy_to_user(optval, &value, len)) return -14;
  if (copy_to_user(optlen, &len, sizeof(len))) return -14;
  return 0;
}

struct netlink_sender { uint32_t pid, uid, gid, groups; };
static ssize_t netlink_recvfrom_full(socket_t *sock, void *buf, size_t len,
                                int flags, struct sockaddr *src_addr,
                                int *addrlen, struct netlink_sender *sender) {
  if (!sock || !sock->sk)
    return -22;
  netlink_sock_t *nsk = (netlink_sock_t *)sock->sk;

  spinlock_acquire(&nsk->recv_queue.lock);
  while (nsk->recv_queue.head == NULL) {
    if (sock->flags & SOCK_NONBLOCK || (flags & MSG_DONTWAIT)) {
      spinlock_release(&nsk->recv_queue.lock);
      return -11; // EAGAIN
    }
    /* Race-free wait: BLOCKED+add while holding recv_queue.lock, recheck
     * before parking. socket_wait() alone would lose a wake between the
     * empty check and the add. */
    struct thread *cur = sched_get_current();
    wait_queue_entry_t nle = {.thread = cur, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};
    if (cur)
      cur->state = THREAD_BLOCKED;
    if (sock->wait_queue)
      wait_queue_add((wait_queue_t *)sock->wait_queue, &nle);
    if (nsk->recv_queue.head != NULL) {
      if (cur)
        cur->state = THREAD_RUNNING;
      if (sock->wait_queue)
        wait_queue_remove((wait_queue_t *)sock->wait_queue, &nle);
      if (cur)
        cur->state = THREAD_RUNNING;
      continue;
    }
    spinlock_release(&nsk->recv_queue.lock);
    sched_yield();
    if (sock->wait_queue)
      wait_queue_remove((wait_queue_t *)sock->wait_queue, &nle);
    if (cur)
      cur->state = THREAD_RUNNING;
    if (cur && thread_has_pending_signal(cur))
      return -4; // EINTR
    spinlock_acquire(&nsk->recv_queue.lock);
  }

  // Manual dequeue while holding lock
  sk_buff_t *skb = nsk->recv_queue.head;
  if (skb && !(flags & MSG_PEEK)) {
    nsk->recv_queue.head = skb->next;
    if (!nsk->recv_queue.head)
      nsk->recv_queue.tail = NULL;
    skb->next = NULL;
    nsk->recv_queue.len--;
  }
  spinlock_release(&nsk->recv_queue.lock);

  if (!skb)
    return -11; // EAGAIN

  size_t to_copy = (len < skb->len) ? len : skb->len;
  if (to_copy)
    memcpy(buf, skb->data, to_copy);

  if (src_addr && addrlen) {
    struct sockaddr_nl nl;
    memset(&nl, 0, sizeof(nl));
    nl.nl_family = AF_NETLINK;
    nl.nl_pid = skb->nl_portid;
    nl.nl_groups = skb->nl_groups;

    int copy_len = (*addrlen < (int)sizeof(nl)) ? *addrlen : (int)sizeof(nl);
    memcpy(src_addr, &nl, copy_len);
    *addrlen = sizeof(nl);
  }

  if (sender) {
    sender->pid = skb->nl_pid; sender->uid = skb->nl_uid; sender->gid = skb->nl_gid;
    sender->groups = skb->nl_groups;
  }
  ssize_t ret = (flags & MSG_TRUNC) ? (ssize_t)skb->len : (ssize_t)to_copy;
  if (!(flags & MSG_PEEK)) {
    free_skb(skb);
  }
  return ret;
}

static ssize_t netlink_recvfrom(socket_t *sock, void *buf, size_t len,
                                int flags, struct sockaddr *src_addr, int *addrlen) {
  return netlink_recvfrom_full(sock, buf, len, flags, src_addr, addrlen, NULL);
}

static ssize_t netlink_recv(socket_t *sock, void *buf, size_t len, int flags) {
  return netlink_recvfrom(sock, buf, len, flags, NULL, NULL);
}

static ssize_t netlink_sendto(socket_t *sock, const void *buf, size_t len,
                              int flags, struct sockaddr *dest_addr,
                              int addrlen) {
  (void)buf;
  (void)flags;
  (void)dest_addr;
  (void)addrlen;
  klog_debugf("[NETLINK] sendto len=%llu\n", (unsigned long long)len);

  netlink_sock_t *nsk = sock ? (netlink_sock_t *)sock->sk : NULL;
  if (!nsk)
    return -22; // EINVAL

  if (nsk->protocol == NETLINK_KOBJECT_UEVENT) {
    if (!dest_addr || addrlen < (int)sizeof(struct sockaddr_nl)) return -89;
    struct sockaddr_nl dest;
    memcpy(&dest, dest_addr, sizeof(dest));
    if (dest.nl_family != AF_NETLINK) return -22;
    struct thread *current = sched_get_current();
    bool uevent_admin = sock->net_ns
        ? (capability_has_init_ns(current, CAP_NET_ADMIN) ||
           (current && current->net_ns == sock->net_ns &&
            capability_has(current, CAP_NET_ADMIN)))
        : capability_has_init_ns(current, CAP_NET_ADMIN);
    // Group 1 is exclusively kernel events. Only root may publish processed
    // udev events to group 2; listeners receive the actual sender credentials.
    if ((dest.nl_groups & 1) || (dest.nl_groups && (!current || !uevent_admin)))
      return -1;
    if (!len || len > 1024 * 1024) return -90;
    void *payload = kmalloc(len);
    if (!payload) return -12;
    if (is_user_ptr((uint64_t)buf)) {
      if (copy_from_user(payload, buf, len)) { kfree(payload); return -14; }
    } else memcpy(payload, buf, len);
    spinlock_acquire(&netlink_lock);
    netlink_sock_t *receiver;
    list_for_each_entry(receiver, &netlink_sockets, list) {
      if (receiver->parent->net_ns != sock->net_ns || receiver->protocol != nsk->protocol || receiver == nsk) continue;
      if (dest.nl_groups ? !(receiver->groups & dest.nl_groups) :
                           receiver->portid != dest.nl_pid) continue;
      sk_buff_t *skb = alloc_skb(len);
      if (!skb) continue;
      memcpy(skb->data, payload, len); skb->len = len;
      skb->nl_portid = nsk->portid; skb->nl_groups = dest.nl_groups;
      skb->nl_pid = current ? current->tgid : 0;
      skb->nl_uid = current ? current->euid : 0;
      skb->nl_gid = current ? current->egid : 0;
      skb_queue_tail(&receiver->recv_queue, skb);
      socket_wake(receiver->parent);
      if (receiver->parent->node) epoll_notify_event(receiver->parent->node, EPOLLIN);
    }
    spinlock_release(&netlink_lock);
    kfree(payload);
    return len;
  }

  if (nsk->protocol == NETLINK_GENERIC) {
    struct {
      struct nlmsghdr_min header;
      uint8_t command, version;
      uint16_t reserved;
    } request;
    if (len < sizeof(request))
      return -22;
    if (is_user_ptr((uint64_t)buf)) {
      if (copy_from_user(&request, buf, sizeof(request)) != 0)
        return -14;
    } else {
      memcpy(&request, buf, sizeof(request));
    }
    if (request.header.nlmsg_len < sizeof(request) || request.header.nlmsg_len > len)
      return -22;

    genl_nl80211_rx_fn handler =
        __atomic_load_n(&genl_nl80211_handler, __ATOMIC_ACQUIRE);
    if (handler && len <= 8192) {
      uint8_t *kbuf = kmalloc(len);
      if (!kbuf)
        return -12;
      if (is_user_ptr((uint64_t)buf)) {
        if (copy_from_user(kbuf, buf, len) != 0) {
          kfree(kbuf);
          return -14;
        }
      } else {
        memcpy(kbuf, buf, len);
      }
      uint32_t reply_pid = nsk->portid ? (uint32_t)nsk->portid : request.header.nlmsg_pid;
      int handled = handler(nsk, reply_pid, kbuf, len);
      kfree(kbuf);
      if (handled >= 0)
        return (ssize_t)len;
      int err = netlink_reply_error(nsk, &request.header, handled);
      return err ? err : (ssize_t)len;
    }

    int status = request.header.nlmsg_type == GENL_ID_CTRL &&
                 request.command == CTRL_CMD_GETFAMILY ? -2 : -95;
    int error = netlink_reply_error(nsk, &request.header, status);
    if (error)
      return error;
    return (ssize_t)len;
  }

  /* Complete route dump requests with an empty multipart result.  This is a
   * valid netlink transaction and lets getifaddrs(3) return an empty list
   * until RTM_NEWLINK/RTM_NEWADDR records are implemented. */
  if (nsk->protocol == NETLINK_ROUTE) {
    if (!buf || len < sizeof(struct nlmsghdr_min))
      return -22; // EINVAL

    struct nlmsghdr_min request;
    if (is_user_ptr((uint64_t)buf)) {
      if (copy_from_user(&request, buf, sizeof(request)) != 0)
        return -14; // EFAULT
    } else {
      memcpy(&request, buf, sizeof(request));
    }

    /* RTM_SETLINK is the legacy spelling of a link change (systemd's
     * loopback-setup uses it to bring "lo" up).  Treat it exactly like
     * RTM_NEWLINK on an existing ifindex so it gets a real acknowledgement
     * instead of EOPNOTSUPP. */
    const uint16_t orig_type = request.nlmsg_type;
    if (request.nlmsg_type == RTM_SETLINK)
      request.nlmsg_type = RTM_NEWLINK;

    uint32_t reply_pid = nsk->portid ? (uint32_t)nsk->portid : request.nlmsg_pid;
    struct net_device *dev = sock->net_ns ? NULL : net_device_default_acquire();
    char dev_name[16] = {0};
    uint8_t link_msg[512];
    size_t link_msg_len = 0;
    bool have_dev = dev != NULL;
    if (dev) {
      memcpy(dev_name, dev->name, sizeof(dev_name));
      if (request.nlmsg_type == RTM_GETLINK)
        link_msg_len = route_build_link(link_msg, request.nlmsg_seq, reply_pid,
                                        NLM_F_MULTI, dev);
      /* The link record owns a snapshot; drop the device pin before queueing
       * replies, waking sockets, or copying any data to userspace. */
      net_device_put(dev);
      dev = NULL;
    }
    const struct ipv4_config *cfg = sock->net_ns ? NULL : ipv4_get_config();
    const struct ipv6_config *cfg6 = sock->net_ns ? NULL : ipv6_get_config();
    if (sock->net_ns && (request.nlmsg_type == RTM_NEWLINK || request.nlmsg_type == RTM_NEWADDR)) {
      struct { struct nlmsghdr_min hdr; int32_t error; struct nlmsghdr_min request; } ack = {0};
      ack.hdr.nlmsg_len = sizeof(ack); ack.hdr.nlmsg_type = 2;
      ack.hdr.nlmsg_seq = request.nlmsg_seq; ack.hdr.nlmsg_pid = reply_pid; ack.request = request;
      ack.request.nlmsg_type = orig_type;
      ack.error = -22;
      uint8_t payload[256];
      struct thread *cur = sched_get_current();
      bool net_admin = capability_has_init_ns(cur, CAP_NET_ADMIN) ||
                       (cur && cur->net_ns == sock->net_ns &&
                        capability_has(cur, CAP_NET_ADMIN));
      if (!net_admin) ack.error = -1;
      else if (request.nlmsg_len <= len && request.nlmsg_len <= sizeof(payload) && request.nlmsg_len >= sizeof(request)) {
        int fault = 0;
        if (is_user_ptr((uint64_t)buf)) fault = copy_from_user(payload, buf, request.nlmsg_len);
        else memcpy(payload, buf, request.nlmsg_len);
        if (fault) ack.error = -14;
        else if (request.nlmsg_type == RTM_NEWLINK && request.nlmsg_len >= sizeof(request) + sizeof(struct ifinfomsg_min)) {
          struct ifinfomsg_min info; memcpy(&info, payload + sizeof(request), sizeof(info));
          if (info.index != 1) ack.error = -19;
          else if (info.change & ~IFF_UP) ack.error = -95;
          else {
            uint32_t flags = __atomic_load_n(&sock->net_ns->loopback_flags, __ATOMIC_ACQUIRE);
            flags = (flags & ~(info.change & IFF_UP)) | (info.flags & info.change & IFF_UP) | IFF_LOOPBACK;
            if (flags & IFF_UP) flags |= IFF_RUNNING;
            else flags &= ~IFF_RUNNING;
            __atomic_store_n(&sock->net_ns->loopback_flags, flags, __ATOMIC_RELEASE); ack.error = 0;
          }
        } else if (request.nlmsg_type == RTM_NEWADDR && request.nlmsg_len >= sizeof(request) + sizeof(struct ifaddrmsg_min)) {
          struct ifaddrmsg_min info; memcpy(&info, payload + sizeof(request), sizeof(info));
          if (info.index != 1) ack.error = -19;
          else if (info.family == 2 && info.prefixlen == 8) {
            uint32_t address = 0; bool invalid = false;
            for (size_t off = sizeof(request) + sizeof(info); off + 4 <= request.nlmsg_len;) {
              struct rtattr_min attr; memcpy(&attr, payload + off, sizeof(attr));
              if (attr.len < 4 || off + attr.len > request.nlmsg_len) { invalid = true; break; }
              if (attr.type == IFA_LOCAL || attr.type == IFA_ADDRESS) {
                if (attr.len != 8 || memcmp(payload + off + 4, "\177\0\0\1", 4)) invalid = true;
                else address = 0x7f000001;
              }
              off += NL_ALIGN(attr.len);
            }
            if (!invalid && address) {
              if ((request.nlmsg_flags & 0x200) && sock->net_ns->loopback_address) ack.error = -17;
              else { __atomic_store_n(&sock->net_ns->loopback_address, address, __ATOMIC_RELEASE); ack.error = 0; }
            }
          }
        }
      }
      if (route_queue(nsk, &ack, sizeof(ack))) {
        return -12;
      }
      socket_wake(sock); if (sock->node) epoll_notify_event(sock->node, EPOLLIN);
      return len;
    }
    if (!sock->net_ns &&
        (request.nlmsg_type == RTM_NEWLINK || request.nlmsg_type == RTM_NEWADDR ||
         request.nlmsg_type == RTM_DELADDR || request.nlmsg_type == RTM_NEWROUTE ||
         request.nlmsg_type == RTM_DELROUTE)) {
      struct { struct nlmsghdr_min hdr; int32_t error; struct nlmsghdr_min request; } ack = {0};
      ack.hdr.nlmsg_len = sizeof(ack); ack.hdr.nlmsg_type = 2;
      ack.hdr.nlmsg_seq = request.nlmsg_seq; ack.hdr.nlmsg_pid = reply_pid; ack.request = request;
      ack.request.nlmsg_type = orig_type;
      ack.error = -22;
      uint8_t payload[512];
      if (!capability_has_init_ns(sched_get_current(), CAP_NET_ADMIN)) {
        ack.error = -1;
      } else if (request.nlmsg_len <= len && request.nlmsg_len <= sizeof(payload) &&
                 request.nlmsg_len >= sizeof(request)) {
        int fault = 0;
        if (is_user_ptr((uint64_t)buf)) fault = copy_from_user(payload, buf, request.nlmsg_len);
        else memcpy(payload, buf, request.nlmsg_len);
        if (fault) {
          ack.error = -14;
        } else if (request.nlmsg_type == RTM_NEWLINK &&
                   request.nlmsg_len >= sizeof(request) + sizeof(struct ifinfomsg_min)) {
          struct ifinfomsg_min info;
          memcpy(&info, payload + sizeof(request), sizeof(info));
          ack.error = (info.index == 1 || info.index == 2) ? 0 : -19;
        } else if ((request.nlmsg_type == RTM_NEWADDR || request.nlmsg_type == RTM_DELADDR) &&
                   request.nlmsg_len >= sizeof(request) + sizeof(struct ifaddrmsg_min)) {
          struct ifaddrmsg_min info;
          memcpy(&info, payload + sizeof(request), sizeof(info));
          if (info.index != 1 && info.index != 2) {
            ack.error = -19;
          } else if (info.index == 1) {
            ack.error = 0;
          } else if (info.family == 2) {
            uint32_t address = 0;
            bool invalid = false;
            for (size_t off = sizeof(request) + sizeof(info); off + 4 <= request.nlmsg_len;) {
              struct rtattr_min attr;
              memcpy(&attr, payload + off, sizeof(attr));
              if (attr.len < 4 || off + attr.len > request.nlmsg_len) { invalid = true; break; }
              if ((attr.type == IFA_LOCAL || attr.type == IFA_ADDRESS) && attr.len >= 8) {
                const uint8_t *p = payload + off + 4;
                address = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                          ((uint32_t)p[2] << 8) | (uint32_t)p[3];
              }
              off += NL_ALIGN(attr.len);
            }
            if (!invalid) {
              struct ipv4_config next = cfg ? *cfg : (struct ipv4_config){0};
              if (request.nlmsg_type == RTM_NEWADDR && address) {
                next.address = address;
                next.netmask = (info.prefixlen == 0) ? 0 :
                               (info.prefixlen >= 32) ? 0xffffffffU :
                               (~0U << (32 - info.prefixlen));
                ipv4_apply_config(&next);
                ack.error = 0;
              } else if (request.nlmsg_type == RTM_DELADDR) {
                if (address == next.address) {
                  next.address = 0;
                  next.netmask = 0;
                  ipv4_apply_config(&next);
                }
                ack.error = 0;
              }
            }
          }
        } else if ((request.nlmsg_type == RTM_NEWROUTE || request.nlmsg_type == RTM_DELROUTE) &&
                   request.nlmsg_len >= sizeof(request) + sizeof(struct rtmsg_min)) {
          struct rtmsg_min rtm;
          memcpy(&rtm, payload + sizeof(request), sizeof(rtm));
          if (rtm.rtm_family == 2) {
            uint32_t gw = 0;
            uint32_t table = rtm.rtm_table;
            uint32_t oif = 0;
            bool invalid = false;
            for (size_t off = sizeof(request) + sizeof(rtm); off + 4 <= request.nlmsg_len;) {
              struct rtattr_min attr;
              memcpy(&attr, payload + off, sizeof(attr));
              if (attr.len < 4 || off + attr.len > request.nlmsg_len) { invalid = true; break; }
              if (attr.type == RTA_GATEWAY || attr.type == RTA_TABLE ||
                  attr.type == RTA_OIF) {
                if (attr.len != sizeof(attr) + sizeof(uint32_t)) {
                  invalid = true;
                  break;
                }
                const uint8_t *value = payload + off + sizeof(attr);
                if (attr.type == RTA_GATEWAY)
                  gw = ((uint32_t)value[0] << 24) | ((uint32_t)value[1] << 16) |
                       ((uint32_t)value[2] << 8) | (uint32_t)value[3];
                else if (attr.type == RTA_TABLE)
                  memcpy(&table, value, sizeof(table));
                else
                  memcpy(&oif, value, sizeof(oif));
              }
              off += NL_ALIGN(attr.len);
            }
            if (!invalid) {
              /* The IPv4 stack holds only the default NIC's main route. */
              if (rtm.rtm_dst_len == 0 && (table == 0 || table == RT_TABLE_MAIN) &&
                  (oif == 0 || oif == 2) && have_dev) {
                struct ipv4_config next = cfg ? *cfg : (struct ipv4_config){0};
                if (request.nlmsg_type == RTM_NEWROUTE && gw) {
                  next.gateway = gw;
                  ipv4_apply_config(&next);
                } else if (request.nlmsg_type == RTM_DELROUTE &&
                           (!gw || next.gateway == gw)) {
                  next.gateway = 0;
                  ipv4_apply_config(&next);
                }
              }
              ack.error = 0;
            }
          }
        }
      }
      if (route_queue(nsk, &ack, sizeof(ack))) {
        return -12;
      }
      socket_wake(sock); if (sock->node) epoll_notify_event(sock->node, EPOLLIN);
      return len;
    }
    int route_ret = 0;
    if (request.nlmsg_type == RTM_GETLINK) {
      route_ret = route_loopback_link(nsk, request.nlmsg_seq, reply_pid);
      if (route_ret == 0 && link_msg_len)
        route_ret = route_queue(nsk, link_msg, link_msg_len);
    } else if (request.nlmsg_type == RTM_GETADDR) {
      if (!sock->net_ns || sock->net_ns->loopback_address)
        route_ret = route_loopback_addr(nsk, request.nlmsg_seq, reply_pid);
      if (route_ret == 0 && have_dev && cfg && cfg->address) {
        uint8_t msg[128];
        size_t msg_len = route_build_address(msg, RTM_NEWADDR, NLM_F_MULTI,
                                             request.nlmsg_seq, reply_pid, dev_name,
                                             cfg->address, cfg->netmask);
        route_ret = route_queue(nsk, msg, msg_len);
      }
      if (route_ret == 0 && cfg6 && cfg6->link_local[0] != 0)
        route_ret = route_address6(nsk, request.nlmsg_seq, reply_pid, cfg6->link_local);
    } else if (request.nlmsg_type == RTM_GETROUTE) {
      if (have_dev && cfg && cfg->gateway) {
        uint8_t msg[128];
        size_t msg_len = route_build_default(msg, RTM_NEWROUTE, NLM_F_MULTI,
                                             request.nlmsg_seq, reply_pid,
                                             cfg->gateway, cfg->address);
        route_ret = route_queue(nsk, msg, msg_len);
      }
    }
    if (route_ret != 0) {
      return route_ret;
    }

    struct {
      struct nlmsghdr_min hdr;
      int32_t status;
    } done = {
      .hdr = {
        .nlmsg_len = sizeof(done),
        .nlmsg_type = NLMSG_DONE,
        .nlmsg_flags = NLM_F_MULTI,
        .nlmsg_seq = request.nlmsg_seq,
        .nlmsg_pid = reply_pid,
      },
    };

    if (route_queue(nsk, &done, sizeof(done)) != 0) {
      return -12; // ENOMEM
    }
    socket_wake(sock);
    if (sock->node)
      epoll_notify_event(sock->node, EPOLLIN);
  }

  return (ssize_t)len;
}

static ssize_t netlink_send(socket_t *sock, const void *buf, size_t len,
                            int flags) {
  return netlink_sendto(sock, buf, len, flags, NULL, 0);
}

struct ucred_nl {
  int pid;
  int uid;
  int gid;
};

static ssize_t netlink_recvmsg(socket_t *sock, struct msghdr *msg, int flags) {
  if (!msg || msg->msg_iovlen == 0)
    return -22;

  netlink_sock_t *nsk = (netlink_sock_t *)sock->sk;

  // For now, only support single iovec
  struct iovec *iov = &msg->msg_iov[0];
  struct netlink_sender sender = {0};
  ssize_t ret = netlink_recvfrom_full(sock, iov->iov_base, iov->iov_len, flags,
                                 (struct sockaddr *)msg->msg_name,
                                 (int *)&msg->msg_namelen, &sender);
  size_t capacity = msg->msg_controllen, used = 0;
  msg->msg_flags = 0;

  // Populate SCM_CREDENTIALS ancillary data when SO_PASSCRED is set.
  // Kernel events have pid 0. Processed udev events carry the sending
  // worker's credentials; libudev authenticates these before consuming them.
  if (ret > 0 && nsk && nsk->passcred && msg->msg_control &&
      msg->msg_controllen >= CMSG_SPACE(sizeof(struct ucred_nl))) {
    struct cmsghdr *cmsg = (struct cmsghdr *)msg->msg_control;
    cmsg->cmsg_len = CMSG_LEN(sizeof(struct ucred_nl));
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_CREDENTIALS;

    struct ucred_nl *cred = (struct ucred_nl *)CMSG_DATA(cmsg);
    cred->pid = sender.pid;
    cred->uid = sender.uid;
    cred->gid = sender.gid;

    used = CMSG_SPACE(sizeof(struct ucred_nl));
  }
  if (ret > 0 && nsk && nsk->pktinfo) {
    if (msg->msg_control && capacity - used >= CMSG_SPACE(sizeof(uint32_t))) {
      struct cmsghdr *cmsg = (void *)((uint8_t *)msg->msg_control + used);
      cmsg->cmsg_len = CMSG_LEN(sizeof(uint32_t));
      cmsg->cmsg_level = SOL_NETLINK;
      cmsg->cmsg_type = NETLINK_PKTINFO;
      uint32_t group = sender.groups ? (uint32_t)__builtin_ctz(sender.groups) + 1 : 0;
      memcpy(CMSG_DATA(cmsg), &group, sizeof(group));
      used += CMSG_SPACE(sizeof(uint32_t));
    } else {
      msg->msg_flags |= MSG_CTRUNC;
    }
  }
  msg->msg_controllen = used;
  return ret;
}

static ssize_t netlink_sendmsg(socket_t *sock, struct msghdr *msg, int flags) {
  if (!msg || msg->msg_iovlen == 0)
    return -22;

  size_t total_len = 0;
  for (size_t i = 0; i < msg->msg_iovlen; i++) {
    total_len += msg->msg_iov[i].iov_len;
  }
  if (total_len == 0)
    return 0;

  if (msg->msg_iovlen == 1) {
    return netlink_sendto(sock, msg->msg_iov[0].iov_base, total_len, flags,
                          (struct sockaddr *)msg->msg_name, msg->msg_namelen);
  }

  void *kbuf = kmalloc(total_len);
  if (!kbuf)
    return -12;
  size_t off = 0;
  for (size_t i = 0; i < msg->msg_iovlen; i++) {
    if (msg->msg_iov[i].iov_base && msg->msg_iov[i].iov_len) {
      memcpy((uint8_t *)kbuf + off, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
      off += msg->msg_iov[i].iov_len;
    }
  }
  ssize_t ret = netlink_sendto(sock, kbuf, total_len, flags,
                              (struct sockaddr *)msg->msg_name, msg->msg_namelen);
  kfree(kbuf);
  return ret;
}

static int netlink_poll(socket_t *sock, int events) {
  if (!sock || !sock->sk)
    return 0;
  netlink_sock_t *nsk = (netlink_sock_t *)sock->sk;
  int revents = 0;

  spinlock_acquire(&nsk->recv_queue.lock);
  if (!skb_queue_empty(&nsk->recv_queue)) {
    revents |= (EPOLLIN | EPOLLRDNORM);
  }
  spinlock_release(&nsk->recv_queue.lock);

  if (events & (EPOLLOUT | EPOLLWRNORM)) {
    revents |= (EPOLLOUT | EPOLLWRNORM);
  }

  return revents;
}

static void netlink_destroy(socket_t *sock) {
  if (sock->sk) {
    netlink_sock_t *nsk = (netlink_sock_t *)sock->sk;
    spinlock_acquire(&netlink_lock);
    list_del(&nsk->list);
    spinlock_release(&netlink_lock);

    // Free pending skbs
    while (!skb_queue_empty(&nsk->recv_queue)) {
      sk_buff_t *skb = skb_dequeue(&nsk->recv_queue);
      if (skb)
        free_skb(skb);
    }

    kfree(sock->sk);
    sock->sk = NULL;
  }
}

static int netlink_ioctl(socket_t *sock, uint32_t request, uint64_t arg) {
  if (!sock || !sock->sk)
    return -22;
  netlink_sock_t *nsk = (netlink_sock_t *)sock->sk;
  switch (request) {
  case 0x541B: { // FIONREAD / TIOCINQ
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
      return -14;
    spinlock_acquire(&nsk->recv_queue.lock);
    int unread = nsk->recv_queue.head ? (int)nsk->recv_queue.head->len : 0;
    spinlock_release(&nsk->recv_queue.lock);
    if (copy_to_user((void *)arg, &unread, sizeof(int)) != 0)
      return -14;
    return 0;
  }
  case 0x5421: { // FIONBIO
    if (!arg || !vmm_is_user_addr_range_valid(arg, sizeof(int)))
      return -14;
    int nonblocking = 0;
    if (copy_from_user(&nonblocking, (const void *)arg, sizeof(int)) != 0)
      return -14;
    if (nonblocking)
      sock->flags |= SOCK_NONBLOCK;
    else
      sock->flags &= ~SOCK_NONBLOCK;
    return 0;
  }
  default:
    return -25; // ENOTTY
  }
}

static sock_ops_t netlink_ops = {
    .bind = netlink_bind,
    .recv = netlink_recv,
    .send = netlink_send,
    .recvfrom = netlink_recvfrom,
    .sendto = netlink_sendto,
    .recvmsg = netlink_recvmsg,
    .sendmsg = netlink_sendmsg,
    .poll = netlink_poll,
    .setsockopt = netlink_setsockopt,
    .getsockopt = netlink_getsockopt,
    .getsockname = netlink_getsockname,
    .ioctl = netlink_ioctl,
    .destroy = netlink_destroy,
};

int netlink_create(socket_t *sock, int protocol) {
  netlink_sock_t *nsk = kmalloc(sizeof(netlink_sock_t));
  if (!nsk)
    return -12; // ENOMEM

  memset(nsk, 0, sizeof(netlink_sock_t));
  nsk->parent = sock; // back-pointer so netlink_broadcast can wake the socket
  nsk->protocol = protocol;
  spinlock_init(&nsk->recv_queue.lock);
  nsk->recv_queue.head = NULL;
  nsk->recv_queue.tail = NULL;
  nsk->recv_queue.len = 0;

  sock->sk = nsk;
  sock->ops = &netlink_ops;
  sock->state = SS_UNCONNECTED;

  spinlock_acquire(&netlink_lock);
  list_add_tail(&nsk->list, &netlink_sockets);
  spinlock_release(&netlink_lock);

  klog_debugf("[OK] AF_NETLINK socket created (protocol=%d)\n", protocol);

  return 0;
}

static net_family_t netlink_family = {
    .family = AF_NETLINK, .create = netlink_create, .next = NULL};

void af_netlink_init(void) {
  INIT_LIST_HEAD(&netlink_sockets);
  spinlock_init(&netlink_lock);
  sock_register_family(&netlink_family);
  kprintf("%s", ("[OK] AF_NETLINK protocol initialized\n"));
}
