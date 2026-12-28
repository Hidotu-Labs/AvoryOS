/* Host test for kernel/src/drivers/pty.c. An edge-triggered epoll watcher only
 * sees what is announced, so after each step every poll bit that went from off
 * to on must have been passed to epoll_notify_event() for that node. */
#include "drivers/pty.h"
#include <ascension/fs/vfs.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <ascension/socket/epoll.h>
#include "smp/smp.h"

extern void *malloc(size_t), free(void *), exit(int) __attribute__((noreturn));
extern int printf(const char *, ...), rand(void);
extern void *memset(void *, int, size_t);
static const char *step;
static unsigned round_no;
#define CHECK(c, ...)                                                          \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("FAIL line %d, round %u, %s: ", __LINE__, round_no, step);        \
      printf(__VA_ARGS__);                                                     \
      printf("\n");                                                            \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

/* ---- kernel services ---- */
uint64_t lapic_timer_get_ticks(void) { return 1000; }
uint64_t lapic_timer_get_ms(void) { return 1000; }
volatile bool cpu_gs_installed = false;
static struct cpu_info host_cpu;
struct cpu_info *cpu_get_current_slow(void) { return &host_cpu; }
static struct thread *running;
struct thread *sched_get_current_slow(void) { return running; }
hal_irq_state_t hal_irq_save(void) { return 0; }
void hal_irq_restore(hal_irq_state_t s) {}
void hal_irq_enable(void) {}
void hal_irq_disable(void) {}
bool hal_irq_enabled(void) { return true; }
void tlb_shootdown_poll(void) {}
void vfs_rcu_poll(void) {}
void lockdiag_spin_begin(const void *l, uint64_t ip) { CHECK(0, "lock taken twice"); }
void lockdiag_spin_end(const void *l) {}
void *kmalloc(size_t n) { return malloc(n); }
void *kmalloc_fallback(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }
int kprintf(const char *f, ...) { return 0; }
void wait_queue_init(wait_queue_t *q) { memset(q, 0, sizeof *q); }
void wait_queue_add(wait_queue_t *q, wait_queue_entry_t *e) { q->head = e; }
void wait_queue_remove(wait_queue_t *q, wait_queue_entry_t *e) { q->head = NULL; }
static void *woken[64];
static unsigned wakes;
void wait_queue_wake_all(wait_queue_t *q) { if (q->head) woken[wakes++ % 64] = q; }
static void (*event)(void);
void sched_yield(void) {
  CHECK(running && running->state == THREAD_BLOCKED && event, "sleeps for ever");
  void (*e)(void) = event;
  event = NULL;
  wakes = 0;
  e();
  CHECK(wakes, "the sleeper was not woken");
  running->state = THREAD_RUNNING;
}
int jobctl_tty_check(struct vfs_node *n, uint32_t pgid, int sig) { return 0; }
static unsigned signals;
void signal_send_pgid(uint32_t pgid, int sig) { signals++; }
void pmm_free_page(void *p) {}
unsigned long copy_to_user(void *d, const void *s, unsigned long n) { __builtin_memcpy(d, s, n); return 0; }
unsigned long copy_from_user(void *d, const void *s, unsigned long n) { __builtin_memcpy(d, s, n); return 0; }
bool vmm_is_user_addr_range_valid(uint64_t a, uint64_t n) { return false; }
uint32_t pid_namespace_visible(void) { return 0; }
int jobctl_tty_validate_pgrp(void) { return 0; }

/* ---- the watchers ---- */
enum { SLAVES = 3 };
static vfs_node_t m, s[SLAVES];
static uint32_t told[1 + SLAVES];
void epoll_notify_event(vfs_node_t *n, uint32_t e) {
  if (n == &m) told[0] |= e;
  for (int i = 0; i < SLAVES; i++)
    if (n == &s[i]) told[1 + i] |= e;
}
static pty_pair_t *p;
static bool master_open;
static void look(int *bits) {
  int want = POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM;
  bits[0] = master_open ? ptmx_poll(&m, want) : 0;
  for (int i = 0; i < SLAVES; i++) bits[1 + i] = s[i].impl ? pty_slave_poll(&s[i], want) : 0;
}
static void setup(void) {
  int i = pty_alloc_pair();
  CHECK(i >= 0, "no pair");
  p = pty_get_pair(i);
  memset(&m, 0, sizeof m);
  memset(s, 0, sizeof s);
  m.device = p;
  m.flags = FS_NONBLOCK;
  p->master_node = &m;
  master_open = true;
  for (i = 0; i < SLAVES; i++) { s[i].device = p; s[i].flags = FS_NONBLOCK; }
}
static void teardown(void) {
  for (int i = 0; i < SLAVES; i++) if (s[i].impl) pty_slave_close(&s[i]);
  if (master_open) { p->master_open = false; ptmx_close(&m); master_open = false; }
}
static uint8_t buf[9000];
static const char text[] = "ab\ncd\r\x03\x7f\x04x";
static void fill(uint32_t n) { for (uint32_t i = 0; i < n; i++) buf[i] = rand() % 4 ? 'a' : text[rand() % (sizeof text - 1)]; }
static uint32_t amount(void) { return rand() % 3 ? 1 + rand() % 12 : 1 + rand() % 6000; }

static void random_steps(void) {
  static const char *const names[] = {"master write", "slave write", "master read", "slave read",
      "slave open", "slave close", "master flush", "slave flush", "mode", "master close"};
  for (round_no = 0; round_no < 4000; round_no++) {
    step = "setup";
    setup();
    unsigned steps = 1 + rand() % 60, bias = rand() % 4;
    for (unsigned k = 0; k < steps && master_open; k++) {
      int before[1 + SLAVES], after[1 + SLAVES], op = rand() % 40, i = rand() % SLAVES;
      op = op < 28 ? (rand() % 3 ? (int)bias : op % 4) : op < 32 ? 4 : op < 34 ? 5 : op - 28;
      if (op > 8) op = op == 9 ? 9 : 8;
      bool open = s[i].impl != 0;
      if ((op == 1 || op == 3 || op == 5 || op == 7) && !open) continue;
      step = names[op];
      look(before);
      memset(told, 0, sizeof told);
      uint32_t n = amount();
      switch (op) {
      case 0: fill(n); ptmx_write(&m, 0, n, buf); break;
      case 1: fill(n); { uint32_t r = pty_slave_write(&s[i], 0, n, buf); CHECK((before[1 + i] & POLLOUT) == 0 || (int)r > 0, "writable, yet the write gave %d", (int)r); } break;
      case 2: ptmx_read(&m, 0, n + 1, buf); break;
      case 3: if (p->termios.c_cc[VMIN]) pty_slave_read(&s[i], 0, n, buf); break;
      case 4: pty_slave_open(&s[i]); CHECK(s[i].flags & FS_POLL_NOTIFIES, "not marked"); before[1 + i] = ~0; break;
      case 5: pty_slave_close(&s[i]); break;
      case 6: ptmx_ioctl(&m, TCFLSH, rand() % 3); break;
      case 7: pty_slave_ioctl(&s[i], TCFLSH, rand() % 3); break;
      case 8: p->termios.c_lflag = rand() & (ICANON | ECHO | ISIG); p->termios.c_iflag = rand() & ICRNL;
              p->termios.c_oflag = rand() & (OPOST | ONLCR); p->pgid = rand() % 2; p->packet_mode = rand() % 2; break;
      case 9: p->master_open = false; { bool gone = !p->slave_open_count; ptmx_close(&m); master_open = false; if (gone) goto next; } break;
      }
      look(after);
      for (int w = 0; w < 1 + SLAVES; w++) {
        int rose = after[w] & ~before[w];
        CHECK((rose & ~told[w]) == 0, "%s became ready (%#x) but only %#x was announced", w ? "slave" : "master", rose, told[w]);
      }
    }
    teardown();
  next:;
  }
}
/* A blocked writer must end when the terminal goes away. */
static void go_away(void) { p->master_open = false; ptmx_close(&m); master_open = false; }
static void read_some(void) { CHECK(ptmx_read(&m, 0, 100, buf) == 100, "read"); }
static void blocked_writer(void) {
  static struct thread t;
  setup();
  pty_slave_open(&s[0]);
  memset(buf, 'a', sizeof buf);
  step = "one byte left";
  uint32_t room = PTY_BUFFER_SIZE - 1;
  CHECK(pty_slave_write(&s[0], 0, room - 1, buf) == room - 1, "fill");
  CHECK((int)pty_slave_write(&s[0], 0, 1, (uint8_t *)"\n") == -11, "a newline needs two bytes");
  s[0].flags &= ~FS_NONBLOCK;
  running = host_cpu.current_thread = &t;
  t.ctty = &s[0];
  extern struct thread *host_thread(struct thread *);
  host_thread(&t);
  step = "newline waits for room";
  event = read_some;
  CHECK(pty_slave_write(&s[0], 0, 1, (uint8_t *)"\n") == 1, "newline");
  step = "terminal closed under a writer";
  event = go_away;
  uint32_t r = pty_slave_write(&s[0], 0, 6000, buf);
  CHECK(r == 99, "wrote %d", (int)r);
  running = host_cpu.current_thread = NULL;
  pty_slave_close(&s[0]);
}
struct thread *host_thread(struct thread *t) {
  t->files = malloc(sizeof *t->files);
  memset(t->files, 0, sizeof *t->files);
  return t;
}
int main(void) {
  random_steps();
  blocked_writer();
  printf("pty: PASS\n");
  return 0;
}
