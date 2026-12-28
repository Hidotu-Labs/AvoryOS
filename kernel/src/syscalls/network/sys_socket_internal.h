/* Shared by sys_socket.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SYSCALLS_NETWORK_SYS_SOCKET_INTERNAL_H
#define SRC_SYSCALLS_NETWORK_SYS_SOCKET_INTERNAL_H

#include <ascension/sched/capability.h>
// Socket Syscalls: socket, socketpair, bind, connect, listen, accept, etc.

#include "../../console/klog.h"
#include <ascension/cpu/ktrack.h>
#include <ascension/fs/vfs.h>
#include "../../include/arch/uaccess.h"
#include "../../lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/vmm.h>
#include <ascension/sched/sched.h>
#include <ascension/socket/socket.h>
#include <ascension/socket/socket_internal.h>
#include <ascension/syscalls/syscall.h>
#include <ascension/syscalls/sys_io_shared.h>
#include <ascension/syscalls/sysdiag.h>
#include <stdint.h>

struct socket_msg_bounce {
  struct msghdr kmsg;
  struct iovec *kiov;
  struct iovec *uiov;
  size_t iovlen;
  void *user_name;
  uint32_t orig_namelen;
  void *kname;
  void *user_control;
  size_t orig_controllen;
  void *kcontrol;
  size_t inline_data_used;
  struct iovec inline_kiov[4];
  struct iovec inline_uiov[4];
  uint8_t inline_name[128];
  uint8_t inline_control[128];
  uint8_t inline_data[256];
};

void socket_release_fd(socket_t **sock);
uint64_t socket_eno_notsock(int fd);
int copy_sockaddr_out(uint64_t addr_ptr, uint64_t addrlen_ptr,
                             const struct sockaddr *kaddr, int kaddrlen);
uint64_t sys_socket(uint64_t domain, uint64_t type, uint64_t protocol,
                           uint64_t _arg3, uint64_t _arg4, uint64_t _arg5);
uint64_t sys_socketpair(uint64_t domain, uint64_t type,
                               uint64_t protocol, uint64_t sv_ptr,
                               uint64_t _arg4, uint64_t _arg5);
uint64_t sys_bind(uint64_t sockfd, uint64_t addr_ptr, uint64_t addrlen,
                         uint64_t _arg3, uint64_t _arg4, uint64_t _arg5);
uint64_t sys_connect(uint64_t sockfd, uint64_t addr_ptr,
                            uint64_t addrlen, uint64_t _arg3, uint64_t _arg4,
                            uint64_t _arg5);
uint64_t sys_listen(uint64_t sockfd, uint64_t backlog, uint64_t _arg2,
                           uint64_t _arg3, uint64_t _arg4, uint64_t _arg5);
uint64_t sys_accept_impl(uint64_t sockfd, uint64_t addr_ptr,
                                uint64_t addrlen_ptr, uint64_t flags);
uint64_t sys_accept(uint64_t sockfd, uint64_t addr_ptr,
                           uint64_t addrlen_ptr, uint64_t _arg3, uint64_t _arg4,
                           uint64_t _arg5);
uint64_t sys_accept4(uint64_t sockfd, uint64_t addr_ptr,
                            uint64_t addrlen_ptr, uint64_t flags, uint64_t _arg4,
                            uint64_t _arg5);
uint64_t sys_sendto(uint64_t sockfd, uint64_t buf_ptr, uint64_t len,
                           uint64_t flags, uint64_t dest_addr_ptr,
                           uint64_t addrlen);
uint64_t sys_recvfrom(uint64_t sockfd, uint64_t buf_ptr, uint64_t len,
                             uint64_t flags, uint64_t src_addr_ptr,
                             uint64_t addrlen_ptr);
uint64_t compat_socket_msg(int fd, uint64_t pointer, int flags,
                                  bool receive, bool *partial);
void socket_msg_bounce_free(struct socket_msg_bounce *b);
int socket_msg_bounce_init(socket_t *sock, struct socket_msg_bounce *b,
                                  uint64_t msg_ptr, bool is_send);
uint64_t socket_send_user_msg(uint64_t sockfd, uint64_t msg_ptr,
                                     uint64_t flags, bool *partial);

#endif
