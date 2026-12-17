"""Boot-test the native CPU devices, temperature drivers and sysfs helpers."""

import argparse
from pathlib import Path

from boot_probe import run_probe


INIT = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define NCPU 4

static int fail(const char *what) {
    printf("CPU_DRIVERS: FAIL %s errno=%d\n", what, errno);
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}

static int pread_exact(int fd, void *buf, size_t len, off_t off) {
    ssize_t got = pread(fd, buf, len, off);
    return got == (ssize_t)len ? 0 : -1;
}

static int read_file(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0)
        return -1;
    buf[n] = '\0';
    return 0;
}

static int parse_first_int(const char *s, long *out) {
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end == s)
        return -1;
    *out = v;
    return 0;
}

int main(void) {
    struct stat st;
    printf("CPU_DRIVERS: START\n");
    fflush(stdout);

    for (int i = 0; i < NCPU; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/cpu/%d/cpuid", i);
        if (stat(path, &st) != 0 || !S_ISCHR(st.st_mode) ||
            (st.st_mode & 0777) != 0444)
            return fail("cpuid node stat/mode");

        snprintf(path, sizeof(path), "/dev/cpu/%d/msr", i);
        if (stat(path, &st) != 0 || !S_ISCHR(st.st_mode) ||
            (st.st_mode & 0777) != 0600)
            return fail("msr node stat/mode");
    }

    unsigned int apic_ids[NCPU] = {0};
    unsigned int leaf1_regs[NCPU][4];
    char vendor[NCPU][13];
    memset(vendor, 0, sizeof(vendor));

    unsigned int leaf0[4], leaf1[4], hai[4];
    char max_vendor[13] = {0};
    for (int i = 0; i < NCPU; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/cpu/%d/cpuid", i);
        int fd = open(path, O_RDONLY);
        if (fd < 0)
            return fail("open cpuid");

        if (pread_exact(fd, leaf0, sizeof(leaf0), 0) != 0)
            return fail("pread cpuid leaf0");
        if (pread_exact(fd, leaf1, sizeof(leaf1), 1) != 0)
            return fail("pread cpuid leaf1");
        if (pread_exact(fd, hai, sizeof(hai), 0x80000000LL) != 0)
            return fail("pread cpuid ext leaf");

        memcpy(&vendor[i][0], &leaf0[1], 4);
        memcpy(&vendor[i][4], &leaf0[3], 4);
        memcpy(&vendor[i][8], &leaf0[2], 4);
        vendor[i][12] = '\0';
        if (strlen(vendor[i]) != 12)
            return fail("cpuid vendor length");
        if (i == 0)
            memcpy(max_vendor, vendor[i], sizeof(max_vendor));
        else if (strcmp(vendor[i], max_vendor) != 0)
            return fail("vendor mismatch");
        if (leaf0[0] == 0)
            return fail("cpuid max leaf zero");
        if (hai[0] < 0x80000001U)
            return fail("cpuid extended leaf missing");

        apic_ids[i] = leaf1[1] >> 24;
        memcpy(leaf1_regs[i], leaf1, sizeof(leaf1));

        unsigned char pair[32];
        if (pread_exact(fd, pair, sizeof(pair), 0) != 0)
            return fail("pread cpuid pair");
        if (memcmp(pair, leaf0, 16) != 0 ||
            memcmp(pair + 16, leaf1, 16) != 0)
            return fail("cpuid sequential records");

        unsigned char shortbuf[16];
        errno = 0;
        if (pread(fd, shortbuf, 15, 0) != -1 || errno != EINVAL)
            return fail("cpuid short read EINVAL");

        int type = leaf1[3];
        (void)type;
        close(fd);
    }

    if (strcmp(max_vendor, "GenuineIntel") != 0 &&
        strcmp(max_vendor, "AuthenticAMD") != 0 &&
        strncmp(max_vendor, "Hygon", 5) != 0)
        return fail("unexpected cpuid vendor");

    for (int i = 0; i < NCPU; i++) {
        for (int j = i + 1; j < NCPU; j++) {
            if (apic_ids[i] == apic_ids[j])
                return fail("cpuid APIC IDs not per-CPU");
        }
    }

    /* Check whether the running CPU advertises RDTSCP/RDPID; the kernel only
     * programs IA32_TSC_AUX when one of them exists. */
    uint32_t ext_edx = 0, leaf7_ecx = 0;
    {
        int fd = open("/dev/cpu/0/cpuid", O_RDONLY);
        if (fd < 0)
            return fail("open cpuid feature probe");
        uint32_t regs[4];
        if (pread_exact(fd, regs, sizeof(regs), 0x80000001LL) != 0)
            return fail("pread ext features");
        ext_edx = regs[3];
        if (pread_exact(fd, regs, sizeof(regs), 7) != 0)
            return fail("pread leaf7 features");
        leaf7_ecx = regs[2];
        close(fd);
    }
    int has_tsc_aux = ((ext_edx & (1U << 27)) != 0) ||
                      ((leaf7_ecx & (1U << 22)) != 0);

    for (int i = 0; i < NCPU; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/cpu/%d/msr", i);
        int fd = open(path, O_RDWR);
        if (fd < 0)
            return fail("open msr");

        uint64_t tsc_aux = 0;
        if (pread_exact(fd, &tsc_aux, sizeof(tsc_aux), 0xC0000103ULL) != 0)
            return fail("pread TSC_AUX");
        if (has_tsc_aux && (tsc_aux & 0xFFFULL) != (uint64_t)i)
            return fail("MSR read did not execute on target CPU");

        if (pwrite(fd, &tsc_aux, sizeof(tsc_aux), 0xC0000103ULL) != 8)
            return fail("pwrite TSC_AUX");
        uint64_t tsc_aux2 = 0;
        if (pread_exact(fd, &tsc_aux2, sizeof(tsc_aux2), 0xC0000103ULL) != 0 ||
            tsc_aux2 != tsc_aux)
            return fail("TSC_AUX write/readback");

        unsigned char shortbuf[8];
        errno = 0;
        if (pread(fd, shortbuf, 7, 0x10) != -1 || errno != EINVAL)
            return fail("msr short read EINVAL");

        close(fd);
    }

    pid_t child = fork();
    if (child == 0) {
        if (setgid(65534) != 0 || setuid(65534) != 0)
            _exit(2);
        if (open("/dev/cpu/0/msr", O_RDONLY) >= 0)
            _exit(3);
        int cfd = open("/dev/cpu/0/cpuid", O_RDONLY);
        if (cfd < 0)
            _exit(4);
        close(cfd);
        _exit(0);
    }
    if (child < 0)
        return fail("fork");
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0)
        return fail("unprivileged device permissions");

    /* Temperature sensor hwmon nodes are hardware-dependent under QEMU.
     * If a real CPU sensor driver published one here, verify its attributes. */
    int found_coretemp = 0, found_k10temp = 0;
    for (int i = 0; i < 32; i++) {
        char path[128], name[64];
        snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%d/name", i);
        if (read_file(path, name, sizeof(name)) != 0)
            continue;
        if (name[strlen(name) ? strlen(name) - 1 : 0] == '\n')
            name[strlen(name) - 1] = '\0';
        int is_core = strcmp(name, "coretemp") == 0;
        int is_k10 = strcmp(name, "k10temp") == 0;
        if (!is_core && !is_k10)
            continue;
        if (is_core)
            found_coretemp = 1;
        if (is_k10)
            found_k10temp = 1;

        char input[64];
        snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%d/temp1_input", i);
        if (read_file(path, input, sizeof(input)) != 0)
            return fail("hwmon temp1_input read");
        long mc = 0;
        if (parse_first_int(input, &mc) != 0 || mc < -40000 || mc > 150000)
            return fail("hwmon temp1_input range");

        char label[64];
        snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%d/temp1_label", i);
        if (read_file(path, label, sizeof(label)) != 0 || label[0] == '\0')
            return fail("hwmon temp1_label read");
    }

    printf("CPU_DRIVERS: HW SENSORS coretemp=%d k10temp=%d\n",
           found_coretemp, found_k10temp);
    printf("CPU_DRIVERS: PASS\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
"""


def test_cpu_drivers_boot(accel=None):
    if accel is None:
        accel = "kvm" if Path("/dev/kvm").exists() else "tcg"
    out = run_probe(
        "cpu-drivers",
        INIT,
        "CPU_DRIVERS: PASS",
        cpus=4,
        timeout=90,
        accel=accel,
        kernel_cmdline="kpi_amdgpu=0 cpu_driver_selftest=1 init=/bin/probe-init",
    )
    log = (out / "serial.log").read_text(errors="replace")
    assert "[TEST] CPU drivers: PASS" in log, "kernel CPU driver self-test did not pass"
    assert "[TEST] CPU drivers: FAIL" not in log
    print(f"CPU_DRIVERS_TEST: PASS ({accel})")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--accel", choices=("kvm", "tcg"), default=None,
                        help="QEMU accelerator (default: kvm when /dev/kvm exists, else tcg)")
    args = parser.parse_args()
    test_cpu_drivers_boot(args.accel)
