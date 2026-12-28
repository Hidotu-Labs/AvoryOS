#!/usr/bin/env python3
"""Boot check that MAP_SHARED|MAP_ANONYMOUS memory stays shared after fork.

Pages first touched after fork must be common to every process holding the
mapping, whatever is unmapped, moved or protected in between, and the memory
must be freed with the last mapping. Private mappings must stay private.
"""
from boot_probe import run_probe
from test_file_fault_cluster_boot import prepare_disk

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <unistd.h>
#define P 4096
#define SH (MAP_SHARED | MAP_ANONYMOUS)
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAILED line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)
static char *map(size_t n, int f) { char *p = mmap(0, n, 3, f, -1, 0); if (p == MAP_FAILED) { fails++; printf("FAILED mmap %zu errno %d\n", n, errno); _exit(1); } return p; }
#define CHILD(body) do { pid_t c_ = fork(); int s_; if (!c_) { body; _exit(0); } waitpid(c_, &s_, 0); CHECK(s_ == 0, "child status %x", s_); } while (0)
static long avail(void) { FILE *f = fopen("/proc/meminfo", "r"); char l[128]; long v = 0; while (f && fgets(l, 128, f)) if (sscanf(l, "MemAvailable: %ld", &v) == 1) break; if (f) fclose(f); return v; }
static void body(void) {
  for (int pages = 1; pages <= 1024; pages *= 4) for (int touch = 0; touch < 3; touch++) {
    volatile char *m = map(pages * P, SH); if (touch == 1) (void)m[0]; if (touch == 2) m[0] = 1;
    CHILD(for (int i = 0; i < pages; i++) { if (i && m[i * P + 9]) _exit(3); m[i * P] = 7 + i; });
    int bad = 0; for (int i = 0; i < pages; i++) bad += m[i * P] != (char)(7 + i); CHECK(!bad, "pages %d touch %d bad %d", pages, touch, bad);
    m[0] = 99; CHILD(if (m[0] != 99) _exit(4)); munmap((void *)m, pages * P); }
  /* Siblings and grandchildren; the mapping outlives its creator's view. */
  int *n = (int *)map(64 * P, SH); pid_t k[8]; for (int i = 0; i < 8; i++) if (!(k[i] = fork())) { CHILD(for (int j = 0; j < 20000; j++) __atomic_add_fetch(&n[(j % 64) * 1024], 1, 5)); for (int j = 0; j < 20000; j++) __atomic_add_fetch(&n[(j % 64) * 1024], 1, 5); _exit(fails); }
  for (int i = 0; i < 8; i++) { int s; waitpid(k[i], &s, 0); CHECK(!s, "sibling %x", s); } long sum = 0; for (int i = 0; i < 64; i++) sum += n[i * 1024]; CHECK(sum == 320000, "sum %ld", sum); munmap(n, 64 * P);
  int go[2]; pipe(go); char *o = map(4 * P, SH), *r = map(P, SH); pid_t c = fork(); if (!c) { char x; close(go[1]); read(go[0], &x, 1); r[0] = o[P] == 0 && o[0] == 5; o[P] = 1; _exit(0); } o[0] = 5; munmap(o, 4 * P); close(go[1]); close(go[0]); waitpid(c, 0, 0); CHECK(r[0] == 1, "after creator unmapped"); munmap(r, P);
  /* Process-shared lock in memory first touched after fork. */
  struct { pthread_mutex_t m; long v; } *l = (void *)map(P, SH); pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED);
  pthread_mutex_init(&l->m, &a); for (int i = 0; i < 6; i++) if (!(k[i] = fork())) { for (int j = 0; j < 30000; j++) { pthread_mutex_lock(&l->m); l->v++; pthread_mutex_unlock(&l->m); } _exit(0); } for (int i = 0; i < 6; i++) waitpid(k[i], 0, 0); CHECK(l->v == 180000, "mutex %ld", l->v); munmap(l, P);
  /* Partial unmap, MAP_FIXED over part, mprotect, mremap, madvise. */
  char *m = map(16 * P, SH); munmap(m + 4 * P, 4 * P); CHECK(mmap(m + 8 * P, 2 * P, 3, SH | MAP_FIXED, -1, 0) == m + 8 * P, "fixed %d", errno);
  CHILD(m[0] = 1; m[8 * P] = 2; m[9 * P] = 3; m[15 * P] = 4); CHECK(m[0] == 1 && m[8 * P] == 2 && m[9 * P] == 3 && m[15 * P] == 4 && !m[10 * P], "pieces %d %d %d %d", m[0], m[8 * P], m[9 * P], m[15 * P]); munmap(m, 16 * P);
  m = map(8 * P, SH); mprotect(m, 8 * P, PROT_READ); CHILD(mprotect(m, 8 * P, 3); m[3 * P] = 8); CHECK(m[3 * P] == 8, "mprotect"); mprotect(m, 8 * P, 3);
  CHECK(!madvise(m, 8 * P, MADV_DONTNEED) && m[3 * P] == 8, "DONTNEED lost data"); char *q = mremap(m, 8 * P, 5000 * P, MREMAP_MAYMOVE); CHECK(q != MAP_FAILED, "mremap %d", errno); if (q != MAP_FAILED) { CHILD(q[5 * P] = 6); CHECK(q[3 * P] == 8 && q[5 * P] == 6, "after mremap"); munmap(q, 5000 * P); }
  m = map(P * 2 + 100, SH); m[3 * P - 1] = 4; CHECK(m[3 * P - 1] == 4, "tail"); CHECK(!msync(m, P, MS_SYNC), "msync %d", errno); FILE *f = fopen("/proc/self/maps", "r"); char line[512]; int seen = 0; while (f && fgets(line, 512, f)) if ((char *)strtoul(line, 0, 16) == m) { seen = !!strstr(line, "rw-s"); printf("maps: %s", line); } if (f) fclose(f); CHECK(seen, "maps entry"); munmap(m, 3 * P);
  m = map(8 * P, MAP_PRIVATE | MAP_ANONYMOUS); m[0] = 1; CHILD(m[0] = 2; m[P] = 3); CHECK(m[0] == 1 && !m[P], "private leaked"); munmap(m, 8 * P);
  m = mmap(0, 1ul << 31, 3, SH | MAP_NORESERVE, -1, 0); CHECK(m != MAP_FAILED, "2 GiB sparse"); if (m != MAP_FAILED) { CHILD(m[(1ul << 31) - 1] = 5); CHECK(m[(1ul << 31) - 1] == 5, "2 GiB end"); munmap(m, 1ul << 31); }
  CHECK(mmap(0, 0, 3, SH, -1, 0) == MAP_FAILED && errno == EINVAL, "zero length");
  /* 6 GiB in total on a 2 GiB machine: everything must be freed each time. */
  long before = avail(); for (int i = 0; i < 96; i++) { m = map(64 << 20, SH); CHILD(for (size_t b = 0; b < 32 << 20; b += P) m[b] = 1); for (size_t b = 32 << 20; b < 64 << 20; b += P) m[b] = 1; CHECK(m[0] == 1, "round %d", i); munmap(m, 64 << 20); } for (int i = 0; i < 2000; i++) { m = map(P, SH); m[0] = 1; munmap(m, P); } sleep(1); long after = avail(); printf("available %ld -> %ld kB\n", before, after); CHECK(after > before - 40000, "leak");
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); puts("SHARED_ANON_BOOT: START"); mount(0, "/", 0, MS_REMOUNT, 0); mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, 0);
  pid_t c = fork(); if (!c) { body(); printf("fails=%d\n", fails); _exit(!!fails); } int s; while (waitpid(c, &s, 0) != c);
  sleep(1); puts(s ? "SHARED_ANON_BOOT: FAIL" : "SHARED_ANON_BOOT: PASS"); sleep(1); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''
INIT = INIT.replace('#include <sys/reboot.h>\n', '#include <sys/reboot.h>\n#include <sys/stat.h>\n')

if __name__ == '__main__':
    run_probe('shared-anon-boot', INIT, 'SHARED_ANON_BOOT: PASS', filesystem='ext4',
              timeout=75, prepare_disk=prepare_disk, memory='2G')
    print('PASS')
