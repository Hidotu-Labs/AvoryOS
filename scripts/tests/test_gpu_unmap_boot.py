#!/usr/bin/env python3
"""Boot check for unmap_mapping_range(), which GPU drivers call to take a
buffer away from every program that has it mapped.

Uses the /dev/kpi_dmabuf test buffer. After the call no process may still have
a translation, neighbouring memory must be untouched, and the buffer's pages
must stay the driver's: the VERIFY call checks their reference counts, and the
number of free pages must not grow or shrink over many rounds."""
from boot_probe import run_probe

INIT = r'''
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define ALLOC _IOWR('K', 1, unsigned long)
#define FREE_PAGES _IOR('K', 7, unsigned long)
#define VERIFY _IO('K', 9)
#define UNMAP _IO('K', 10)
#define PRESENT _IOWR('K', 11, unsigned long)
enum { PAGES = 1500, ROUNDS = 200 };
#define SIZE (PAGES * 4096ul)
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAILED " __VA_ARGS__); puts(""); } } while (0)
static double ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static int present(int dev, char *m) { int n = 0; for (int i = 0; i < PAGES; i++) n += ioctl(dev, PRESENT, m + i * 4096ul) == 1; return n; }
static double unmap_ms;
static void round_trip(int dev, int check) {
  int fd = ioctl(dev, ALLOC, (unsigned long)PAGES); CHECK(fd >= 0, "alloc errno=%d", errno); if (fd < 0) return;
  /* The buffer sits between two pages of ordinary memory. */
  char *area = mmap(0, SIZE + 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); area[0] = 'a'; area[SIZE + 4096] = 'z';
  char *m = mmap(area + 4096, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0); CHECK(m == area + 4096, "mmap errno=%d", errno);
  if (m != area + 4096) return;
  for (int i = 0; i < PAGES; i++) m[i * 4096ul] = (char)i;
  int go[2], ready[2], status = 0; pid_t child = 0; char c;
  if (check) {
    CHECK(present(dev, m) == PAGES, "only %d pages mapped", present(dev, m));
    pipe(go); pipe(ready); fflush(stdout);
    if (!(child = fork())) {
      volatile char x = 0; for (int i = 0; i < PAGES; i++) x += m[i * 4096ul];
      write(ready[1], "r", 1); read(go[0], &c, 1); _exit(present(dev, m) != 0 || area[0] != 'a');
    }
    read(ready[0], &c, 1);
  }
  double t = ms(); CHECK(ioctl(dev, UNMAP) == 0, "unmap errno=%d", errno); unmap_ms += ms() - t;
  if (check) {
    CHECK(present(dev, m) == 0, "%d pages still mapped", present(dev, m));
    write(go[1], "g", 1); waitpid(child, &status, 0); CHECK(status == 0, "child still has the buffer, status %#x", status);
    close(go[0]); close(go[1]); close(ready[0]); close(ready[1]);
  }
  CHECK(area[0] == 'a' && area[SIZE + 4096] == 'z', "neighbouring memory changed");
  CHECK(ioctl(dev, VERIFY) == PAGES, "page reference counts, errno=%d", errno);
  munmap(area, SIZE + 8192); close(fd);
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); mount("devtmpfs", "/dev", "devtmpfs", 0, 0); sleep(2); puts("GPU_UNMAP_BOOT: START");
  int dev = open("/dev/kpi_dmabuf", O_RDWR); CHECK(dev >= 0, "open errno=%d", errno);
  if (dev >= 0) {
    for (int i = 0; i < 5; i++) round_trip(dev, 1);
    long before = ioctl(dev, FREE_PAGES); unmap_ms = 0;
    for (int i = 0; i < ROUNDS; i++) round_trip(dev, 0);
    long after = ioctl(dev, FREE_PAGES);
    printf("unmap of %d pages: %.3f ms; free pages %ld, then %ld\n", PAGES, unmap_ms / ROUNDS, before, after);
    CHECK(after - before < 1500 && before - after < 1500, "free pages moved by %ld", after - before);
  }
  puts(bad ? "GPU_UNMAP_BOOT: FAIL" : "GPU_UNMAP_BOOT: PASS"); sleep(1); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    run_probe('gpu-unmap-boot', INIT, 'GPU_UNMAP_BOOT: PASS', timeout=120,
              kernel_cmdline='kpi_amdgpu=0 boot_selftest=1 init=/bin/probe-init')
    print('PASS')
