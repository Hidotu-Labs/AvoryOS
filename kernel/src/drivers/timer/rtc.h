#ifndef RTC_H
#define RTC_H

#include <stdint.h>
#include <stddef.h>

void rtc_init(void);
uint64_t rtc_get_timestamp(void);
uint64_t rtc_get_boot_timestamp(void);
/* Firmware wall clock at boot (Limine date-at-boot, UEFI GetTime), set by
 * kmain before rtc_init(). 0 = not provided. */
void rtc_set_firmware_boot_time(uint64_t unix_seconds);
/* clock_settime(CLOCK_REALTIME): rebase the realtime clock so it reads
 * `unix_seconds` now. Updates the vDSO. Returns 0 or -EINVAL. */
int rtc_set_realtime(uint64_t unix_seconds);
void rtc_format_datetime(uint64_t timestamp, char *buf, size_t bufsize);

#endif
