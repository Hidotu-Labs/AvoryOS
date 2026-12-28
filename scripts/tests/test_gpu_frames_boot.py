#!/usr/bin/env python3
"""Boot check that /proc/gpu_frames can be read and written without an AMD GPU."""
from boot_probe import run_probe

INIT = r'''
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>
int main(void) {
  char b[2049]; int bad = 0; mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, 0); sleep(3);
  puts("GPU_FRAMES_BOOT: START");
  for (int k = 0; k < 3; k++) {
    int f = open("/proc/gpu_frames", O_RDONLY), n = 0, r; while ((r = read(f, b + n, k == 2 ? 7 : sizeof b - 1 - n)) > 0) n += r;
    close(f); b[n > 0 ? n : 0] = 0; printf("%s", b); if (r < 0 || !strstr(b, "memory moved")) bad = 1;
    f = open("/proc/gpu_frames", O_WRONLY); if (write(f, "bench\n", 6) != 6) bad = 1; close(f); sleep(1);
  }
  puts(bad ? "GPU_FRAMES_BOOT: FAIL" : "GPU_FRAMES_BOOT: PASS"); fflush(stdout); sleep(1); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    run_probe('gpu-frames-boot', INIT, 'GPU_FRAMES_BOOT: PASS', timeout=60)
    print('PASS')
