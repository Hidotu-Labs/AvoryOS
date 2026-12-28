"""Boot-test the ACPI lid switch input device with a fake lid.

As in test_acpi_battery_boot.py, evaluating _LID advances a step counter and
sends the next Notify, so the lid moves by itself."""

import argparse
from pathlib import Path

from boot_probe import ROOT, run_probe
from test_acpi_battery_boot import (EQ, LT, device, expect, method, name, notify,
                                    num, pkg, ret, ssdt, value, when)

INIT = r"""
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>
struct ev { long long sec, usec; unsigned short type, code; int value; };
#define GET(nr, len) (0x80004500u | (nr) | ((unsigned)(len) << 16))
static int bad;
#define CHECK(c) do { if (!(c)) { bad++; printf("ACPI_LID: FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); } } while (0)
static const char *get(const char *file) {
    static char buf[512];
    int fd = open(file, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof(buf) - 1);
    if (fd >= 0) close(fd);
    buf[n < 0 ? 0 : n] = 0;
    return buf;
}
static int closed(int fd) {
    unsigned char sw[2] = {0xff, 0xff};
    CHECK(ioctl(fd, GET(0x1b, 2), sw) >= 0);
    CHECK(sw[1] == 0 && sw[0] <= 1);
    return sw[0];
}
#define IN "/sys/class/input/event2/"
static void lid(void) {
    unsigned char bits[96];
    char text[64] = "";
    struct stat st;
    int fd = -1;
    /* The first _LID evaluation fails on purpose, so the device is late. */
    for (int i = 0; i < 100 && fd < 0; i++, usleep(50000))
        fd = open("/dev/input/event2", O_RDONLY | O_NONBLOCK);
    CHECK(fd >= 0);
    if (fd < 0) return;
    CHECK(!fstat(fd, &st) && S_ISCHR(st.st_mode) && major(st.st_rdev) == 13 && minor(st.st_rdev) == 66);
    CHECK(ioctl(fd, GET(0x06, sizeof(text)), text) >= 0 && !strcmp(text, "Lid Switch"));
    CHECK(ioctl(fd, GET(0x20, 4), bits) >= 0 && bits[0] == 0x21 && !bits[1] && !bits[2]);
    CHECK(ioctl(fd, GET(0x25, 2), bits) >= 0 && bits[0] == 1 && !bits[1]);
    CHECK(ioctl(fd, GET(0x21, 96), bits) >= 0);
    for (int i = 0; i < 96; i++) CHECK(!bits[i]);
    CHECK(!strcmp(get(IN "dev"), "13:66\n"));
    CHECK(!strcmp(get(IN "device/name"), "Lid Switch\n"));
    CHECK(!strcmp(get(IN "device/capabilities/sw"), "1\n"));
    CHECK(!strcmp(get(IN "device/capabilities/ev"), "21\n"));
    CHECK(!strcmp(get("/sys/dev/char/13:66/dev"), "13:66\n"));

    /* Every event must be a change, followed by a SYN_REPORT. */
    int state = closed(fd), moves = 0, syn_due = 0;
    time_t end = time(NULL) + 14;
    while (time(NULL) < end) {
        struct pollfd p = {fd, POLLIN, 0};
        struct ev e[8];
        if (poll(&p, 1, 200) <= 0) continue;
        ssize_t n = read(fd, e, sizeof(e));
        CHECK(n > 0 && n % sizeof(e[0]) == 0);
        for (int i = 0; i < n / (ssize_t)sizeof(e[0]); i++) {
            if (e[i].type == 0) { CHECK(syn_due && e[i].code == 0); syn_due = 0; continue; }
            CHECK(e[i].type == 5 && e[i].code == 0 && !syn_due);
            CHECK(e[i].value == !state);
            state = e[i].value; moves++; syn_due = 1;
        }
    }
    printf("ACPI_LID: %d moves\n", moves);
    CHECK(moves >= 4 && !syn_due);
    CHECK(!state && !closed(fd));   /* the table ends with the lid open */
    /* The keyboard must not have become a switch. */
    int kbd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    CHECK(ioctl(kbd, GET(0x20, 4), bits) >= 0 && (bits[0] & 0x22) == 0x02);
    CHECK(!closed(kbd));
}
static void no_lid(void) {
    sleep(2);
    CHECK(access("/dev/input/event2", F_OK) && access("/sys/class/input/event2", F_OK));
    CHECK(!access("/dev/input/event1", F_OK));
}
int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("ACPI_LID: START\n");
    mount("sysfs", "/sys", "sysfs", 0, 0);
    CASE();
    /* Kernel messages from other CPUs can land inside a line, so repeat it. */
    for (int i = 0; i < 6; i++) {
        usleep(200000);
        printf(bad ? "ACPI_LID: BAD\n" : "ACPI_LID: PASS\n");
    }
    reboot(RB_POWER_OFF);
    return 1;
}
"""


def lid_table(last=22, delay_ms=700, malformed=True, present=True):
    """Two steps open, two closed, so every other Notify changes nothing;
    stays open from step `last` on. The first _LID returns a string."""
    lid = (b"\x75STEP" + when(LT, last, b"\x5b\x22" + num(delay_ms) +
                               notify(b"LID0", 0x80)) +
           (when(EQ, 1, ret(value("bad"))) if malformed else b"") +
           when(LT, last, ret(b"\x7bSTEP\x0a\x02\x00")) + ret(num(1)))
    dev = (name(b"_HID", b"\x0c\x41\xd0\x0c\x0d") +   # EisaId("PNP0C0D")
           (b"" if present else method(b"_STA", ret(num(0)))) +
           method(b"_LID", lid))
    return ssdt(pkg(b"\x10", b"\\_SB_" + name(b"STEP", b"\x0a\x00") +
                    device(b"LID0", dev)))


def boot(label, table, accel, case, extra=""):
    args = ()
    if table is not None:
        path = ROOT / "build" / f"acpi-lid-{label}.aml"
        path.write_bytes(table)
        args = ("-acpitable", f"file={path}")
    out = run_probe(f"acpi-lid-{label}", INIT.replace("CASE()", f"{case}()"), "ACPI_LID: PASS",
                    timeout=60, accel=accel, qemu_args=args, cpus=2,
                    kernel_cmdline=f"kpi_amdgpu=0 {extra} init=/bin/probe-init")
    log = (out / "serial.log").read_text(errors="replace")
    assert "ACPI_LID: FAIL" not in log and "ACPI_LID: BAD" not in log
    return log


def case_events(accel):
    log = boot("events", lid_table(), accel, "lid")
    expect(log, "lid: _LID failed; retrying", "lid: open", "lid: closed", "lid: open")


def case_absent(accel):
    assert "[ACPI] lid:" not in boot("absent", lid_table(present=False), accel, "no_lid")


def case_disabled(accel):
    log = boot("disabled", lid_table(), accel, "no_lid", "acpi_lid=0")
    assert "disabled by acpi_lid=0" in log and "[ACPI] lid:" not in log


CASES = {n[5:]: f for n, f in list(globals().items()) if n.startswith("case_")}

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    default = "kvm" if Path("/dev/kvm").exists() else "tcg"
    parser.add_argument("--accel", choices=("kvm", "tcg"), default=default)
    parser.add_argument("--case", action="append", choices=CASES)
    parser.add_argument("--demo", action="store_true",
                        help="only write build/acpi-lid-demo.aml: for `make run`, a "
                             "lid that closes or opens every 20 s for ten minutes")
    args = parser.parse_args()
    if args.demo:
        path = ROOT / "build/acpi-lid-demo.aml"
        path.write_bytes(lid_table(last=62, delay_ms=10000, malformed=False))
        print(path)
    else:
        for case in args.case or CASES:
            CASES[case](args.accel)
            print(f"{case}: ok")
        print("ACPI_LID_TEST: PASS")
