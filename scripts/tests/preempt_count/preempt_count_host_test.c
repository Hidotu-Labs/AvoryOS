/* linuxkpi/preempt_count.h with GS pointing at a fake CPU, as in the kernel.
 * A fast timer signal stands in for interrupts that take locks themselves. */
#include <asm/prctl.h>
#include <linuxkpi/preempt_count.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); _exit(1); } } while (0)
struct fake_cpu { char before[KPI_PREEMPT_COUNT_OFFSET]; unsigned int count; char after[60]; } __attribute__((aligned(64)));
static struct fake_cpu cpus[4];
static volatile unsigned long interrupts;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void interrupt(int sig) {
  unsigned int before = kpi_preempt_count_read();
  kpi_preempt_count_add(2);
  CHECK(kpi_preempt_count_read() == before + 2);
  CHECK(kpi_preempt_count_sub(2) == before);
  __atomic_add_fetch(&interrupts, 1, __ATOMIC_RELAXED);
  (void)sig;
}
static void *cpu(void *arg) {
  struct fake_cpu *me = arg;
  syscall(SYS_arch_prctl, ARCH_SET_GS, me);
  struct sigevent ev = {.sigev_notify = SIGEV_THREAD_ID, .sigev_signo = SIGUSR1};
  ev._sigev_un._tid = (int)syscall(SYS_gettid);
  timer_t timer;
  struct itimerspec every = {{0, 50000}, {0, 50000}};
  CHECK(!timer_create(CLOCK_MONOTONIC, &ev, &timer) && !timer_settime(timer, 0, &every, NULL));
  CHECK(kpi_preempt_count_sub(1) == 0 && me->count == 0); /* unbalanced */
  double end = now() + 3;
  while (now() < end)
    for (unsigned i = 0; i < 100000; i++) {
      unsigned n = i % 5 + 1;
      kpi_preempt_count_add(1);
      kpi_preempt_count_add(n);
      CHECK(me->count == n + 1);
      CHECK(kpi_preempt_count_sub(n) == 1);
      CHECK(kpi_preempt_count_sub(1) == 0);
    }
  timer_delete(timer);
  CHECK(me->count == 0);
  double t = now();
  for (int i = 0; i < 50000000; i++) { kpi_preempt_count_add(1); kpi_preempt_count_sub(1); }
  if (me == cpus) printf("one pair: %.2f ns\n", (now() - t) / 50000000 * 1e9);
  return NULL;
}
int main(void) {
  pthread_t threads[4];
  memset(cpus, 0x5a, sizeof cpus);
  for (int i = 0; i < 4; i++) cpus[i].count = 0;
  signal(SIGUSR1, interrupt);
  for (int i = 0; i < 4; i++) pthread_create(&threads[i], NULL, cpu, &cpus[i]);
  for (int i = 0; i < 4; i++) pthread_join(threads[i], NULL);
  for (int i = 0; i < 4; i++)
    for (unsigned j = 0; j < sizeof cpus[0].before; j++) CHECK(cpus[i].before[j] == 0x5a);
  CHECK(interrupts > 1000);
  printf("PASS preempt count: %lu interrupts\n", interrupts);
}
