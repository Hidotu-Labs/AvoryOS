"""Verify memfd_create MFD_EXEC, FUSE_DEV_IOC_CLONE, and FUSE readdir/getdents64."""

from boot_probe import run_probe


INIT = r"""
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define FUSE_DEV_IOC_CLONE _IOR(229, 0, uint32_t)
#define MFD_NOEXEC_SEAL 0x0008U
#define MFD_EXEC        0x0010U

#define FUSE_LOOKUP   1
#define FUSE_OPENDIR  27
#define FUSE_READDIR  28
#define FUSE_RELEASEDIR 29
#define FUSE_INIT     26

struct fuse_in_header {
    uint32_t len;
    uint32_t opcode;
    uint64_t unique;
    uint64_t nodeid;
    uint32_t uid;
    uint32_t gid;
    uint32_t pid;
    uint32_t padding;
};

struct fuse_out_header {
    uint32_t len;
    int32_t  error;
    uint64_t unique;
};

struct fuse_init_in {
    uint32_t major;
    uint32_t minor;
    uint32_t max_readahead;
    uint32_t flags;
};

struct fuse_init_out {
    uint32_t major;
    uint32_t minor;
    uint32_t max_readahead;
    uint32_t flags;
    uint16_t max_background;
    uint16_t congestion_threshold;
    uint32_t max_write;
    uint32_t time_gran;
    uint16_t max_pages;
    uint16_t map_alignment;
    uint32_t flags2;
    uint32_t max_stack_depth;
    uint16_t request_timeout;
    uint16_t unused[11];
};

struct fuse_open_out {
    uint64_t fh;
    uint32_t open_flags;
    uint32_t padding;
};

struct fuse_read_in {
    uint64_t fh;
    uint64_t offset;
    uint32_t size;
    uint32_t read_flags;
    uint64_t lock_owner;
    uint32_t flags;
    uint32_t padding;
};

struct fuse_dirent {
    uint64_t ino;
    uint64_t off;
    uint32_t namelen;
    uint32_t type;
    char name[];
};

static int worker_fd = -1;
static volatile int stop_worker = 0;

static void reply_raw(uint64_t unique, int32_t err, const void *payload, size_t plen) {
    struct fuse_out_header h = {
        .len = (uint32_t)(sizeof(h) + (err ? 0 : plen)),
        .error = err,
        .unique = unique,
    };
    struct iovec iov[2] = {
        { .iov_base = &h, .iov_len = sizeof(h) },
        { .iov_base = (void *)payload, .iov_len = err ? 0 : plen },
    };
    writev(worker_fd, iov, (err || plen == 0) ? 1 : 2);
}

static void *fuse_worker(void *arg) {
    (void)arg;
    static uint8_t buf[1052672];
    const int total_entries = 100;

    while (!stop_worker) {
        ssize_t n = read(worker_fd, buf, sizeof(buf));
        if (n <= 0)
            break;
        struct fuse_in_header *in = (struct fuse_in_header *)buf;
        if (in->opcode == FUSE_INIT) {
            struct fuse_init_out out = {
                .major = 7, .minor = 26,
                .max_readahead = 65536, .max_write = 65536,
            };
            reply_raw(in->unique, 0, &out, sizeof(out));
        } else if (in->opcode == FUSE_OPENDIR) {
            struct fuse_open_out out = { .fh = 42 };
            reply_raw(in->unique, 0, &out, sizeof(out));
        } else if (in->opcode == FUSE_RELEASEDIR) {
            reply_raw(in->unique, 0, NULL, 0);
        } else if (in->opcode == FUSE_READDIR) {
            struct fuse_read_in *ri = (struct fuse_read_in *)(buf + sizeof(*in));
            if (ri->offset >= (uint64_t)total_entries) {
                reply_raw(in->unique, 0, NULL, 0);
                continue;
            }
            uint8_t outbuf[4096];
            size_t pos = 0;
            for (uint64_t i = ri->offset; i < (uint64_t)total_entries; i++) {
                char name[32];
                if (i == 0) strcpy(name, ".");
                else if (i == 1) strcpy(name, "..");
                else if (i == 2) strcpy(name, "hello.txt");
                else snprintf(name, sizeof(name), "entry_%llu", (unsigned long long)i);
                size_t nlen = strlen(name);
                size_t rec = (sizeof(struct fuse_dirent) + nlen + 7) & ~7u;
                if (pos + rec > ri->size || pos + rec > sizeof(outbuf))
                    break;
                struct fuse_dirent *de = (struct fuse_dirent *)(outbuf + pos);
                de->ino = i + 1;
                de->off = i + 1;
                de->namelen = (uint32_t)nlen;
                de->type = (i < 2) ? DT_DIR : DT_REG;
                memcpy(de->name, name, nlen);
                pos += rec;
            }
            reply_raw(in->unique, 0, outbuf, pos);
        } else {
            reply_raw(in->unique, -ENOSYS, NULL, 0);
        }
    }
    return NULL;
}

int main(void) {
    /* 1. memfd_create MFD_EXEC vs MFD_NOEXEC_SEAL */
    int mfd_exec = (int)syscall(SYS_memfd_create, "exec_test", MFD_EXEC);
    int mfd_noexec = (int)syscall(SYS_memfd_create, "noexec_test", MFD_NOEXEC_SEAL);
    if (mfd_exec < 0 || mfd_noexec < 0) {
        printf("MEMFD_CREATE_FAIL\n");
        goto poweroff;
    }
    char p1[64], p2[64];
    snprintf(p1, sizeof(p1), "/proc/self/fd/%d", mfd_exec);
    snprintf(p2, sizeof(p2), "/proc/self/fd/%d", mfd_noexec);
    if (access(p1, X_OK) != 0) {
        printf("MEMFD_EXEC_ACCESS_FAIL errno=%d\n", errno);
        goto poweroff;
    }
    if (access(p2, X_OK) == 0 || errno != EACCES) {
        printf("MEMFD_NOEXEC_ACCESS_FAIL errno=%d\n", errno);
        goto poweroff;
    }
    close(mfd_exec);
    close(mfd_noexec);

    /* 2. FUSE mount + FUSE_DEV_IOC_CLONE + readdir/getdents64 */
    int master_fd = open("/dev/fuse", O_RDWR);
    if (master_fd < 0) {
        printf("FUSE_OPEN_MASTER_FAIL errno=%d\n", errno);
        goto poweroff;
    }
    char opts[128];
    snprintf(opts, sizeof(opts), "fd=%d,rootmode=40000,user_id=0,group_id=0", master_fd);
    if (mount("fuse", "/mnt", "fuse", 0, opts) != 0) {
        printf("FUSE_MOUNT_FAIL errno=%d\n", errno);
        goto poweroff;
    }
    worker_fd = open("/dev/fuse", O_RDWR);
    if (worker_fd < 0) {
        printf("FUSE_OPEN_WORKER_FAIL errno=%d\n", errno);
        goto poweroff;
    }
    uint32_t mfd = (uint32_t)master_fd;
    if (ioctl(worker_fd, FUSE_DEV_IOC_CLONE, &mfd) != 0) {
        printf("FUSE_CLONE_FAIL errno=%d\n", errno);
        goto poweroff;
    }

    pthread_t th;
    if (pthread_create(&th, NULL, fuse_worker, NULL) != 0) {
        printf("PTHREAD_CREATE_FAIL\n");
        goto poweroff;
    }

    pid_t pid = fork();
    if (pid == 0) {
        DIR *d = opendir("/mnt");
        if (!d)
            _exit(2);
        int count = 0;
        int saw_hello = 0;
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            count++;
            if (strcmp(ent->d_name, "hello.txt") == 0)
                saw_hello = 1;
            if (count > 200)
                break;
        }
        closedir(d);
        _exit((count == 100 && saw_hello) ? 0 : 3);
    }
    int status = 0;
    if (pid > 0 && waitpid(pid, &status, 0) == pid &&
        WIFEXITED(status) && WEXITSTATUS(status) == 0)
        puts("FUSE_CLONE_READDIR: PASS");
    else
        printf("FUSE_CLONE_READDIR: FAIL status=%d\n", status);

poweroff:
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
"""


if __name__ == '__main__':
    run_probe('fuse-clone-readdir', INIT, 'FUSE_CLONE_READDIR: PASS',
              setup=lambda root: (root / 'mnt').mkdir(), accel='tcg')
