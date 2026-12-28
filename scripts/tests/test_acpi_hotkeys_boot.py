"""Boot-test the ACPI hotkeys and the PS/2 media keys.

A fake Lenovo VPC2004 device and fake power and sleep buttons report one event
after another, driven by a fake lid's _LID. The media keys are typed on QEMU's
PS/2 keyboard. scripts/tests/hotkeys/run.sh runs the same table on the host.

`--table FILE` only writes the table."""

import argparse
import json
import time
from pathlib import Path

from boot_probe import ROOT, run_probe
from test_acpi_battery_boot import (EQ, GT, device, method, name, notify, num,
                                    pkg, ret, ssdt, value, when)

INIT = r"""
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>
struct ev { long long sec, usec; unsigned short type, code; int value; };
static const struct { int code; const char *name; } want[] = {
    {227, "switch display"}, {212, "camera"}, {248, "mic mute"}, {186, "F16"},
    {238, "wlan"}, {148, "novo short"}, {149, "novo long"}, {203, "special 0"},
    {202, "special 1"}, {531, "touchpad on"}, {532, "touchpad off"},
    {116, "power"}, {142, "sleep"},
    {113, "mute"}, {114, "volume down"}, {115, "volume up"}, {164, "play"},
    {163, "next"}, {165, "previous"}, {140, "calculator"}, {125, "super"},
};
#define N (int)(sizeof(want) / sizeof(want[0]))
int main(void) {
    int presses[768] = {0}, held[768] = {0}, bad = 0, missing = N;
    unsigned char bits[96] = {0};
    setvbuf(stdout, NULL, _IOLBF, 0);
    int fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    if (fd < 0 || ioctl(fd, 0x80004521u | (96u << 16), bits) < 0) bad++;
    for (int i = 0; i < N; i++)
        if (!(bits[want[i].code / 8] >> want[i].code % 8 & 1)) {
            printf("HOTKEYS: FAIL key %d not advertised\n", want[i].code);
            bad++;
        }
    for (int i = 0; i < 3; i++) printf("HOTKEYS: READY\n");
    time_t end = time(NULL) + 40;
    while (time(NULL) < end && missing) {
        struct pollfd p = {fd, POLLIN, 0};
        struct ev e[16];
        if (poll(&p, 1, 200) <= 0) continue;
        ssize_t n = read(fd, e, sizeof(e));
        for (int i = 0; i < n / (ssize_t)sizeof(e[0]); i++) {
            if (e[i].type != 1 || e[i].code >= 768 || e[i].value == 2) continue;
            if (e[i].value == held[e[i].code]) { bad++; printf("HOTKEYS: FAIL unpaired %d\n", e[i].code); }
            held[e[i].code] = e[i].value;
            presses[e[i].code] += e[i].value;
        }
        missing = 0;
        for (int i = 0; i < N; i++) missing += !presses[want[i].code];
    }
    for (int i = 0; i < N; i++)
        if (!presses[want[i].code]) printf("HOTKEYS: FAIL no %s key\n", want[i].name);
    /* The kernel log can land inside a line, so repeat it. */
    for (int i = 0; i < 6; i++) {
        usleep(200000);
        printf(bad || missing ? "HOTKEYS: BAD\n" : "HOTKEYS: PASS\n");
    }
    reboot(RB_POWER_OFF);
    return 1;
}
"""

ARG0, ARG1 = b"\x68", b"\x69"
LAST_STEP = 13  # the lid's loop; the host test also uses 14


def table():
    def store(val, target):
        return b"\x70" + val + target

    def method_n(n, args, body):
        return pkg(b"\x14", n + bytes([args]) + body)

    def if_eq(left, val, body):
        return pkg(b"\xa0", EQ + left + num(val) + body)

    def by_step(values):
        return b"".join(when(EQ, s, ret(num(v))) for s, v in values.items())

    # What the controller answers to each command, by step.
    answers = {
        0x10: {1: 0x40, 2: 0x80, 6: 0x08, 7: 0x08, 8: 0x20, 9: 0x20, 10: 0x20,
               11: 0x01, 12: 0x01, 14: 0x40},
        0x19: {3: 0x01, 4: 0x08, 5: 0x20},
        0x18: {7: 1},                                       # Novo: long press
        0x1A: {s: 1 for s in range(15) if s != 8},          # touchpad: off at 8
        0x31: {11: 0x01, 12: 0x02},                         # special buttons
    }
    vpcw = if_eq(ARG0, 1, store(ARG1, b"VCMD") + store(num(1), b"BUSY"))
    vpcr = (if_eq(ARG0, 1,
                  store(b"BUSY", b"\x60") +
                  # Step 14: the controller never finishes.
                  pkg(b"\xa0", b"\x92" + EQ + b"STEP" + num(14) +
                      store(num(0), b"BUSY")) +
                  ret(b"\x60")) +
            b"".join(if_eq(b"VCMD", c, by_step(v)) for c, v in answers.items()) +
            ret(num(0)))
    vpc = (name(b"_HID", value("VPC2004")) + name(b"_CFG", num(0x000C0000)) +
           method_n(b"VPCW", 2, vpcw) + method_n(b"VPCR", 1, vpcr))
    # An absent device must be ignored.
    vpc_absent = (name(b"_HID", value("VPC2004")) + name(b"_STA", num(0)) +
                  name(b"_CFG", num(0)))

    fire = (store(ARG0, b"STEP") +
            when(EQ, 13, notify(b"PBTN", 2) + notify(b"PBTN", 0x80) +
                 notify(b"SBTN", 0x80)) +
            pkg(b"\xa0", b"\x92" + EQ + b"STEP" + num(13) +
                notify(b"VPC0", 0x80)))
    lid = (b"\x5b\x22" + num(300) + b"\x75NEXT" +
           pkg(b"\xa0", GT + b"NEXT" + num(LAST_STEP) + store(num(1), b"NEXT")) +
           b"FIRENEXT" + notify(b"LID0", 0x80) + ret(num(1)))

    def eisa(last):
        return name(b"_HID", b"\x0c\x41\xd0\x0c" + bytes([last]))

    integers = b"".join(name(n, num(0)) for n in (b"STEP", b"NEXT", b"VCMD", b"BUSY"))
    return ssdt(pkg(b"\x10", b"\\_SB_" + integers + device(b"VPCX", vpc_absent) +
                    device(b"VPC0", vpc) + device(b"PBTN", eisa(0x0C)) +
                    device(b"SBTN", eisa(0x0E)) + method_n(b"FIRE", 1, fire) +
                    device(b"LID0", eisa(0x0D) + method(b"_LID", lid))))


def type_media_keys(process, out):
    def command(execute, **arguments):
        process.stdin.write(json.dumps({"execute": execute, "arguments": arguments}).encode() + b"\n")
        process.stdin.flush()
        while True:
            line = process.stdout.readline()
            if not line:
                raise RuntimeError("QEMU exited early")
            reply = json.loads(line)
            if "error" in reply:
                raise RuntimeError(reply["error"])
            if "return" in reply:
                return

    process.stdout.readline()
    command("qmp_capabilities")
    serial = out / "serial.log"
    end = time.monotonic() + 40
    while "HOTKEYS: READY" not in serial.read_text(errors="replace"):
        if time.monotonic() > end or process.poll() is not None:
            raise RuntimeError(f"the guest did not start; see {serial}")
        time.sleep(0.2)
    for _ in range(2):
        for key in ("audiomute", "volumedown", "volumeup", "audioplay",
                    "audionext", "audioprev", "calculator", "meta_l"):
            command("send-key", keys=[{"type": "qcode", "data": key}])
            time.sleep(0.2)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--accel", default="kvm")
    parser.add_argument("--table", type=Path)
    args = parser.parse_args()
    aml = args.table or ROOT / "build/acpi-hotkeys.aml"
    aml.write_bytes(table())
    if args.table:
        raise SystemExit
    out = run_probe("acpi-hotkeys", INIT, "HOTKEYS: PASS", timeout=90, accel=args.accel,
                    qemu_args=("-acpitable", f"file={aml}"), cpus=2,
                    qmp_stdio=True, started=type_media_keys)
    log = (out / "serial.log").read_text(errors="replace")
    assert "HOTKEYS: FAIL" not in log and "HOTKEYS: BAD" not in log
    assert "[ACPI] hotkeys: Lenovo VPC2004" in log
    print("ACPI_HOTKEYS_TEST: PASS")
