#!/usr/bin/env python3
"""What a new process starts with.

A forked child keeps the parent's blocked signals from its first instruction,
an exec'd program gets fresh random bytes, a stack start that varies and the
CPU capabilities, fsync on a tmpfs directory succeeds, and an
ignored child exit does not interrupt TCP calls."""

from boot_probe import run_probe

INIT = r'''

#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { if (bad++ < 20) { printf("FAILED line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } } while (0)
static volatile sig_atomic_t got; static void on(int s) { (void)s; got++; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
/* A raw fork: libc wrappers hide the mask the kernel gave the child. */
static void masks(void) {
  sigset_t m, o; sigemptyset(&m); sigaddset(&m, SIGUSR1); sigaddset(&m, SIGTERM); sigprocmask(SIG_BLOCK, &m, &o); struct sigaction sa = {.sa_handler = on}; sigaction(SIGUSR1, &sa, 0);
  for (int k = 0; k < 2; k++) { pid_t c = k ? syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0) : syscall(SYS_fork); if (!c) { uint64_t now_ = 0; syscall(SYS_rt_sigprocmask, SIG_BLOCK, 0, &now_, 8); syscall(SYS_exit, (now_ & (1u << (SIGUSR1 - 1))) && (now_ & (1u << (SIGTERM - 1))) ? 0 : 1); } int st = -1; waitpid(c, &st, 0); CHECK(!st, "blocked signals lost, way %d", k); }
  /* Signalled right after fork, the child must still find it in sigsuspend. */
  double end = now() + 10; int rounds = 0;
  while (now() < end && !bad) { pid_t c = fork(); if (!c) { while (!got) sigsuspend(&o); _exit(got == 1 ? 0 : 2); } kill(c, SIGUSR1); int st = -1; double t = now(); while (waitpid(c, &st, WNOHANG) == 0) if (now() - t > 3) { CHECK(0, "child stuck in round %d", rounds); kill(c, SIGKILL); waitpid(c, &st, 0); break; } CHECK(!st, "status %x", st); rounds++; }
  printf("mask rounds %d\n", rounds); sigprocmask(SIG_SETMASK, &o, 0);
}
struct seen { uint8_t rnd[16]; uint64_t sp, hwcap2, clk; };
static void execs(char *self) {
  struct seen s[40]; char big[60000]; memset(big, 'x', sizeof big - 1); big[sizeof big - 1] = 0;
  for (int i = 0; i < 40; i++) { int p[2]; pipe(p); pid_t c = fork(); if (!c) { dup2(p[1], 9); char *none[] = {self, "child", 0}, *many[] = {self, "child", big, big, 0}; execve(self, i < 36 ? none : many, i & 1 ? (char *[]){"A=b", 0} : (char *[]){0}); printf("exec errno %d\n", errno); _exit(9); } close(p[1]); long n = read(p[0], &s[i], sizeof s[i]); CHECK(n == sizeof s[i], "exec %d read %ld errno %d fds %d %d", i, n, errno, p[0], p[1]); close(p[0]); int st; waitpid(c, &st, 0); CHECK(!st, "exec %d status %x", i, st); }
  int spots = 0; for (int i = 0; i < 40; i++) { int fresh = 1; for (int j = 0; j < i; j++) { CHECK(memcmp(s[i].rnd, s[j].rnd, 16), "random bytes repeat"); if (s[i].sp == s[j].sp) fresh = 0; } spots += fresh; CHECK(s[i].sp % 16 == 0, "stack alignment %lx", (long)s[i].sp); CHECK(s[i].clk == 100, "auxv"); }
  CHECK(spots > 25, "only %d stack positions", spots); printf("stack positions %d hwcap2 %lx\n", spots, (long)s[0].hwcap2);
}
/* An ignored child exit must not interrupt accept() or recv(); a handler must. */
static void tcp(void) {
  struct ifreq q = {0}; int c = socket(AF_INET, SOCK_STREAM, 0); strcpy(q.ifr_name, "lo"); if (!ioctl(c, SIOCGIFFLAGS, &q)) { q.ifr_flags |= IFF_UP; ioctl(c, SIOCSIFFLAGS, &q); } close(c);
  int l = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(4321), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}; CHECK(!bind(l, (void *)&a, sizeof a) && !listen(l, 4), "listen %d", errno); int st;
  for (int k = 0; k < 5; k++) { pid_t e = fork(); if (!e) _exit(0); waitpid(e, &st, 0); pid_t p = fork(); if (!p) { usleep(150000); int s = socket(AF_INET, SOCK_STREAM, 0); if (connect(s, (void *)&a, sizeof a)) _exit(1); usleep(150000); if (!fork()) _exit(0); usleep(150000); write(s, "hi", 2); usleep(300000); _exit(0); }
    int s = accept(l, 0, 0); CHECK(s >= 0, "accept %d", errno); e = fork(); if (!e) _exit(0); char b[4]; long n = recv(s, b, 4, 0); CHECK(n == 2, "recv %ld errno %d", n, errno); waitpid(e, &st, 0);
    struct sigaction sa = {.sa_handler = on}; sigaction(SIGUSR1, &sa, 0); pid_t me = getpid(); e = fork(); if (!e) { usleep(100000); kill(me, SIGUSR1); _exit(0); } n = recv(s, b, 4, 0); CHECK(n == -1 && errno == EINTR, "handled signal: recv %ld errno %d", n, errno); waitpid(e, &st, 0); waitpid(p, &st, 0); CHECK(!st, "client %x", st); close(s); }
  close(l);
}
extern char **environ;
int main(int c, char **v) {
  if (c > 1 && !strcmp(v[1], "child")) { struct seen s; memcpy(s.rnd, (void *)getauxval(AT_RANDOM), 16); s.sp = (uint64_t)(v - 1); s.hwcap2 = getauxval(AT_HWCAP2); s.clk = getauxval(AT_CLKTCK);
    if (s.hwcap2 & 2) { uint64_t fs, self; __asm__("rdfsbase %0" : "=r"(fs)); __asm__("mov %%fs:0, %0" : "=r"(self)); if (fs != self) return 3; }
    for (char **e = environ; *e; e++) if (strcmp(*e, "A=b")) return 4; if (c > 2 && (strlen(v[2]) != 59999 || strlen(v[3]) != 59999)) return 5; char deep[200000]; memset(deep, 1, sizeof deep); __asm__("" ::"r"(deep) : "memory"); return write(9, &s, sizeof s) != sizeof s; }
  setvbuf(stdout, 0, _IOLBF, 0); puts("FORK_EXEC_BOOT: START"); mount(0, "/", 0, MS_REMOUNT, 0); mkdir("/tmp", 0755); mount("t", "/tmp", "tmpfs", 0, 0);
  masks(); mkdir("/proc", 0755); mount("p", "/proc", "proc", 0, 0); char l[99] = ""; long n = readlink("/proc/self/exe", l, 98); printf("exe link %ld %s errno %d\n", n, l, errno); execs("/bin/probe-init"); tcp(); printf("tcp bad=%d\n", bad);
  int d = open("/tmp", O_RDONLY | O_DIRECTORY); CHECK(!fsync(d) && !fdatasync(d), "tmpfs directory fsync"); close(d); CHECK(fsync(d) == -1 && errno == EBADF, "closed fd"); CHECK(fsync(-1) == -1 && errno == EBADF, "fd -1"); d = open("/", O_RDONLY | O_DIRECTORY); CHECK(!fsync(d), "disk directory fsync"); close(d);
  sleep(1); printf("%s bad=%d\n", bad ? "FORK_EXEC_BOOT: FAIL" : "FORK_EXEC_BOOT: PASS", bad); sleep(1); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    run_probe('fork-exec-state-boot', INIT, 'FORK_EXEC_BOOT: PASS', filesystem='ext4',
              # TCP only starts with a network card, loopback included.
              qemu_args=('-netdev', 'user,id=n0,restrict=on',
                         '-device', 'rtl8139,netdev=n0'))
    print('PASS')
