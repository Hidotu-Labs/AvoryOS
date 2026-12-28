"""Boot-test ACPI battery and AC adapter reading with fake devices.

QEMU has no battery, so a small SSDT (assembled here: no iasl needed) defines
them. Each _PSR evaluation advances a step counter and sends the Notify that
makes the driver refresh again, so the whole script plays out in seconds; were
Notify broken, the next refresh would only come 30 s later.
"""

import argparse
from pathlib import Path
import struct

from boot_probe import ROOT, run_probe

INIT = r"""
#include <stdio.h>
#include <sys/reboot.h>
#include <unistd.h>
int main(void) {
    printf("ACPI_BATTERY: START\n");
    fflush(stdout);
    sleep(SECONDS);
    printf("ACPI_BATTERY: DONE\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
"""

# Prints every power_supply uevent for a while, then the final sysfs contents.
SYSFS_INIT = r"""
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
/* musl toolchains may lack the kernel headers. */
struct sockaddr_nl { unsigned short nl_family, pad; unsigned nl_pid, nl_groups; };
#define NETLINK_KOBJECT_UEVENT 15
static void dump(const char *dev) {
    char path[256], buf[2048];
    snprintf(path, sizeof(path), "/sys/class/power_supply/%s", dev);
    DIR *d = opendir(path);
    if (!d) { printf("SYSFS %s missing\n", dev); return; }
    for (struct dirent *e; (e = readdir(d));) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "subsystem")) continue;
        snprintf(path, sizeof(path), "/sys/class/power_supply/%s/%s", dev, e->d_name);
        int fd = open(path, O_RDONLY);
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        if (n < 0) { printf("SYSFS %s/%s errno %d\n", dev, e->d_name, errno); close(fd); continue; }
        buf[n] = 0;
        for (char *l = strtok(buf, "\n"); l; l = strtok(NULL, "\n"))
            printf("SYSFS %s/%s=%s\n", dev, e->d_name, l);
        close(fd);
    }
    closedir(d);
}
int main(void) {
    printf("ACPI_BATTERY: START\n");
    mount("sysfs", "/sys", "sysfs", 0, 0);
    int s = socket(AF_NETLINK, SOCK_DGRAM, NETLINK_KOBJECT_UEVENT);
    struct sockaddr_nl a = {.nl_family = AF_NETLINK, .nl_groups = 1};
    if (bind(s, (void *)&a, sizeof(a))) printf("bind errno %d\n", errno);
    time_t end = time(NULL) + SECONDS;
    while (time(NULL) < end) {
        struct pollfd p = {s, POLLIN, 0};
        if (poll(&p, 1, 200) <= 0) continue;
        char m[4096];
        ssize_t n = recv(s, m, sizeof(m) - 1, 0);
        if (n <= 0) continue;
        m[n] = 0;
        if (!strstr(m, "power_supply")) continue;
        printf("UEVENT");
        for (char *f = m; f < m + n; f += strlen(f) + 1)
            if (f == m || strstr(f, "ONLINE=") || strstr(f, "STATUS="))
                printf(" %s", f);
        printf("\n");
        fflush(stdout);
    }
    dump("BAT0"); dump("BAT1"); dump("ADP0"); dump("ACAD");
    printf("ACPI_BATTERY: DONE\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
"""


# ---- minimal AML assembler ------------------------------------------------
def pkg(op, body):
    n = len(body)
    if n + 1 < 0x40:
        head = bytes([n + 1])
    elif n + 2 < 0x1000:
        head = bytes([0x40 | ((n + 2) & 0xF), (n + 2) >> 4])
    else:
        raise ValueError("AML object too large")
    return op + head + body


def num(v):
    if v == 0:
        return b"\x00"
    return b"\x0c" + struct.pack("<I", v)


def value(v):
    return b"\x0d" + v.encode() + b"\0" if isinstance(v, str) else num(v)


def package(*items):
    return pkg(b"\x12", bytes([len(items)]) + b"".join(map(value, items)))


def ret(term):
    return b"\xa4" + term


def name(n, term):
    return b"\x08" + n + term


def method(n, body):
    return pkg(b"\x14", n + b"\x00" + body)


def device(n, body):
    return pkg(b"\x5b\x82", n + body)


def when(op, step, body):
    """If (STEP <op> step) { body }"""
    return pkg(b"\xa0", op + b"STEP" + num(step) + body)


EQ, GT, LT = b"\x93", b"\x94", b"\x95"


def notify(target, code):
    return b"\x86" + target + num(code)


def ssdt(body):
    table = bytearray(struct.pack("<4sIBB6s8sI4sI", b"SSDT", 36 + len(body), 2, 0,
                                  b"AVORY ", b"FAKEBAT ", 1, b"TEST", 1) + body)
    table[9] = -sum(table) & 0xFF
    return bytes(table)


def bif(unit, design, full, model):
    return package(unit, design, full, 1, 10800, 2400, 1000, 1, 1,
                   model, "1234", "LION", "AVORY")


def bix(design, full, cycles, model):
    return package(1, 0, design, full, 1, 11100, 3000, 1500, cycles, 95000,
                   0, 0, 0, 0, 1, 1, model, "42", "LiP", "AVORY")


def scripted_table():
    """BAT0 (_BIX, mWh), BAT1 (_BIF, mAh, inserted at step 3), and ADP0."""
    psr = (b"\x75STEP" +                              # Increment(STEP)
           when(LT, 7, notify(b"ADP0", 0x80)) +
           when(EQ, 5, notify(b"BAT0", 0x81)) +       # a different battery
           when(EQ, 2, ret(num(0))) + ret(num(1)))
    bat0 = (name(b"_HID", b"\x0c\x41\xd0\x0c\x0a") +  # EisaId("PNP0C0A")
            method(b"_STA", ret(num(0x1F))) +
            method(b"_BIX", when(GT, 5, ret(bix(60000, 60000, 1, "NEWPACK"))) +
                   ret(bix(50000, 48000, 321, "OLDPACK"))) +
            method(b"_BST",
                   when(EQ, 1, ret(package(2, 15000, 24000, 12100))) +
                   when(EQ, 2, ret(package(1, 0xFFFFD8F0, 23900, 11800))) +
                   when(EQ, 3, ret(package(1, 0))) +  # malformed
                   ret(package(0, 0, 60000, 12600))))
    bat1 = (name(b"_HID", b"\x0c\x41\xd0\x0c\x0a") +
            method(b"_STA", when(LT, 3, ret(num(0x0F))) + ret(num(0x1F))) +
            method(b"_BIF", ret(bif(1, 4400, 4000, "BAYPACK"))) +
            method(b"_BST", ret(package(5, 0xFC18, 200, 9900))))
    adp = name(b"_HID", value("ACPI0003")) + method(b"_PSR", psr)
    scope = (name(b"STEP", b"\x0a\x00") + device(b"BAT0", bat0) +
             device(b"BAT1", bat1) + device(b"ADP0", adp))
    return ssdt(pkg(b"\x10", b"\\_SB_" + scope))


def live_table():
    """Slow enough to watch from userspace: every 700 ms the adapter toggles
    and BAT1 is inserted or removed. Settles on AC, with BAT1 gone."""
    odd = b"\x7bSTEP\x01\x00"                      # And(STEP, One)
    last = 20
    psr = (b"\x75STEP" + when(LT, last, b"\x5b\x22" + num(700) +
                               notify(b"ADP0", 0x80)) +
           when(GT, last - 1, ret(num(1))) + ret(odd))
    bat0 = (name(b"_HID", b"\x0c\x41\xd0\x0c\x0a") +
            method(b"_STA", ret(num(0x1F))) +
            method(b"_BIX", ret(bix(50000, 48000, 321, "LIVEPACK"))) +
            method(b"_BST", when(GT, last - 1, ret(package(2, 15000, 24000, 12100))) +
                   pkg(b"\xa0", odd + ret(package(2, 15000, 24000, 12100))) +
                   ret(package(1, 9000, 23000, 11800))))
    bat1 = (name(b"_HID", b"\x0c\x41\xd0\x0c\x0a") +
            method(b"_STA", when(GT, last - 1, ret(num(0x0F))) +
                   pkg(b"\xa0", odd + ret(num(0x1F))) + ret(num(0x0F))) +
            method(b"_BIF", ret(bif(1, 4400, 4000, "BAYPACK"))) +
            method(b"_BST", ret(package(1, 1000, 2000, 9900))))
    adp = name(b"_HID", value("ACPI0003")) + method(b"_PSR", psr)
    return ssdt(pkg(b"\x10", b"\\_SB_" + name(b"STEP", b"\x0a\x00") +
                    device(b"BAT0", bat0) + device(b"BAT1", bat1) +
                    device(b"ADP0", adp)))


def dead_ec_table():
    """A battery whose _BST reads an EC that QEMU does not have."""
    region = b"\x5b\x80ERAM\x03" + num(0) + num(0xFF)
    field = pkg(b"\x5b\x81", b"ERAM\x01" + b"ECRM\x10")
    bst = b"\x70ECRM\x60" + ret(package(1, 0, 1, 1))  # Store(ECRM, Local0)
    bat = (name(b"_HID", b"\x0c\x41\xd0\x0c\x0a") + region + field +
           method(b"_STA", ret(num(0x1F))) +
           method(b"_BIF", ret(bif(0, 48000, 40000, "ECPACK"))) +
           method(b"_BST", bst))
    return ssdt(pkg(b"\x10", b"\\_SB_" + device(b"BAT0", bat)))


def boot(label, table, accel, extra="", seconds=1, init=INIT, **probe):
    args = ()
    if table is not None:
        path = ROOT / "build" / f"acpi-battery-{label}.aml"
        path.write_bytes(table)
        args = ("-acpitable", f"file={path}")
    out = run_probe("acpi-battery", init.replace("SECONDS", str(seconds)), "ACPI_BATTERY: DONE", timeout=120,
                    accel=accel, qemu_args=args, **probe,
                    kernel_cmdline=f"kpi_amdgpu=0 {extra} init=/bin/probe-init")
    log = (out / "serial.log").read_text(errors="replace")
    (out / f"serial-{label}.log").write_text(log)
    for line in log.splitlines():
        if any(k in line for k in ("battery", "AC adapter", "power supplies")):
            print(f"  {line.strip()}")
    return log


def expect(log, *lines):
    at = 0
    for line in lines:
        found = log.find(line, at)
        assert found >= 0, f"missing or out of order: {line!r}"
        at = found


def case_scripted(accel):
    log = boot("scripted", scripted_table(), accel, seconds=5)
    expect(log, "power supplies: 2 battery device(s), 1 AC adapter(s)",
           "AC adapter ADP0: online", "AC adapter ADP0: offline",
           "AC adapter ADP0: online")
    expect(log, '"OLDPACK" by "AVORY", LiP, full 48000 of 50000 mWh, '
                "design 11100 mV, cycles 321",
           "BAT0: 50%, charging, remaining 24000 mWh, rate 15000 mW, 12100 mV",
           "BAT0: 49%, discharging, remaining 23900 mWh, rate 10000 mW",
           "BAT0: firmware read failed; retrying",
           "BAT0: firmware reads recovered", "BAT0: 100%, full", '"NEWPACK"')
    expect(log, "BAT1: not present",
           '"BAYPACK" by "AVORY", LION, full 4000 of 4400 mAh',
           "BAT1: 5%, discharging (critical), remaining 200 mAh, rate 1000 mA")
    assert log.count("BAT0: firmware read failed") == 1


def case_sysfs(accel):
    log = boot("sysfs", live_table(), accel, seconds=17, init=SYSFS_INIT)
    dev = "/devices/virtual/power_supply"
    for line in (f"UEVENT change@{dev}/ADP0 POWER_SUPPLY_ONLINE=0",
                 f"UEVENT change@{dev}/ADP0 POWER_SUPPLY_ONLINE=1",
                 f"UEVENT change@{dev}/BAT0 POWER_SUPPLY_STATUS=Discharging",
                 f"UEVENT change@{dev}/BAT0 POWER_SUPPLY_STATUS=Charging",
                 f"UEVENT add@{dev}/BAT1", f"UEVENT remove@{dev}/BAT1",
                 "SYSFS BAT0/type=Battery", "SYSFS BAT0/status=Charging",
                 "SYSFS BAT0/capacity=50", "SYSFS BAT0/energy_now=24000000",
                 "SYSFS BAT0/energy_full=48000000",
                 "SYSFS BAT0/energy_full_design=50000000",
                 "SYSFS BAT0/power_now=15000000", "SYSFS BAT0/cycle_count=321",
                 "SYSFS BAT0/voltage_now=12100000",
                 "SYSFS BAT0/model_name=LIVEPACK",
                 "SYSFS BAT0/uevent=POWER_SUPPLY_CAPACITY=50",
                 "SYSFS ADP0/type=Mains", "SYSFS ADP0/online=1",
                 "SYSFS BAT1 missing", "SYSFS ACAD missing"):
        assert line in log, f"missing: {line}"
    assert "BAT0/charge_now" not in log and "errno" not in log.split("START")[1]


def case_dead_ec(accel):
    log = boot("dead-ec", dead_ec_table(), accel, seconds=4)
    expect(log, "power supplies: 1 battery device(s), 0 AC adapter(s)",
           "BAT0: firmware read failed; retrying")
    assert log.count("BAT0: firmware read failed") == 1


def case_none(accel):
    log = boot("none", None, accel)
    expect(log, "power supplies: 0 battery device(s), 0 AC adapter(s)")


def case_disabled(accel):
    log = boot("disabled", scripted_table(), accel, "acpi_battery=0")
    expect(log, "support disabled by acpi_battery=0")
    assert "power supplies:" not in log


CASES = {n[5:]: f for n, f in list(globals().items()) if n.startswith("case_")}


def main(accel, cases):
    for case in cases or CASES:
        print(f"{case}:")
        CASES[case](accel)
    print("ACPI_BATTERY_TEST: PASS")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    default = "kvm" if Path("/dev/kvm").exists() else "tcg"
    parser.add_argument("--accel", choices=("kvm", "tcg"), default=default)
    parser.add_argument("--case", action="append", choices=CASES)
    args = parser.parse_args()
    main(args.accel, args.case)
