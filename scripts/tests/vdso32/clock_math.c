/* Built twice: -m64 with vdso.c and -m32 with vdso32.c. Both read clock data
 * and a TSC value per line and print every clock; run.sh compares them. */
typedef __UINT64_TYPE__ u64;
static u64 fake_tsc;
static u64 fake_data[12];
#define VDSO_HOST_TEST
struct vdso_data;
static inline const struct vdso_data *get_vdso_data(void) {
  return (const struct vdso_data *)fake_data;
}
static inline u64 rdtsc(void) { return fake_tsc; }
#ifdef __i386__
#include "vdso32.c"
#define TS struct timespec64
#define GETTIME __vdso_clock_gettime64
#define TV struct timeval32
#else
#define clock_gettime own_clock_gettime
#define gettimeofday own_gettimeofday
#define time own_time
#define getcpu own_getcpu
#include "vdso.c"
#define TS struct timespec
#define GETTIME __vdso_clock_gettime
#define TV struct timeval
#endif
extern int printf(const char *, ...);
extern int scanf(const char *, ...);

int main(void) {
  for (;;) {
    for (int i = 0; i < 12; i++)
      if (scanf("%llu", (unsigned long long *)&fake_data[i]) != 1)
        return 0;
    if (scanf("%llu", (unsigned long long *)&fake_tsc) != 1)
      return 1;
    static const int ids[] = {0, 1, 4, 5, 6, 7};
    for (int i = 0; i < 6; i++) {
      TS ts = {-1, -1};
      int r = GETTIME(ids[i], &ts);
      printf("%d %lld %lld ", r, (long long)ts.tv_sec, (long long)ts.tv_nsec);
#ifdef __i386__
      struct timespec32 old = {-1, -1};
      if (__vdso_clock_gettime(ids[i], &old) || old.tv_sec != (int32_t)ts.tv_sec ||
          old.tv_nsec != ts.tv_nsec)
        printf("OLD CALL DIFFERS ");
#endif
    }
    TV tv;
    int r = __vdso_gettimeofday(&tv, 0);
    printf("%d %d %d %d\n", r, (int)tv.tv_sec, (int)tv.tv_usec,
           (int)__vdso_time(0));
  }
}
