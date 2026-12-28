#!/usr/bin/env python3
"""Boot check that shared memory is given back in every way programs do it.

Each case uses 16 MB of shared memory per round and must leave Shmem in
/proc/meminfo where it was. Steam's browser processes churn through shared
memory; whatever stays behind cannot be swapped and pushes everything else
out of RAM. `--host` runs the checks on Linux.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#ifndef MADV_REMOVE
#define MADV_REMOVE 9
#endif
enum { SZ = 16 << 20, ROUNDS = 5 };
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAILED " __VA_ARGS__); puts(""); } } while (0)
static long shmem_mb(void) { char l[128]; long v = -1; FILE *f = fopen("/proc/meminfo", "r"); while (f && fgets(l, sizeof l, f)) if (!strncmp(l, "Shmem:", 6)) v = atol(l + 6); if (f) fclose(f); return v / 1024; }
static int mfd(void) { int fd = syscall(SYS_memfd_create, "t", 1); if (ftruncate(fd, SZ)) CHECK(0, "ftruncate"); return fd; }
static char *map(int fd, int prot) { char *p = mmap(0, SZ, prot, MAP_SHARED, fd, 0); CHECK(p != MAP_FAILED, "mmap errno=%d", errno); return p; }
#define RW (PROT_READ | PROT_WRITE)
static char *full(int fd) { char *p = map(fd, RW); memset(p, 7, SZ); return p; }
static void c_plain(void) { int fd = mfd(); char *p = full(fd); munmap(p, SZ); close(fd); }
static void c_close_first(void) { int fd = mfd(); char *p = full(fd); close(fd); munmap(p, SZ); }
static void c_partial(void) { int fd = mfd(); char *p = full(fd); close(fd); munmap(p + SZ / 2, SZ / 4); munmap(p, SZ / 2); munmap(p + SZ / 4 * 3, SZ / 4); }
static void c_protect(void) { int fd = mfd(); char *p = full(fd); close(fd); mprotect(p + 4096, 8192, PROT_READ); mprotect(p + (1 << 20), 1 << 20, PROT_NONE); munmap(p, SZ); }
static int devshm(int *ro) { char n[64]; static int k; snprintf(n, sizeof n, "/dev/shm/.t%d.%d", getpid(), k++); int fd = open(n, O_RDWR | O_CREAT | O_EXCL, 0600); CHECK(fd >= 0, "open %s errno=%d", n, errno); *ro = open(n, O_RDONLY); unlink(n); if (ftruncate(fd, SZ)) CHECK(0, "ftruncate"); return fd; }
static void c_chromium(void) { int ro, fd = devshm(&ro); char *p = full(fd), *q = map(ro, PROT_READ); volatile char x = 0; for (int i = 0; i < SZ; i += 4096) x += q[i]; close(fd); munmap(p, SZ); close(ro); munmap(q, SZ); }
static void c_overmap(void) { int fd = mfd(); char *p = full(fd); close(fd); mmap(p, SZ, RW, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0); munmap(p, SZ); }
static void c_mremap(void) { int fd = mfd(); char *p = full(fd); close(fd); p = mremap(p, SZ, SZ / 2, 0); char *q = mremap(p, SZ / 2, SZ, MREMAP_MAYMOVE); if (q != MAP_FAILED) munmap(q, SZ); else munmap(p, SZ / 2); }
static void c_anon(void) { char *p = mmap(0, SZ, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0); memset(p, 1, SZ); munmap(p, SZ); }
static void c_fork(void) { int fd = mfd(); char *p = full(fd); pid_t c = fork(); if (!c) { volatile char x = 0; for (int i = 0; i < SZ; i += 4096) x += p[i]; _exit(0); } waitpid(c, 0, 0); munmap(p, SZ); close(fd); }
static void c_killed(void) { pid_t c = fork(); if (!c) { int fd = mfd(); full(fd); raise(SIGKILL); } waitpid(c, 0, 0); usleep(200000); }
static void c_sysv(void) { int id = shmget(IPC_PRIVATE, SZ, IPC_CREAT | 0600); char *p = shmat(id, 0, 0); CHECK(p != (void *)-1, "shmat errno=%d", errno); memset(p, 1, SZ); shmctl(id, IPC_RMID, 0); shmdt(p); }
static void c_sysv_fork(void) { int id = shmget(IPC_PRIVATE, SZ, IPC_CREAT | 0600); char *p = shmat(id, 0, 0); memset(p, 1, SZ); pid_t c = fork(); if (!c) _exit(0); waitpid(c, 0, 0); shmctl(id, IPC_RMID, 0); shmdt(p); }
static void c_sysv_two(void) { int id = shmget(IPC_PRIVATE, SZ, IPC_CREAT | 0600); char *p = shmat(id, 0, 0); memset(p, 1, SZ); pid_t c = fork(); if (!c) { char *q = shmat(id, 0, 0); q[0] = 1; pause(); } usleep(20000); shmctl(id, IPC_RMID, 0); shmdt(p); kill(c, SIGKILL); waitpid(c, 0, 0); usleep(200000); }
/* The segment must stay whole while any piece of a split mapping is attached. */
static void c_sysv_pieces(void) { int id = shmget(IPC_PRIVATE, SZ, IPC_CREAT | 0600); char *p = shmat(id, 0, 0); memset(p, 1, SZ); p[SZ - 1] = 5; shmctl(id, IPC_RMID, 0); munmap(p, SZ / 2); pid_t c = fork(); if (!c) _exit(p[SZ - 1] == 5 && p[SZ / 2] == 1 ? 0 : 1); int st; waitpid(c, &st, 0); CHECK(st == 0, "split segment in the child"); CHECK(p[SZ - 1] == 5, "split segment"); munmap(p + SZ / 2, SZ / 2); }
static void c_sysv_lazy(void) { int id = shmget(IPC_PRIVATE, SZ, IPC_CREAT | 0600); char *q = shmat(id, 0, 0); for (int i = 0; i < SZ; i += 4096) q[i] = i >> 12; char *p = shmat(id, 0, 0); shmctl(id, IPC_RMID, 0); munmap(p, 8192); shmdt(q); int wrong = 0; for (int i = 8192; i < SZ; i += 4096) wrong += p[i] != (char)(i >> 12); CHECK(!wrong, "%d wrong pages behind a trimmed start", wrong); munmap(p + 8192, SZ - 8192); }
static void send_fd(int s, int fd) { char b = 1, u[CMSG_SPACE(sizeof(int))] = {0}; struct iovec v = {&b, 1}; struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = u, .msg_controllen = sizeof u}; struct cmsghdr *h = CMSG_FIRSTHDR(&m); h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(int)); memcpy(CMSG_DATA(h), &fd, sizeof fd); CHECK(sendmsg(s, &m, 0) == 1, "sendmsg errno=%d", errno); }
static int recv_fd(int s) { char b, u[CMSG_SPACE(sizeof(int))]; int fd = -1; struct iovec v = {&b, 1}; struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = u, .msg_controllen = sizeof u}; CHECK(recvmsg(s, &m, 0) == 1, "recvmsg errno=%d", errno); struct cmsghdr *h = CMSG_FIRSTHDR(&m); if (h) memcpy(&fd, CMSG_DATA(h), sizeof fd); return fd; }
static void c_passed(void) { int s[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, s); int fd = mfd(); char *p = full(fd); send_fd(s[0], fd); close(fd); munmap(p, SZ); int g = recv_fd(s[1]); char *q = map(g, RW); q[5] = 1; close(g); munmap(q, SZ); close(s[0]); close(s[1]); }
static void c_in_flight(void) { int s[2]; socketpair(AF_UNIX, SOCK_SEQPACKET, 0, s); int fd = mfd(); char *p = full(fd); send_fd(s[0], fd); close(fd); munmap(p, SZ); close(s[0]); close(s[1]); }
static void c_no_room(void) { int s[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, s); int fd = mfd(); char *p = full(fd); send_fd(s[0], fd); close(fd); munmap(p, SZ); char b; CHECK(read(s[1], &b, 1) == 1, "read"); close(s[0]); close(s[1]); }
static void *toucher(void *x) { memset(x, 3, SZ); return 0; }
static void c_threads(void) { int fd = mfd(); char *p = map(fd, RW); pthread_t t[4]; for (int i = 0; i < 4; i++) pthread_create(&t[i], 0, toucher, p); for (int i = 0; i < 4; i++) pthread_join(t[i], 0); close(fd); munmap(p, SZ); }
static void c_truncate(void) { int fd = mfd(); char *p = full(fd); CHECK(!ftruncate(fd, 0), "truncate"); long now = shmem_mb(); CHECK(!ftruncate(fd, SZ), "grow"); CHECK(p[SZ / 2] == 0, "old contents after truncate"); (void)now; munmap(p, SZ); close(fd); }
static void run(const char *name, void (*f)(void)) {
  long before = shmem_mb(); for (int i = 0; i < ROUNDS; i++) f(); long after = shmem_mb();
  for (int i = 0; i < 20 && after > before + 2; i++) { usleep(100000); after = shmem_mb(); }
  printf("%-24s %+ld MB\n", name, after - before); CHECK(after <= before + 2, "%s keeps %ld MB of %d", name, after - before, ROUNDS * 16);
}
/* The memory must come back while the file stays open and mapped. */
static void punch(const char *name, int how) {
  int fd = mfd(); char *p = full(fd), *q = map(fd, RW); volatile char x = 0; for (int i = 0; i < SZ; i += 4096) x += q[i];
  long before = shmem_mb(); int r = how ? syscall(SYS_fallocate, fd, 3L, 4096L, (long)SZ - 8192) : madvise(p + 4096, SZ - 8192, MADV_REMOVE);
  long after = shmem_mb(); printf("%-24s %+ld MB\n", name, after - before);
  CHECK(r == 0, "%s errno=%d", name, errno); CHECK(before - after >= 14, "%s gave back %ld of 16 MB", name, before - after);
  CHECK(p[0] == 7 && p[SZ - 1] == 7, "%s: neighbours changed", name); CHECK(p[SZ / 2] == 0 && q[SZ / 2] == 0, "%s: %d %d instead of zeroes", name, p[SZ / 2], q[SZ / 2]);
  p[SZ / 2] = 9; CHECK(q[SZ / 2] == 9, "%s: mappings no longer share", name); struct stat st; fstat(fd, &st); CHECK(st.st_size == SZ, "%s: size changed", name);
  munmap(p, SZ); munmap(q, SZ); close(fd);
}
/* Two programs map the file, one of them privately with a changed page, while a
 * third keeps writing during the punches. */
static void punch_shared(void) {
  int fd = mfd(), up[2], down[2]; char *p = full(fd), b; pipe(up); pipe(down);
  pid_t reader = fork();
  if (!reader) { char *q = map(fd, PROT_READ), *r = mmap(0, SZ, RW, MAP_PRIVATE, fd, 0); int wrong = 0; volatile char x = 0; for (int i = 0; i < SZ; i += 4096) x += q[i] + r[i]; r[SZ / 2] = 42; write(up[1], "r", 1); read(down[0], &b, 1); wrong += q[SZ / 2] != 0; wrong += r[SZ / 2 + 4096] != 0; wrong += r[SZ / 2] != 42; wrong += q[0] != 7; _exit(wrong); }
  read(up[0], &b, 1); long before = shmem_mb(); CHECK(!syscall(SYS_fallocate, fd, 3L, 4096L, (long)SZ - 4096), "punch errno=%d", errno); CHECK(before - shmem_mb() >= 14, "shared punch gave back too little"); write(down[1], "g", 1); int st; waitpid(reader, &st, 0); CHECK(st == 0, "%d wrong pages in the other program", WEXITSTATUS(st));
  pid_t w = fork(); if (!w) for (;;) for (int i = 0; i < SZ; i += 4096) p[i]++;
  for (int i = 0; i < 200; i++) syscall(SYS_fallocate, fd, 3L, 0L, (long)SZ);
  kill(w, SIGKILL); waitpid(w, 0, 0); syscall(SYS_fallocate, fd, 3L, 0L, (long)SZ); int left = 0; for (int i = 0; i < SZ; i += 512) left += p[i] != 0; CHECK(!left, "%d old bytes after racing punches", left);
  memset(p, 3, 8192); syscall(SYS_fallocate, fd, 3L, 100L, 5000L); CHECK(p[99] == 3 && !p[100] && !p[4096] && !p[5099] && p[5100] == 3, "partial punch"); syscall(SYS_fallocate, fd, 3L, 10L, 5L); CHECK(p[9] == 3 && !p[10] && !p[14] && p[15] == 3, "punch in one page");
  munmap(p, SZ); close(fd); puts("punch_shared done");
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0); if (getpid() == 1) { mount("proc", "/proc", "proc", 0, 0); mkdir("/dev/shm", 01777); mount("tmpfs", "/dev/shm", "tmpfs", 0, 0); } puts("SHMEM_RELEASE: START");
#define R(n) run(#n, c_##n)
  R(plain); R(close_first); R(partial); R(protect); R(chromium); R(overmap); R(mremap); R(anon); R(fork); R(killed); R(sysv); R(sysv_fork); R(sysv_two); R(sysv_pieces); R(sysv_lazy); R(passed); R(in_flight); R(no_room); R(threads); R(truncate);
  punch("MADV_REMOVE", 0); punch("PUNCH_HOLE", 1); run("punch_shared", punch_shared);
  printf("SHMEM_RELEASE: %s\n", bad ? "FAIL" : "PASS"); if (getpid() == 1) { sync(); reboot(RB_POWER_OFF); for (;;) pause(); }
  return bad != 0;
}
'''

if __name__ == '__main__':
    if '--host' in sys.argv[1:]:
        with tempfile.TemporaryDirectory() as d:
            src, exe = Path(d) / 'init.c', Path(d) / 'init'
            src.write_text(INIT)
            subprocess.run(['cc', '-O2', '-pthread', '-w', src, '-o', exe], check=True)
            sys.exit(subprocess.run([str(exe)], timeout=120).returncode)
    from boot_probe import run_probe
    run_probe('shmem-release-boot', INIT, 'SHMEM_RELEASE: PASS', timeout=90)
    print('PASS')
