"""Verify AVM refuses VM creation when no hardware backend is available."""

from boot_probe import run_probe


INIT = r"""
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <unistd.h>

#define KVMIO 0xAE
#define KVM_CREATE_VM ((KVMIO << 8) | 0x01)

int main(void) {
    int fd = open("/dev/kvm", O_RDWR);
    if (fd < 0) {
        perror("open /dev/kvm");
        return 1;
    }

    int vm = ioctl(fd, KVM_CREATE_VM, 0);
    if (vm >= 0) {
        close(vm);
        fprintf(stderr, "AVM unexpectedly created a VM without a backend\n");
        close(fd);
        return 1;
    }
    if (errno != ENODEV) {
        fprintf(stderr, "AVM returned errno=%d, expected ENODEV\n", errno);
        close(fd);
        return 1;
    }

    puts("AVM_NO_BACKEND_REJECTED");
    fflush(stdout);
    close(fd);
    reboot(RB_POWER_OFF);
    return 0;
}
"""


if __name__ == "__main__":
    run_probe(
        "avm-unsupported-backend",
        INIT,
        "AVM_NO_BACKEND_REJECTED",
        cpus=1,
        accel="tcg",
        memory="1G",
    )
