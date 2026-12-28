#!/usr/bin/env python3
"""Reserved ("unwritten") file space on ext4, checked by the guest and by Linux.

The free blocks of the disk start out full of junk. The guest reserves, writes,
shrinks and grows files at random next to a model of what they must contain, so
a block that shows its old contents is caught. After power off, e2fsck checks
the disk and debugfs reads every file back for a comparison with the model.

usage: test_fallocate_boot.py [1024|4096 ...]
"""
import re
import subprocess
import sys

from boot_probe import ROOT, run_probe

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 1
#endif
#define MAX (6u << 20)
static int failed;
static void fail(const char *what, int id, long at) {
  printf("FALLOC: FAIL %s file=%d at=%ld errno=%d\n", what, id, at, errno);
  failed = 1;
}
static unsigned next(unsigned *s) { return (*s = *s * 1664525u + 1013904223u) >> 7; }

/* Later reads have to come from the disk. */
static void drop(void) {
  sync();
  int f = open("/proc/sys/vm/drop_caches", O_WRONLY);
  if (f < 0 || write(f, "3", 1) != 1) fail("drop_caches", -1, 0);
  close(f);
}

static void check(int f, const unsigned char *model, long size, int id,
                  unsigned char *tmp, const char *what) {
  struct stat st;
  drop();
  if (fstat(f, &st) || st.st_size != size) { fail("size", id, st.st_size); return; }
  if (pread(f, tmp, MAX, 0) != size) { fail("short read", id, size); return; }
  if (memcmp(tmp, model, size)) {
    long i = 0;
    while (tmp[i] == model[i]) i++;
    fail(what, id, i);
  }
}

static void report(int id, const unsigned char *model, long size) {
  unsigned long long h = 1469598103934665603ull;
  for (long i = 0; i < size; i++) h = (h ^ model[i]) * 1099511628211ull;
  printf("FALLOC: FILE r%d %ld %016llx\n", id, size, h);
}

/* Random reserve / write / resize, checked against the model. */
static void *random_file(void *arg) {
  int id = (int)(long)arg;
  unsigned s = id * 7919 + 5;
  unsigned char *model = calloc(1, MAX), *data = malloc(MAX), *tmp = malloc(MAX);
  char path[32];
  long size = 0;
  snprintf(path, sizeof path, "/r%d", id);
  int f = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (f < 0) { fail("open", id, 0); return 0; }
  for (unsigned i = 0; i < MAX; i++) data[i] = next(&s) | 1;
  for (int op = 0; op < 400 && !failed; op++) {
    unsigned kind = next(&s) % 100;
    long at = next(&s) % (MAX - 700000);
    if (kind < 15) {
      long len = 1 + next(&s) % 700000;
      int keep = next(&s) & 1;
      if (fallocate(f, keep ? FALLOC_FL_KEEP_SIZE : 0, at, len)) fail("fallocate", id, at);
      if (!keep && at + len > size) size = at + len;
    } else if (kind < 93) {
      long len = kind < 70 ? 1 + next(&s) % 9000 : 1 + next(&s) % 300000;
      if (kind & 1) at &= ~1023l, len = (len + 1023) & ~1023l;
      if (pwrite(f, data + (op & 1023), len, at) != len) fail("pwrite", id, at);
      memcpy(model + at, data + (op & 1023), len);
      if (at + len > size) size = at + len;
    } else {
      long len = next(&s) % (MAX - 1);
      if (ftruncate(f, len)) fail("ftruncate", id, len);
      if (len < size) memset(model + len, 0, size - len);
      size = len;
    }
    if (op % 40 == 39) check(f, model, size, id, tmp, "contents");
  }
  check(f, model, size, id, tmp, "final contents");
  fsync(f);
  close(f);
  report(id, model, size);
  free(model); free(data); free(tmp);
  return 0;
}

/* Every other block of a reserved file: the most pieces a tree can get. */
static void comb(int id, long block) {
  unsigned char *model = calloc(1, MAX), *tmp = malloc(MAX);
  char path[32];
  snprintf(path, sizeof path, "/r%d", id);
  int f = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (posix_fallocate(f, 0, MAX)) fail("reserve", id, 0);
  check(f, model, MAX, id, tmp, "reserved space is not zero");
  for (int pass = 0; pass < 2; pass++) {
    /* the second pass fills most gaps, so pieces merge again */
    for (long at = pass ? block : 0; at < MAX; at += 2 * block) {
      if (pass && (at / block) % 10 == 1) continue;
      memset(model + at, 1 + (at / block) % 250, block);
      if (pwrite(f, model + at, block, at) != block) { fail("comb write", id, at); break; }
    }
    check(f, model, MAX, id, tmp, pass ? "comb filled" : "comb");
  }
  close(f);
  report(id, model, MAX);
  free(model); free(tmp);
}

/* Readers of a reserved file being filled see zeros or new data, never what the
 * disk held before, and a finished write stays visible. */
static volatile int race_done;
static unsigned char race_ready[MAX / 1024];
static void *race_reader(void *arg) {
  unsigned s = (long)arg * 31 + 1;
  unsigned char b[4096];
  int f = open("/r15", O_RDONLY);
  while (!race_done && !failed) {
    long block = next(&s) % (MAX / 1024 - 4);
    int ready = __atomic_load_n(&race_ready[block], __ATOMIC_ACQUIRE);
    if (pread(f, b, sizeof b, block * 1024) != sizeof b) { fail("race read", 15, block); break; }
    for (int i = 0; i < 4096; i++)
      if (b[i] != 0 && b[i] != 0x11) { fail("old disk contents", 15, block * 1024 + i); break; }
    if (ready && b[0] != 0x11) fail("finished write not visible", 15, block * 1024);
  }
  close(f);
  return 0;
}
static void *race_dropper(void *arg) {
  (void)arg;
  while (!race_done && !failed) {
    int f = open("/proc/sys/vm/drop_caches", O_WRONLY);
    if (write(f, "3", 1) != 1) fail("drop_caches", 15, 0);
    close(f);
    usleep(500);
  }
  return 0;
}
static void race(void) {
  unsigned char *model = malloc(MAX), *tmp = malloc(MAX);
  memset(model, 0x11, MAX);
  int f = open("/r15", O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (posix_fallocate(f, 0, MAX)) fail("reserve", 15, 0);
  pthread_t t[3];
  for (long i = 0; i < 2; i++) pthread_create(&t[i], 0, race_reader, (void *)i);
  pthread_create(&t[2], 0, race_dropper, 0);
  long blocks = MAX / 1024;
  for (long i = 0; i < blocks && !failed; i++) {
    long block = i * 1237 % blocks;
    if (pwrite(f, model, 1024, block * 1024) != 1024) fail("race write", 15, block);
    __atomic_store_n(&race_ready[block], 1, __ATOMIC_RELEASE);
  }
  race_done = 1;
  for (int i = 0; i < 3; i++) pthread_join(t[i], 0);
  if (!failed) check(f, model, MAX, 15, tmp, "after the race");
  close(f);
  report(15, model, MAX);
  free(model); free(tmp);
}

/* Reserve, use up the disk, then write into the middle of the reservation. */
static void full_disk(int id) {
  unsigned char *model = calloc(1, MAX), *tmp = malloc(MAX);
  static char junk[1 << 16];
  char path[32];
  snprintf(path, sizeof path, "/r%d", id);
  int f = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (posix_fallocate(f, 0, MAX)) fail("reserve", id, 0);
  int fill = open("/fill", O_CREAT | O_RDWR, 0644);
  long filled = 0;
  for (long step = sizeof junk; step >= 512; step /= 2)
    for (ssize_t n; (n = write(fill, junk, step)) > 0;) filled += n;
  printf("FALLOC: disk full after %ld MB, errno %d\n", filled >> 20, errno);
  for (long at = 3000; at < MAX - 5000; at += 50001) {
    memset(model + at, 7, 4000);
    if (pwrite(f, model + at, 4000, at) != 4000) { fail("write to reserved space", id, at); break; }
  }
  check(f, model, MAX, id, tmp, "full disk");
  close(f);
  close(fill);
  unlink("/fill");
  report(id, model, MAX);
  free(model); free(tmp);
}

int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0);
  mount(0, "/", 0, MS_REMOUNT, 0);
  mkdir("/proc", 0755);
  mount("p", "/proc", "proc", 0, 0);
  pthread_t t[4];
  for (long round = 0; round < 3 && !failed; round++) {
    for (long i = 0; i < 4; i++) pthread_create(&t[i], 0, random_file, (void *)(round * 4 + i));
    for (int i = 0; i < 4; i++) pthread_join(t[i], 0);
  }
  if (!failed) comb(12, 1024);
  if (!failed) comb(13, 4096);
  if (!failed) race();

  struct timespec a, b;
  int f = open("/big", O_CREAT | O_RDWR, 0644);
  clock_gettime(CLOCK_MONOTONIC, &a);
  if (posix_fallocate(f, 0, 100 << 20)) fail("big reserve", -1, 0);
  clock_gettime(CLOCK_MONOTONIC, &b);
  printf("FALLOC: reserving 100 MB took %.1f ms\n",
         (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6);
  close(f);
  unlink("/big");

  if (!failed) full_disk(14);
  sync();
  if (!failed) puts("FALLOC: PASS");
  sleep(1);
  reboot(RB_POWER_OFF);
  for (;;) pause();
}
'''


def fnv(data):
    # Matches report() in the guest.
    h = 1469598103934665603
    for byte in data:
        h = ((h ^ byte) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h


def run(block_size):
    name = f"fallocate-{block_size}"
    build = ROOT / "build" / name

    def prepare(disk, out):
        # Junk in every block mke2fs does not write itself.
        size = disk.stat().st_size
        with open(disk, "r+b") as f:
            for _ in range(size >> 20):
                f.write(b"\xa5" * (1 << 20))
        subprocess.run(
            ["mke2fs", "-q", "-F", "-t", "ext4", "-E", "nodiscard,lazy_itable_init=0",
             "-O", "none,filetype,sparse_super,extent,has_journal,dir_index",
             "-b", str(block_size), "-I", "128", "-d", str(out / "root"), str(disk)],
            check=True)

    run_probe(name, INIT, "FALLOC: PASS", cpus=4, timeout=100, disk_mib=300,
              prepare_disk=prepare)
    disk = build / "root.img"
    fsck = subprocess.run(["e2fsck", "-fn", str(disk)], capture_output=True, text=True)
    if fsck.returncode:
        raise SystemExit(f"e2fsck: {fsck.stdout[-2000:]}")
    log = (build / "serial.log").read_text(errors="replace")
    files = re.findall(r"FALLOC: FILE (r\d+) (\d+) ([0-9a-f]{16})", log)
    if len(files) != 16:
        raise SystemExit(f"expected 16 files in the log, found {len(files)}")
    for file, size, want in files:
        copy = build / "copy"
        copy.unlink(missing_ok=True)
        subprocess.run(["debugfs", "-R", f"dump /{file} {copy}", str(disk)],
                       check=True, capture_output=True)
        data = copy.read_bytes()
        if len(data) != int(size) or f"{fnv(data):016x}" != want:
            raise SystemExit(f"{file}: Linux reads something else than the guest wrote")
        copy.unlink()
    print(re.search(r"reserving 100 MB took .*", log).group(0))
    print(f"fallocate {block_size}: PASS (e2fsck clean, {len(files)} files match)")


for size in [int(a) for a in sys.argv[1:]] or [1024, 4096]:
    run(size)
