#!/usr/bin/env python3
"""Boot check that page-flip events reach a compositor whose DRM descriptor was
opened inside a private mount namespace, as systemd-logind does for KWin.

read() on such a descriptor used to fail with EFAULT and leave the event
queued. Uses the VKMS test display, which runs the same DRM core as i915."""
from boot_probe import run_probe

INIT = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <unistd.h>
struct version { int v[3]; size_t name_len; char *name; size_t date_len; char *date; size_t desc_len; char *desc; };
struct res { uint64_t fbs, crtcs, conns, encs; uint32_t n_fb, n_crtc, n_conn, n_enc, min_w, max_w, min_h, max_h; };
struct mode { uint32_t clock; uint16_t h[5], v[5]; uint32_t refresh, flags, type; char name[32]; };
struct conn { uint64_t encs, modes, props, vals; uint32_t n_modes, n_props, n_encs, enc, id, type, type_id, connection, mm_w, mm_h, subpixel, pad; };
struct dumb { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; };
struct fb { uint32_t id, width, height, pitch, bpp, depth, handle; };
struct crtc { uint64_t conns; uint32_t n_conns, id, fb, x, y, gamma, valid; struct mode mode; };
struct flip { uint32_t crtc, fb, flags, reserved; uint64_t user; };
struct event { uint32_t type, length; uint64_t user; uint32_t sec, usec, seq, crtc; };
#define VERSION _IOWR('d', 0x00, struct version)
#define GETRES _IOWR('d', 0xa0, struct res)
#define SETCRTC _IOWR('d', 0xa2, struct crtc)
#define GETCONN _IOWR('d', 0xa7, struct conn)
#define ADDFB _IOWR('d', 0xae, struct fb)
#define FLIP _IOWR('d', 0xb0, struct flip)
#define CREATE_DUMB _IOWR('d', 0xb2, struct dumb)
static int bad;
static void check(const char *what, long got, long want) {
  printf("%s: %ld (want %ld)\n", what, got, want); if (got != want) bad = 1;
}
static int call(int fd, unsigned long req, void *arg) { return ioctl(fd, req, arg) ? errno : 0; }
static int open_vkms(void) {
  for (int i = 0; i < 8; i++) {
    char path[32], name[32] = {0};
    snprintf(path, sizeof path, "/dev/dri/card%d", i);
    int fd = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) continue;
    struct version v = {.name_len = sizeof name - 1, .name = name};
    if (!ioctl(fd, VERSION, &v) && !strcmp(name, "vkms")) return fd;
    close(fd);
  }
  return -1;
}
static void flip_test(int fd) {
  uint32_t crtcs[8] = {0}, conns[8] = {0}; static struct mode modes[64]; char buf[1024];
  struct res r = {.crtcs = (uintptr_t)crtcs, .conns = (uintptr_t)conns, .n_crtc = 8, .n_conn = 8};
  check("GETRESOURCES", call(fd, GETRES, &r), 0);
  struct conn c = {.id = conns[0]};
  check("GETCONNECTOR count", call(fd, GETCONN, &c), 0);
  if (!c.n_modes) { puts("no modes"); bad = 1; return; }
  if (c.n_modes > 64) c.n_modes = 64;
  c.modes = (uintptr_t)modes; c.n_props = c.n_encs = 0;
  check("GETCONNECTOR modes", call(fd, GETCONN, &c), 0);
  struct dumb d = {.width = modes[0].h[0], .height = modes[0].v[0], .bpp = 32};
  check("CREATE_DUMB", call(fd, CREATE_DUMB, &d), 0);
  struct fb f = {.width = d.width, .height = d.height, .pitch = d.pitch, .bpp = 32, .depth = 24, .handle = d.handle};
  check("ADDFB", call(fd, ADDFB, &f), 0);
  struct crtc s = {.conns = (uintptr_t)conns, .n_conns = 1, .id = crtcs[0], .fb = f.id, .valid = 1, .mode = modes[0]};
  check("SETCRTC", call(fd, SETCRTC, &s), 0);
  errno = 0; check("read without an event", read(fd, buf, sizeof buf), -1); check("  errno", errno, EAGAIN);
  for (int i = 1; i <= 3; i++) {
    struct flip p = {.crtc = crtcs[0], .fb = f.id, .flags = 1, .user = 1000 + i};
    check("PAGE_FLIP", call(fd, FLIP, &p), 0);
    struct pollfd w = {.fd = fd, .events = POLLIN};
    check("poll", poll(&w, 1, 2000), 1);
    errno = 0; long n = read(fd, buf, sizeof buf); int e = errno;
    check("read event", n, sizeof(struct event)); if (n < 0) check("  errno", e, 0);
    if (n == sizeof(struct event)) check("  user data", ((struct event *)buf)->user, 1000 + i);
    check("queue drained", poll(&w, 1, 0), 0);
  }
}
int main(void) {
  mount("devtmpfs", "/dev", "devtmpfs", 0, 0); sleep(3); puts("DRM_NS_EVENT_BOOT: START");
  puts("-- shared namespace"); int fd = open_vkms();
  if (fd < 0) { puts("no vkms card"); bad = 1; goto done; }
  flip_test(fd);
  check("unshare", unshare(CLONE_NEWNS) ? errno : 0, 0);
  puts("-- private namespace"); int ns = open_vkms();
  if (ns < 0) { puts("no vkms card"); bad = 1; goto done; }
  close(fd); check("SET_MASTER", ioctl(ns, _IO('d', 0x1e), 0) ? errno : 0, 0);
  flip_test(ns);
done:
  puts(bad ? "DRM_NS_EVENT_BOOT: FAIL" : "DRM_NS_EVENT_BOOT: PASS"); fflush(stdout); sleep(1); sync();
  reboot(RB_POWER_OFF); for (;;) pause();
}
'''

if __name__ == '__main__':
    run_probe('drm-ns-event-boot', INIT, 'DRM_NS_EVENT_BOOT: PASS', timeout=180,
              kernel_cmdline='kpi_amdgpu=0 boot_selftest=1 init=/bin/probe-init')
    print('PASS')
