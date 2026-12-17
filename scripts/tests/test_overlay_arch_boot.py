"""Live-root style overlayfs test against the full Arch rootfs image.

Boots the probe kernel with the real desktop root filesystem (disk.img,
attached through a QEMU snapshot so the host image is never modified),
mounts its ext4 root read-only as a lower layer under a tmpfs upper layer,
and runs the Arch userland (dynamic glibc binaries, bash) from inside the
merged root via chroot. Exercises merged reads, copy-up on write and
rename, whiteouts on delete, and remount persistence of the upper layer.
"""

from pathlib import Path

from boot_probe import ROOT, run_probe


INIT = r"""
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define REQUIRE(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "LIVE_OVL check failed at line %d: %s (errno %d)\n", \
                __LINE__, #condition, errno); \
        goto poweroff; \
    } \
} while (0)

static char *read_file(const char *path, char *buf, size_t size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    ssize_t n = read(fd, buf, size - 1);
    close(fd);
    if (n < 0) return NULL;
    buf[n] = '\0';
    return buf;
}

static int write_file(const char *path, const char *data, int truncate_first) {
    int flags = O_WRONLY | (truncate_first ? O_TRUNC : 0);
    int fd = open(path, flags);
    if (fd < 0) return -1;
    ssize_t n = write(fd, data, strlen(data));
    int saved = errno;
    close(fd);
    errno = saved;
    return n == (ssize_t)strlen(data) ? 0 : -1;
}

/* Try a normal unmount while background readahead jobs (which pin nodes
 * they prefetch) drain, then fall back to a lazy detach. */
static int umount_retry(const char *path) {
    for (int i = 0; i < 20; i++) {
        if (umount(path) == 0) return 0;
        if (errno != EBUSY) return -1;
        usleep(20000);
    }
    return umount2(path, MNT_DETACH);
}

static int run_bash_in_chroot(const char *script) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (chdir("/newroot") != 0 || chroot(".") != 0 || chdir("/") != 0)
            _exit(101);
        char *const argv[] = {"/usr/bin/bash", "-c", (char *)script, NULL};
        char *const envp[] = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin",
                              "HOME=/root", "TERM=dumb", NULL};
        execve("/usr/bin/bash", argv, envp);
        _exit(102);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (!WIFEXITED(status))
        return -1;
    return WEXITSTATUS(status);
}

int main(void) {
    char buf[4096];
    char lower_release[256], lower_issue[256];
    struct stat st;

    /* Mount the real desktop root filesystem (GPT partition 1) as lower. */
    REQUIRE(mount("/dev/nvme1n1p1", "/lower", "ext4", MS_RDONLY, NULL) == 0 ||
            mount("/dev/nvme0n1p1", "/lower", "ext4", MS_RDONLY, NULL) == 0);
    REQUIRE(read_file("/lower/etc/arch-release", lower_release,
                      sizeof(lower_release)) != NULL);
    REQUIRE(read_file("/lower/etc/issue", lower_issue,
                      sizeof(lower_issue)) != NULL);
    REQUIRE(stat("/lower/usr/bin/bash", &st) == 0 && S_ISREG(st.st_mode));
    REQUIRE(stat("/lower/usr/lib/systemd/systemd", &st) == 0 && S_ISREG(st.st_mode));
    REQUIRE(stat("/lower/etc/profile", &st) == 0 && S_ISREG(st.st_mode));

    /* tmpfs upper/work and the merged live root. */
    REQUIRE(mount("tmpfs", "/live", "tmpfs", 0, NULL) == 0);
    REQUIRE(mkdir("/live/upper", 0755) == 0);
    REQUIRE(mkdir("/live/work", 0755) == 0);
    REQUIRE(mount("overlay", "/newroot", "overlay", 0,
                  "lowerdir=/lower,upperdir=/live/upper,workdir=/live/work") == 0);

    /* Merged view of the full Arch rootfs. */
    REQUIRE(read_file("/newroot/etc/arch-release", buf, sizeof(buf)) != NULL);
    REQUIRE(strcmp(buf, lower_release) == 0);
    REQUIRE(access("/newroot/usr/bin/bash", X_OK) == 0);
    REQUIRE(access("/newroot/usr/lib/systemd/systemd", F_OK) == 0);
    REQUIRE(access("/newroot/lib64/ld-linux-x86-64.so.2", F_OK) == 0);
    REQUIRE(access("/newroot/usr/bin/cat", X_OK) == 0);
    REQUIRE(stat("/newroot/etc/arch-release", &st) == 0 && st.st_size > 0);

    /* Copy-up on write to a real rootfs file. */
    REQUIRE(write_file("/newroot/etc/arch-release", "overlay-live\n", 1) == 0);
    REQUIRE(read_file("/newroot/etc/arch-release", buf, sizeof(buf)) != NULL);
    REQUIRE(strcmp(buf, "overlay-live\n") == 0);
    REQUIRE(read_file("/lower/etc/arch-release", buf, sizeof(buf)) != NULL);
    REQUIRE(strcmp(buf, lower_release) == 0);
    REQUIRE(read_file("/live/upper/etc/arch-release", buf, sizeof(buf)) != NULL);
    REQUIRE(strcmp(buf, "overlay-live\n") == 0);

    /* Whiteout on delete: lower /etc/issue disappears from the view. */
    REQUIRE(unlink("/newroot/etc/issue") == 0);
    REQUIRE(access("/newroot/etc/issue", F_OK) == -1 && errno == ENOENT);
    REQUIRE(access("/lower/etc/issue", F_OK) == 0);
    REQUIRE(access("/live/upper/etc/.wh.issue", F_OK) == 0);
    REQUIRE(read_file("/newroot/etc/issue", buf, sizeof(buf)) == NULL);

    /* Rename of a lower-only file across the merged root. */
    REQUIRE(rename("/newroot/etc/profile", "/newroot/etc/profile.moved") == 0);
    REQUIRE(access("/newroot/etc/profile", F_OK) == -1 && errno == ENOENT);
    REQUIRE(access("/newroot/etc/profile.moved", F_OK) == 0);
    REQUIRE(access("/lower/etc/profile", F_OK) == 0);
    REQUIRE(access("/live/upper/etc/profile.moved", F_OK) == 0);
    REQUIRE(access("/live/upper/etc/.wh.profile", F_OK) == 0);

    /* Execute the real Arch userland (dynamic glibc, bash, coreutils)
     * from inside the merged root via chroot. */
    int rc = run_bash_in_chroot(
        "set -e; "
        "echo ARCH_LIVE_BASH_START; "
        "cat /etc/arch-release; "
        "test \"$(cat /etc/arch-release)\" = \"overlay-live\"; "
        "test ! -e /etc/issue; "
        "test -f /etc/profile.moved; "
        "/usr/bin/cat /etc/profile.moved > /dev/null; "
        "/usr/lib/systemd/systemd --version | head -n 1 || true; "
        "echo bash-wrote-this > /bash-created.txt; "
        "echo ARCH_LIVE_BASH_END");
    REQUIRE(rc == 0);
    REQUIRE(read_file("/newroot/bash-created.txt", buf, sizeof(buf)) != NULL);
    REQUIRE(strcmp(buf, "bash-wrote-this\n") == 0);
    REQUIRE(access("/lower/bash-created.txt", F_OK) == -1 && errno == ENOENT);
    REQUIRE(access("/live/upper/bash-created.txt", F_OK) == 0);

    /* Lower layer stayed pristine through every operation. */
    REQUIRE(read_file("/lower/etc/arch-release", buf, sizeof(buf)) != NULL);
    REQUIRE(strcmp(buf, lower_release) == 0);
    REQUIRE(read_file("/lower/etc/issue", buf, sizeof(buf)) != NULL);
    REQUIRE(strcmp(buf, lower_issue) == 0);
    REQUIRE(read_file("/live/upper/bash-created.txt", buf, sizeof(buf)) != NULL);
    REQUIRE(strcmp(buf, "bash-wrote-this\n") == 0);

    /* Unmount and remount the overlay over the same upper layer: the
     * changes must persist like a live-boot session restarted on a saved
     * upper (or the upper snapshot surviving a reboot). */
    REQUIRE(umount_retry("/newroot") == 0);
    REQUIRE(mount("overlay", "/newroot", "overlay", 0,
                  "lowerdir=/lower,upperdir=/live/upper,workdir=/live/work") == 0);
    REQUIRE(read_file("/newroot/etc/arch-release", buf, sizeof(buf)) != NULL);
    REQUIRE(strcmp(buf, "overlay-live\n") == 0);
    REQUIRE(read_file("/newroot/bash-created.txt", buf, sizeof(buf)) != NULL);
    REQUIRE(strcmp(buf, "bash-wrote-this\n") == 0);
    REQUIRE(access("/newroot/etc/profile.moved", F_OK) == 0);
    REQUIRE(access("/newroot/etc/profile", F_OK) == -1 && errno == ENOENT);
    REQUIRE(access("/newroot/etc/issue", F_OK) == -1 && errno == ENOENT);
    REQUIRE(stat("/newroot/usr/lib/systemd/systemd", &st) == 0 &&
            S_ISREG(st.st_mode));

    /* Arch binaries still run from the remounted merged root. */
    rc = run_bash_in_chroot(
        "set -e; test \"$(cat /etc/arch-release)\" = \"overlay-live\"; "
        "test -f /etc/profile.moved; test ! -e /etc/issue; "
        "echo REMOUNT_OK");
    REQUIRE(rc == 0);

    REQUIRE(umount_retry("/newroot") == 0);
    puts("LIVE_OVERLAY: PASS");
poweroff:
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
"""


def setup(root):
    for name in ('lower', 'live', 'newroot'):
        (root / name).mkdir(parents=True, exist_ok=True)


if __name__ == '__main__':
    arch_disk = ROOT / 'disk.img'
    if not arch_disk.is_file():
        raise SystemExit(f'{arch_disk} missing; build the full desktop image first')
    qemu_disk = ('-drive',
                 f'file={arch_disk.resolve()},format=raw,if=none,id=archlive,'
                 'snapshot=on,file.locking=off',
                 '-device', 'nvme,serial=arch-live,drive=archlive')
    # The attached desktop disk carries a "rootfs"-labelled partition, which
    # auto-discovery prefers; pin root to the probe's whole-disk ext2 root
    # (the probe nvme controller comes up as nvme1, the desktop one as nvme0).
    cmdline = 'kpi_amdgpu=0 init=/bin/probe-init root=/dev/nvme1n1'
    out = run_probe('overlay-arch-live', INIT, 'LIVE_OVERLAY: PASS',
                    accel='kvm', timeout=240, setup=setup, memory='2G',
                    kernel_cmdline=cmdline, qemu_args=qemu_disk)
    print('LIVE_OVERLAY', out / 'serial.log')
