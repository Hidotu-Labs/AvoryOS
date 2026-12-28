/* Shared by cfg80211.c and the files split from it. Not for use elsewhere. */
#ifndef LINUXKPI_SRC_CFG80211_INTERNAL_H
#define LINUXKPI_SRC_CFG80211_INTERNAL_H

#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/ieee80211.h>
#include <linux/netdevice.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <net/cfg80211.h>
#include <uapi/linux/genetlink.h>
#include <uapi/linux/nl80211.h>
#include <ascension/socket/genl_bridge.h>

#define MAX_KPI_WIPHYS 4
#define MAX_KPI_BSS 64
#define MAX_KPI_BSS_IE 512
#define NL_ALIGN4(n) (((n) + 3U) & ~3U)

struct kpi_wiphy_slot {
  bool used;
  struct wiphy *wiphy;
  const struct cfg80211_ops *ops;
  struct cfg80211_scan_request *active_scan;
  bool power_mgmt_configured;
};

struct kpi_bss_entry {
  bool used;
  struct cfg80211_bss pub;
  struct wiphy *wiphy;
  struct ieee80211_channel *channel;
  u8 bssid[ETH_ALEN];
  u64 tsf;
  u16 capability;
  u16 beacon_interval;
  s32 signal_mbm;
  union {
    struct cfg80211_bss_ies ies;
    u8 ies_storage[sizeof(struct cfg80211_bss_ies) + MAX_KPI_BSS_IE];
  };
};

/* ── Netlink message builder & parser helpers ────────────────────────────── */

struct nl_hdr_min {
  u32 nlmsg_len;
  u16 nlmsg_type;
  u16 nlmsg_flags;
  u32 nlmsg_seq;
  u32 nlmsg_pid;
};

struct genl_hdr_min {
  u8 cmd;
  u8 version;
  u16 reserved;
};

struct nla_min {
  u16 nla_len;
  u16 nla_type;
};

struct nl_buf {
  u8 *data;
  size_t pos;
  size_t cap;
};

extern spinlock_t cfg_lock;
extern struct kpi_wiphy_slot wiphy_slots[MAX_KPI_WIPHYS];
extern struct kpi_bss_entry bss_cache[MAX_KPI_BSS];
size_t nl_begin_genl(struct nl_buf *b, u16 type, u16 flags, u32 seq,
                            u32 pid, u8 cmd, u8 version);
void nl_put_attr(struct nl_buf *b, u16 type, const void *val,
                        size_t len);
size_t nl_nest_start(struct nl_buf *b, u16 type);
const struct nla_min *nl_find_attr(const u8 *attrs, size_t len,
                                          u16 type);
void nl_send_ack(void *nsk, const struct nl_hdr_min *req, int err);
void nl_send_done(void *nsk, u32 seq, u32 pid);
int handle_ctrl_getfamily(void *nsk, u32 pid,
                                 const struct nl_hdr_min *req,
                                 const u8 *attrs, size_t alen);
int handle_get_wiphy(void *nsk, u32 pid, const struct nl_hdr_min *req,
                            struct kpi_wiphy_slot *slot);
int cfg80211_nl80211_rx(void *nsk, uint32_t portid, const void *msg,
                               size_t len);

static inline struct net_device *find_netdev_for_wiphy(struct wiphy *wiphy) {
  struct net_device *dev = linuxkpi_netdev_by_ifindex(2);
  if (dev && (!dev->ieee80211_ptr || dev->ieee80211_ptr->wiphy == wiphy))
    return dev;
  return NULL;
}

static inline void nl_end_msg(struct nl_buf *b, size_t start) {
  struct nl_hdr_min *nl = (struct nl_hdr_min *)(b->data + start);
  nl->nlmsg_len = (u32)(b->pos - start);
}

static inline void nl_put_u16(struct nl_buf *b, u16 type, u16 v) {
  nl_put_attr(b, type, &v, sizeof(v));
}

static inline void nl_put_u32(struct nl_buf *b, u16 type, u32 v) {
  nl_put_attr(b, type, &v, sizeof(v));
}

static inline void nl_put_str(struct nl_buf *b, u16 type, const char *s) {
  nl_put_attr(b, type, s, strlen(s) + 1);
}

static inline void nl_nest_end(struct nl_buf *b, size_t off) {
  if (off == (size_t)-1 || off >= b->pos)
    return;
  struct nla_min *a = (struct nla_min *)(b->data + off);
  a->nla_len = (u16)(b->pos - off);
}

static inline const void *nla_data_ptr(const struct nla_min *a) {
  return (const void *)(a + 1);
}

#endif
