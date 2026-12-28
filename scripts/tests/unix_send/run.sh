#!/bin/sh
# Run the real AF_UNIX stream send and receive against each other in threads.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
kernel=$here/../../../kernel
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
io=$kernel/src/socket/unix
hdr=$kernel/include/ascension/socket/af_unix_internal.h
{
  for f in unix_round_pow2 unix_ring_append unix_ring_consume; do
    sed -n "/^static inline size_t $f/,/^}/p" "$hdr"
  done
  for f in 'void unix_record_sender_credentials' 'bool unix_ensure_recv_buf' \
           'size_t unix_trim_idle_buffers' \
           'ssize_t unix_send_impl' 'ssize_t unix_recv_impl'; do
    sed -n "/^$f.*[^;]$/,/^}/p" "$io/af_unix_io.c" "$io/af_unix_recv.c"
  done
  # The stream part of sendmsg, without ancillary data.
  echo 'ssize_t stream_sendmsg(socket_t *sock, struct msghdr *msg, int flags) {'
  echo '  unix_sock_t *usk = sock->sk, *peer; socket_t *peer_sock = unix_get_live_peer(sock, &peer);'
  echo '  struct thread *current = sched_get_current(); size_t total_len = 0;'
  echo '  for (size_t i = 0; i < msg->msg_iovlen; i++) total_len += msg->msg_iov[i].iov_len;'
  sed -n '/^ssize_t unix_sendmsg_impl.*{$/,/^}/p' "$io/af_unix_sendmsg.c" |
    sed -n '/^  uint64_t deadline = /,$p' |
    sed '/Deliver SCM_RIGHTS nodes/,/^  spinlock_release(&peer_sock->lock);/d'
} > "$out/real.inc"
for san in address,undefined thread; do
  cc -O1 -g -w -pthread -fsanitize=$san -I"$out" "$here/send_host_test.c" -o "$out/test"
  timeout 60 "$out/test"
done
