#!/usr/bin/env python3
"""Boot check that DRM master moves to a new session without a VT switch.

Uses the VKMS test display, which runs the same DRM core as i915."""
from boot_probe import run_probe

INIT = r'''
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <unistd.h>
struct version { int v[3]; size_t name_len; char *name; size_t date_len; char *date; size_t desc_len; char *desc; };
#define VERSION _IOWR('d', 0x00, struct version)
#define SET_MASTER _IO('d', 0x1e)
struct lessees { uint32_t count, pad; uint64_t ptr; };
#define LIST_LESSEES _IOWR('d', 0xc7, struct lessees)
static int bad;
static void check(const char *what, int got, int want) {
  printf("%s: %d (want %d)\n", what, got, want); if (got != want) bad = 1;
}
static int is_master(int fd) { struct lessees l = {0}; return ioctl(fd, LIST_LESSEES, &l) == 0; }
static int set_master(int fd) { return ioctl(fd, SET_MASTER, 0) ? errno : 0; }
int main(void) {
  char path[32], name[32]; int old = -1, new, status;
  mount("devtmpfs", "/dev", "devtmpfs", 0, 0); sleep(3); puts("DRM_MASTER_BOOT: START");
  for (int i = 0; i < 8 && old < 0; i++) {
    snprintf(path, sizeof path, "/dev/dri/card%d", i);
    if ((old = open(path, O_RDWR | O_CLOEXEC)) < 0) continue;
    memset(name, 0, sizeof name); struct version v = {.name_len = sizeof name - 1, .name = name};
    if (ioctl(old, VERSION, &v) || strcmp(name, "vkms")) { close(old); old = -1; }
  }
  if (old < 0) { puts("no vkms card"); bad = 1; goto done; }
  check("first open is master", is_master(old), 1);
  new = open(path, O_RDWR | O_CLOEXEC);
  check("second open is not master", is_master(new), 0);
  fflush(stdout);
  if (!fork()) { /* an ordinary user must not be able to take the display */
    setgid(1000); setuid(1000);
    _exit(set_master(new));
  }
  wait(&status); check("unprivileged SET_MASTER", WEXITSTATUS(status), EACCES);
  check("old still master", is_master(old), 1);
  check("privileged SET_MASTER", set_master(new), 0);
  check("new is master", is_master(new), 1);
  check("old lost master", is_master(old), 0);
  close(old);
  check("new keeps master after old exits", is_master(new), 1);
  close(new);
done:
  puts(bad ? "DRM_MASTER_BOOT: FAIL" : "DRM_MASTER_BOOT: PASS"); fflush(stdout); sleep(1); sync();
  reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    run_probe('drm-master-boot', INIT, 'DRM_MASTER_BOOT: PASS', timeout=180,
              kernel_cmdline='kpi_amdgpu=0 boot_selftest=1 init=/bin/probe-init')
    print('PASS')
