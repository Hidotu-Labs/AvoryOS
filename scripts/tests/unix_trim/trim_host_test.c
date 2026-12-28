#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef pthread_mutex_t spinlock_t;
#define spinlock_acquire pthread_mutex_lock
#define spinlock_release pthread_mutex_unlock
#define kfree free
#define kmalloc_fallback malloc
#define AF_UNIX 1
#define SOCKET_MAX_COUNT 16
#define SOCKET_DEFAULT_RCVBUF 262144
#define UNIX_RECV_BUF_MIN 4096
typedef struct socket { int domain, rcvbuf; void *sk; uint64_t refcount; } socket_t;
typedef struct unix_sock {
  socket_t *parent;
  uint8_t *recv_buf;
  size_t recv_buf_size, recv_buf_head, recv_buf_tail, recv_buf_count, recv_buf_mask;
  size_t bytes_written, trim_mark;
  spinlock_t recv_lock;
} unix_sock_t;
static socket_t *socket_table[SOCKET_MAX_COUNT];
static spinlock_t socket_table_lock = PTHREAD_MUTEX_INITIALIZER;
static bool socket_try_get(socket_t *s) {
  uint64_t r = __atomic_load_n(&s->refcount, __ATOMIC_ACQUIRE);
  while (r) if (__atomic_compare_exchange_n(&s->refcount, &r, r + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
  return false;
}
static void socket_put(socket_t *s) { assert(__atomic_fetch_sub(&s->refcount, 1, __ATOMIC_ACQ_REL) > 1); }
#include "real.inc"

#define PAIRS 4
#define TOTAL (8u << 20)
static socket_t socks[PAIRS];
static unix_sock_t usks[PAIRS];
static volatile int running = PAIRS;
static size_t trims;

static void put(unix_sock_t *u, const uint8_t *p, size_t n) {
  while (n) {
    spinlock_acquire(&u->recv_lock);
    assert(unix_ensure_recv_buf(u, n));
    size_t room = u->recv_buf_size - u->recv_buf_count, c = n < room ? n : room;
    if (c) u->recv_buf_tail = unix_ring_append(u->recv_buf, u->recv_buf_size, u->recv_buf_tail, p, c);
    u->recv_buf_count += c; u->bytes_written += c;
    spinlock_release(&u->recv_lock);
    p += c; n -= c;
  }
}
static size_t get(unix_sock_t *u, uint8_t *p, size_t n) {
  spinlock_acquire(&u->recv_lock);
  size_t c = n < u->recv_buf_count ? n : u->recv_buf_count;
  if (c) {
    u->recv_buf_head = unix_ring_consume(u->recv_buf, u->recv_buf_size, u->recv_buf_head, p, c);
    if (!(u->recv_buf_count -= c)) u->recv_buf_head = u->recv_buf_tail = 0;
  }
  spinlock_release(&u->recv_lock);
  return c;
}
static void *sender(void *a) {
  unsigned seed = (uintptr_t)a; uint8_t b[20000]; uint32_t at = 0;
  while (at < TOTAL) {
    size_t n = 1 + rand_r(&seed) % sizeof(b);
    if (n > TOTAL - at) n = TOTAL - at;
    for (size_t i = 0; i < n; i++) b[i] = (at + i) * 31 >> 3;
    put(a, b, n); at += n;
  }
  return NULL;
}
static void *reader(void *a) {
  unsigned seed = (uintptr_t)a + 1; uint8_t b[20000]; uint32_t at = 0;
  while (at < TOTAL) {
    size_t n = get(a, b, 1 + rand_r(&seed) % sizeof(b));
    for (size_t i = 0; i < n; i++) assert(b[i] == (uint8_t)((at + i) * 31 >> 3));
    at += n;
  }
  __atomic_sub_fetch(&running, 1, __ATOMIC_SEQ_CST);
  return NULL;
}
int main(void) {
  for (int i = 0; i < PAIRS; i++) {
    socks[i] = (socket_t){AF_UNIX, SOCKET_DEFAULT_RCVBUF, &usks[i], 1};
    usks[i].parent = &socks[i]; pthread_mutex_init(&usks[i].recv_lock, NULL);
    socket_table[i * 2] = &socks[i];
  }
  static socket_t creating = {AF_UNIX, 0, NULL, 1}, inet = {2, 0, &inet, 1};
  socket_table[1] = &creating; socket_table[3] = &inet;

  /* A used ring survives the pass that first sees it, then goes. */
  uint8_t msg[5000], back[5000]; memset(msg, 7, sizeof(msg));
  put(&usks[0], msg, sizeof(msg));
  assert(!unix_trim_idle_buffers() && !unix_trim_idle_buffers()); /* unread data stays */
  assert(get(&usks[0], back, sizeof(back)) == 5000 && !memcmp(msg, back, 5000));
  assert(!unix_trim_idle_buffers());
  put(&usks[0], msg, 10); get(&usks[0], back, 10);
  assert(!unix_trim_idle_buffers()); /* used since the last pass */
  assert(unix_trim_idle_buffers() == 8192 && !usks[0].recv_buf);
  put(&usks[0], msg, 5000);
  assert(get(&usks[0], back, 5000) == 5000 && !memcmp(msg, back, 5000));

  pthread_t t[PAIRS * 2];
  for (int i = 0; i < PAIRS; i++) {
    pthread_create(&t[i * 2], NULL, sender, &usks[i]);
    pthread_create(&t[i * 2 + 1], NULL, reader, &usks[i]);
  }
  while (__atomic_load_n(&running, __ATOMIC_SEQ_CST))
    trims += unix_trim_idle_buffers() != 0;
  for (int i = 0; i < PAIRS * 2; i++) pthread_join(t[i], NULL);
  for (int i = 0; i < 2; i++) unix_trim_idle_buffers();
  for (int i = 0; i < PAIRS; i++) assert(!usks[i].recv_buf && socks[i].refcount == 1);
  assert(trims);
  printf("unix_trim: PASS (%zu passes freed rings under traffic)\n", trims);
}
