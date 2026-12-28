#!/usr/bin/env python3
"""Boot check that x87/SSE/AVX registers survive every kind of switch.

Threads and processes hold unique patterns in all vector registers across
preemption, sleeps, pipes, migration, signals, fork and exec, and a thread that
never touched a register must see its architectural initial value.
"""
from boot_probe import run_probe
from test_file_fault_cluster_boot import prepare_disk

INIT = r'''
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static int avx, *bad;
#define FAIL(...) do { if (__atomic_fetch_add(bad, 1, 0) < 30) { printf("FAILED " __VA_ARGS__); puts(""); } } while (0)
struct regs { uint8_t y[16][32]; uint32_t mxcsr; uint16_t cw; } __attribute__((aligned(32)));
#define ALL(op) op(0) op(1) op(2) op(3) op(4) op(5) op(6) op(7) op(8) op(9) op(10) op(11) op(12) op(13) op(14) op(15)
#define LDY(n) "vmovdqa " #n "*32(%0), %%ymm" #n "\n"
#define STY(n) "vmovdqa %%ymm" #n ", " #n "*32(%1)\n"
#define LDX(n) "movdqa " #n "*32(%0), %%xmm" #n "\n"
#define STX(n) "movdqa %%xmm" #n ", " #n "*32(%1)\n"
#define CLOB "memory", "cc", "rcx", "r11", "rax", "rdx", "rsi", "rdi", "r10", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"
static struct timespec nap = {0, 150000};
/* Load, do something that switches, store: no library code in between. */
#define HOLD(ld, st) __asm__ volatile("ldmxcsr 512(%0)\nfldcw 516(%0)\n" ALL(ld) \
  "test %k2, %k2\njz 3f\ncmp $1, %k2\nje 2f\nmov $24, %%eax\nsyscall\njmp 4f\n2: mov $35, %%eax\nmov %4, %%rdi\nxor %%esi, %%esi\nsyscall\njmp 4f\n" \
  "3: mov %3, %%rcx\n5: dec %%rcx\njnz 5b\n4:\n" ALL(st) "stmxcsr 512(%1)\nfnstcw 516(%1)\n" \
  :: "r"(in), "r"(out), "r"((long)how), "r"((long)spin), "r"(&nap) : CLOB)
static void hold(const struct regs *in, struct regs *out, int how, long spin) { if (avx) HOLD(LDY, STY); else HOLD(LDX, STX); uint32_t m = 0x1f80; uint16_t c = 0x37f; __asm__ volatile("ldmxcsr %0\nfldcw %1" :: "m"(m), "m"(c)); }
static void run(uint32_t id, int rounds, int migrate) {
  struct regs in, out; for (int r = 0; r < rounds; r++) {
    for (int i = 0; i < 16; i++) for (int j = 0; j < 8; j++) { uint32_t v = id * 0x01000193u ^ (r << 8) ^ (i << 4) ^ j; memcpy(&in.y[i][j * 4], &v, 4); }
    in.mxcsr = 0x1f80 | (id & 3) << 13; in.cw = 0x37f & ~((id & 1) << 9); memset(&out, 0, sizeof out);
    if (migrate && r % 16 == 0) { cpu_set_t s; CPU_ZERO(&s); CPU_SET((r / 16 + id) % 4, &s); sched_setaffinity(0, sizeof s, &s); }
    hold(&in, &out, r % 3, 3000 + r % 7 * 40000);
    for (int i = 0; i < 16; i++) if (memcmp(in.y[i], out.y[i], avx ? 32 : 16)) { FAIL("id %u round %d register %d", id, r, i); return; }
    if ((in.mxcsr & ~63u) != (out.mxcsr & ~63u) || in.cw != out.cw) { FAIL("id %u round %d control %x %x", id, r, out.mxcsr, out.cw); return; } } }
static void *thr(void *x) { run((uintptr_t)x, 3000, (uintptr_t)x & 1); return 0; }
static void onsig(int s) { (void)s; __asm__ volatile("pcmpeqd %%xmm3, %%xmm3\npcmpeqd %%xmm9, %%xmm9\npcmpeqd %%xmm15, %%xmm15" ::: "xmm3", "xmm9", "xmm15"); if (avx) __asm__ volatile("vpxor %%ymm3, %%ymm3, %%ymm3" ::: "xmm3"); struct timespec t = {0, 20000}; nanosleep(&t, 0); }
/* Integer-only spinner: gives others switches without FPU use of its own. */
static void integer(void) { for (volatile long i = 0; i < 400000000; i++) if (i % 5000 == 0) syscall(SYS_sched_yield); _exit(0); }
extern char **environ;
int main(int argc, char **argv) {
  if (argc > 1) return 0;
  (void)argv; setvbuf(stdout, 0, _IOLBF, 0); unsigned a, b, c, d; __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : 0(1), 2(0)); avx = (c >> 28 & 1) && (c >> 27 & 1);
  puts("FPU_SWITCH_BOOT: START"); printf("avx=%d\n", avx); mount(0, "/", 0, MS_REMOUNT, 0); static int sh; bad = &sh;
  /* Installed before fork: the parent may signal a worker before it runs. */
  struct sigaction sa = {.sa_handler = onsig, .sa_flags = SA_RESTART}; sigaction(SIGUSR1, &sa, 0);
  pid_t p[12]; for (int i = 0; i < 10; i++) if (!(p[i] = fork())) { if (i == 9) integer(); if (i >= 6) { run(100 + i, 5000, i & 1); } else { pthread_t t[3]; for (long k = 0; k < 3; k++) pthread_create(&t[k], 0, thr, (void *)(i * 8 + k + 1)); for (int k = 0; k < 3; k++) pthread_join(t[k], 0); } _exit(*bad != 0); }
  int left = 10, st, fails = 0; time_t end = time(0) + 40; while (left && time(0) < end) { for (int i = 6; i < 9; i++) if (p[i]) kill(p[i], SIGUSR1); usleep(700); pid_t q; while ((q = waitpid(-1, &st, WNOHANG)) > 0) { left--; for (int i = 0; i < 10; i++) if (p[i] == q) { p[i] = 0; if (st) { fails++; printf("FAILED worker %d status %x\n", i, st); } } } }
  if (left) { printf("FAILED %d workers still running\n", left); fails++; }
  /* Children keep the parent's registers across fork; exec resets them. */
  for (int r = 0; r < 200; r++) { uint64_t v = 0x1122334455667788ull * (r + 1), w = 0; long pid; __asm__ volatile("movq %2, %%xmm7\nmov $57, %%eax\nsyscall\nmovq %%xmm7, %1" : "=&a"(pid), "=r"(w) : "r"(v) : "rcx", "r11", "xmm7", "memory"); if (!pid) syscall(SYS_exit_group, w != v); waitpid(pid, &st, 0); if (w != v || st) { fails++; puts("FAILED fork registers"); break; } }
  for (int r = 0; r < 100; r++) { pid_t q = fork(); if (!q) { __asm__ volatile("pcmpeqd %%xmm5, %%xmm5\npcmpeqd %%xmm6, %%xmm6" ::: "xmm5", "xmm6"); execl("/bin/fresh", "fresh", (char *)0); _exit(9); } waitpid(q, &st, 0); if (st) { fails++; printf("FAILED exec registers %x\n", st); break; } }
  /* A debugger's register writes win over the copy still in the CPU. */
  cpu_set_t one; CPU_ZERO(&one); CPU_SET(1, &one); sched_setaffinity(0, sizeof one, &one);
  for (int r = 0; r < 200; r++) { uint64_t v = 0x0101010101010101ull * (r % 250 + 1), w = 0; pid_t q = fork();
    if (!q) { ptrace(PTRACE_TRACEME, 0, 0, 0); long me = getpid(), x; __asm__ volatile("movq %2, %%xmm7\nmov $62, %%eax\nmov %3, %%rdi\nmov $19, %%esi\nsyscall\nmovq %%xmm7, %1" : "=&a"(x), "=r"(w) : "r"(v), "r"(me) : "rcx", "r11", "rdi", "rsi", "xmm7", "memory"); syscall(SYS_exit_group, w == ~v ? 0 : w == v ? 1 : 2); }
    struct user_fpregs_struct f; waitpid(q, &st, 0); uint64_t *x7 = (uint64_t *)f.xmm_space + 14;
    if (!WIFSTOPPED(st) || ptrace(PTRACE_GETFPREGS, q, 0, &f) || *x7 != v) { fails++; printf("FAILED ptrace read %x\n", st); kill(q, SIGKILL); waitpid(q, &st, 0); break; }
    *x7 = ~v; ptrace(PTRACE_SETFPREGS, q, 0, &f); ptrace(PTRACE_CONT, q, 0, 0); waitpid(q, &st, 0); if (st) { fails++; printf("FAILED ptrace write %x\n", st); break; } }
  printf("fails=%d\n", fails + *bad); sleep(1); puts(fails + *bad ? "FPU_SWITCH_BOOT: FAIL" : "FPU_SWITCH_BOOT: PASS"); sleep(1); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''
INIT = INIT.replace(': 0(1), 2(0))', ': "0"(1), "2"(0))')

# First instructions of a new image: every vector register must be zero.
FRESH = r'''
.globl _start
_start:
  pxor %xmm0, %xmm1
''' + ''.join(f'  por %xmm{i}, %xmm0\n' for i in range(1, 16)) + r'''
  movq %xmm0, %rdi
  psrldq $8, %xmm0
  movq %xmm0, %rax
  or %rax, %rdi
  setne %dil
  movzbl %dil, %edi
  mov $60, %eax
  syscall
'''


def setup(root):
    import subprocess
    src = root.parent / 'fresh.S'
    src.write_text(FRESH)
    subprocess.run(['gcc', '-nostdlib', '-static', '-no-pie', str(src), '-o',
                    str(root / 'bin/fresh')], check=True)


if __name__ == '__main__':
    # The second boot takes the path that scrubs the registers between user
    # tasks, which AMD CPUs skip.
    for name, args in (('fpu-switch-boot', ()),
                       ('fpu-switch-scrub-boot', ('-cpu', 'host,vendor=GenuineIntel'))):
        run_probe(name, INIT, 'FPU_SWITCH_BOOT: PASS', setup=setup,
                  filesystem='ext4', timeout=75, prepare_disk=prepare_disk,
                  qemu_args=args)
        print('PASS', name)
