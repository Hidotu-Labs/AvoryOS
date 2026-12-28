#!/usr/bin/env python3
"""A disk can be unmounted after programs using it have died.

Each phase mounts its own disk, runs one kind of work on it, waits for every
process to be gone, and unmounts. A thread that dies in the kernel while it
holds a file or folder leaves the mount busy for good. e2fsck then checks the
disks on the host: a file deleted while such a reference exists is never freed.

usage: test_umount_busy_boot.py [phase ...]
"""
import subprocess
import sys

from boot_probe import ROOT, run_probe

PHASES = ["plain", "threads", "sigkill", "sigkill-map", "sigkill-threads",
          "exit-open", "exit-write", "exit-map", "exit-rename", "exec-threads"]

INIT = r'''
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *phase;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static unsigned next(unsigned *s) { return (*s = *s * 1664525u + 1013904223u) >> 8; }

static void one(unsigned *s) {
  char p[64], q[64], b[8192];
  struct stat st;
  int fd;
  memset(b, 'x', sizeof b);
  snprintf(p, sizeof p, "/mnt/d%u/f%u", next(s) % 4, next(s) % 40);
  snprintf(q, sizeof q, "/mnt/d%u/f%u", next(s) % 4, next(s) % 40);
  if (strstr(phase, "rename")) {
    fd = open(p, O_CREAT | O_RDWR, 0644); close(fd);
    rename(p, q); mkdir("/mnt/tmpdir", 0755); rmdir("/mnt/tmpdir"); symlink(p, "/mnt/link"); unlink("/mnt/link");
  } else if (strstr(phase, "map")) {
    fd = open(p, O_CREAT | O_RDWR, 0644);
    if (fd < 0) return;
    ftruncate(fd, 65536);
    char *m = mmap(0, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (next(s) & 1) unlink(p);
    close(fd);
    if (m != MAP_FAILED) { memset(m, 'm', 65536); munmap(m, 65536); }
  } else if (strstr(phase, "open")) {
    stat(p, &st); access(q, F_OK);
    fd = open(q, O_CREAT | O_RDONLY, 0644);
    if (fd >= 0) close(fd);
  } else {
    fd = open(p, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) return;
    write(fd, b, sizeof b);
    if (next(s) % 4 == 0) fsync(fd);
    pread(fd, b, sizeof b, 0);
    close(fd);
    if (next(s) % 3 == 0) unlink(q);
  }
}
static void *forever(void *x) { unsigned s = (long)x * 7919 + getpid(); for (;;) one(&s); return 0; }
static void *limited(void *x) { unsigned s = (long)x * 7919 + 3; for (int i = 0; i < 40; i++) one(&s); return 0; }
static void *ender(void *x) {
  usleep((long)x);
  if (strstr(phase, "exec")) execl("/bin/probe-init", "probe-init", "child", (char *)0);
  _exit(7);
}

static void child(unsigned delay) {
  pthread_t t[4];
  int threads = strstr(phase, "threads") || strstr(phase, "exit");
  if (!strcmp(phase, "plain") || !strcmp(phase, "threads")) {
    for (long i = 0; i < 4; i++) pthread_create(&t[i], 0, limited, (void *)i);
    for (int i = 0; i < 4; i++) pthread_join(t[i], 0);
    _exit(0);
  }
  if (threads) for (long i = 0; i < 4; i++) pthread_create(&t[i], 0, forever, (void *)(i + 1));
  if (!strstr(phase, "sigkill")) pthread_create(&t[0], 0, ender, (void *)(long)delay);
  forever(0);
}

/* What the threads of a process that does not die are waiting for. */
static void stuck(pid_t pid) {
  char p[300], b[2048];
  printf("UMOUNT: %s: pid %d is stuck\n", phase, pid);
  mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, 0);
  snprintf(p, sizeof p, "/proc/%d/task", pid);
  DIR *d = opendir(p);
  for (struct dirent *e; d && (e = readdir(d));) {
    static const char *files[] = {"stat", "syscall", "wchan"};
    for (int i = 0; i < 3 && e->d_name[0] != '.'; i++) {
      snprintf(p, sizeof p, "/proc/%d/task/%s/%s", pid, e->d_name, files[i]);
      int fd = open(p, O_RDONLY), n = fd < 0 ? 0 : read(fd, b, 90);
      if (fd >= 0) close(fd);
      b[n > 0 ? n : 0] = 0; b[strcspn(b, "\n")] = 0;
      printf("UMOUNT:   %s %s: %s\n", e->d_name, files[i], b);
    }
  }
  if (d) closedir(d);
}

static void ring(int sig) { (void)sig; }

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "child")) _exit(7);
  static const char *phases[] = {@PHASES@};
  int bad = 0;
  struct sigaction sa = {.sa_handler = ring};
  sigaction(SIGALRM, &sa, 0);
  setvbuf(stdout, 0, _IOLBF, 0);
  mkdir("/dev", 0755); mkdir("/mnt", 0755);
  for (unsigned k = 0; k < sizeof phases / sizeof *phases; k++) {
    char dev[32], p[64];
    phase = phases[k];
    /* The disk for this phase carries a file with its number. */
    int found = 0;
    for (int i = 0; i < 12 && !found; i++) {
      snprintf(dev, sizeof dev, "/dev/sd%c", 'a' + i);
      if (mount(dev, "/mnt", "ext4", 0, 0)) continue;
      snprintf(p, sizeof p, "/mnt/disk%u", k);
      if (!access(p, F_OK)) found = 1; else umount("/mnt");
    }
    if (!found) { printf("UMOUNT: FAIL no disk for %s errno=%d\n", phase, errno); bad = 1; break; }
    for (int i = 0; i < 4; i++) { snprintf(p, sizeof p, "/mnt/d%d", i); if (mkdir(p, 0755)) { printf("UMOUNT: FAIL %s: cannot write, errno=%d\n", phase, errno); bad = 1; } }
    unsigned s = k + 1;
    int rounds = 0;
    for (double t0 = now(); now() - t0 < 3 && !bad; rounds++) {
      pid_t c[4];
      unsigned delay = 1000 + next(&s) % 20000;
      for (int i = 0; i < 4; i++) if (!(c[i] = fork())) child(delay + i * 500);
      if (strstr(phase, "sigkill")) { usleep(delay); for (int i = 0; i < 4; i++) kill(c[i], SIGKILL); }
      for (int i = 0; i < 4; i++) {
        int st = 0;
        double a = now();
        /* Sleep in waitpid: a poll would hide a parent that is never woken. */
        alarm(6);
        pid_t got = waitpid(c[i], &st, 0);
        alarm(0);
        if (got != c[i]) { printf("UMOUNT: FAIL %s: waitpid errno=%d\n", phase, errno); bad = 1; stuck(c[i]); break; }
        int want = strstr(phase, "sigkill") ? SIGKILL : strstr(phase, "ex") ? 7 << 8 : 0;
        if (st != want) { printf("UMOUNT: FAIL %s: status %x, not %x\n", phase, st, want); bad = 1; }
        if (now() - a > 2) { printf("UMOUNT: FAIL %s: a process took %.1f s to die\n", phase, now() - a); bad = 1; }
      }
    }
    int rc = -1;
    for (int i = 0; i < 20 && rc; i++) { usleep(100000); rc = umount("/mnt"); }
    printf("UMOUNT: %-16s rounds=%d %s errno=%d\n", phase, rounds, rc ? "BUSY" : "ok", rc ? errno : 0);
    if (rc) { bad = 1; umount2("/mnt", MNT_DETACH); }
  }
  puts(bad ? "UMOUNT: FAIL" : "UMOUNT: PASS");
  sync(); sleep(1); reboot(RB_POWER_OFF);
  for (;;) pause();
}
'''


def run(phases):
    out = ROOT / "build/umount-busy"
    disks = [out / f"disk{i}.img" for i in range(len(phases))]

    def setup(root):
        (root / "mnt").mkdir(exist_ok=True)
        for i, disk in enumerate(disks):
            tree = out / "tree"
            subprocess.run(["rm", "-rf", tree], check=True)
            tree.mkdir()
            (tree / f"disk{i}").write_text("x")
            disk.unlink(missing_ok=True)
            with disk.open("wb") as f:
                f.truncate(64 << 20)
            subprocess.run(["mke2fs", "-q", "-F", "-t", "ext4", "-b", "1024", "-I", "128", "-O",
                            # metadata_csum would make the kernel mount it read-only
                            "none,filetype,sparse_super,extent,has_journal,dir_index",
                            "-d", tree, disk], check=True, stderr=subprocess.DEVNULL)

    args = []
    # The host's own flushes would only make the guest wait, hence cache=unsafe.
    # q35 has six SATA ports and the boot CD uses number 2.
    for i, disk in enumerate(disks):
        args += ["-drive", f"file={disk},format=raw,if=none,id=d{i},cache=unsafe",
                 "-device", f"ide-hd,bus=ide.{[0, 1, 3, 4, 5][i]},drive=d{i}"]
    error = None
    (out / "serial.log").unlink(missing_ok=True)
    try:
        run_probe("umount-busy", INIT.replace("@PHASES@", ", ".join(f'"{p}"' for p in phases)),
                  "UMOUNT: PASS", setup=setup, cpus=4, timeout=30 + 8 * len(phases), qemu_args=args)
    except (RuntimeError, subprocess.TimeoutExpired) as e:
        error = str(e)[-200:]
    log = (out / "serial.log").read_text(errors="replace")
    print("\n".join(l[:160] for l in log.splitlines() if "UMOUNT:" in l))
    for phase, disk in zip(phases, disks):
        fsck = subprocess.run(["e2fsck", "-fn", disk], capture_output=True, text=True)
        if fsck.returncode:
            print(f"{phase}: e2fsck rc={fsck.returncode}: " + " | ".join(fsck.stdout.splitlines()[5:9])[:400])
            error = error or "e2fsck"
    if "double free" in log:
        error = error or "double free on disk"
    return error


def main():
    phases = sys.argv[1:] or PHASES
    errors = [e for i in range(0, len(phases), 5) if (e := run(phases[i:i + 5]))]
    if errors:
        raise SystemExit("FAIL: " + "; ".join(errors))
    print("PASS")


main()
