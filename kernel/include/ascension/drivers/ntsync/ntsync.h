#ifndef ASCENSION_DRIVERS_NTSYNC_H
#define ASCENSION_DRIVERS_NTSYNC_H

#include <stdint.h>

/* Linux-compatible UAPI for /dev/ntsync (NT synchronization primitives). */

#define NTSYNC_MAX_WAIT_COUNT 64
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

/* _IO* ioctl numbers matching x86_64 Linux <uapi/linux/ntsync.h> */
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

struct vfs_node;
void ntsync_init(struct vfs_node *dev_dir);

#endif /* ASCENSION_DRIVERS_NTSYNC_H */
