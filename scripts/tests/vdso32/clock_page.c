/* A 32-bit program that loads the real vdso32.so: through the dynamic loader,
 * which checks what libc needs from it, and as the kernel maps it. */
#define _GNU_SOURCE
#include <errno.h>
#include <execinfo.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
struct ts64 { int64_t sec, nsec; };
#define CHECK(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      printf("FAIL line %d: %s\n", __LINE__, #c);                              \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)
static uint64_t tsc(void) {
  uint64_t t;
  __asm__ volatile("rdtsc" : "=A"(t));
  return t;
}
static int kernel_clock(int id, struct ts64 *ts) {
  int r;
  __asm__ volatile("int $0x80" : "=a"(r) : "0"(403), "b"(id), "c"(ts) : "memory");
  return r;
}
static int64_t ns(struct ts64 t) { return t.sec * 1000000000 + t.nsec; }

static volatile int unwound;
static __attribute__((noinline)) int wait_in_kernel(void) {
  int r = syscall(SYS_pause);
  __asm__ volatile("");
  return r;
}
static void on_alarm(int sig) {
  void *pc[32];
  int n = backtrace(pc, 32);
  for (int i = 0; i < n; i++)
    unwound |= (uintptr_t)pc[i] - (uintptr_t)wait_in_kernel < 64;
}

int main(int argc, char **argv) {
  /* No clock data after the file's end: every call must reach the kernel. */
  void *h = dlopen(argv[1], RTLD_NOW);
  if (!h) printf("%s\n", dlerror());
  CHECK(h);
  int (*get64)(int, struct ts64 *) = dlvsym(h, "__vdso_clock_gettime64", "LINUX_2.6");
  int (*get32)(int, int32_t *) = dlvsym(h, "__vdso_clock_gettime", "LINUX_2.6");
  int (*tod)(int32_t *, int32_t *) = dlvsym(h, "__vdso_gettimeofday", "LINUX_2.6");
  int32_t (*wall)(int32_t *) = dlvsym(h, "__vdso_time", "LINUX_2.6");
  CHECK(get64 && get32 && tod && wall);
  struct ts64 a, b;
  for (int id = 0; id <= 7; id++) {
    int32_t old[2];
    CHECK(kernel_clock(id, &a) == 0 && get64(id, &b) == 0);
    CHECK(ns(b) - ns(a) >= 0 && ns(b) - ns(a) < 100000000);
    CHECK(get32(id, old) == 0 && old[0] - b.sec <= 1);
  }
  CHECK(get64(99, &a) == -22 && get32(99, (int32_t *)&a) == -22);
  int32_t tv[2], tz[2] = {5, 5};
  CHECK(tod(tv, tz) == 0 && !tz[0] && !tz[1] && kernel_clock(0, &a) == 0);
  CHECK(a.sec - tv[0] <= 1 && a.sec - wall(NULL) <= 1);

  /* As with AT_SYSINFO: libc makes its system calls through the entry point. */
  int hfd = open(argv[1], O_RDONLY);
  uint32_t entry = 0;
  CHECK(pread(hfd, &entry, 4, 24) == 4 && close(hfd) == 0);
  void *vsyscall = dlvsym(h, "__kernel_vsyscall", "LINUX_2.5");
  CHECK(entry && vsyscall == (char *)wall - strtoul(argv[2], NULL, 16) + entry);
  void *host_entry;
  __asm__("movl %%gs:0x10, %0; movl %1, %%gs:0x10" : "=&r"(host_entry) : "r"(vsyscall));
  int pid = getpid(), st;
  pid_t child = fork();
  if (!child) _exit(getppid() == pid ? 7 : 1);
  CHECK(waitpid(child, &st, 0) == child && WEXITSTATUS(st) == 7);
  CHECK(syscall(SYS_close, 9999) == -1 && errno == EBADF);
  /* A signal inside the entry point: the backtrace must get past it. */
  signal(SIGALRM, on_alarm);
  ualarm(50000, 0);
  CHECK(wait_in_kernel() == -1 && errno == EINTR && unwound);
  __asm__("movl %0, %%gs:0x10" : : "r"(host_entry));

  /* The page as the kernel builds it, with this CPU's real TSC rate. */
  char *page = mmap(NULL, 4096, 7, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  int fd = open(argv[1], O_RDONLY);
  CHECK(page != MAP_FAILED && fd >= 0 && read(fd, page, 0xE00) > 0);
  uint64_t t0, t1, data[12] = {0};
  kernel_clock(4, &a), t0 = tsc();
  usleep(200000);
  kernel_clock(4, &b), t1 = tsc();
  uint64_t khz = (t1 - t0) * 1000000 / (ns(b) - ns(a)), hz = khz * 1000;
  data[0] = t0, data[1] = khz, data[2] = 1000, data[3] = hz, data[5] = 20;
  /* 2^84 / hz by long division, as the kernel's 128-bit one gives. */
  uint64_t q = 0, r = 0;
  for (int bit = 84; bit >= 0; bit--) {
    r = r << 1 | (bit == 84);
    q <<= 1;
    if (r >= hz) r -= hz, q |= 1;
  }
  data[4] = q + 1;
  data[6] = (1000000000ULL << 32) / hz;
  data[10] = a.sec, data[11] = a.nsec;
  memcpy(page + 0xE00, data, sizeof(data));
  get64 = (void *)(page + ((char *)get64 - (char *)dlsym(h, "__vdso_time")) +
                   strtoul(argv[2], NULL, 16));
  int64_t last = 0, worst = 0;
  for (int i = 0; i < 200000; i++) {
    CHECK(kernel_clock(4, &a) == 0 && get64(4, &b) == 0);
    int64_t off = ns(b) - ns(a);
    if (off < 0) off = -off;
    if (off > worst && i % 100 == 0) worst = off;
    CHECK(ns(b) >= last && b.nsec >= 0 && b.nsec < 1000000000);
    last = ns(b);
  }
  CHECK(worst < 1000000); /* rate error of the calibration above */
  get64(0, &b), get64(1, &a);
  CHECK(b.sec - a.sec == 1000 || b.sec - a.sec == 999);

  enum { N = 300000 };
  uint64_t c0 = tsc();
  for (int i = 0; i < N; i++) kernel_clock(4, &a);
  uint64_t c1 = tsc();
  for (int i = 0; i < N; i++) get64(4, &a);
  uint64_t c2 = tsc();
  printf("PASS clock page; one read on this host: int 0x80 %u ns, page %u ns\n",
         (unsigned)((c1 - c0) * 1000000 / khz / N),
         (unsigned)((c2 - c1) * 1000000 / khz / N));
  return 0;
}
