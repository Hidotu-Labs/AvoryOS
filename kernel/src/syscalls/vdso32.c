/* vDSO of 32-bit x86 programs. Without it each clock read is an `int 0x80`,
 * and Windows games under 32-bit Wine read the clock all the time.
 *
 * One page, mapped at ELF32_SIGRETURN_PAGE: the ELF image, the clock data at
 * 0xE00 (written by vmm_update_vdso_data(), same layout as for vdso.c) and the
 * signal restorers at 0xF00. The results equal those of vdso.c. There is no
 * libgcc here, so 64-bit divisions and 128-bit types are not available. */
#include <stdint.h>

struct timespec32 {
    int32_t tv_sec;
    int32_t tv_nsec;
};

struct timespec64 {
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct timeval32 {
    int32_t tv_sec;
    int32_t tv_usec;
};

struct timezone {
    int tz_minuteswest;
    int tz_dsttime;
};

struct vdso_data {
    uint64_t boot_tsc;
    uint64_t khz;
    uint64_t boot_sec;
    uint64_t tsc_hz;
    uint64_t sec_mult;
    uint64_t sec_shift;
    uint64_t mult_rem_ns;
    uint64_t mult_rem_us;
    uint64_t getcpu_mode;
    uint64_t boot_mono_ns;
    uint64_t boot_mono_sec;
    uint64_t boot_mono_nsec;
};

#ifndef VDSO_HOST_TEST
static inline const struct vdso_data *get_vdso_data(void) {
    uintptr_t eip;
    __asm__ volatile("call 1f\n1: pop %0" : "=r"(eip));
    return (const struct vdso_data *)((eip & ~0xFFFUL) + 0xE00);
}

static inline uint64_t rdtsc(void) {
    uint64_t tsc;
    __asm__ volatile("rdtsc" : "=A"(tsc));
    return tsc;
}
#endif

/* a * b as a 128-bit number. */
static inline void mul_64x64(uint64_t a, uint64_t b, uint64_t *hi,
                             uint64_t *lo) {
    uint32_t a0 = (uint32_t)a, a1 = (uint32_t)(a >> 32);
    uint32_t b0 = (uint32_t)b, b1 = (uint32_t)(b >> 32);
    uint64_t low = (uint64_t)a0 * b0;
    uint64_t mid = (uint64_t)a1 * b0 + (low >> 32);
    uint64_t mid2 = (uint64_t)a0 * b1 + (uint32_t)mid;
    *hi = (uint64_t)a1 * b1 + (mid >> 32) + (mid2 >> 32);
    *lo = (mid2 << 32) | (uint32_t)low;
}

/* CLOCK_REALTIME (0), CLOCK_REALTIME_COARSE (5), and the monotonic family:
 * MONOTONIC (1), RAW (4), COARSE (6) and BOOTTIME (7). False means that only
 * the kernel can answer. */
static inline int read_clock(int clock_id, uint64_t *sec_out,
                             uint32_t *nsec_out) {
    const struct vdso_data *data = get_vdso_data();
    if ((unsigned)clock_id > 7 || !((1U << clock_id) & 0xF3U) ||
        !data->tsc_hz || !data->sec_mult)
        return 0;

    uint64_t tsc = rdtsc(), boot = data->boot_tsc, hi, lo;
    uint64_t delta = tsc > boot ? tsc - boot : 0;
    mul_64x64(delta, data->sec_mult, &hi, &lo);
    uint64_t sec = hi >> (uint32_t)data->sec_shift;
    uint64_t whole = sec * data->tsc_hz;
    uint64_t rem = delta > whole ? delta - whole : 0;
    mul_64x64(rem, data->mult_rem_ns, &hi, &lo);
    /* Both parts are below 1e9 and a bit: the sum fits. */
    uint32_t nsec = (uint32_t)data->boot_mono_nsec + (uint32_t)(lo >> 32);
    sec += data->boot_mono_sec;
    while (nsec >= 1000000000U) {
        nsec -= 1000000000U;
        sec++;
    }
    if (clock_id == 0 || clock_id == 5)
        sec += data->boot_sec;
    *sec_out = sec;
    *nsec_out = nsec;
    return 1;
}

/* glibc makes its i386 system calls through this (AT_SYSINFO, the ELF entry
 * point). The unwind data lets backtraces and C++ thread cancellation pass. */
#ifndef VDSO_HOST_TEST
__asm__(".cfi_sections .eh_frame\n"
        ".pushsection .text\n"
        ".globl __kernel_vsyscall\n"
        ".type __kernel_vsyscall, @function\n"
        "__kernel_vsyscall:\n"
        ".cfi_startproc\n"
        "int $0x80\n"
        "ret\n"
        ".cfi_endproc\n"
        ".size __kernel_vsyscall, . - __kernel_vsyscall\n"
        ".popsection");
#endif

static inline int syscall2(int nr, int a, void *b) {
    int ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "0"(nr), "b"(a), "c"(b)
                     : "memory");
    return ret;
}

int __vdso_clock_gettime64(int clock_id, struct timespec64 *ts) {
    uint64_t sec;
    uint32_t nsec;
    if (!ts || !read_clock(clock_id, &sec, &nsec))
        return syscall2(403, clock_id, ts);
    ts->tv_sec = (int64_t)sec;
    ts->tv_nsec = nsec;
    return 0;
}

int __vdso_clock_gettime(int clock_id, struct timespec32 *ts) {
    uint64_t sec;
    uint32_t nsec;
    if (!ts || !read_clock(clock_id, &sec, &nsec))
        return syscall2(265, clock_id, ts);
    ts->tv_sec = (int32_t)sec;
    ts->tv_nsec = (int32_t)nsec;
    return 0;
}

/* Wall clock for the two calls below. */
static int read_wall(uint64_t *sec, uint32_t *nsec) {
    if (read_clock(0, sec, nsec))
        return 0;
    struct timespec64 ts;
    int err = syscall2(403, 0, &ts);
    if (err)
        return err;
    *sec = (uint64_t)ts.tv_sec;
    *nsec = (uint32_t)ts.tv_nsec;
    return 0;
}

int __vdso_gettimeofday(struct timeval32 *tv, struct timezone *tz) {
    if (tv) {
        uint64_t sec;
        uint32_t nsec;
        int err = read_wall(&sec, &nsec);
        if (err)
            return err;
        tv->tv_sec = (int32_t)sec;
        tv->tv_usec = (int32_t)(nsec / 1000U);
    }
    if (tz) {
        tz->tz_minuteswest = 0;
        tz->tz_dsttime = 0;
    }
    return 0;
}

int32_t __vdso_time(int32_t *tloc) {
    uint64_t sec;
    uint32_t nsec;
    int err = read_wall(&sec, &nsec);
    if (err)
        return err;
    if (tloc)
        *tloc = (int32_t)sec;
    return (int32_t)sec;
}
