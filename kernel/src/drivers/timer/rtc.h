#ifndef RTC_H
#define RTC_H

#include <stdint.h>
#include <stddef.h>

struct vfs_node;

void rtc_init(void);
void rtc_devfs_init(struct vfs_node *dev_dir);
uint64_t rtc_get_timestamp(void);
uint64_t rtc_get_boot_timestamp(void);
/* Firmware wall clock at boot (Limine date-at-boot, UEFI GetTime), set by
 * kmain before rtc_init(). 0 = not provided. */
void rtc_set_firmware_boot_time(uint64_t unix_seconds);
/* Write a UTC Unix timestamp back to the CMOS RTC registers. */
void rtc_write_timestamp(uint64_t unix_seconds);
/* Warp boot_timestamp when userspace declares the hardware RTC is in local
 * time (first settimeofday(NULL, &tz) call with tz_minuteswest != 0). */
int rtc_warp_timezone(int tz_minuteswest);
/* clock_settime(CLOCK_REALTIME): rebase the realtime clock so it reads
 * `unix_seconds` now. Updates the vDSO and writes back to CMOS. */
int rtc_set_realtime(uint64_t unix_seconds);
void rtc_format_datetime(uint64_t timestamp, char *buf, size_t bufsize);

#endif
