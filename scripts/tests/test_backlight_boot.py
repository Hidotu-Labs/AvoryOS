"""Boot-test /sys/class/backlight and the ACPI brightness keys.

`kpi_backlight_test` adds a backlight without a panel. The keys come from a
fake graphics adapter: a fake lid's _LID sends the brightness Notify events,
but only after the kernel has called _DOS(4) and evaluated _BCL."""

import argparse

from boot_probe import ROOT, run_probe
from test_acpi_battery_boot import (LT, device, method, name, notify, num,
                                    package, pkg, ret, ssdt, when)

INIT = r"""
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
struct ev { long long sec, usec; unsigned short type, code; int value; };
/* musl ships no linux/netlink.h */
struct sockaddr_nl { unsigned short nl_family, nl_pad; unsigned nl_pid, nl_groups; };
#define NETLINK_KOBJECT_UEVENT 15
static int bad;
#define CHECK(c) do { if (!(c)) { bad++; printf("BACKLIGHT: FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); } } while (0)
#define BL "/sys/class/backlight/test_backlight/"
static int is(const char *file, const char *want) {
    char buf[128] = "", path[256];
    snprintf(path, sizeof(path), BL "%s", file);
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof(buf) - 1);
    if (fd >= 0) close(fd);
    buf[n < 0 ? 0 : n] = 0;
    if (strcmp(buf, want)) printf("BACKLIGHT: %s is '%s'\n", file, buf);
    return !strcmp(buf, want);
}
/* 0, or the errno; -1 for a short write */
static int set(const char *file, const char *text) {
    char path[256];
    snprintf(path, sizeof(path), BL "%s", file);
    int fd = open(path, O_WRONLY | O_TRUNC);
    if (fd < 0) return errno;
    ssize_t n = write(fd, text, strlen(text));
    int err = n < 0 ? errno : n == (ssize_t)strlen(text) ? 0 : -1;
    close(fd);
    return err;
}
static int change_events(int nl) {
    char buf[4096];
    int count = 0;
    struct pollfd p = {nl, POLLIN, 0};
    while (poll(&p, 1, 200) > 0) {
        ssize_t n = recv(nl, buf, sizeof(buf) - 1, 0);
        if (n <= 0) break;
        buf[n] = 0;
        count += !strcmp(buf, "change@/devices/virtual/backlight/test_backlight");
    }
    return count;
}
static void backlight(void) {
    struct sockaddr_nl addr = {.nl_family = AF_NETLINK, .nl_groups = 1};
    char real[512] = "";
    int nl = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    CHECK(nl >= 0 && !bind(nl, (void *)&addr, sizeof(addr)));
    CHECK(realpath("/sys/class/backlight/test_backlight", real) &&
          !strcmp(real, "/sys/devices/virtual/backlight/test_backlight"));
    CHECK(is("type", "raw\n"));
    CHECK(is("max_brightness", "100\n"));
    CHECK(is("brightness", "40\n") && is("actual_brightness", "40\n"));
    CHECK(is("bl_power", "0\n"));
    change_events(nl);
    CHECK(set("brightness", "75\n") == 0);
    CHECK(is("brightness", "75\n") && is("actual_brightness", "75\n"));
    CHECK(change_events(nl) == 1);
    CHECK(set("brightness", "0") == 0 && is("actual_brightness", "0\n"));
    CHECK(set("brightness", "100") == 0 && is("actual_brightness", "100\n"));
    change_events(nl);
    /* Refused writes fail, change nothing and announce nothing. */
    CHECK(set("brightness", "101") == EINVAL);
    CHECK(set("brightness", "-1") == EINVAL);
    CHECK(set("brightness", "bright") == EINVAL);
    CHECK(set("brightness", "13") == EIO);
    CHECK(set("bl_power", "5") == EINVAL);
    CHECK(is("brightness", "100\n") && is("actual_brightness", "100\n"));
    CHECK(change_events(nl) == 0);
    /* Off and on again keeps the requested level. */
    CHECK(set("bl_power", "4") == 0 && is("actual_brightness", "0\n") && is("brightness", "100\n"));
    CHECK(set("bl_power", "0") == 0 && is("actual_brightness", "100\n"));
}
static void permissions(void) {
    /* udev rules hand the file to a group this way. */
    struct stat st = {0};
    CHECK(!chown(BL "brightness", -1, 44) && !chmod(BL "brightness", 0664));
    CHECK(!stat(BL "brightness", &st) && st.st_gid == 44 && st.st_uid == 0 && (st.st_mode & 07777) == 0664);
    CHECK(set("brightness", "60") == 0 && is("brightness", "60\n"));
}
static void keys(void) {
    int fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK), up = 0, down = 0, held = 0;
    unsigned char bits[96] = {0};
    CHECK(fd >= 0);
    CHECK(ioctl(fd, 0x80004521u | (96u << 16), bits) >= 0 && (bits[28] & 3) == 3);
    time_t end = time(NULL) + 15;
    while (time(NULL) < end && (up < 3 || down < 3)) {
        struct pollfd p = {fd, POLLIN, 0};
        struct ev e[16];
        if (poll(&p, 1, 200) <= 0) continue;
        ssize_t n = read(fd, e, sizeof(e));
        for (int i = 0; i < n / (ssize_t)sizeof(e[0]); i++) {
            if (e[i].type != 1) continue;
            CHECK(e[i].code == 224 || e[i].code == 225);
            CHECK(e[i].value == !held);
            held = e[i].value;
            if (held) *(e[i].code == 225 ? &up : &down) += 1;
        }
    }
    printf("BACKLIGHT: keys up %d down %d\n", up, down);
    CHECK(up >= 3 && down >= 3);
}
int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("sysfs", "/sys", "sysfs", 0, 0);
    backlight();
    permissions();
    keys();
    /* Kernel messages from other CPUs can land inside a line, so repeat it. */
    for (int i = 0; i < 6; i++) {
        usleep(200000);
        printf(bad ? "BACKLIGHT: BAD\n" : "BACKLIGHT: PASS\n");
    }
    reboot(RB_POWER_OFF);
    return 1;
}
"""


def table():
    def store(value, target):
        return b"\x70" + value + target

    def method1(n, body):
        return pkg(b"\x14", n + b"\x01" + body)

    lcd = (name(b"_ADR", num(0x400)) + method1(b"_BCM", b"") +
           method(b"_BCL", store(num(1), b"BCLV") +
                  ret(package(100, 50, 0, 50, 100))))
    gfx = (name(b"_ADR", num(0x20000)) + method1(b"_DOS", store(b"\x68", b"DOSV")) +
           method(b"_DOD", ret(package(0x400))) + device(b"LCD0", lcd))
    ready = b"\x90\x93DOSV" + num(4) + b"\x93BCLV" + num(1)
    target = b"\\\x2f\x03_SB_VGFXLCD0"
    lid = (b"\x75STEP" +
           pkg(b"\xa0", ready + when(LT, 100, b"\x5b\x22" + num(300) +
                                     notify(target, 0x86) + notify(target, 0x87))) +
           when(LT, 100, notify(b"LID0", 0x80)) + ret(num(1)))
    lid0 = name(b"_HID", b"\x0c\x41\xd0\x0c\x0d") + method(b"_LID", lid)
    return ssdt(pkg(b"\x10", b"\\_SB_" + name(b"STEP", num(0)) +
                    name(b"DOSV", num(0)) + name(b"BCLV", num(0)) +
                    device(b"VGFX", gfx) + device(b"LID0", lid0)))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--accel", default="kvm")
    args = parser.parse_args()
    aml = ROOT / "build/acpi-video.aml"
    aml.write_bytes(table())
    out = run_probe("backlight", INIT, "BACKLIGHT: PASS", timeout=60, accel=args.accel,
                    qemu_args=("-acpitable", f"file={aml}"), cpus=2,
                    kernel_cmdline="kpi_amdgpu=0 kpi_backlight_test init=/bin/probe-init")
    log = (out / "serial.log").read_text(errors="replace")
    assert "BACKLIGHT: FAIL" not in log and "BACKLIGHT: BAD" not in log
    assert "[ACPI] video: 1 adapter(s), 1 output(s)" in log
    print("BACKLIGHT_TEST: PASS")
