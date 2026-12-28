#include "string_internal.h"

typedef uint64_t __attribute__((__may_alias__, aligned(1))) u64_ua;
typedef uint32_t __attribute__((__may_alias__, aligned(1))) u32_ua;
typedef uint16_t __attribute__((__may_alias__, aligned(1))) u16_ua;

#define ONES64  0x0101010101010101ULL
#define HIGHS64 0x8080808080808080ULL

static inline uint64_t has_zero_byte(uint64_t v) {
  return (v - ONES64) & ~v & HIGHS64;
}

#if !defined(__aarch64__)
int strcmp(const char *s1, const char *s2) {
  // Check bytes until s1 is 8-byte aligned or difference/null is reached
  while (((uintptr_t)s1 & 7) && *s1 && (*s1 == *s2)) {
    s1++;
    s2++;
  }
  if (!*s1 || *s1 != *s2) {
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
  }

  while (1) {
    // If s2 is near the end of a 4KB page, avoid reading past the page boundary
    if (__builtin_expect((((uintptr_t)s2 & 4095) > 4096 - 8), 0)) {
      for (int i = 0; i < 8; i++) {
        if (!*s1 || *s1 != *s2)
          return *(const unsigned char *)s1 - *(const unsigned char *)s2;
        s1++;
        s2++;
      }
      continue;
    }

    uint64_t v1 = *(const uint64_t *)s1;
    uint64_t v2 = *(const u64_ua *)s2;

    if (v1 != v2) {
      for (int i = 0; i < 8; i++) {
        unsigned char c1 = (unsigned char)s1[i];
        unsigned char c2 = (unsigned char)s2[i];
        if (c1 != c2 || c1 == 0)
          return c1 - c2;
      }
    }

    if (has_zero_byte(v1)) {
      return 0; // Matched all the way to null terminator
    }

    s1 += 8;
    s2 += 8;
  }
}
#endif

#if !defined(__aarch64__)
int strncmp(const char *s1, const char *s2, size_t n) {
  while (n && ((uintptr_t)s1 & 7) && *s1 && (*s1 == *s2)) {
    s1++;
    s2++;
    n--;
  }
  if (n == 0)
    return 0;
  if (!*s1 || *s1 != *s2) {
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
  }

  while (n >= 8) {
    if (__builtin_expect((((uintptr_t)s2 & 4095) > 4096 - 8), 0)) {
      for (int i = 0; i < 8; i++) {
        if (!*s1 || *s1 != *s2)
          return *(const unsigned char *)s1 - *(const unsigned char *)s2;
        s1++;
        s2++;
        n--;
      }
      continue;
    }

    uint64_t v1 = *(const uint64_t *)s1;
    uint64_t v2 = *(const u64_ua *)s2;

    if (v1 != v2) {
      for (int i = 0; i < 8; i++) {
        unsigned char c1 = (unsigned char)s1[i];
        unsigned char c2 = (unsigned char)s2[i];
        if (c1 != c2 || c1 == 0)
          return c1 - c2;
      }
    }

    if (has_zero_byte(v1)) {
      return 0;
    }

    s1 += 8;
    s2 += 8;
    n -= 8;
  }

  while (n && *s1 && (*s1 == *s2)) {
    s1++;
    s2++;
    n--;
  }
  if (n == 0)
    return 0;
  return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}
#endif

size_t strlen(const char *s) {
  const char *orig = s;

  // Align s to 8-byte boundary
  while ((uintptr_t)s & 7) {
    if (!*s)
      return (size_t)(s - orig);
    s++;
  }

  const uint64_t *w = (const uint64_t *)s;
  while (1) {
    uint64_t v0 = w[0];
    uint64_t m0 = has_zero_byte(v0);
    if (m0)
      return (size_t)((const char *)w - orig) + (__builtin_ctzll(m0) >> 3);

    uint64_t v1 = w[1];
    uint64_t m1 = has_zero_byte(v1);
    if (m1)
      return (size_t)((const char *)(w + 1) - orig) + (__builtin_ctzll(m1) >> 3);

    w += 2;
  }
}

char *strcpy(char *dest, const char *src) {
  char *orig_dest = dest;

  // Align src to 8-byte boundary
  while ((uintptr_t)src & 7) {
    if (!(*dest++ = *src++))
      return orig_dest;
  }

  while (1) {
    uint64_t v = *(const uint64_t *)src;
    uint64_t z = has_zero_byte(v);
    if (z) {
      int len = __builtin_ctzll(z) >> 3;
      for (int i = 0; i <= len; i++) {
        dest[i] = src[i];
      }
      return orig_dest;
    }
    *(u64_ua *)dest = v;
    src += 8;
    dest += 8;
  }
}

char *strncpy(char *dest, const char *src, size_t n) {
  char *orig_dest = dest;

  while (n && ((uintptr_t)src & 7)) {
    if (!(*dest++ = *src++)) {
      n--;
      while (n--)
        *dest++ = '\0';
      return orig_dest;
    }
    n--;
  }

  while (n >= 8) {
    uint64_t v = *(const uint64_t *)src;
    uint64_t z = has_zero_byte(v);
    if (z) {
      int len = __builtin_ctzll(z) >> 3;
      for (int i = 0; i <= len; i++) {
        dest[i] = src[i];
      }
      dest += (len + 1);
      n -= (len + 1);
      while (n--)
        *dest++ = '\0';
      return orig_dest;
    }
    *(u64_ua *)dest = v;
    src += 8;
    dest += 8;
    n -= 8;
  }

  while (n) {
    if (!(*dest++ = *src++)) {
      n--;
      while (n--)
        *dest++ = '\0';
      return orig_dest;
    }
    n--;
  }

  return orig_dest;
}

char *strchr(const char *s, int c) {
  uint8_t ch = (uint8_t)c;
  if (ch == 0)
    return (char *)s + strlen(s);

  while ((uintptr_t)s & 7) {
    if (*s == (char)ch)
      return (char *)s;
    if (!*s)
      return NULL;
    s++;
  }

  uint64_t c8 = ch * ONES64;
  const uint64_t *w = (const uint64_t *)s;

  while (1) {
    uint64_t v = *w;
    uint64_t z = has_zero_byte(v);
    uint64_t match = v ^ c8;
    uint64_t m = has_zero_byte(match);

    if (z || m) {
      const char *p = (const char *)w;
      for (int i = 0; i < 8; i++) {
        if ((uint8_t)p[i] == ch)
          return (char *)p + i;
        if (p[i] == 0)
          return NULL;
      }
    }
    w++;
  }
}

char *strnchrnul(const char *s, size_t count, int c) {
  while (count-- && *s && *s != (char)c)
    s++;
  return (char *)s;
}

char *strrchr(const char *s, int c) {
  char *last = 0;
  do {
    if (*s == (char)c)
      last = (char *)s;
  } while (*s++);
  return last;
}

char *strcat(char *dest, const char *src) {
  char *ptr = dest;
  while (*ptr)
    ptr++;
  while ((*ptr++ = *src++))
    ;
  return dest;
}

char *strncat(char *dest, const char *src, size_t n) {
  char *ptr = dest;
  while (*ptr)
    ptr++;
  while (n && (*ptr++ = *src++))
    n--;
  if (n == 0)
    *ptr = '\0';
  return dest;
}

char *strstr(const char *haystack, const char *needle) {
  if (!*needle)
    return (char *)haystack;
  for (; *haystack; haystack++) {
    if (*haystack == *needle) {
      const char *h = haystack;
      const char *n = needle;
      while (*h && *n && *h == *n) {
        h++;
        n++;
      }
      if (!*n)
        return (char *)haystack;
    }
  }
  return NULL;
}

#if !defined(__aarch64__)
void *memset(void *s, int c, size_t n) {
  void *d = s;
  uint8_t *p = (uint8_t *)s;
  uint64_t c8 = (uint8_t)c * 0x0101010101010101ULL;

  if (n < 16) {
    if (n >= 8) {
      *(u64_ua *)p = c8;
      *(u64_ua *)(p + n - 8) = c8;
      return d;
    }
    if (n >= 4) {
      *(u32_ua *)p = (uint32_t)c8;
      *(u32_ua *)(p + n - 4) = (uint32_t)c8;
      return d;
    }
    if (n >= 2) {
      *(u16_ua *)p = (uint16_t)c8;
      *(u16_ua *)(p + n - 2) = (uint16_t)c8;
      return d;
    }
    if (n == 1)
      *p = (uint8_t)c;
    return d;
  }

  if (n <= 32) {
    *(u64_ua *)p = c8;
    *(u64_ua *)(p + 8) = c8;
    *(u64_ua *)(p + n - 16) = c8;
    *(u64_ua *)(p + n - 8) = c8;
    return d;
  }

  if (n <= 64) {
    *(u64_ua *)p = c8;
    *(u64_ua *)(p + 8) = c8;
    *(u64_ua *)(p + 16) = c8;
    *(u64_ua *)(p + 24) = c8;
    *(u64_ua *)(p + n - 32) = c8;
    *(u64_ua *)(p + n - 24) = c8;
    *(u64_ua *)(p + n - 16) = c8;
    *(u64_ua *)(p + n - 8) = c8;
    return d;
  }

  /* For large blocks, ERMS rep stosb provides hardware-accelerated fills */
#if defined(__x86_64__)
  if (n >= 2048) {
    size_t cnt = n;
    __asm__ volatile("rep stosb"
                     : "+D"(p), "+c"(cnt)
                     : "a"((uint8_t)c)
                     : "memory");
    return d;
  }
#endif

  /* 64 to 2048 bytes: unrolled 64-byte quadword pipeline */
  while (n >= 64) {
    *(u64_ua *)(p)      = c8;
    *(u64_ua *)(p + 8)  = c8;
    *(u64_ua *)(p + 16) = c8;
    *(u64_ua *)(p + 24) = c8;
    *(u64_ua *)(p + 32) = c8;
    *(u64_ua *)(p + 40) = c8;
    *(u64_ua *)(p + 48) = c8;
    *(u64_ua *)(p + 56) = c8;
    p += 64;
    n -= 64;
  }

  while (n >= 8) {
    *(u64_ua *)p = c8;
    p += 8;
    n -= 8;
  }
  if (n >= 4) {
    *(u32_ua *)p = (uint32_t)c8;
    p += 4;
    n -= 4;
  }
  if (n >= 2) {
    *(u16_ua *)p = (uint16_t)c8;
    p += 2;
    n -= 2;
  }
  if (n == 1) {
    *p = (uint8_t)c;
  }

  return d;
}
#endif

#if !defined(__aarch64__)
void *memcpy(void *dest, const void *src, size_t n) {
  void *d = dest;
  uint8_t *dst = (uint8_t *)dest;
  const uint8_t *s = (const uint8_t *)src;

  if (n < 16) {
    if (n >= 8) {
      *(u64_ua *)dst = *(const u64_ua *)s;
      *(u64_ua *)(dst + n - 8) = *(const u64_ua *)(s + n - 8);
      return d;
    }
    if (n >= 4) {
      *(u32_ua *)dst = *(const u32_ua *)s;
      *(u32_ua *)(dst + n - 4) = *(const u32_ua *)(s + n - 4);
      return d;
    }
    if (n >= 2) {
      *(u16_ua *)dst = *(const u16_ua *)s;
      *(u16_ua *)(dst + n - 2) = *(const u16_ua *)(s + n - 2);
      return d;
    }
    if (n == 1)
      *dst = *s;
    return d;
  }

  if (n <= 32) {
    *(u64_ua *)dst = *(const u64_ua *)s;
    *(u64_ua *)(dst + 8) = *(const u64_ua *)(s + 8);
    *(u64_ua *)(dst + n - 16) = *(const u64_ua *)(s + n - 16);
    *(u64_ua *)(dst + n - 8) = *(const u64_ua *)(s + n - 8);
    return d;
  }

  if (n <= 64) {
    *(u64_ua *)dst = *(const u64_ua *)s;
    *(u64_ua *)(dst + 8) = *(const u64_ua *)(s + 8);
    *(u64_ua *)(dst + 16) = *(const u64_ua *)(s + 16);
    *(u64_ua *)(dst + 24) = *(const u64_ua *)(s + 24);
    *(u64_ua *)(dst + n - 32) = *(const u64_ua *)(s + n - 32);
    *(u64_ua *)(dst + n - 24) = *(const u64_ua *)(s + n - 24);
    *(u64_ua *)(dst + n - 16) = *(const u64_ua *)(s + n - 16);
    *(u64_ua *)(dst + n - 8) = *(const u64_ua *)(s + n - 8);
    return d;
  }

  /* Multi-kilobyte transfers: ERMS rep movsb provides hardware-accelerated moves */
#if defined(__x86_64__)
  if (n >= 2048) {
    size_t cnt = n;
    __asm__ volatile("rep movsb"
                     : "+D"(dst), "+S"(s), "+c"(cnt)
                     :
                     : "memory");
    return d;
  }
#endif

  /* 64 to 2048 bytes: Unrolled 64-byte quadword pipeline (ideal for IPC messages, audio, and Wayland) */
  while (n >= 64) {
    u64_ua q0 = *(const u64_ua *)(s);
    u64_ua q1 = *(const u64_ua *)(s + 8);
    u64_ua q2 = *(const u64_ua *)(s + 16);
    u64_ua q3 = *(const u64_ua *)(s + 24);
    u64_ua q4 = *(const u64_ua *)(s + 32);
    u64_ua q5 = *(const u64_ua *)(s + 40);
    u64_ua q6 = *(const u64_ua *)(s + 48);
    u64_ua q7 = *(const u64_ua *)(s + 56);

    *(u64_ua *)(dst)      = q0;
    *(u64_ua *)(dst + 8)  = q1;
    *(u64_ua *)(dst + 16) = q2;
    *(u64_ua *)(dst + 24) = q3;
    *(u64_ua *)(dst + 32) = q4;
    *(u64_ua *)(dst + 40) = q5;
    *(u64_ua *)(dst + 48) = q6;
    *(u64_ua *)(dst + 56) = q7;

    s += 64;
    dst += 64;
    n -= 64;
  }

  while (n >= 8) {
    *(u64_ua *)dst = *(const u64_ua *)s;
    dst += 8;
    s += 8;
    n -= 8;
  }
  if (n >= 4) {
    *(u32_ua *)dst = *(const u32_ua *)s;
    dst += 4;
    s += 4;
    n -= 4;
  }
  if (n >= 2) {
    *(u16_ua *)dst = *(const u16_ua *)s;
    dst += 2;
    s += 2;
    n -= 2;
  }
  if (n == 1) {
    *dst = *s;
  }

  return d;
}
#endif

void *memmove(void *dest, const void *src, size_t n) {
  void *d = dest;
  if (!n || dest == src)
    return dest;
  bool down = (uintptr_t)dest < (uintptr_t)src;
  size_t gap = down ? (uintptr_t)src - (uintptr_t)dest
                    : (uintptr_t)dest - (uintptr_t)src;
  if (gap >= n)
    return memcpy(dest, src, n);
  if (down) {
    /* Overlapping copy towards lower addresses: strictly ascending, each word
     * read before any store that can reach it. memcpy() must not be used here:
     * up to 64 bytes it stores the head before it loads the tail, which mangled
     * short moves (a symlink target spliced into a path, for example). */
    const uint8_t *s = (const uint8_t *)src;
    uint8_t *dst = (uint8_t *)dest;
    while (n >= 32) {
      uint64_t w0 = *(const u64_ua *)s;
      uint64_t w1 = *(const u64_ua *)(s + 8);
      uint64_t w2 = *(const u64_ua *)(s + 16);
      uint64_t w3 = *(const u64_ua *)(s + 24);
      *(u64_ua *)dst = w0;
      *(u64_ua *)(dst + 8) = w1;
      *(u64_ua *)(dst + 16) = w2;
      *(u64_ua *)(dst + 24) = w3;
      s += 32;
      dst += 32;
      n -= 32;
    }
    while (n >= 8) {
      *(u64_ua *)dst = *(const u64_ua *)s;
      s += 8;
      dst += 8;
      n -= 8;
    }
    while (n--)
      *dst++ = *s++;
  } else {
    /* Overlapping copy towards higher addresses: copy from the tail.
     *
     * This was `std; rep movsb; cld`, which leaks the direction flag. Those
     * are three separate instructions, so an interrupt or exception that
     * arrives after `std` and before `cld` runs its whole handler with
     * RFLAGS.DF set - and every memset/memcpy in that handler (both are REP
     * strings here) then walks *backwards*, writing over whatever sits below
     * its destination. A 8 MiB console_clear() inside a panic handler turning
     * into a descending zero-fill through read-only .rodata is exactly what
     * hung the machine after an unrelated fault. A plain descending loop keeps
     * RFLAGS alone.
     *
     * When the overlap offset (dest - src) is at least 8 bytes, descending
     * 32-byte / 8-byte unaligned stores are completely safe and 8x faster
     * than a byte loop (e.g. console scroll and ring buffer compaction). */
    const uint8_t *s = (const uint8_t *)src + n;
    uint8_t *dst = (uint8_t *)dest + n;
    if ((uintptr_t)dest - (uintptr_t)src >= 8) {
      while (n >= 32) {
        uint64_t w0 = *(const u64_ua *)(s - 8);
        uint64_t w1 = *(const u64_ua *)(s - 16);
        uint64_t w2 = *(const u64_ua *)(s - 24);
        uint64_t w3 = *(const u64_ua *)(s - 32);
        *(u64_ua *)(dst - 8) = w0;
        *(u64_ua *)(dst - 16) = w1;
        *(u64_ua *)(dst - 24) = w2;
        *(u64_ua *)(dst - 32) = w3;
        s -= 32;
        dst -= 32;
        n -= 32;
      }
      while (n >= 8) {
        s -= 8;
        dst -= 8;
        *(u64_ua *)dst = *(const u64_ua *)s;
        n -= 8;
      }
    }
    while (n--) {
      *--dst = *--s;
    }
  }
  return d;
}

#if defined(__x86_64__)
static int memcpy_wc_use_rep(void) {
  /* Give QEMU (both KVM and TCG) and hardware with ERMS fast string operations
   * instead of a guest loop with MOVNTI per machine word. In KVM and TCG,
   * MOVNTI is an un-accelerated MMIO exit per 8 bytes, causing severe console lag.
   * REP MOVSQ is handled in kernel/host fastpath. */
  static uint8_t mode;
  uint8_t cached = __atomic_load_n(&mode, __ATOMIC_RELAXED);
  if (cached)
    return cached == 2;

  uint32_t eax = 1, ebx, ecx, edx;
  __asm__ volatile("cpuid"
                   : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
  int use_rep = 0;
  if (ecx & (1U << 31)) {
    /* Running inside a hypervisor (KVM, QEMU TCG, Xen, VMware, Hyper-V).
     * Emulated MMIO/WC stores are vastly faster with REP MOVSQ than MOVNTI. */
    use_rep = 1;
  } else {
    /* On bare metal, check for ERMS (Enhanced REP MOVSB/STOSB) */
    uint32_t eax7 = 7, ecx7 = 0;
    uint32_t ebx7 = 0, edx7 = 0;
    __asm__ volatile("cpuid"
                     : "+a"(eax7), "=b"(ebx7), "+c"(ecx7), "+d"(edx7));
    if (ebx7 & (1U << 9)) {
      use_rep = 1;
    }
  }
  __atomic_store_n(&mode, use_rep ? 2 : 1, __ATOMIC_RELAXED);
  return use_rep;
}
#endif

void *memcpy_to_wc(void *dest, const void *src, size_t n) {
#if defined(__x86_64__)
  uint8_t *d = dest;
  const uint8_t *s = src;

  /* Both MOVNTI and REP MOVSQ benefit from an aligned WC destination. */
  while (n && ((uintptr_t)d & 7)) {
    *d++ = *s++;
    n--;
  }

  if (memcpy_wc_use_rep()) {
    size_t qwords = n >> 3;
    __asm__ volatile("rep movsq"
                     : "+D"(d), "+S"(s), "+c"(qwords)
                     :
                     : "memory");
    n &= 7;
    while (n--)
      *d++ = *s++;
    return dest;
  }

  while (n >= 64) {
    __asm__ volatile(
        "movq 0(%[src]), %%rax\n\t"
        "movq 8(%[src]), %%rcx\n\t"
        "movq 16(%[src]), %%rdx\n\t"
        "movq 24(%[src]), %%r8\n\t"
        "movq 32(%[src]), %%r9\n\t"
        "movq 40(%[src]), %%r10\n\t"
        "movq 48(%[src]), %%r11\n\t"
        "movq 56(%[src]), %%r12\n\t"
        "movnti %%rax, 0(%[dst])\n\t"
        "movnti %%rcx, 8(%[dst])\n\t"
        "movnti %%rdx, 16(%[dst])\n\t"
        "movnti %%r8, 24(%[dst])\n\t"
        "movnti %%r9, 32(%[dst])\n\t"
        "movnti %%r10, 40(%[dst])\n\t"
        "movnti %%r11, 48(%[dst])\n\t"
        "movnti %%r12, 56(%[dst])"
        :
        : [dst] "r"(d), [src] "r"(s)
        : "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12",
          "memory");
    d += 64;
    s += 64;
    n -= 64;
  }

  while (n >= 8) {
    __asm__ volatile(
        "movq (%[src]), %%rax\n\t"
        "movnti %%rax, (%[dst])"
        :
        : [dst] "r"(d), [src] "r"(s)
        : "rax", "memory");
    d += 8;
    s += 8;
    n -= 8;
  }

  while (n--)
    *d++ = *s++;

  return dest;
#else
  return memcpy(dest, src, n);
#endif
}

int memcmp(const void *s1, const void *s2, size_t n) {
  const unsigned char *p1 = s1, *p2 = s2;
  while (n >= 8) {
    uint64_t a = *(const u64_ua *)p1;
    uint64_t b = *(const u64_ua *)p2;
    if (a != b)
      break;
    p1 += 8;
    p2 += 8;
    n -= 8;
  }
  while (n--) {
    if (*p1 != *p2) {
      return *p1 - *p2;
    }
    p1++;
    p2++;
  }
  return 0;
}

uint32_t atoui(const char *s) {
  uint32_t res = 0;
  while (*s >= '0' && *s <= '9') {
    res = res * 10 + (*s - '0');
    s++;
  }
  return res;
}
