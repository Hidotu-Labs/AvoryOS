/* Shared by socket.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SOCKET_CORE_SOCKET_INTERNAL_H
#define SRC_SOCKET_CORE_SOCKET_INTERNAL_H

#include <ascension/sched/net_namespace.h>
#include <ascension/sched/capability.h>
// Socket Subsystem Core Implementation

// socket creation and FD management

#include <ascension/socket/socket.h>
#include "apic/lapic_timer.h"
#include "../../console/klog.h"
#include <ascension/fs/vfs.h>
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <ascension/socket/af_unix.h>
#include <ascension/socket/af_netlink.h>
#include <ascension/socket/af_inet.h>
#include <ascension/socket/af_inet6.h>
#include <ascension/socket/af_packet.h>
#include <ascension/socket/af_qrtr.h>
#include <ascension/socket/socket_internal.h>
#include <ascension/syscalls/sys_io_shared.h>
#include "../../net/core.h"
#include "../../net/ipv4.h"
#include <stdint.h>

/* Linux x86_64 SIOCGIFCONF ABI: ifconf is 16 bytes and each IPv4 ifreq is
 * 40 bytes. Avory currently routes IPv4 through the default net_device. */
struct avory_ifconf64 {
  int32_t length;
  uint32_t _pad;
  uint64_t buffer;
};

struct avory_ifreq64 {
  char name[16];
  uint16_t family;
  uint8_t address_data[14];
  uint8_t _union_padding[8];
};

extern socket_t *socket_table[SOCKET_MAX_COUNT];
extern int socket_count;
extern spinlock_t socket_table_lock;
int socket_ifconf_read(struct avory_ifconf64 *out, uint64_t arg);
int socket_ioctl_ifconf(uint64_t arg);
bool socket_ifreq_name_is(const char requested[16], const char *actual);
int socket_ioctl_ifreq(uint32_t request, uint64_t arg);
socket_t *socket_create(int domain, int type, int protocol);
void socket_get(socket_t *sock);
bool socket_try_get(socket_t *sock);
void socket_put(socket_t *sock);
ssize_t socket_send(socket_t *sock, const void *buf, size_t len, int flags);
net_family_t *sock_lookup_family(int family);

static inline size_t socket_ifreq_size(void) {
  struct thread *t = sched_get_current();
  return t && t->seccomp_compat_dispatch ? 32 : 40;
}
static inline int socket_ifconf_write(uint64_t arg, const struct avory_ifconf64 *in) {
  if (socket_ifreq_size() == 32) {
    uint32_t narrow[2] = {(uint32_t)in->length, (uint32_t)in->buffer};
    return copy_to_user((void *)arg, narrow, sizeof(narrow)) ? -14 : 0;
  }
  return copy_to_user((void *)arg, in, sizeof(*in)) ? -14 : 0;
}

#endif
