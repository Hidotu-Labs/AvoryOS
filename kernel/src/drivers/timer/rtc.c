#include "rtc.h"
#include <ascension/io/io.h>
#include "../../console/klog.h"
#include "../../lib/string.h"
#include "../../apic/lapic_timer.h"
#include "../../mm/vmm.h"
#include <stdbool.h>

#define CMOS_ADDR 0x70
#define CMOS_DATA 0x71

static uint64_t boot_timestamp = 0;

static uint8_t rtc_read(uint8_t reg) {
    outb(CMOS_ADDR, reg);
    return inb(CMOS_DATA);
}

static int rtc_is_updating(void) {
    return rtc_read(0x0A) & 0x80;
}

static uint8_t bcd_to_bin(uint8_t bcd) {
    return ((bcd / 16) * 10) + (bcd & 0x0F);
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
    rtc_read_raw(&a);
    for (int tries = 0; tries < 8; tries++) {
        rtc_read_raw(&b);
        if (!memcmp(&a, &b, sizeof(a)))
            break;
        a = b;
    }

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
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 ||
        minute > 59 || second > 59)
        return 0;

    uint64_t y = (uint64_t)century * 100 + year2;
    uint64_t m = month;
    uint64_t d = day;
    if (m <= 2) {
        m += 12;
        y -= 1;
    }
    uint64_t days =
        (d + (153 * m - 457) / 5 + 365 * y + y / 4 - y / 100 + y / 400) -
        719469;
    return days * 86400 + (uint64_t)hour * 3600 + (uint64_t)minute * 60 +
           second;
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

int rtc_set_realtime(uint64_t unix_seconds) {
    uint64_t mono_sec = lapic_timer_get_ns() / 1000000000ULL;
    if (unix_seconds < mono_sec)
        return -22;
    __atomic_store_n(&boot_timestamp, unix_seconds - mono_sec,
                     __ATOMIC_RELEASE);
    vmm_update_vdso_data();
    return 0;
}

static const char *month_names[] = {
  "Jan", "Feb", "Mar", "Apr", "May", "Jun",
  "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};

void rtc_format_datetime(uint64_t timestamp, char *buf, size_t bufsize) {
  // Convert Unix timestamp to date/time string: "May 9 2026 10:35:16"
  uint64_t seconds = timestamp;
  uint64_t days = seconds / 86400;
  uint64_t secs_remaining = seconds % 86400;
  
  uint64_t hour = secs_remaining / 3600;
  uint64_t minute = (secs_remaining % 3600) / 60;
  uint64_t sec = secs_remaining % 60;
  
  // Calculate year, month, day from days since epoch
  uint64_t year = 1970;
  while (1) {
    uint64_t days_in_year = ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0) ? 366 : 365;
    if (days < days_in_year) break;
    days -= days_in_year;
    year++;
  }
  
  uint64_t month = 0;
  uint64_t days_in_months[] = {31, ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0) ? 29 : 28, 
                                31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  while (month < 12 && days >= days_in_months[month]) {
    days -= days_in_months[month];
    month++;
  }
  
  uint64_t day = days + 1;
  month++; // 1-indexed
  
  // Format: "May 9 2026 10:35:16"
  char tmp[32];
  char *p = tmp;
  
  // Month name
  const char *mname = month_names[(month - 1) % 12];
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
