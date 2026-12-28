/* Host test of kernel/src/arch/x86_64/uaccess.asm.
 *
 * run.sh replaces stac and clac by a counter, because user mode may not
 * execute them, and RFLAGS.AC by RFLAGS.ID, which user mode can set. Every
 * routine must return what it promises, for good and for faulting addresses,
 * and must leave the user-access window exactly as it found it. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

uint8_t cpu_has_smap_flag;
int window;
unsigned long copy_from_user(void *, const void *, unsigned long);
unsigned long copy_from_user_partial(void *, const void *, unsigned long);
unsigned long copy_to_user(void *, const void *, unsigned long);
unsigned long clear_user(void *, unsigned long);
long strncpy_from_user(char *, const char *, long);
long strnlen_user(const char *, long);
int cmpxchg_user_u32(uint32_t *, uint32_t *, uint32_t);
int load_user_u32_nofault(uint32_t *, const uint32_t *);
int store_user_u32_nofault(uint32_t *, uint32_t);
extern const char uaccess_nofault_start[], uaccess_nofault_end[];

static volatile int nofault_hit; /* last fault was in the nofault range */
extern const uint64_t __start___ex_table[][2], __stop___ex_table[][2];
static void on_fault(int sig, siginfo_t *si, void *context) {
  (void)si;
  greg_t *ip = &((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP];
  for (const uint64_t(*e)[2] = __start___ex_table; e < __stop___ex_table; e++)
    if ((*e)[0] == (uint64_t)*ip) {
      nofault_hit = (uint64_t)*ip >= (uint64_t)uaccess_nofault_start &&
                    (uint64_t)*ip < (uint64_t)uaccess_nofault_end;
      *ip = (greg_t)(*e)[1];
      return;
    }
  signal(sig, SIG_DFL);
}

static int failures;
static const char *mode;
#define CHECK(c, ...)                                                          \
  do {                                                                         \
    if (!(c) && failures++ < 20) {                                             \
      printf("FAIL (%s): ", mode);                                             \
      printf(__VA_ARGS__);                                                     \
      printf("\n");                                                            \
    }                                                                          \
  } while (0)

static void set_outer(int on) {
  uint64_t f;
  __asm__ volatile("pushfq; pop %0" : "=r"(f));
  f = on ? f | 0x200000 : f & ~0x200000ull;
  __asm__ volatile("push %0; popfq" : : "r"(f) : "cc");
}

static int expected; /* change of the window that one call may leave behind */
static void closed(const char *what, unsigned long n) {
  CHECK(window == expected, "%s(%lu) left the window at %d, wanted %d", what, n,
        window, expected);
  window = 0;
}

#define PAGE 4096
#define KERNEL ((char *)0xffff800000000000ull)
static void run(int smap, int outer) {
  char *user = mmap(0, 3 * PAGE, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  static char k[2 * PAGE], ref[2 * PAGE];
  mprotect(user + 2 * PAGE, PAGE, PROT_NONE);
  char *end = user + 2 * PAGE;
  cpu_has_smap_flag = (uint8_t)smap;
  expected = smap && outer ? 1 : 0; /* opened again, closed by nobody here */
  window = 0;
  set_outer(outer);
  for (int i = 0; i < 2 * PAGE; i++)
    ref[i] = (char)(i * 7 + 1);

  for (unsigned long n = 0; n <= 4200; n += n < 130 ? 1 : 509) {
    /* `fit` bytes are accessible, the rest is behind the end. */
    for (unsigned long miss = 0; miss <= n; miss += miss < 20 ? 1 : 333) {
      char *u = end - (n - miss);
      memcpy(u, ref, n - miss);
      memset(k, 0x55, sizeof(k));
      unsigned long left = copy_from_user(k, u, n);
      closed("copy_from_user", n);
      CHECK(!!left == !!miss && left >= miss && left <= n,
            "copy_from_user(%lu) missing %lu returned %lu", n, miss, left);
      CHECK(!memcmp(k, ref, n - left), "copy_from_user(%lu) data", n);
      for (unsigned long i = n; i < n + 16; i++)
        CHECK(k[i] == 0x55, "copy_from_user(%lu) wrote past the end", n);

      memset(k, 0x55, sizeof(k));
      left = copy_from_user_partial(k, u, n);
      closed("copy_from_user_partial", n);
      CHECK(left == miss && !memcmp(k, ref, n - miss) && k[n - miss] == 0x55,
            "copy_from_user_partial(%lu) missing %lu returned %lu", n, miss, left);

      memset(u, 0, n - miss);
      left = copy_to_user(u, ref, n);
      closed("copy_to_user", n);
      CHECK(!!left == !!miss && left >= miss && left <= n && !memcmp(u, ref, n - left),
            "copy_to_user(%lu) missing %lu returned %lu", n, miss, left);

      left = clear_user(u, n);
      closed("clear_user", n);
      CHECK(!!left == !!miss && left >= miss && left <= n,
            "clear_user(%lu) missing %lu returned %lu", n, miss, left);
      for (unsigned long i = 0; i < n - left; i++)
        CHECK(!u[i], "clear_user(%lu) left byte %lu", n, i);
    }
    /* Kernel addresses, and ranges that end in them, are refused. */
    if (n) {
      char *bad[] = {KERNEL, (char *)0x800000000000ull - n + 1, (char *)-1ull};
      for (int i = 0; i < 3; i++) {
        CHECK(copy_from_user(k, bad[i], n) == n, "copy_from_user accepted a kernel address");
        closed("copy_from_user", n);
        CHECK(copy_to_user(bad[i], k, n) == n, "copy_to_user accepted a kernel address");
        closed("copy_to_user", n);
        CHECK(clear_user(bad[i], n) == n, "clear_user accepted a kernel address");
        closed("clear_user", n);
      }
    }
  }

  for (long len = 0; len < 40; len++)
    for (int off = 0; off < 9; off++) {
      char *u = end - len - 1 - off;
      memset(u, 'x', (size_t)len + 1 + (size_t)off);
      u[len] = 0;
      memset(k, 0x55, 64);
      CHECK(strncpy_from_user(k, u, 64) == len && !strcmp(k, u), "strncpy_from_user %ld", len);
      closed("strncpy_from_user", (unsigned long)len);
      CHECK(strnlen_user(u, 64) == len + 1, "strnlen_user %ld", len);
      closed("strnlen_user", (unsigned long)len);
      u = end - len;
      memset(u, 'x', (size_t)len);
      CHECK(strncpy_from_user(k, u, 64) == -14, "strncpy_from_user fault %ld", len);
      closed("strncpy_from_user", (unsigned long)len);
      CHECK(strnlen_user(u, 64) == 0, "strnlen_user fault %ld", len);
      closed("strnlen_user", (unsigned long)len);
    }

  uint32_t *word = (uint32_t *)(end - 4), want = 5;
  *word = 5;
  CHECK(cmpxchg_user_u32(word, &want, 9) == 1 && *word == 9, "cmpxchg");
  closed("cmpxchg_user_u32", 1);
  CHECK(cmpxchg_user_u32(word, &want, 7) == 0 && want == 9 && *word == 9, "cmpxchg mismatch");
  closed("cmpxchg_user_u32", 2);
  CHECK(cmpxchg_user_u32((uint32_t *)end, &want, 7) == -14, "cmpxchg fault");
  closed("cmpxchg_user_u32", 3);
  CHECK(cmpxchg_user_u32((uint32_t *)KERNEL, &want, 7) == -14, "cmpxchg kernel address");
  closed("cmpxchg_user_u32", 4);
  CHECK(!nofault_hit, "a normal routine is inside the nofault range");

  /* The nofault pair: same promises, and its faults must lie inside the range
   * that page_fault_handler() keeps away from the paging engine. */
  uint32_t got = 0;
  CHECK(load_user_u32_nofault(&got, word) == 0 && got == 9, "nofault load");
  closed("load_user_u32_nofault", 1);
  CHECK(store_user_u32_nofault(word, 11) == 0 && *word == 11, "nofault store");
  closed("store_user_u32_nofault", 1);
  CHECK(load_user_u32_nofault(&got, (uint32_t *)end) == -14 && nofault_hit, "nofault load fault");
  closed("load_user_u32_nofault", 2);
  nofault_hit = 0;
  CHECK(store_user_u32_nofault((uint32_t *)end, 1) == -14 && nofault_hit, "nofault store fault");
  closed("store_user_u32_nofault", 2);
  nofault_hit = 0;
  CHECK(load_user_u32_nofault(&got, (uint32_t *)KERNEL) == -14, "nofault load kernel address");
  closed("load_user_u32_nofault", 3);
  CHECK(store_user_u32_nofault((uint32_t *)KERNEL, 1) == -14, "nofault store kernel address");
  closed("store_user_u32_nofault", 3);
  set_outer(0);
  munmap(user, 3 * PAGE);
}

int main(void) {
  struct sigaction sa = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
  sigaction(SIGSEGV, &sa, NULL);
  sigaction(SIGBUS, &sa, NULL);
  mode = "SMAP";
  run(1, 0);
  mode = "SMAP, window already open";
  run(1, 1);
  mode = "no SMAP";
  run(0, 0);
  if (failures)
    printf("%d failures\n", failures);
  else
    puts("uaccess: PASS");
  return failures != 0;
}
