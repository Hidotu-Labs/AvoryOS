#!/usr/bin/env python3
"""/proc/PID/cmdline shows what the program's arguments are now, in full, and the
fault counts in /proc/PID/stat stay sane. Chromium and Steam rename their
processes this way; monitors need it to tell them apart."""
from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
static int failures;
static void check(const char *n, int ok) { printf("%s: %s\n", ok ? "ok" : "FAIL", n); failures += !ok; }
static int cmdline(int pid, char *b, int cap, int step) {
  char p[64]; snprintf(p, 64, "/proc/%d/cmdline", pid); int fd = open(p, O_RDONLY), n = 0, r;
  while (n < cap && (r = read(fd, b + n, step < cap - n ? step : cap - n)) > 0) n += r;
  close(fd); return n; }
static char b[9000], big[3001];
int main(int argc, char **argv) {
  setvbuf(stdout, 0, _IOLBF, 0);
  if (argc < 3) {
    mount("proc", "/proc", "proc", 0, 0); memset(big, 'x', 3000);
    int st, c = fork();
    if (!c) { execl("/proc/self/exe", "probe", "second", big, "tail", (char *)0); perror("exec self"); execl("/bin/probe-init", "probe", "second", big, "tail", (char *)0); perror("exec path"); _exit(99); }
    waitpid(c, &st, 0); check("child ran", WIFEXITED(st)); failures += WEXITSTATUS(st);
    int k = open("/proc/2/cmdline", O_RDONLY); check("kernel thread is empty", k < 0 || read(k, b, 10) == 0);
    printf("CMDLINE: %s\n", failures ? "FAIL" : "PASS"); reboot(RB_POWER_OFF); for (;;) pause(); }
  size_t want = 6 + 7 + 3001 + 5;
  int n = cmdline(getpid(), b, sizeof b, 4096);
  check("full length", n == (int)want); check("last argument", n > 5 && !strcmp(b + n - 5, "tail"));
  memset(b, 0, sizeof b); check("small reads agree", cmdline(getpid(), b, sizeof b, 100) == (int)want && !strcmp(b + want - 5, "tail"));
  int hold[2]; pipe(hold); int c = fork();
  if (!c) { memset(argv[0], 0, want); strcpy(argv[0], "probe --type=renderer"); write(hold[1], "x", 1); pause(); }
  read(hold[0], b, 1); memset(b, 0, sizeof b); n = cmdline(c, b, sizeof b, 4096);
  check("renamed after fork", !strcmp(b, "probe --type=renderer")); 
  cmdline(getpid(), b, sizeof b, 4096); check("parent keeps its own", !strcmp(b, "probe") && !strcmp(b + 6, "second"));
  kill(c, 9); waitpid(c, 0, 0); c = fork();
  if (!c) { memset(argv[0], 'y', want); write(hold[1], "x", 1); pause(); }
  read(hold[0], b, 1); n = cmdline(c, b, sizeof b, 4096); check("title past the end", n >= (int)want && b[want - 1] == 'y');
  kill(c, 9); waitpid(c, 0, 0);
  /* glibc's fork() is a clone(), which takes another path in the kernel. */
  static char own[1024], theirs[1024]; char p[64]; memset(b, 0, sizeof b);
  c = syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0); if (!c) for (;;) pause();
  n = cmdline(c, b, sizeof b, 4096); check("clone keeps the arguments", n == (int)want && !strcmp(b + 6, "second"));
  int a = open("/proc/self/auxv", O_RDONLY), an = read(a, own, sizeof own); close(a);
  snprintf(p, 64, "/proc/%d/auxv", c); a = open(p, O_RDONLY); int bn = read(a, theirs, sizeof theirs); close(a);
  check("clone keeps the auxv", an > 0 && an == bn && !memcmp(own, theirs, an));
  kill(c, 9); waitpid(c, 0, 0); c = syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0);
  if (!c) { memset(argv[0], 0, want); strcpy(argv[0], "probe --type=gpu-process"); argv[0][want - 1] = '.'; write(hold[1], "x", 1); for (;;) pause(); }
  read(hold[0], b, 1); memset(b, 0, sizeof b); cmdline(c, b, sizeof b, 4096); check("renamed after clone", !strcmp(b, "probe --type=gpu-process"));
  kill(c, 9); waitpid(c, 0, 0);
  FILE *f = fopen("/proc/self/stat", "r"); fgets(b, sizeof b, f); long long mn = -1; sscanf(strrchr(b, ')') + 2, "%*c %*d %*d %*d %*d %*d %*u %lld", &mn);
  printf("minor faults %lld\n", mn); check("minor faults", mn > 0 && mn < 1000000);
  return failures; }
'''
if __name__ == '__main__':
    run_probe('cmdline', INIT.replace('#include <fcntl.h>', '#include <fcntl.h>\n#include <signal.h>'), 'CMDLINE: PASS', timeout=40)
