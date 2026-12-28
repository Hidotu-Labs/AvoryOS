"""Look for freezes in ext3/ext4 journal commits and disk cache flushes.

Boots a private guest whose data disk hangs off the real AHCI driver (or
NVMe). Many threads write, fsync, sync, truncate, rename, unlink, fault in
mapped pages, get SIGKILLed or end their whole thread group in the middle of
it. Meanwhile one pinned
thread per CPU measures how long that CPU went without running it, and a
watchdog reports any worker that stops making progress. The guest then
unmounts, and e2fsck checks the disk on the host.

    test_ext_freeze_boot.py [--bus ahci|nvme] [--fs ext4|ext3]
                            [--disk fast|hdd|badflush] [--seconds N]

`hdd` limits the disk to hard-disk speed; `badflush` makes every cache flush
fail. AVORY_TEST_KERNEL selects another kernel to compare with."""

import argparse
import re
import subprocess
import threading
import time

from boot_probe import ROOT, run_probe

INIT = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SECONDS @SECONDS@
#define NCPU @CPUS@
#define NW 16
#define BIG (24u << 20)

static volatile int stop;
static volatile uint64_t ops[NW], last_ms[NW], worst_ms[NW], errs[NW];
static volatile uint64_t gap[NCPU], fsyncs, fsync_worst, fsync_total;
static const char *names[NW] = {"create", "create", "create", "fsync", "fsync",
    "overwrite+fsync", "rename", "truncate", @MMAP@, "read", "read", "sync",
    @KILLERS@, "group-exit", "group-exit"};

static uint64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000ull + t.tv_nsec / 1000000;
}
static unsigned rnd(unsigned *s, unsigned n) { return (*s = *s * 1103515245 + 12345, (*s >> 8) % n); }

static void memory(void) {
    char line[128];
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return;
    printf("EXT_FREEZE: mem");
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = 0;
        if (!strncmp(line, "MemFree", 7) || !strncmp(line, "Cached", 6) || !strncmp(line, "Dirty", 5) ||
            !strncmp(line, "Slab", 4) || !strncmp(line, "KernelStack", 11) || !strncmp(line, "PageTables", 10))
            printf(" %s", line);
    }
    printf("\n");
    fclose(f);
}

static long free_kb(void) {
    char line[128];
    long kb = -1;
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return -1;
    while (fgets(line, sizeof(line), f)) if (sscanf(line, "MemFree: %ld", &kb) == 1) break;
    fclose(f);
    return kb;
}

static void *heartbeat(void *arg) {
    long c = (long)arg;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(c, &set);
    sched_setaffinity(0, sizeof(set), &set);
    uint64_t prev = now();
    while (!stop) {
        struct timespec t = {0, 10000000};
        nanosleep(&t, NULL);
        uint64_t n = now();
        if (n - prev > gap[c]) gap[c] = n - prev;
        prev = n;
    }
    return NULL;
}

static int do_fsync(int fd) {
    uint64_t a = now();
    int rc = fsync(fd);
    a = now() - a;
    __atomic_add_fetch(&fsyncs, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&fsync_total, a, __ATOMIC_RELAXED);
    if (a > fsync_worst) fsync_worst = a;
    return rc;
}

/* A process with several threads in disk I/O that ends as a whole while its
 * main thread sleeps in the driver. The parent leaves the zombie alone for a
 * while and uses the same filesystem first: whatever the dead threads still
 * held in the kernel then stops the journal. This froze Steam's start. */
static int group_id;
static void *group_io(void *arg) {
    unsigned s = (unsigned)(uintptr_t)arg * 7919 + getpid();
    char p[64], buf[8192];
    memset(buf, 'g', sizeof(buf));
    for (;;) {
        snprintf(p, sizeof(p), "/mnt/big%u", rnd(&s, 40));
        int fd = open(p, O_RDONLY);
        if (fd >= 0) {
            for (int i = 0; i < 8; i++)
                if (pread(fd, buf, sizeof(buf), rnd(&s, BIG / 8192) * 8192) < 0) break;
            close(fd);
        }
        snprintf(p, sizeof(p), "/mnt/w%d/x%u", group_id, rnd(&s, 50));
        fd = open(p, O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 0) continue;
        if (write(fd, buf, sizeof(buf)) > 0 && !rnd(&s, 4)) fsync(fd);
        close(fd);
    }
    return NULL;
}
static void *group_end(void *arg) {
    usleep((unsigned)(uintptr_t)arg);
    _exit(7); /* exit_group from a thread that is not the leader */
}
static int group_exit(int id, unsigned *s) {
    char p[64];
    unsigned delay = 2000 + rnd(s, 40000);
    pid_t c = fork();
    if (!c) {
        pthread_t t;
        group_id = id;
        for (uintptr_t i = 1; i <= 5; i++) pthread_create(&t, NULL, group_io, (void *)i);
        pthread_create(&t, NULL, group_end, (void *)(uintptr_t)delay);
        group_io(NULL);
    }
    if (c < 0) return -1;
    usleep(delay + 30000);
    snprintf(p, sizeof(p), "/mnt/w%d/parent", id);
    int rc = 0, st = 0, fd = open(p, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0 || write(fd, p, sizeof(p)) < 0 || do_fsync(fd)) rc = -1;
    if (fd >= 0) close(fd);
    if (waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 7) rc = -1;
    return rc;
}

static int one_op(int id, unsigned *s) {
    char p[64], q[64], buf[8192];
    const char *k = names[id];
    memset(buf, 'a' + id, sizeof(buf));
    int rc = 0, fd;
    snprintf(p, sizeof(p), "/mnt/w%d/f%u", id, rnd(s, 200));
    if (k[0] == 'g') return group_exit(id, s);
    if (!strcmp(k, "create") || !strcmp(k, "fsync")) {
        if ((fd = open(p, O_CREAT | O_RDWR | O_TRUNC, 0644)) < 0) return -1;
        for (unsigned n = 1 + rnd(s, 6); n--;) rc |= write(fd, buf, sizeof(buf)) < 0;
        if (k[0] == 'f') rc |= do_fsync(fd);
        close(fd);
        if (!rnd(s, 3)) rc |= unlink(p);
    } else if (k[0] == 'o') {
        snprintf(p, sizeof(p), "/mnt/w%d/db", id);
        if ((fd = open(p, O_CREAT | O_RDWR, 0644)) < 0) return -1;
        rc |= pwrite(fd, buf, 4096, rnd(s, 256) * 4096) < 0;
        rc |= do_fsync(fd);
        close(fd);
    } else if (!strcmp(k, "rename")) {
        snprintf(q, sizeof(q), "/mnt/w%d/g%u", id, rnd(s, 200));
        if ((fd = open(p, O_CREAT | O_RDWR, 0644)) < 0) return -1;
        rc |= write(fd, buf, 100) < 0;
        close(fd);
        rc |= rename(p, q);
        snprintf(p, sizeof(p), "/mnt/w%d/d%u", id, rnd(s, 20));
        if (mkdir(p, 0755)) rmdir(p);
    } else if (k[0] == 't') {
        if ((fd = open(p, O_CREAT | O_RDWR, 0644)) < 0) return -1;
        rc |= pwrite(fd, buf, sizeof(buf), rnd(s, 200) * 4096) < 0;
        rc |= ftruncate(fd, rnd(s, 400000));
        close(fd);
    } else if (k[0] == 'm') {
        snprintf(p, sizeof(p), "/mnt/w%d/map%u", id, rnd(s, 4));
        if ((fd = open(p, O_CREAT | O_RDWR, 0644)) < 0) return -1;
        rc |= ftruncate(fd, 1 << 20);
        char *m = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (m == MAP_FAILED) rc = -1;
        else {
            for (int i = 0; i < 40; i++) m[rnd(s, 256) * 4096] = i;
            rc |= msync(m, 1 << 20, MS_SYNC);
            munmap(m, 1 << 20);
        }
        close(fd);
    } else if (!strcmp(k, "read")) {
        /* More data than the guest can cache, so these reach the disk. */
        snprintf(p, sizeof(p), "/mnt/big%u", rnd(s, 40));
        if ((fd = open(p, O_RDONLY)) < 0) return -1;
        for (int i = 0; i < 16; i++) rc |= pread(fd, buf, sizeof(buf), rnd(s, BIG / 8192) * 8192) != sizeof(buf);
        close(fd);
    } else if (!strcmp(k, "sync")) {
        sync();
        usleep(200000);
    } else { /* a process killed inside a write or fsync */
        pid_t c = fork();
        if (!c) {
            for (unsigned i = 0;; i++) {
                snprintf(p, sizeof(p), "/mnt/w%d/k%u", id, i % 50);
                if (@MAPKILL@ && i % 2) { /* die holding a dirty mapping, sometimes of a deleted file */
                    fd = open(p, O_CREAT | O_RDWR, 0644);
                    if (fd < 0) continue;
                    if (!ftruncate(fd, 200000)) {
                        char *m = mmap(NULL, 200000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                        if (m != MAP_FAILED) memset(m, 'k', 200000);
                    }
                    if (i % 4 == 1) unlink(p);
                    close(fd);
                    continue;
                }
                fd = open(p, O_CREAT | O_RDWR | O_TRUNC, 0644);
                if (fd >= 0 && write(fd, buf, sizeof(buf)) > 0) fsync(fd);
                close(fd);
            }
        }
        if (c < 0) return -1;
        usleep(1000 + rnd(s, 60000));
        kill(c, SIGKILL);
        int st;
        rc = waitpid(c, &st, 0) != c;
    }
    return rc;
}

static void *worker(void *arg) {
    long id = (long)arg;
    unsigned s = 77 * id + 5;
    last_ms[id] = now();
    while (!stop) {
        if (one_op(id, &s)) errs[id]++;
        uint64_t n = now(), d = n - last_ms[id];
        if (d > worst_ms[id]) worst_ms[id] = d;
        last_ms[id] = n;
        ops[id]++;
    }
    return NULL;
}

int main(void) {
    int stalled = 0;
    static pthread_t h[NCPU], w[NW];
    char p[64];
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("EXT_FREEZE: START\n");
    if (mount("@DEV@", "/mnt", "@FS@", 0, NULL)) {
        printf("EXT_FREEZE: FAIL mount errno=%d\n", errno);
        goto off;
    }
    if (access("/mnt/big0", F_OK)) { /* the root disk: NVMe order is not fixed */
        umount("/mnt");
        if (mount("/dev/nvme0n1", "/mnt", "@FS@", 0, NULL) || access("/mnt/big0", F_OK)) {
            printf("EXT_FREEZE: FAIL no data disk errno=%d\n", errno);
            goto off;
        }
    }
    for (long i = 0; i < NW; i++) {
        snprintf(p, sizeof(p), "/mnt/w%ld", i);
        mkdir(p, 0755);
    }
    if (@SOLO@) { /* which operation keeps memory after its files are gone? */
        for (int i = 0; i < NW; i++) {
            if (i && !strcmp(names[i], names[i - 1])) continue;
            unsigned s = i;
            long before = free_kb(), n = 0;
            uint64_t t = now();
            while (now() - t < 3500) { one_op(i, &s); n++; }
            long during = free_kb();
            snprintf(p, sizeof(p), "/mnt/w%d", i);
            for (int k = 0; k < 200; k++) {
                static const char *const kinds[] = {"f", "g", "k", "map"};
                for (int j = 0; j < 4; j++) {
                    char q[80];
                    snprintf(q, sizeof(q), "%s/%s%d", p, kinds[j], k);
                    unlink(q);
                }
            }
            int fd = open("/proc/sys/vm/drop_caches", O_WRONLY);
            if (fd >= 0) { if (write(fd, "3", 1) < 0) perror("drop"); close(fd); }
            sleep(1);
            long after = free_kb();
            printf("EXT_FREEZE: solo %-16s ops=%-6ld used=%ld kB kept=%ld kB (%ld bytes per op)\n",
                   names[i], n, before - during, before - after, (before - after) * 1024 / n);
        }
        goto finish;
    }
    for (long i = 0; i < NCPU; i++) pthread_create(&h[i], NULL, heartbeat, (void *)i);
    for (long i = 0; i < NW; i++) pthread_create(&w[i], NULL, worker, (void *)i);
    uint64_t start = now();
    while (now() - start < SECONDS * 1000ull) {
        sleep(5);
        uint64_t total = 0;
        for (int i = 0; i < NW; i++) {
            total += ops[i];
            uint64_t n = now(), l = last_ms[i];
            if (n > l && n - l > 10000) {
                printf("EXT_FREEZE: STALL %s stuck for %lu ms\n", names[i], (unsigned long)(n - l));
                stalled++;
            }
        }
        printf("EXT_FREEZE: t=%lus ops=%lu fsyncs=%lu\n", (unsigned long)((now() - start) / 1000),
               (unsigned long)total, (unsigned long)fsyncs);
        memory();
    }
    stop = 1;
    for (int i = 0; i < NW; i++) pthread_join(w[i], NULL);
    for (int i = 0; i < NCPU; i++) pthread_join(h[i], NULL);
    for (int i = 0; i < NW; i++)
        printf("EXT_FREEZE: worker %-16s ops=%-6lu errors=%-5lu slowest=%lu ms\n", names[i],
               (unsigned long)ops[i], (unsigned long)errs[i], (unsigned long)worst_ms[i]);
    for (int i = 0; i < NCPU; i++)
        printf("EXT_FREEZE: cpu %d longest gap %lu ms\n", i, (unsigned long)gap[i]);
    printf("EXT_FREEZE: fsync count=%lu avg=%lu ms worst=%lu ms\n", (unsigned long)fsyncs,
           (unsigned long)(fsyncs ? fsync_total / fsyncs : 0), (unsigned long)fsync_worst);
finish:
    /* Data stored through shared mappings must reach the disk: after msync,
     * after munmap alone, and when the process just dies. main() checks it. */
    for (int k = 0; k < 3; k++) {
        pid_t c = fork();
        if (!c) {
            snprintf(p, sizeof(p), "/mnt/mapped%d", k);
            int fd = open(p, O_CREAT | O_RDWR, 0644);
            if (fd < 0 || ftruncate(fd, 300000)) _exit(1);
            char *m = mmap(NULL, 300000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (m == MAP_FAILED) _exit(2);
            close(fd);
            memset(m, 'M', 300000);
            if (k == 0 && msync(m, 300000, MS_SYNC)) _exit(3);
            if (k < 2) munmap(m, 300000);
            else kill(getpid(), SIGKILL);
            _exit(0);
        }
        int st = -1;
        waitpid(c, &st, 0);
        printf("EXT_FREEZE: mapped%d status=%x\n", k, st);
    }
    sync();
    int rc = umount("/mnt");
    printf("EXT_FREEZE: umount rc=%d errno=%d stalls=%d\n", rc, rc ? errno : 0, stalled);
    if (!rc) printf("EXT_FREEZE: DONE\n");
off:
    fflush(stdout);
    sleep(1);
    reboot(RB_POWER_OFF);
    return 0;
}
"""

# What AvoryOS mounts read-write.
FEATURES = ('extent,filetype,has_journal,dir_index,^64bit,^metadata_csum,'
            '^flex_bg,^huge_file,^large_file,^dir_nlink,^extra_isize,'
            '^metadata_csum_seed,^orphan_file')


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--bus', choices=('ahci', 'nvme'), default='ahci')
    ap.add_argument('--fs', choices=('ext4', 'ext3'), default='ext4')
    ap.add_argument('--disk', choices=('fast', 'hdd', 'badflush'), default='fast')
    ap.add_argument('--seconds', type=int, default=60)
    ap.add_argument('--cpus', type=int, default=4)
    ap.add_argument('--memory', default='2G')
    ap.add_argument('--no-kill', action='store_true',
                    help='do not SIGKILL processes in the middle of writes')
    ap.add_argument('--no-mmap', action='store_true',
                    help='skip shared file mappings (kernels before 2026-12-23 leak them)')
    ap.add_argument('--solo', action='store_true',
                    help='run each operation alone and report the memory it keeps')
    ap.add_argument('--tag', default='')
    a = ap.parse_args()
    name = f'ext-freeze-{a.bus}-{a.fs}-{a.disk}{a.tag}'
    out = ROOT / 'build' / name
    data = out / 'data.img'

    def setup(root):
        tree = ROOT / 'build/ext-freeze-tree'
        tree.mkdir(exist_ok=True)
        (root / 'mnt').mkdir(exist_ok=True)
        for i in range(40):
            f = tree / f'big{i}'
            if not f.exists():
                f.write_bytes(bytes([65 + i % 26]) * (24 << 20))
        data.unlink(missing_ok=True)
        with data.open('wb') as f:
            f.truncate(2 << 30)
        kind = ['-O', FEATURES] if a.fs == 'ext4' else []
        subprocess.run(['mke2fs', '-q', '-F', '-t', a.fs, '-b', '4096', '-I', '256',
                        *kind, '-d', tree, data], check=True)

    if a.disk == 'badflush':
        (out).mkdir(parents=True, exist_ok=True)
        (out / 'blkdebug.conf').write_text(
            '[inject-error]\nevent = "flush_to_disk"\nerrno = "5"\n'
            'iotype = "flush"\nonce = "off"\n')
        drive = f'file=blkdebug:{out}/blkdebug.conf:{data},format=raw'
    else:
        drive = f'file={data},format=raw'
    drive += ',if=none,id=data,cache=writeback,werror=report,rerror=report'
    if a.disk == 'hdd':
        drive += ',throttling.iops-total=150'
    dev = ('ide-hd,bus=ide.0,drive=data,rotation_rate=5400' if a.bus == 'ahci'
           else 'nvme,serial=extdata,drive=data')
    init = (INIT.replace('@SECONDS@', str(a.seconds)).replace('@CPUS@', str(a.cpus))
            .replace('@FS@', a.fs)
            .replace('@MAPKILL@', str(int(not a.no_mmap)))
            .replace('@MMAP@', '"create"' if a.no_mmap else '"mmap"')
            .replace('@SOLO@', str(int(a.solo)))
            .replace('@KILLERS@', '"create", "fsync"' if a.no_kill else '"killer", "killer"')
            .replace('@DEV@', '/dev/sda' if a.bus == 'ahci' else '/dev/nvme1n1'))

    def stop_on_panic(process, _):
        def watch():
            while process.poll() is None:
                time.sleep(1)
                try:
                    if b'report complete - direct' in (out / 'serial.log').read_bytes():
                        process.terminate()
                        return
                except OSError:
                    pass
        threading.Thread(target=watch, daemon=True).start()

    error = None
    try:
        run_probe(name, init, 'EXT_FREEZE: DONE', setup=setup, cpus=a.cpus,
                  timeout=a.seconds + 60, memory=a.memory,
                  started=stop_on_panic, qemu_args=('-drive', drive, '-device', dev))
    except (RuntimeError, subprocess.TimeoutExpired) as e:
        error = e
    log = (out / 'serial.log').read_text(errors='replace')
    interesting = re.compile(r'EXT_FREEZE|JBD2\] (?!Found)|LOCKDIAG|AHCI.*(timeout|error|stuck|fail)|panic|hung|stopped taking', re.I)
    lines = [l.strip()[:200] for l in log.splitlines() if interesting.search(l)]
    print(f'== {name}')
    print('\n'.join(lines[:12] + ['...'] + lines[-40:] if len(lines) > 60 else lines))
    fsck = subprocess.run(['e2fsck', '-fn', data], capture_output=True, text=True)
    print(f'e2fsck rc={fsck.returncode} ' + ' | '.join(fsck.stdout.splitlines()[-6:])[:600])
    for k in range(3):
        data_out = subprocess.run(['debugfs', '-R', f'cat /mapped{k}', data], capture_output=True).stdout
        good = data_out == b'M' * 300000
        print(f'mapped{k}: ' + ('on disk' if good else f'LOST ({data_out.count(b"M")} of 300000 bytes)'))
        if not good and not error:
            error = RuntimeError('data written through a shared mapping is missing')
    if error and 'report complete - direct' not in log:
        raise SystemExit(f'FAIL: {type(error).__name__}: {str(error)[-200:]}')
    if 'report complete - direct' in log:
        raise SystemExit('FAIL: kernel panic')
    if 'STALL' in log:
        raise SystemExit('FAIL: a worker stalled')
    print('PASS: no freeze')


if __name__ == '__main__':
    main()
