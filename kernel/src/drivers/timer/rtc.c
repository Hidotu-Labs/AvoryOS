#include "rtc.h"
#include <ascension/io/io.h>
#include "../../console/klog.h"
#include "../../lib/string.h"
#include "../../lock/spinlock.h"
#include "../../apic/lapic_timer.h"
#include <ascension/mm/vmm.h>
#include <ascension/fs/devfs.h>
#include <ascension/fs/vfs.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/capability.h>
#include "arch/uaccess.h"
#include <stdbool.h>

#define CMOS_ADDR 0x70
#define CMOS_DATA 0x71

#define RTC_RD_TIME  0x80247009U
#define RTC_SET_TIME 0x4024700aU

struct linux_rtc_time {
    int tm_sec;
    int tm_min;
    int tm_hour;
    int tm_mday;
    int tm_mon;
    int tm_year;
    int tm_wday;
    int tm_yday;
    int tm_isdst;
};

static uint64_t boot_timestamp = 0;
static spinlock_t cmos_lock = SPINLOCK_INIT;

static uint8_t rtc_read(uint8_t reg) {
    outb(CMOS_ADDR, reg);
    return inb(CMOS_DATA);
}

static void rtc_write(uint8_t reg, uint8_t val) {
    outb(CMOS_ADDR, reg);
    outb(CMOS_DATA, val);
}

static int rtc_is_updating(void) {
    return rtc_read(0x0A) & 0x80;
}

static uint8_t bcd_to_bin(uint8_t bcd) {
    return ((bcd / 16) * 10) + (bcd & 0x0F);
}

static uint8_t bin_to_bcd(uint8_t bin) {
    return (uint8_t)(((bin / 10) << 4) | (bin % 10));
}

static bool rtc_is_leap_year(uint64_t year) {
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

static void rtc_unix_to_tm(uint64_t timestamp, int *year_out, int *mon_out,
                           int *day_out, int *hour_out, int *min_out,
                           int *sec_out, int *wday_out, int *yday_out) {
    uint64_t days = timestamp / 86400;
    uint64_t secs_remaining = timestamp % 86400;

    int hour = (int)(secs_remaining / 3600);
    int minute = (int)((secs_remaining % 3600) / 60);
    int sec = (int)(secs_remaining % 60);
    int wday = (int)((days + 4) % 7); /* 1970-01-01 was Thursday (4) */

    uint64_t year = 1970;
    while (1) {
        uint64_t days_in_year = rtc_is_leap_year(year) ? 366 : 365;
        if (days < days_in_year)
            break;
        days -= days_in_year;
        year++;
    }
    int yday = (int)days;

    uint64_t month = 0;
    uint64_t days_in_months[] = {31, rtc_is_leap_year(year) ? 29 : 28, 31, 30,
                                 31, 30, 31, 31, 30, 31, 30, 31};
    while (month < 12 && days >= days_in_months[month]) {
        days -= days_in_months[month];
        month++;
    }

    if (year_out) *year_out = (int)year;
    if (mon_out)  *mon_out  = (int)month; /* 0..11 */
    if (day_out)  *day_out  = (int)(days + 1);
    if (hour_out) *hour_out = hour;
    if (min_out)  *min_out  = minute;
    if (sec_out)  *sec_out  = sec;
    if (wday_out) *wday_out = wday;
    if (yday_out) *yday_out = yday;
}

static bool rtc_tm_to_unix(int year, int month1, int day, int hour, int minute,
                           int second, uint64_t *out) {
    if (year < 1970 || month1 < 1 || month1 > 12 || day < 1 || day > 31 ||
        hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 ||
        second > 59)
        return false;

    uint64_t y = (uint64_t)year;
    uint64_t m = (uint64_t)month1;
    uint64_t d = (uint64_t)day;
    if (m <= 2) {
        m += 12;
        y -= 1;
    }
    uint64_t days =
        (d + (153 * m - 457) / 5 + 365 * y + y / 4 - y / 100 + y / 400) -
        719469;
    *out = days * 86400 + (uint64_t)hour * 3600 + (uint64_t)minute * 60 +
           (uint64_t)second;
    return true;
}

/* 2020-01-01 00:00:00 UTC. Anything earlier is a dead CMOS battery or a
 * misread, and systemd refuses to boot with time before its build epoch. */
#define RTC_PLAUSIBLE_MIN 1577836800ULL

static uint64_t firmware_boot_time;

struct rtc_raw {
    uint8_t second, minute, hour, day, month, year, century, status_b;
};

static void rtc_read_raw(struct rtc_raw *r) {
    uint32_t guard = 0;
    while (rtc_is_updating() && ++guard < 1000000)
        __asm__ volatile("pause");
    r->second = rtc_read(0x00);
    r->minute = rtc_read(0x02);
    r->hour = rtc_read(0x04);
    r->day = rtc_read(0x07);
    r->month = rtc_read(0x08);
    r->year = rtc_read(0x09);
    r->century = rtc_read(0x32);
    r->status_b = rtc_read(0x0B);
}

uint64_t rtc_get_timestamp(void) {
    /* An update can start between the UIP check and the reads; repeat until
     * two consecutive snapshots agree (the usual CMOS idiom). */
    struct rtc_raw a, b;
    spinlock_acquire(&cmos_lock);
    rtc_read_raw(&a);
    for (int tries = 0; tries < 8; tries++) {
        rtc_read_raw(&b);
        if (!memcmp(&a, &b, sizeof(a)))
            break;
        a = b;
    }
    spinlock_release(&cmos_lock);

    bool binary = (a.status_b & 0x04) != 0;
    bool h24 = (a.status_b & 0x02) != 0;
    /* The 12-hour PM flag is bit 7 of the raw byte: strip it before BCD
     * decoding, or 1 PM decodes as hour 81. */
    bool pm = !h24 && (a.hour & 0x80);
    uint8_t hour = a.hour & 0x7F;
    uint8_t second = a.second, minute = a.minute, day = a.day;
    uint8_t month = a.month, year2 = a.year, century = a.century;
    if (!binary) {
        second = bcd_to_bin(second);
        minute = bcd_to_bin(minute);
        hour = bcd_to_bin(hour);
        day = bcd_to_bin(day);
        month = bcd_to_bin(month);
        year2 = bcd_to_bin(year2);
        century = bcd_to_bin(century);
    }
    if (!h24) {
        hour %= 12;
        if (pm)
            hour += 12;
    }

    /* Register 0x32 is the century only where the FADT says so; elsewhere
     * it is arbitrary CMOS (often 0x19, which used to yield 19xx dates
     * before the epoch). Only 20xx is meaningful for a running system. */
    if (century != 20)
        century = 20;

    uint64_t ts = 0;
    if (!rtc_tm_to_unix((int)century * 100 + (int)year2, month, day, hour,
                        minute, second, &ts))
        return 0;
    return ts;
}

void rtc_write_timestamp(uint64_t unix_seconds) {
    int year, mon0, day, hour, minute, second;
    rtc_unix_to_tm(unix_seconds, &year, &mon0, &day, &hour, &minute, &second,
                   NULL, NULL);

    uint8_t sec = (uint8_t)second;
    uint8_t min = (uint8_t)minute;
    uint8_t hr = (uint8_t)hour;
    uint8_t mday = (uint8_t)day;
    uint8_t mon = (uint8_t)(mon0 + 1);
    uint8_t yr2 = (uint8_t)(year % 100);
    uint8_t cent = (uint8_t)(year / 100);

    spinlock_acquire(&cmos_lock);
    uint32_t guard = 0;
    while (rtc_is_updating() && ++guard < 1000000)
        __asm__ volatile("pause");

    uint8_t status_b = rtc_read(0x0B);
    bool binary = (status_b & 0x04) != 0;
    bool h24 = (status_b & 0x02) != 0;
    bool pm = false;

    if (!h24) {
        pm = hr >= 12;
        hr %= 12;
        if (hr == 0)
            hr = 12;
    }

    if (!binary) {
        sec = bin_to_bcd(sec);
        min = bin_to_bcd(min);
        hr = bin_to_bcd(hr);
        mday = bin_to_bcd(mday);
        mon = bin_to_bcd(mon);
        yr2 = bin_to_bcd(yr2);
        cent = bin_to_bcd(cent);
    }

    if (!h24 && pm)
        hr |= 0x80;

    rtc_write(0x00, sec);
    rtc_write(0x02, min);
    rtc_write(0x04, hr);
    rtc_write(0x07, mday);
    rtc_write(0x08, mon);
    rtc_write(0x09, yr2);
    rtc_write(0x32, cent);
    spinlock_release(&cmos_lock);
}

void rtc_set_firmware_boot_time(uint64_t unix_seconds) {
    firmware_boot_time = unix_seconds;
}

void rtc_init(void) {
    uint64_t cmos = rtc_get_timestamp();
    /* Prefer the firmware's own clock service: it knows the century
     * register and the RTC encoding, which raw CMOS reads have to guess. */
    if (firmware_boot_time >= RTC_PLAUSIBLE_MIN)
        boot_timestamp = firmware_boot_time;
    else if (cmos >= RTC_PLAUSIBLE_MIN)
        boot_timestamp = cmos;
    else
        boot_timestamp = cmos > firmware_boot_time ? cmos : firmware_boot_time;
    kprintf("[RTC] boot time %llu (firmware=%llu cmos=%llu)\n",
            (unsigned long long)boot_timestamp,
            (unsigned long long)firmware_boot_time,
            (unsigned long long)cmos);
}

uint64_t rtc_get_boot_timestamp(void) {
    return __atomic_load_n(&boot_timestamp, __ATOMIC_ACQUIRE);
}

int rtc_warp_timezone(int tz_minuteswest) {
    int64_t offset = (int64_t)tz_minuteswest * 60LL;
    uint64_t cur = __atomic_load_n(&boot_timestamp, __ATOMIC_ACQUIRE);
    if (offset < 0 && (uint64_t)(-offset) > cur)
        return -22;
    __atomic_store_n(&boot_timestamp, (uint64_t)((int64_t)cur + offset),
                     __ATOMIC_RELEASE);
    vmm_update_vdso_data();
    return 0;
}

int rtc_set_realtime(uint64_t unix_seconds) {
    uint64_t mono_sec = lapic_timer_get_ns() / 1000000000ULL;
    if (unix_seconds < mono_sec)
        return -22;
    __atomic_store_n(&boot_timestamp, unix_seconds - mono_sec,
                     __ATOMIC_RELEASE);
    vmm_update_vdso_data();
    rtc_write_timestamp(unix_seconds);
    return 0;
}

static int rtc_dev_ioctl(struct vfs_node *node, uint32_t req, uint64_t arg) {
    (void)node;
    if (req == RTC_RD_TIME) {
        if (!arg)
            return -14;
        uint64_t ts = rtc_get_timestamp();
        if (ts == 0)
            ts = rtc_get_boot_timestamp() + lapic_timer_get_ns() / 1000000000ULL;
        int year, mon0, day, hour, minute, second, wday, yday;
        rtc_unix_to_tm(ts, &year, &mon0, &day, &hour, &minute, &second,
                       &wday, &yday);
        struct linux_rtc_time tm = {
            .tm_sec = second,
            .tm_min = minute,
            .tm_hour = hour,
            .tm_mday = day,
            .tm_mon = mon0,
            .tm_year = year - 1900,
            .tm_wday = wday,
            .tm_yday = yday,
            .tm_isdst = 0,
        };
        return copy_to_user((void *)arg, &tm, sizeof(tm)) ? -14 : 0;
    }
    if (req == RTC_SET_TIME) {
        if (!capability_has(sched_get_current(), 25 /* CAP_SYS_TIME */))
            return -1;
        if (!arg)
            return -14;
        struct linux_rtc_time tm;
        if (copy_from_user(&tm, (const void *)arg, sizeof(tm)))
            return -14;
        uint64_t ts = 0;
        if (!rtc_tm_to_unix(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                            tm.tm_hour, tm.tm_min, tm.tm_sec, &ts))
            return -22;
        rtc_write_timestamp(ts);
        return 0;
    }
    return -25;
}

void rtc_devfs_init(struct vfs_node *dev_dir) {
    if (!dev_dir)
        return;
    devfs_setup_chardev(dev_dir, "rtc0", NULL, NULL, NULL, NULL, NULL,
                        rtc_dev_ioctl, NULL, NULL, 0, (254U << 8) | 0U);
    vfs_symlink(dev_dir, "rtc", "rtc0");
}

static const char *month_names[] = {
  "Jan", "Feb", "Mar", "Apr", "May", "Jun",
  "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};

void rtc_format_datetime(uint64_t timestamp, char *buf, size_t bufsize) {
  int year_i, mon0, day_i, hour_i, min_i, sec_i;
  rtc_unix_to_tm(timestamp, &year_i, &mon0, &day_i, &hour_i, &min_i, &sec_i,
                 NULL, NULL);
  uint64_t year = (uint64_t)year_i;
  uint64_t day = (uint64_t)day_i;
  uint64_t hour = (uint64_t)hour_i;
  uint64_t minute = (uint64_t)min_i;
  uint64_t sec = (uint64_t)sec_i;
  
  // Format: "May 9 2026 10:35:16"
  char tmp[32];
  char *p = tmp;
  
  // Month name
  const char *mname = month_names[mon0 % 12];
  while (*mname) *p++ = *mname++;
  *p++ = ' ';
  
  // Day
  if (day >= 10) {
    *p++ = '0' + (day / 10);
  }
  *p++ = '0' + (day % 10);
  *p++ = ' ';
  
  // Year
  uint64_t y = year;
  char ybuf[5] = {0};
  for (int i = 3; i >= 0; i--) {
    ybuf[i] = '0' + (y % 10);
    y /= 10;
  }
  for (int i = 0; i < 4; i++) *p++ = ybuf[i];
  
  *p++ = ' ';
  
  // Hour
  if (hour < 10) *p++ = '0';
  else *p++ = '0' + (hour / 10);
  *p++ = '0' + (hour % 10);
  *p++ = ':';
  
  // Minute
  if (minute < 10) *p++ = '0';
  else *p++ = '0' + (minute / 10);
  *p++ = '0' + (minute % 10);
  *p++ = ':';
  
  // Second
  if (sec < 10) *p++ = '0';
  else *p++ = '0' + (sec / 10);
  *p++ = '0' + (sec % 10);
  
  *p = '\0';
  
  size_t len = p - tmp;
  if (len >= bufsize) len = bufsize - 1;
  memcpy(buf, tmp, len + 1);
}
