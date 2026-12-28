/* Shared by net_frontend.c and the files split from it. Not for use elsewhere. */
#ifndef LINUXKPI_SRC_NET_FRONTEND_INTERNAL_H
#define LINUXKPI_SRC_NET_FRONTEND_INTERNAL_H

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/errno.h>
#include <linux/gfp.h>
#include <linux/hrtimer.h>
#include <linux/mm.h>
#include <linux/netdevice.h>
#include <linux/ethtool.h>
#include <linux/rtnetlink.h>
#include <linux/refcount.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linuxkpi/native_net.h>
#include <linuxkpi/native_sched.h>
#include <linuxkpi/frontend_net.h>

#define FRONTEND_NETDEVS 8
#define FRONTEND_NAPI_SLOTS 64

struct frontend_netdev {
  struct net_device *dev;
  struct linuxkpi_native_net *native;
  bool used;
  bool active;
  unsigned int rx_tap_users;
  unsigned int rx_inflight;
  struct timer_list watchdog;
  bool watchdog_armed;
  unsigned long tx_progress;   /* accepted xmits + queue wakes */
  unsigned long stall_progress;
  unsigned long stall_since;   /* jiffies | 1 while stopped, 0 otherwise */
};
struct frontend_napi {
  struct napi_struct *napi;
  struct net_device *dev;
  struct linuxkpi_native_napi *native;
  bool used;
  bool removing;
  unsigned references;
  void *poll_thread;
  struct frontend_netdev *rx_batch_netdev;
  struct linuxkpi_native_net *rx_batch_native;
  struct sk_buff *rx_batch_skbs[LINUXKPI_NATIVE_RX_BATCH_MAX];
  struct linuxkpi_native_rx_frame rx_batch_frames[LINUXKPI_NATIVE_RX_BATCH_MAX];
  unsigned int rx_batch_count;
  struct hrtimer defer_timer;
  unsigned int defer_hard_irqs_count;
};

extern void linuxkpi_guid_bytes(void *buffer, size_t len);

extern struct frontend_netdev net_frontend_netdevs[FRONTEND_NETDEVS];
extern struct frontend_napi net_frontend_napis[FRONTEND_NAPI_SLOTS];
extern spinlock_t frontend_lock;
extern unsigned int frontend_tx_active;
bool linuxkpi_netdev_is_bound(struct net_device *dev);
void unregister_netdev(struct net_device *dev);
void frontend_napi_flush_rx(struct frontend_napi *entry);

static inline struct frontend_netdev *find_netdev_locked(struct net_device *dev) {
  for (unsigned i = 0; i < FRONTEND_NETDEVS; i++)
    if (net_frontend_netdevs[i].used && net_frontend_netdevs[i].active && net_frontend_netdevs[i].dev == dev)
      return &net_frontend_netdevs[i];
  return NULL;
}

static inline struct frontend_napi *find_napi_locked(struct napi_struct *napi) {
  for (unsigned i = 0; i < FRONTEND_NAPI_SLOTS; i++)
    if (net_frontend_napis[i].used && !net_frontend_napis[i].removing && net_frontend_napis[i].napi == napi)
      return &net_frontend_napis[i];
  return NULL;
}

static inline void frontend_napi_put(struct frontend_napi *entry) {
  if (!entry)
    return;
  unsigned long irq_flags;
  spin_lock_irqsave(&frontend_lock, irq_flags);
  __atomic_sub_fetch(&entry->references, 1, __ATOMIC_RELEASE);
  spin_unlock_irqrestore(&frontend_lock, irq_flags);
}

#endif
