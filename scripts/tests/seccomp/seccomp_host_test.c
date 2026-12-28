/* Host test for the call cache in kernel/src/sched/seccomp/seccomp.c: random
 * filter chains must decide every call as an uncached run of them does. */
#include "../../../kernel/src/sched/seccomp/seccomp.c"

extern void *malloc(size_t);
extern void free(void *);
extern void exit(int) __attribute__((noreturn));
extern int printf(const char *, ...);
#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("FAIL line %d (seed %u): %s\n", __LINE__, seed, #c);              \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)
static unsigned seed, state;
static unsigned rnd(unsigned n) {
  state = state * 1664525 + 1013904223;
  return (state >> 8) % n;
}

volatile bool cpu_gs_installed = false;
bool cpu_has_smap_flag;
static struct cpu_info host_cpu;
struct cpu_info *cpu_get_current_slow(void) { return &host_cpu; }
hal_irq_state_t hal_irq_save(void) { return 0; }
void hal_irq_restore(hal_irq_state_t s) {}
void hal_irq_enable(void) {}
void hal_irq_disable(void) {}
bool hal_irq_enabled(void) { return true; }
void tlb_shootdown_poll(void) {}
void vfs_rcu_poll(void) {}
void lockdiag_spin_begin(const void *l, uint64_t ip) {}
void lockdiag_spin_end(const void *l) {}
void kprintf(const char *f, ...) {}
static int live;
void *kmalloc_fallback(size_t n) { live++; return malloc(n); }
void kfree(void *p) { if (p) live--; free(p); }
spinlock_t tid_lock;
struct thread *global_thread_list;
#define running host_cpu.current_thread
bool capability_has_init_ns(struct thread *t, unsigned c) { return true; }
uint32_t pid_namespace_tid(struct thread *a, struct thread *b) { return b->tid; }
size_t copy_from_user(void *d, const void *s, size_t n) { memcpy(d, s, n); return 0; }
static int traps, kills;
void signal_send(struct thread *t, int sig) { traps++; }
void sched_terminate_thread_group(struct thread *t) {}
static void *kill_jump[5];
void process_do_exit(uint64_t status) { kills++; __builtin_longjmp(kill_jump, 1); }

static const uint32_t arches[] = {0xC000003EU, 0x40000003U, 0xC00000B7U};
static const uint32_t rets[] = {SC_ALLOW, SC_ALLOW, SC_ALLOW, SC_ERRNO | 13,
                                SC_ERRNO | 1, SC_TRAP, 0, SC_KILL_PROCESS,
                                0x7ff00000U};

/* Valid random programs, mostly comparisons of the number, the architecture,
 * the address and the arguments. */
static int install(struct thread *t, bool tsync) {
  struct sc_instruction p[40];
  unsigned n = 2 + rnd(38);
  for (unsigned i = 0; i < n; i++) {
    unsigned left = n - i - 1;
    p[i] = (struct sc_instruction){0x20, 0, 0, 0};
    if (!left || rnd(8) == 0) {
      p[i].code = 0x06;
      p[i].k = rets[rnd(9)];
      continue;
    }
    switch (rnd(6)) {
    case 0: p[i].k = 0; break;
    case 1: p[i].k = rnd(2) * 4; break;
    case 2: p[i].k = rnd(4) ? 0 : rnd(16) * 4; break;
    case 3: p[i].code = 0x54; p[i].k = rnd(1024); break;
    default:
      p[i].code = (uint16_t[]){0x15, 0x15, 0x25, 0x35, 0x45}[rnd(5)];
      p[i].k = rnd(5) ? rnd(520) : arches[rnd(3)];
      p[i].jt = rnd(left > 9 ? 9 : left);
      p[i].jf = rnd(left > 9 ? 9 : left);
    }
  }
  struct { uint16_t count; uint64_t ptr; } prog = {n, (uint64_t)p};
  running = t;
  return (int)seccomp_control(1, tsync, (uint64_t)&prog);
}

static uint32_t plain(struct thread *t, const struct sc_data *d) {
  uint32_t result = SC_ALLOW;
  for (struct seccomp_filter *f = t->seccomp_filter; f; f = f->prev) {
    uint32_t r = sc_run(f, d, false);
    if (!sc_action_supported(r & SC_MASK)) r = SC_KILL_PROCESS;
    if ((int32_t)(r & SC_MASK) < (int32_t)(result & SC_MASK)) result = r;
  }
  return result;
}

static unsigned long decided[4], cached;
static void call(struct thread *t) {
  struct sc_data d = {.nr = rnd(20) ? rnd(40) * 13 : (uint32_t)-rnd(3),
                      .arch = arches[rnd(20) ? rnd(2) : 2], .ip = rnd(600)};
  for (int i = 0; i < 6; i++) d.args[i] = rnd(3) ? rnd(600) : ~0ULL;
  uint32_t want = plain(t, &d);
  struct syscall_regs regs = {.rax = 77, .rip = d.ip};
  int traps0 = traps, kills0 = kills;
  running = rnd(4) ? t : NULL; /* NULL: an io_uring worker asks for t */
  uint32_t refs = t->seccomp_filter ? t->seccomp_filter->refs : 0;
  volatile bool ok = false;
  if (!__builtin_setjmp(kill_jump))
    ok = seccomp_syscall(t, &regs, d.nr, d.arch, d.args);
  if (t->seccomp_filter) {
    CHECK(t->seccomp_filter->refs == refs);
    cached += sc_always_allowed(t->seccomp_filter, d.nr, d.arch);
  }
  switch (want & SC_MASK) {
  case SC_ALLOW: decided[0]++; CHECK(ok && regs.rax == 77); break;
  case SC_ERRNO: decided[1]++;
    CHECK(!ok && regs.rax == (uint64_t)-(int64_t)(want & 0xffff)); break;
  case SC_TRAP: decided[2]++; CHECK(!ok && traps == traps0 + 1); break;
  default: decided[3]++; CHECK(!ok && kills == kills0 + 1);
  }
}

int main(void) {
  for (seed = 1; seed <= 6000; seed++) {
    state = seed * 7919;
    struct thread *t[2];
    for (int i = 0; i < 2; i++) {
      t[i] = malloc(sizeof(struct thread));
      memset(t[i], 0, sizeof(struct thread));
      t[i]->tid = 10 + i, t[i]->tgid = 10;
      t[i]->state = THREAD_RUNNING;
    }
    t[0]->global_next = t[1];
    global_thread_list = t[0];
    for (int round = 0; round < 4; round++) {
      int r = install(t[rnd(2)], rnd(2));
      CHECK(r == 0 || r == 10 || r == 11 || r == -22);
      if (rnd(4) == 0) seccomp_inherit(t[1], t[0]);
      for (int i = 0; i < 60; i++) call(t[rnd(2)]);
    }
    seccomp_release_task(t[0]);
    seccomp_release_task(t[1]);
    CHECK(live == 0);
    free(t[0]);
    free(t[1]);
  }
  CHECK(decided[0] && decided[1] && decided[2] && decided[3] && cached);
  printf("PASS seccomp: %lu allowed (%lu from the cache), %lu errno, %lu trap, "
         "%lu kill\n", decided[0], cached, decided[1], decided[2], decided[3]);
  return 0;
}
