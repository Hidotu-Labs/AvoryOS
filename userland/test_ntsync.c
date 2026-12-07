/* NTsync (/dev/ntsync) kernel driver verification test. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define NTSYNC_WAIT_REALTIME  0x1U

struct ntsync_sem_args {
    uint32_t count;
    uint32_t max;
};

struct ntsync_mutex_args {
    uint32_t owner;
    uint32_t count;
};

struct ntsync_event_args {
    uint32_t manual;
    uint32_t signaled;
};

struct ntsync_wait_args {
    uint64_t timeout;
    uint64_t objs;
    uint32_t count;
    uint32_t index;
    uint32_t flags;
    uint32_t owner;
    uint32_t alert;
    uint32_t pad;
};

#define NTSYNC_IOC_CREATE_SEM   0x40084E80U
#define NTSYNC_IOC_SEM_RELEASE  0xC0044E81U
#define NTSYNC_IOC_WAIT_ANY     0xC0284E82U
#define NTSYNC_IOC_WAIT_ALL     0xC0284E83U
#define NTSYNC_IOC_CREATE_MUTEX 0x40084E84U
#define NTSYNC_IOC_MUTEX_UNLOCK 0xC0084E85U
#define NTSYNC_IOC_MUTEX_KILL   0x40044E86U
#define NTSYNC_IOC_CREATE_EVENT 0x40084E87U
#define NTSYNC_IOC_EVENT_SET    0x80044E88U
#define NTSYNC_IOC_EVENT_RESET  0x80044E89U
#define NTSYNC_IOC_EVENT_PULSE  0x80044E8AU
#define NTSYNC_IOC_SEM_READ     0x80084E8BU
#define NTSYNC_IOC_MUTEX_READ   0x80084E8CU
#define NTSYNC_IOC_EVENT_READ   0x80084E8DU

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("NTSYNC: FAIL %s (errno=%d)\n", (msg), errno); \
        return 1; \
    } \
} while (0)

static uint64_t mono_ns_plus(uint64_t add_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec +
           add_ms * 1000000ULL;
}

struct thread_ctx {
    int dev;
    int obj1;
    int obj2;
};

static void *wait_all_waker(void *arg) {
    struct thread_ctx *c = (struct thread_ctx *)arg;
    struct timespec delay = {.tv_nsec = 25000000};
    uint32_t prev = 0;
    nanosleep(&delay, NULL);
    ioctl(c->obj1, NTSYNC_IOC_EVENT_SET, &prev);
    nanosleep(&delay, NULL);
    ioctl(c->obj2, NTSYNC_IOC_SEM_RELEASE, &(uint32_t){1});
    return NULL;
}

int main(void) {
    int log = open("/dev/kmsg", O_WRONLY);
    if (log >= 0) {
        dup2(log, 1);
        dup2(log, 2);
        close(log);
    }

    puts("NTSYNC: START");

    int dev = open("/dev/ntsync", O_RDWR);
    CHECK(dev >= 0, "open /dev/ntsync");

    /* 1. Semaphore tests */
    struct ntsync_sem_args sem_a = {.count = 1, .max = 2};
    int sem = ioctl(dev, NTSYNC_IOC_CREATE_SEM, &sem_a);
    CHECK(sem >= 0, "CREATE_SEM");

    struct ntsync_sem_args sem_r = {0};
    CHECK(ioctl(sem, NTSYNC_IOC_SEM_READ, &sem_r) == 0 && sem_r.count == 1 && sem_r.max == 2,
          "SEM_READ initial");

    uint32_t rel = 2;
    CHECK(ioctl(sem, NTSYNC_IOC_SEM_RELEASE, &rel) == -1 && errno == EOVERFLOW,
          "SEM_RELEASE overflow");
    rel = 1;
    CHECK(ioctl(sem, NTSYNC_IOC_SEM_RELEASE, &rel) == 0 && rel == 1,
          "SEM_RELEASE +1");

    uint32_t wait_objs[2] = {(uint32_t)sem, 0};
    struct ntsync_wait_args w = {
        .timeout = 0,
        .objs = (uint64_t)(uintptr_t)wait_objs,
        .count = 1,
        .owner = 100,
    };
    CHECK(ioctl(dev, NTSYNC_IOC_WAIT_ANY, &w) == 0 && w.index == 0, "WAIT_ANY sem #1");
    CHECK(ioctl(dev, NTSYNC_IOC_WAIT_ANY, &w) == 0 && w.index == 0, "WAIT_ANY sem #2");
    CHECK(ioctl(dev, NTSYNC_IOC_WAIT_ANY, &w) == -1 && errno == ETIMEDOUT,
          "WAIT_ANY sem timeout");

    /* 2. Mutex tests (recursive + EPERM + MUTEX_KILL -> EOWNERDEAD) */
    struct ntsync_mutex_args mtx_a = {.owner = 0, .count = 0};
    int mtx = ioctl(dev, NTSYNC_IOC_CREATE_MUTEX, &mtx_a);
    CHECK(mtx >= 0, "CREATE_MUTEX");

    wait_objs[0] = (uint32_t)mtx;
    w.count = 1;
    w.owner = 42;
    w.timeout = 0;
    CHECK(ioctl(dev, NTSYNC_IOC_WAIT_ANY, &w) == 0, "WAIT_ANY mutex acquire");
    CHECK(ioctl(dev, NTSYNC_IOC_WAIT_ANY, &w) == 0, "WAIT_ANY mutex recursive");

    struct ntsync_mutex_args mtx_r = {0};
    CHECK(ioctl(mtx, NTSYNC_IOC_MUTEX_READ, &mtx_r) == 0 && mtx_r.owner == 42 && mtx_r.count == 2,
          "MUTEX_READ recursive");

    struct ntsync_mutex_args unl = {.owner = 99, .count = 0};
    CHECK(ioctl(mtx, NTSYNC_IOC_MUTEX_UNLOCK, &unl) == -1 && errno == EPERM,
          "MUTEX_UNLOCK wrong owner");

    uint32_t kill_owner = 42;
    CHECK(ioctl(mtx, NTSYNC_IOC_MUTEX_KILL, &kill_owner) == 0, "MUTEX_KILL");
    w.owner = 77;
    CHECK(ioctl(dev, NTSYNC_IOC_WAIT_ANY, &w) == -1 && errno == EOWNERDEAD,
          "WAIT_ANY abandoned mutex -> EOWNERDEAD");
    unl.owner = 77;
    CHECK(ioctl(mtx, NTSYNC_IOC_MUTEX_UNLOCK, &unl) == 0 && unl.count == 1,
          "MUTEX_UNLOCK after EOWNERDEAD");

    /* 3. Event tests (auto-reset, manual-reset, pulse, alert) */
    struct ntsync_event_args ev_auto_a = {.manual = 0, .signaled = 0};
    int ev_auto = ioctl(dev, NTSYNC_IOC_CREATE_EVENT, &ev_auto_a);
    struct ntsync_event_args ev_man_a = {.manual = 1, .signaled = 0};
    int ev_man = ioctl(dev, NTSYNC_IOC_CREATE_EVENT, &ev_man_a);
    CHECK(ev_auto >= 0 && ev_man >= 0, "CREATE_EVENT");

    uint32_t prev = 99;
    CHECK(ioctl(ev_auto, NTSYNC_IOC_EVENT_SET, &prev) == 0 && prev == 0, "EVENT_SET auto");
    wait_objs[0] = (uint32_t)ev_auto;
    CHECK(ioctl(dev, NTSYNC_IOC_WAIT_ANY, &w) == 0, "WAIT_ANY auto event");
    CHECK(ioctl(dev, NTSYNC_IOC_WAIT_ANY, &w) == -1 && errno == ETIMEDOUT,
          "WAIT_ANY auto event consumed");

    CHECK(ioctl(ev_man, NTSYNC_IOC_EVENT_PULSE, &prev) == 0 && prev == 0, "EVENT_PULSE");
    struct ntsync_event_args ev_r = {0};
    CHECK(ioctl(ev_man, NTSYNC_IOC_EVENT_READ, &ev_r) == 0 && ev_r.signaled == 0,
          "EVENT_READ after pulse");

    /* 4. WAIT_ALL + duplicate-FD check + multi-threaded wakeup */
    wait_objs[0] = (uint32_t)ev_man;
    wait_objs[1] = (uint32_t)ev_man;
    w.count = 2;
    w.timeout = mono_ns_plus(500);
    CHECK(ioctl(dev, NTSYNC_IOC_WAIT_ALL, &w) == -1 && errno == EINVAL,
          "WAIT_ALL duplicate object -> EINVAL");

    wait_objs[0] = (uint32_t)ev_man;
    wait_objs[1] = (uint32_t)sem;
    w.count = 2;
    w.timeout = mono_ns_plus(2000);
    pthread_t th;
    struct thread_ctx ctx = {.dev = dev, .obj1 = ev_man, .obj2 = sem};
    CHECK(pthread_create(&th, NULL, wait_all_waker, &ctx) == 0, "pthread_create");
    CHECK(ioctl(dev, NTSYNC_IOC_WAIT_ALL, &w) == 0, "WAIT_ALL multi-thread wake");
    pthread_join(th, NULL);

    /* 5. WAIT_ALL interrupted by alert event */
    CHECK(ioctl(ev_man, NTSYNC_IOC_EVENT_RESET, &prev) == 0, "EVENT_RESET");
    CHECK(ioctl(ev_auto, NTSYNC_IOC_EVENT_SET, &prev) == 0, "EVENT_SET alert");
    w.alert = (uint32_t)ev_auto;
    w.timeout = mono_ns_plus(500);
    CHECK(ioctl(dev, NTSYNC_IOC_WAIT_ALL, &w) == 0 && w.index == 2,
          "WAIT_ALL alert index");

    close(ev_auto);
    close(ev_man);
    close(mtx);
    close(sem);
    close(dev);

    puts("NTSYNC: PASS");
    return 0;
}
