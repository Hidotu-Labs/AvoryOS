#include "socket_internal.h"

// Global Socket Table
socket_t *socket_table[SOCKET_MAX_COUNT];
int socket_count = 0;
spinlock_t socket_table_lock = SPINLOCK_INIT;
_Static_assert(sizeof(struct avory_ifconf64) == 16, "Linux x86_64 ifconf ABI");
_Static_assert(sizeof(struct avory_ifreq64) == 40, "Linux x86_64 ifreq ABI");

static bool socket_default_netdev_snapshot(char name[16], uint8_t mac[6],
                                           bool *registered, bool *carrier) {
  struct net_device *dev = net_device_default_acquire();
  if (!dev)
    return false;
  memcpy(name, dev->name, 16);
  memcpy(mac, dev->mac, 6);
  *registered = __atomic_load_n(&dev->registered, __ATOMIC_RELAXED);
  *carrier = *registered && dev->ops && dev->ops->link_up &&
             dev->ops->link_up(dev);
  net_device_put(dev);
  return true;
}

int socket_ifconf_read(struct avory_ifconf64 *out, uint64_t arg) {
  memset(out, 0, sizeof(*out));
  if (socket_ifreq_size() == 32) {
    uint32_t narrow[2];
    if (copy_from_user(narrow, (void *)arg, sizeof(narrow))) return -14;
    out->length = (int32_t)narrow[0]; out->buffer = narrow[1]; return 0;
  }
  return copy_from_user(out, (void *)arg, sizeof(*out)) ? -14 : 0;
}

int socket_ioctl_ifconf(uint64_t arg) {
  if (!arg || !vmm_is_user_addr_range_valid(arg, (socket_ifreq_size() == 32 ? 8 : 16)))
    return -14;

  struct avory_ifconf64 ifc;
  if (socket_ifconf_read(&ifc, arg))
    return -14;
  if (ifc.length < 0)
    return -22;

  char dev_name[16] = {0};
  uint8_t dev_mac[6];
  bool dev_registered = false, carrier = false;
  bool have_dev = socket_default_netdev_snapshot(dev_name, dev_mac,
                                                  &dev_registered, &carrier);
  const struct ipv4_config *cfg = ipv4_get_config();
  bool have_ipv4 = have_dev && dev_registered && cfg && cfg->address != 0;
  int written = 0;

  /* Linux accepts a NULL buffer as a size query, regardless of ifc_len.
   * getifaddrs/JVM callers may pass a nonzero capacity for this first call. */
  if (!ifc.buffer) {
    ifc.length = have_ipv4 ? socket_ifreq_size() : 0;
    return socket_ifconf_write(arg, &ifc) ? -14 : 0;
  }
  if (have_ipv4 && ifc.length >= (int32_t)socket_ifreq_size()) {
    if (!vmm_is_user_addr_range_valid(
                           ifc.buffer, socket_ifreq_size()))
      return -14;

    struct avory_ifreq64 ifr = {0};
    memset(&ifr, 0, sizeof(ifr));
    size_t name_len = strlen(dev_name);
    if (name_len >= sizeof(ifr.name))
      name_len = sizeof(ifr.name) - 1;
    memcpy(ifr.name, dev_name, name_len);
    ifr.family = 2; /* AF_INET */
    /* sockaddr_in address begins after family and the two-byte port. */
    ifr.address_data[2] = (uint8_t)(cfg->address >> 24);
    ifr.address_data[3] = (uint8_t)(cfg->address >> 16);
    ifr.address_data[4] = (uint8_t)(cfg->address >> 8);
    ifr.address_data[5] = (uint8_t)cfg->address;
    if (copy_to_user((void *)ifc.buffer, &ifr, socket_ifreq_size()))
      return -14;
    written = socket_ifreq_size();
  }

  ifc.length = written;
  return socket_ifconf_write(arg, &ifc) ? -14 : 0;
}

bool socket_ifreq_name_is(const char requested[16], const char *actual) {
  if (!actual || !requested[0])
    return false;
  for (size_t i = 0; i < 16; i++) {
    if (requested[i] != actual[i])
      return false;
    if (!actual[i])
      return true;
  }
  return true;
}

int socket_ioctl_ifreq(uint32_t request, uint64_t arg) {
  if (!arg || !vmm_is_user_addr_range_valid(arg, socket_ifreq_size()))
    return -14;

  struct avory_ifreq64 ifr = {0};
  if (copy_from_user(&ifr, (const void *)arg, socket_ifreq_size()) != 0)
    return -14;
  char dev_name[16] = {0};
  uint8_t dev_mac[6];
  bool dev_registered = false, carrier = false;
  bool have_dev = socket_default_netdev_snapshot(dev_name, dev_mac,
                                                  &dev_registered, &carrier);
  bool loopback = socket_ifreq_name_is(ifr.name, "lo");

  if (request == 0x8910) { /* SIOCGIFNAME: input is an index, not a name. */
    int32_t ifindex;
    memcpy(&ifindex, &ifr.family, sizeof(ifindex));
    const char *name;
    if (ifindex == 1)
      name = "lo";
    else if (ifindex == 2 && have_dev && dev_registered)
      name = dev_name;
    else
      return -19; /* ENODEV */
    memset(ifr.name, 0, sizeof(ifr.name));
    strncpy(ifr.name, name, sizeof(ifr.name) - 1);
    return copy_to_user((void *)arg, &ifr, socket_ifreq_size()) ? -14 : 0;
  }

  if (!loopback && (!have_dev || !dev_registered ||
                    !socket_ifreq_name_is(ifr.name, dev_name)))
    return -19; /* ENODEV */

  if (request == 0x8915) { /* SIOCGIFADDR */
    const struct ipv4_config *cfg = ipv4_get_config();
    uint32_t address = loopback ? 0x7f000001U : (cfg ? cfg->address : 0);
    if (!address)
      return -99; /* EADDRNOTAVAIL */
    memset(&ifr.family, 0, sizeof(ifr) - 16);
    ifr.family = 2; /* AF_INET */
    ifr.address_data[2] = (uint8_t)(address >> 24);
    ifr.address_data[3] = (uint8_t)(address >> 16);
    ifr.address_data[4] = (uint8_t)(address >> 8);
    ifr.address_data[5] = (uint8_t)address;
  } else if (request == 0x8913) { /* SIOCGIFFLAGS: short ifr_flags */
    uint16_t flags = loopback ? (0x1 | 0x8 | 0x40) : (0x1 | 0x2 | 0x1000);
    if (!loopback && carrier)
      flags |= 0x40; /* IFF_RUNNING */
    memset(&ifr.family, 0, sizeof(ifr) - 16);
    memcpy(&ifr.family, &flags, sizeof(flags));
  } else if (request == 0x8927) { /* SIOCGIFHWADDR */
    memset(&ifr.family, 0, sizeof(ifr) - 16);
    ifr.family = loopback ? 772 : 1; /* ARPHRD_LOOPBACK / ARPHRD_ETHER */
    if (!loopback)
      memcpy(ifr.address_data, dev_mac, sizeof(dev_mac));
  } else if (request == 0x891b || request == 0x8919) {
    /* SIOCGIFNETMASK / SIOCGIFBRDADDR: IPv4 in network byte order. */
    const struct ipv4_config *cfg = ipv4_get_config();
    uint32_t mask = loopback ? 0xff000000U : (cfg ? cfg->netmask : 0);
    if (request == 0x8919)
      mask = loopback ? 0 : (cfg ? cfg->address | ~cfg->netmask : 0);
    memset(&ifr.family, 0, sizeof(ifr) - 16);
    ifr.family = 2;
    ifr.address_data[2] = (uint8_t)(mask >> 24);
    ifr.address_data[3] = (uint8_t)(mask >> 16);
    ifr.address_data[4] = (uint8_t)(mask >> 8);
    ifr.address_data[5] = (uint8_t)mask;
  } else if (request == 0x8921) { /* SIOCGIFMTU: int ifr_mtu */
    int32_t mtu = loopback ? 65536 : 1500;
    memset(&ifr.family, 0, sizeof(ifr) - 16);
    memcpy(&ifr.family, &mtu, sizeof(mtu));
  } else if (request == 0x8933) { /* SIOCGIFINDEX */
    uint32_t ifindex = loopback ? 1 : 2; /* Match route netlink. */
    memset(&ifr.family, 0, sizeof(ifr) - 16);
    memcpy(&ifr.family, &ifindex, sizeof(ifindex));
  } else if (request == 0x8914 || request == 0x8916 ||
             request == 0x891a || request == 0x891c) {
    if (!capability_has_init_ns(sched_get_current(), CAP_NET_ADMIN))
      return -1; /* EPERM */
    if (loopback)
      return 0;
    if (request == 0x8914) /* SIOCSIFFLAGS */
      return 0;
    if (request == 0x891a) /* SIOCSIFBRDADDR */
      return 0;
    if (ifr.family != 2 && ifr.family != 0)
      return -97; /* EAFNOSUPPORT */
    uint32_t ip_val = ((uint32_t)ifr.address_data[2] << 24) |
                      ((uint32_t)ifr.address_data[3] << 16) |
                      ((uint32_t)ifr.address_data[4] << 8) |
                      (uint32_t)ifr.address_data[5];
    const struct ipv4_config *cur = ipv4_get_config();
    struct ipv4_config next = cur ? *cur : (struct ipv4_config){0};
    if (request == 0x8916) { /* SIOCSIFADDR */
      next.address = ip_val;
    } else if (request == 0x891c) { /* SIOCSIFNETMASK */
      next.netmask = ip_val;
    }
    ipv4_apply_config(&next);
    return 0;
  } else {
    return -25;
  }

  return copy_to_user((void *)arg, &ifr, socket_ifreq_size()) ? -14 : 0;
}

// Socket Table Management

int socket_table_alloc(void) {
  spinlock_acquire(&socket_table_lock);

  for (int i = 0; i < SOCKET_MAX_COUNT; i++) {
    if (socket_table[i] == NULL) {
      // Found empty slot
      socket_count++;
      spinlock_release(&socket_table_lock);
      return i;
    }
  }

  spinlock_release(&socket_table_lock);
  return -1; // Table full
}

void socket_table_free(int idx) {
  if (idx < 0 || idx >= SOCKET_MAX_COUNT)
    return;

  spinlock_acquire(&socket_table_lock);
  socket_table[idx] = NULL;
  socket_count--;
  spinlock_release(&socket_table_lock);
}

socket_t *socket_table_get(int idx) {
  if (idx < 0 || idx >= SOCKET_MAX_COUNT)
    return NULL;

  spinlock_acquire(&socket_table_lock);
  socket_t *sock = socket_table[idx];
  spinlock_release(&socket_table_lock);
  return sock;
}

// Socket Buffer Management

sk_buff_t *alloc_skb(size_t size) {
  sk_buff_t *skb = kmalloc(sizeof(sk_buff_t));
  if (!skb)
    return NULL;

  memset(skb, 0, sizeof(*skb));
  skb->data = kmalloc(size);
  if (!skb->data) {
    kfree(skb);
    return NULL;
  }

  skb->len = 0;
  skb->capacity = size;
  skb->next = NULL;
  return skb;
}

void free_skb(sk_buff_t *skb) {
  if (!skb)
    return;
  if (skb->data)
    kfree(skb->data);
  kfree(skb);
}

void skb_queue_tail(sk_buff_head_t *list, sk_buff_t *skb) {
  spinlock_acquire(&list->lock);

  skb->next = NULL;
  if (list->tail)
    list->tail->next = skb;
  else
    list->head = skb;
  list->tail = skb;
  list->len++;

  spinlock_release(&list->lock);
}

void skb_queue_head(sk_buff_head_t *list, sk_buff_t *skb) {
  spinlock_acquire(&list->lock);

  skb->next = list->head;
  list->head = skb;
  if (!list->tail)
    list->tail = skb;
  list->len++;

  spinlock_release(&list->lock);
}

sk_buff_t *skb_dequeue(sk_buff_head_t *list) {
  spinlock_acquire(&list->lock);

  if (!list->head) {
    spinlock_release(&list->lock);
    return NULL;
  }

  sk_buff_t *skb = list->head;
  list->head = skb->next;
  if (!list->head)
    list->tail = NULL;
  skb->next = NULL;
  list->len--;

  spinlock_release(&list->lock);
  return skb;
}

bool skb_queue_empty(sk_buff_head_t *list) { return list->head == NULL; }

// Socket Wait Queue Helpers

void socket_wait_queue_init(socket_t *sock) {
  _Static_assert(sizeof(wait_queue_t) <= sizeof(sock->_wait_queue_mem),
                 "wait_queue_t grew: enlarge socket_t._wait_queue_mem");
  wait_queue_init((wait_queue_t *)sock->_wait_queue_mem);
  sock->wait_queue = sock->_wait_queue_mem;
}

void socket_wait(socket_t *sock) {
  if (!sock->wait_queue)
    return;

  struct thread *current = sched_get_current();
  if (!current)
    return;

  /* NOTE: unconditional wait, no condition to recheck. Callers with a
   * condition must add+recheck under their object lock instead of using
   * this (see netlink_recvfrom). Kept race-narrow: BLOCKED before add. */
  wait_queue_entry_t entry = {.thread = current, .next = NULL, .wq = NULL, .thread_next = NULL, .thread_prev = NULL};

  current->state = THREAD_BLOCKED;
  wait_queue_add(sock->wait_queue, &entry);

  sched_yield();

  wait_queue_remove(sock->wait_queue, &entry);
  current->state = THREAD_RUNNING;
}

void socket_wake(socket_t *sock) {
  if (sock->wait_queue)
    wait_queue_wake_all(sock->wait_queue);
}

// Socket Creation/Destruction

socket_t *socket_create(int domain, int type, int protocol) {
  struct thread *owner = sched_get_current();
  return socket_create_in_namespace(domain, type, protocol, owner ? owner->net_ns : NULL);
}
socket_t *socket_create_in_namespace(int domain, int type, int protocol, struct net_namespace *net_ns) {
  if (net_ns && domain == AF_QIPCRTR) return NULL;
  // Validate domain
  if (domain != AF_UNIX && domain != AF_INET && domain != AF_INET6 &&
      domain != AF_NETLINK && domain != AF_PACKET && domain != AF_QIPCRTR) {
    return NULL; // EAFNOSUPPORT
  }

  // Extract base type and flags
  int base_type = type & ~SOCK_NONBLOCK & ~SOCK_CLOEXEC;

  // Validate type
  if (base_type != SOCK_STREAM && base_type != SOCK_DGRAM &&
      base_type != SOCK_RAW && base_type != SOCK_SEQPACKET) {
    return NULL; // EPROTONOSUPPORT
  }

  if (domain == AF_UNIX && protocol != 0) {
    return NULL; // EPROTONOSUPPORT
  }

  // Allocate socket structure
  socket_t *sock = kmalloc(sizeof(socket_t));
  if (!sock) {
    kprintf("%s", ("[ERR] socket: failed to allocate socket structure\n"));
    return NULL;
  }

  // Initialize socket
  memset(sock, 0, sizeof(socket_t));
  sock->net_ns = net_namespace_get(net_ns);
  sock->domain = domain;
  sock->type = type & ~SOCK_NONBLOCK & ~SOCK_CLOEXEC; // Strip flags
  sock->protocol = protocol;
  sock->state = SS_UNCONNECTED;
  sock->fd = -1;
  sock->flags = type & (SOCK_NONBLOCK | SOCK_CLOEXEC);
  sock->error = 0;
  sock->rcvbuf = SOCKET_DEFAULT_RCVBUF;
  sock->sndbuf = SOCKET_DEFAULT_SNDBUF;
  sock->reuseaddr = 0;
  sock->ops = NULL;
  sock->sk = NULL;
  sock->node = NULL;
  sock->peer = NULL;
  sock->wait_queue = NULL;
  sock->refcount = 1;
  sock->closing = false;
  sock->table_index = -1; // memset left 0, which is a valid table slot
  spinlock_init(&sock->lock);

  // Allocate socket table slot
  int idx = socket_table_alloc();
  if (idx < 0) {
    net_namespace_put(sock->net_ns);
    kfree(sock);
    kprintf("%s", ("[ERR] socket: socket table full\n"));
    return NULL;
  }

  socket_table[idx] = sock;
  sock->table_index = idx;

  // Initialize wait queue
  socket_wait_queue_init(sock);

  // Create family-specific socket
  net_family_t *family = sock_lookup_family(domain);
  if (sock->net_ns && (domain == AF_INET || domain == AF_INET6)) {
    /* No physical devices or routes exist in this namespace. Transport
     * endpoints must never be inserted into the initial namespace stack. */
    sock->ops = NULL;
  } else if (family && family->create) {
    int ret = family->create(sock, protocol);
    if (ret < 0) {
      socket_table_free(idx);
      sock->wait_queue = NULL; // embedded storage, nothing to free
      net_namespace_put(sock->net_ns);
      kfree(sock);
      return NULL;
    }
  }

  // Socket created successfully
  return sock;
}

void socket_destroy(socket_t *sock) {
  if (!sock)
    return;

  // Call family-specific destroy first without holding sock->lock.
  // Family destroy (e.g. unix_destroy) may need to notify/lock the peer socket.
  // Not holding sock->lock prevents AB-BA deadlocks when peers are destroyed concurrently.
  if (sock->ops && sock->ops->destroy) {
    sock->ops->destroy(sock);
  }

  spinlock_acquire(&sock->lock);

  // Release wait queue (embedded in the socket: wake and detach, no free)
  if (sock->wait_queue) {
    /* Waking is attempted by every family's destroy handler, but do it here as
     * well: this is the last point before the queue goes away, and
     * wait_queue_wake_all() detaches entries so nothing can touch it after. */
    wait_queue_wake_all((wait_queue_t *)sock->wait_queue);
    sock->wait_queue = NULL;
  }

  // NOTE: Family-specific data (sock->sk) is freed by the destroy handler
  // above (e.g., unix_destroy).  Do NOT kfree(sock->sk) here — doing so
  // would be a double-free if the handler already released it.
  sock->sk = NULL;

  // Free VFS node
  if (sock->node) {
    // VFS node cleanup handled elsewhere
    sock->node = NULL;
  }

  sock->peer = NULL;

  spinlock_release(&sock->lock);

  // Free socket table slot. The index is remembered at create time; this
  // used to rescan all SOCKET_MAX_COUNT (4096) slots on every close to find
  // the socket's own slot.
  int idx = sock->table_index;
  if (idx >= 0 && idx < SOCKET_MAX_COUNT && socket_table[idx] == sock) {
    socket_table_free(idx);
  } else {
    for (int i = 0; i < SOCKET_MAX_COUNT; i++) {
      if (socket_table[i] == sock) {
        socket_table_free(i);
        break;
      }
    }
  }

  net_namespace_put(sock->net_ns);
  kfree(sock);
}

void socket_get(socket_t *sock) {
  if (!sock)
    return;
  __atomic_fetch_add(&sock->refcount, 1, __ATOMIC_ACQ_REL);
}

bool socket_try_get(socket_t *sock) {
  if (!sock)
    return false;

  uint64_t refs = __atomic_load_n(&sock->refcount, __ATOMIC_ACQUIRE);
  while (refs != 0) {
    if (__atomic_compare_exchange_n(&sock->refcount, &refs, refs + 1, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      return true;
  }

  return false;
}

void socket_put(socket_t *sock) {
  if (!sock)
    return;

  if (__atomic_fetch_sub(&sock->refcount, 1, __ATOMIC_ACQ_REL) == 1) {
    socket_destroy(sock);
  }
}

int socket_bind(socket_t *sock, struct sockaddr *addr, int addrlen) {
  if (!sock || !addr)
    return -22; // EINVAL

  if (sock->net_ns && (sock->domain == AF_INET || sock->domain == AF_INET6)) return -101;

  if (!sock->ops || !sock->ops->bind)
    return -95; // EOPNOTSUPP

  return sock->ops->bind(sock, addr, addrlen);
}

int socket_connect(socket_t *sock, struct sockaddr *addr, int addrlen) {
  if (!sock || !addr)
    return -22; // EINVAL

  if (sock->net_ns && (sock->domain == AF_INET || sock->domain == AF_INET6)) return -101;

  if (!sock->ops || !sock->ops->connect)
    return -95; // EOPNOTSUPP

  return sock->ops->connect(sock, addr, addrlen);
}

int socket_listen(socket_t *sock, int backlog) {
  if (!sock)
    return -22; // EINVAL

  if (sock->net_ns && (sock->domain == AF_INET || sock->domain == AF_INET6)) return -101;

  if (!sock->ops || !sock->ops->listen)
    return -95; // EOPNOTSUPP

  return sock->ops->listen(sock, backlog);
}

int socket_accept(socket_t *sock, socket_t **newsock) {
  if (!sock || !newsock)
    return -22; // EINVAL

  if (sock->net_ns && (sock->domain == AF_INET || sock->domain == AF_INET6)) return -101;

  if (!sock->ops || !sock->ops->accept)
    return -95; // EOPNOTSUPP

  return sock->ops->accept(sock, newsock);
}

ssize_t socket_send(socket_t *sock, const void *buf, size_t len, int flags) {
  if (!sock || (len > 0 && !buf))
    return -22; // EINVAL

  if (sock->net_ns && (sock->domain == AF_INET || sock->domain == AF_INET6)) return -101;

  if (!sock->ops || !sock->ops->send)
    return -95; // EOPNOTSUPP

  return sock->ops->send(sock, buf, len, flags);
}

#define DATAGRAM_STACK_BYTES 1472

/* One datagram whose payload is the concatenation of all iovecs. */
ssize_t socket_datagram_sendmsg(socket_t *sock, struct msghdr *msg, int flags,
                                size_t max) {
  struct sockaddr *dest = msg->msg_name;
  int addrlen = dest ? (int)msg->msg_namelen : 0;
  if (msg->msg_iovlen == 1)
    return sock->ops->sendto(sock, msg->msg_iov[0].iov_base,
                             msg->msg_iov[0].iov_len, flags, dest, addrlen);
  size_t total = 0;
  for (size_t i = 0; i < msg->msg_iovlen; i++) {
    if (msg->msg_iov[i].iov_len > max - total)
      return -90; /* EMSGSIZE */
    total += msg->msg_iov[i].iov_len;
  }
  uint8_t small[DATAGRAM_STACK_BYTES];
  uint8_t *data = total <= sizeof(small) ? small : kmalloc_fallback(total);
  if (!data)
    return -105; /* ENOBUFS */
  size_t copied = 0;
  for (size_t i = 0; i < msg->msg_iovlen; i++) {
    memcpy(data + copied, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
    copied += msg->msg_iov[i].iov_len;
  }
  ssize_t sent = sock->ops->sendto(sock, data, total, flags, dest, addrlen);
  if (data != small)
    kfree(data);
  return sent;
}

/* Receives once and spreads the datagram over the iovecs. Receiving once per
 * iovec would consume the first packet and then wait for another. */
ssize_t socket_datagram_recvmsg(socket_t *sock, struct msghdr *msg, int flags,
                                size_t max) {
  size_t capacity = 0;
  for (size_t i = 0; i < msg->msg_iovlen && capacity < max; i++) {
    size_t room = max - capacity;
    capacity += msg->msg_iov[i].iov_len < room ? msg->msg_iov[i].iov_len : room;
  }
  uint8_t small[DATAGRAM_STACK_BYTES];
  uint8_t *data = msg->msg_iovlen == 1 ? msg->msg_iov[0].iov_base
                  : capacity <= sizeof(small) ? small
                                              : kmalloc_fallback(capacity);
  if (!data && capacity)
    return -12;
  uint8_t source[28] = {0}; /* sockaddr_in6, the larger one */
  int source_len = sizeof(source);
  ssize_t received = sock->ops->recvfrom(
      sock, data, capacity, flags | MSG_TRUNC,
      msg->msg_name ? (struct sockaddr *)source : NULL,
      msg->msg_name ? &source_len : NULL);
  if (received >= 0) {
    bool truncated = (size_t)received > capacity;
    size_t remaining = truncated ? capacity : (size_t)received;
    if (!(flags & MSG_TRUNC))
      received = (ssize_t)remaining;
    size_t copied = 0;
    for (size_t i = 0; msg->msg_iovlen > 1 && i < msg->msg_iovlen && remaining;
         i++) {
      size_t count = msg->msg_iov[i].iov_len;
      if (count > remaining)
        count = remaining;
      memcpy(msg->msg_iov[i].iov_base, data + copied, count);
      copied += count;
      remaining -= count;
    }
    if (msg->msg_name) {
      size_t bytes = msg->msg_namelen < (uint32_t)source_len
                         ? msg->msg_namelen : (uint32_t)source_len;
      memcpy(msg->msg_name, source, bytes);
      msg->msg_namelen = (uint32_t)source_len;
    }
    msg->msg_controllen = 0;
    msg->msg_flags = truncated ? MSG_TRUNC : 0;
  }
  if (msg->msg_iovlen > 1 && data != small)
    kfree(data);
  return received;
}
