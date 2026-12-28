/* A wait queue is a generation count here: a waiter sleeps until a wake-up
 * after it joined, its deadline or a signal. A lost wake-up hangs the test. */
#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

typedef pthread_mutex_t spinlock_t;
#define spinlock_acquire pthread_mutex_lock
#define spinlock_release pthread_mutex_unlock
#define kfree free
static size_t max_alloc = -1;
static void *kmalloc_fallback(size_t n) { return n > max_alloc ? NULL : malloc(n); }
#define vfs_close(n)
#define KTRACK(...)
#define KTRACK_ERR(...)
#define EPOLLIN 1
#define EPOLLRDNORM 0x40
#define EPOLLOUT 4
#define EPOLLWRNORM 0x100
#define SOCKET_DEFAULT_RCVBUF 262144
#define UNIX_RECV_BUF_MIN 4096
enum { SOCK_STREAM = 1, SOCK_DGRAM, SOCK_SEQPACKET = 5, SOCK_NONBLOCK = 0x800 };
enum { SS_CONNECTING = 1, SS_CONNECTED };
enum { THREAD_RUNNING, THREAD_BLOCKED };
struct msghdr { struct iovec *msg_iov; size_t msg_iovlen; };
struct sockaddr_un { int x; };
struct thread { int state, tgid, uid, gid; uint64_t wakeup_ticks; bool signal; void *wq; unsigned seen; };
typedef struct { unsigned gen; } wait_queue_t;
typedef struct { struct thread *thread; void *next, *wq, *thread_next, *thread_prev; } wait_queue_entry_t;
typedef struct unix_scm_msg { size_t stream_offset; int count; struct { void *node; } fds[1]; } unix_scm_msg_t;
typedef struct unix_packet { struct unix_packet *next; size_t data_len; unix_scm_msg_t *scm; bool cred_pending;
  int cred_pid, cred_uid, cred_gid, sender_addr_len; struct sockaddr_un sender_addr; uint8_t data[]; } unix_packet_t;
#define AF_UNIX 1
#define SOCKET_MAX_COUNT 2
typedef struct socket { int domain, type, state, flags, error, rcvbuf; bool closing; void *sk; spinlock_t lock; } socket_t;
typedef struct unix_sock {
  socket_t *parent; struct unix_sock *peer; void *listener; wait_queue_t *wait, queue;
  uint8_t *recv_buf; size_t recv_buf_size, recv_buf_head, recv_buf_tail, recv_buf_count, recv_buf_mask;
  size_t bytes_written, bytes_read, trim_mark, packet_queue_bytes; spinlock_t recv_lock;
  bool orphaned, write_shutdown, read_shutdown, was_connected, is_syslog_sink, passcred, scm_cred_pending, accepted_orphaned;
  int scm_cred_pid, scm_cred_uid, scm_cred_gid; uint64_t sndtimeo_ms, rcvtimeo_ms;
  unix_scm_msg_t *scm_queue_head; unix_packet_t *packet_queue_head, *packet_queue_tail;
  struct sockaddr_un addr, last_sender_addr; int addr_len, last_sender_addr_len;
} unix_sock_t;

static pthread_mutex_t sleep_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sleep_cond = PTHREAD_COND_INITIALIZER;
static __thread struct thread me;
static int sleeps;
static struct thread *sched_get_current(void) { return &me; }
static uint64_t lapic_timer_get_ticks(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000ull + t.tv_nsec / 1000000; }
static bool thread_has_pending_signal(struct thread *t) { return __atomic_load_n(&t->signal, __ATOMIC_SEQ_CST); }
static void wait_queue_add(wait_queue_t *q, wait_queue_entry_t *e) { pthread_mutex_lock(&sleep_lock); me.wq = q; me.seen = q->gen; pthread_mutex_unlock(&sleep_lock); }
static void wait_queue_remove(wait_queue_t *q, wait_queue_entry_t *e) { me.wq = NULL; }
static void wait_queue_wake_all(wait_queue_t *q) { pthread_mutex_lock(&sleep_lock); q->gen++; pthread_cond_broadcast(&sleep_cond); pthread_mutex_unlock(&sleep_lock); }
static void sched_yield_(void) {
  __atomic_add_fetch(&sleeps, 1, __ATOMIC_SEQ_CST);
  pthread_mutex_lock(&sleep_lock);
  while (((wait_queue_t *)me.wq)->gen == me.seen && !thread_has_pending_signal(&me) &&
         !(me.wakeup_ticks && lapic_timer_get_ticks() >= me.wakeup_ticks)) {
    struct timespec t; clock_gettime(CLOCK_REALTIME, &t);
    if (me.wakeup_ticks) { t.tv_nsec += 2000000; if (t.tv_nsec >= 1000000000) t.tv_sec++, t.tv_nsec -= 1000000000; }
    else t.tv_sec += 60;
    pthread_cond_timedwait(&sleep_cond, &sleep_lock, &t);
  }
  pthread_mutex_unlock(&sleep_lock);
}
#define sched_yield sched_yield_
static void socket_put(socket_t *s) {}
static bool socket_try_get(socket_t *s) { return true; }
static socket_t *socket_table[SOCKET_MAX_COUNT];
static spinlock_t socket_table_lock = PTHREAD_MUTEX_INITIALIZER;
static void unix_notify_epoll(socket_t *s, uint32_t e) {}
static void unix_discard_consumed_scm(unix_sock_t *u) {}
static void unix_wake_recv_waiters(unix_sock_t *u) { wait_queue_wake_all(u->wait); }
static socket_t *unix_get_live_peer(socket_t *s, unix_sock_t **p) { unix_sock_t *u = s->sk; *p = u->peer; return u->peer->parent; }
#include "real.inc"

enum { ALL = 3000000 };
static socket_t so[2];
static unix_sock_t us[2];
static uint8_t data[ALL];
static void fresh(void) {
  for (int i = 0; i < 2; i++) {
    free(us[i].recv_buf); memset(&us[i], 0, sizeof us[i]); memset(&so[i], 0, sizeof so[i]);
    so[i].type = SOCK_STREAM; so[i].state = SS_CONNECTED; so[i].sk = &us[i]; pthread_mutex_init(&so[i].lock, NULL);
    us[i].parent = &so[i]; us[i].peer = &us[!i]; us[i].wait = &us[i].queue; us[i].was_connected = true; pthread_mutex_init(&us[i].recv_lock, NULL);
  }
  sleeps = 0;
}
static ssize_t send_as(int how, size_t n, int flags) {
  if (!how) return unix_send_impl(&so[0], data, n, flags);
  struct iovec v[3] = {{data, 70000}, {data + 70000, 5}, {data + 70005, n - 70005}};
  return stream_sendmsg(&so[0], &(struct msghdr){v, 3}, flags);
}
static void *reader(void *slow) {
  static uint8_t b[50000]; size_t got = 0;
  while (got < ALL) {
    ssize_t r = unix_recv_impl(&so[1], b, 1 + rand() % sizeof b, 0);
    assert(r > 0 && !memcmp(b, data + got, r)); got += r;
    if (slow) usleep(300);
  }
  return NULL;
}
static int trimming, trims;
static void *trimmer(void *u) { while (__atomic_load_n(&trimming, __ATOMIC_SEQ_CST)) trims += unix_trim_idle_buffers() != 0; return NULL; }
static void *later(void *thread) {
  usleep(50000);
  if (thread) { __atomic_store_n(&((struct thread *)thread)->signal, true, __ATOMIC_SEQ_CST); pthread_mutex_lock(&sleep_lock); pthread_cond_broadcast(&sleep_cond); pthread_mutex_unlock(&sleep_lock); }
  else { pthread_mutex_lock(&us[1].recv_lock); so[0].state = 0; pthread_mutex_unlock(&us[1].recv_lock); wait_queue_wake_all(us[1].wait); }
  return NULL;
}
/* Read everything and trim the ring before the waiting sender looks again. */
static void *drain_and_trim(void *u) {
  usleep(50000);
  pthread_mutex_lock(&us[1].recv_lock); us[1].recv_buf_count = us[1].recv_buf_head = us[1].recv_buf_tail = 0; pthread_mutex_unlock(&us[1].recv_lock);
  unix_trim_idle_buffers(); assert(unix_trim_idle_buffers() && !us[1].recv_buf);
  wait_queue_wake_all(us[1].wait);
  return NULL;
}
int main(void) {
  pthread_t t;
  for (int i = 0; i < ALL; i++) data[i] = i * 7 >> 3;
  for (int how = 0; how < 2; how++) {
    /* Everything goes out in 60 KB sends (more than fits) and arrives. The
     * reader sleeps first in half the rounds, so it must be woken early. */
    for (int round = 0; round < 40; round++) {
      fresh(); so[0].domain = so[1].domain = AF_UNIX; so[1].rcvbuf = 16384; socket_table[1] = &so[1]; trimming = 1;
      pthread_t cut; if (round & 2) pthread_create(&cut, NULL, trimmer, NULL); pthread_create(&t, NULL, reader, (void *)(uintptr_t)(round < 4));
      if (round & 1) usleep(2000);
      ssize_t n = how ? 120000 : 60000;
      for (size_t at = 0; at < ALL; at += n) {
        ssize_t r = how ? stream_sendmsg(&so[0], &(struct msghdr){(struct iovec[]){{data + at, 50000}, {data + at + 50000, n - 50000}}, 2}, 0)
                        : unix_send_impl(&so[0], data + at, n, 0);
        assert(r == n);
      }
      pthread_join(t, NULL); assert(sleeps); __atomic_store_n(&trimming, 0, __ATOMIC_SEQ_CST); if (round & 2) pthread_join(cut, NULL);
    }
    /* Half full: part of a message fits, then nobody reads. */
    #define HALF() do { fresh(); assert(unix_send_impl(&so[0], data, 200000, 0) == 200000); } while (0)
    HALF(); ssize_t fits = send_as(how, 262144, 0x40); assert(fits > 0 && fits < 262144);
    assert(send_as(how, 100000, 0x40) == -11);
    HALF(); us[0].sndtimeo_ms = 100; uint64_t t0 = lapic_timer_get_ticks();
    assert(send_as(how, 262144, 0) == fits); t0 = lapic_timer_get_ticks() - t0; assert(t0 >= 100 && t0 < 1000);
    t0 = lapic_timer_get_ticks(); assert(send_as(how, 100000, 0) == -11); assert(lapic_timer_get_ticks() - t0 >= 100);
    HALF(); pthread_create(&t, NULL, later, &me); assert(send_as(how, 262144, 0) == fits); assert(send_as(how, 100000, 0) == -4);
    pthread_join(t, NULL); me.signal = false;
    HALF(); pthread_create(&t, NULL, later, NULL); assert(send_as(how, 262144, 0) == fits); pthread_join(t, NULL); assert(send_as(how, 100000, 0) == -32);
  }
  assert(trims);
  for (int how = 0; how < 2; how++) {
    fresh(); so[1].domain = AF_UNIX; socket_table[1] = &so[1];
    while (send_as(how, 262144, 0x40) > 0) ;
    pthread_create(&t, NULL, drain_and_trim, NULL); assert(send_as(how, 100000, 0) == 100000); pthread_join(t, NULL);
    /* Little memory: the ring stays smaller than the message, and the reader
     * already sleeps. Without a wake-up halfway both would wait for ever. */
    fresh(); max_alloc = 8192; pthread_create(&t, NULL, reader, NULL); usleep(50000);
    assert(send_as(how, ALL, 0) == ALL); pthread_join(t, NULL); max_alloc = -1;
  }
  puts("unix_send: PASS");
}
