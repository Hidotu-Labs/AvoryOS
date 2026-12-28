/* Shared by af_unix_io.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_SOCKET_UNIX_AF_UNIX_IO_INTERNAL_H
#define SRC_SOCKET_UNIX_AF_UNIX_IO_INTERNAL_H

#include <ascension/socket/af_unix_internal.h>
#include "../../apic/lapic_timer.h"
#include <ascension/syscalls/sys_io_shared.h>
#include "arch/uaccess.h"

/* Ancillary data is a userspace ABI, independent of the socket's peer ABI. */
struct unix_cmsg32 { uint32_t length; int32_t level, type; };
#define CMSG_ALIGN(n) unix_cmsg_align(n)
#define CMSG_DATA(c) ((uint8_t *)(c) + unix_cmsg_size())
#define CMSG_SPACE(n) (unix_cmsg_size() + unix_cmsg_align(n))
#define CMSG_LEN(n) (unix_cmsg_size() + (n))
#define CMSG_FIRSTHDR(m) ((m)->msg_controllen >= unix_cmsg_size() ? (struct cmsghdr *)(m)->msg_control : NULL)
#define CMSG_NXTHDR(m,c) unix_cmsg_next(m,c)

ssize_t unix_sendmsg_impl(socket_t *sock, struct msghdr *msg, int flags);

struct cmsghdr *unix_cmsg_next(struct msghdr *m, struct cmsghdr *c);
bool unix_scm_capture_fd(struct thread *sender, int fd,
                                unix_scm_fd_t *saved);
void unix_record_sender_credentials(unix_sock_t *peer,
                                           struct thread *sender);
socket_t *unix_get_live_peer(socket_t *sock, unix_sock_t **peer_out);
void unix_notify_epoll(socket_t *s, uint32_t events);
void unix_wake_recv_waiters(unix_sock_t *peer);
bool unix_ensure_recv_buf(unix_sock_t *usk, size_t needed);
ssize_t unix_send_impl(socket_t *sock, const void *buf, size_t len, int flags);
ssize_t unix_sendmsg_impl(socket_t *sock, struct msghdr *msg, int flags);
static inline bool unix_cmsg_compat(void) {
  struct thread *t = sched_get_current();
  return t && t->seccomp_compat_dispatch;
}
static inline size_t unix_cmsg_size(void) { return unix_cmsg_compat() ? 12 : 16; }
static inline size_t unix_cmsg_align(size_t n) {
  size_t a = unix_cmsg_compat() ? 4 : 8;
  return (n + a - 1) & ~(a - 1);
}
static inline size_t unix_cmsg_len(const struct cmsghdr *c) {
  return unix_cmsg_compat() ? ((const struct unix_cmsg32 *)c)->length : c->cmsg_len;
}

#endif
