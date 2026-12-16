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

/* AvoryOS LinuxKPI cfg80211/wiphy + nl80211 bridge for LINUXKPI_NET_FRONTEND.
 * Connects wiphy/cfg80211_ops drivers (such as Broadcom wl) to userspace
 * wpa_supplicant/iw over NETLINK_GENERIC (nl80211). */

struct net init_net;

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

static DEFINE_SPINLOCK(cfg_lock);
static struct kpi_wiphy_slot wiphy_slots[MAX_KPI_WIPHYS];
static struct kpi_bss_entry bss_cache[MAX_KPI_BSS];
static bool nl80211_registered;

static int cfg80211_nl80211_rx(void *nsk, uint32_t portid, const void *msg,
                               size_t len);

/* ── wiphy lifecycle ─────────────────────────────────────────────────────── */

struct wiphy *wiphy_new_nm(const struct cfg80211_ops *ops, int sizeof_priv,
                           const char *requested_name) {
  size_t total;
  struct wiphy *wiphy;

  if (sizeof_priv < 0)
    return NULL;
  total = sizeof(*wiphy) + (size_t)sizeof_priv;
  wiphy = kzalloc(total, GFP_KERNEL);
  if (!wiphy)
    return NULL;

  device_initialize(&wiphy->dev);
  mutex_init(&wiphy->mtx);
  write_pnet(&wiphy->_net, &init_net);
  if (requested_name && requested_name[0])
    dev_set_name(&wiphy->dev, "%s", requested_name);
  else
    dev_set_name(&wiphy->dev, "phy0");

  dev_set_drvdata(&wiphy->dev, (void *)ops);
  return wiphy;
}

int wiphy_register(struct wiphy *wiphy) {
  unsigned long flags;
  const struct cfg80211_ops *ops;
  int i;

  if (!wiphy)
    return -EINVAL;
  ops = dev_get_drvdata(&wiphy->dev);
  spin_lock_irqsave(&cfg_lock, flags);
  for (i = 0; i < MAX_KPI_WIPHYS; i++) {
    if (!wiphy_slots[i].used || wiphy_slots[i].wiphy == wiphy) {
      wiphy_slots[i].used = true;
      wiphy_slots[i].wiphy = wiphy;
      wiphy_slots[i].ops = ops;
      wiphy_slots[i].active_scan = NULL;
      wiphy_slots[i].power_mgmt_configured = false;
      break;
    }
  }
  if (!nl80211_registered) {
    nl80211_registered = true;
    netlink_genl_register_nl80211(cfg80211_nl80211_rx);
  }
  spin_unlock_irqrestore(&cfg_lock, flags);
  wiphy->registered = true;
  pr_info("linuxkpi-cfg80211: registered wiphy %s\n",
          dev_name(&wiphy->dev) ? dev_name(&wiphy->dev) : "(unnamed)");
  return 0;
}

void wiphy_unregister(struct wiphy *wiphy) {
  unsigned long flags;
  int i;

  if (!wiphy)
    return;
  spin_lock_irqsave(&cfg_lock, flags);
  for (i = 0; i < MAX_KPI_WIPHYS; i++) {
    if (wiphy_slots[i].used && wiphy_slots[i].wiphy == wiphy) {
      wiphy_slots[i].used = false;
      wiphy_slots[i].wiphy = NULL;
      wiphy_slots[i].ops = NULL;
      wiphy_slots[i].active_scan = NULL;
    }
  }
  for (i = 0; i < MAX_KPI_BSS; i++) {
    if (bss_cache[i].used && bss_cache[i].wiphy == wiphy)
      bss_cache[i].used = false;
  }
  spin_unlock_irqrestore(&cfg_lock, flags);
  wiphy->registered = false;
  pr_info("linuxkpi-cfg80211: unregistered wiphy %s\n",
          dev_name(&wiphy->dev) ? dev_name(&wiphy->dev) : "(unnamed)");
}

void wiphy_free(struct wiphy *wiphy) {
  if (!wiphy)
    return;
  kfree(wiphy);
}

static struct kpi_wiphy_slot *find_wiphy_slot(u32 idx) {
  if (idx < MAX_KPI_WIPHYS && wiphy_slots[idx].used)
    return &wiphy_slots[idx];
  for (int i = 0; i < MAX_KPI_WIPHYS; i++) {
    if (wiphy_slots[i].used)
      return &wiphy_slots[i];
  }
  return NULL;
}

static struct net_device *find_netdev_for_wiphy(struct wiphy *wiphy) {
  struct net_device *dev = linuxkpi_netdev_by_ifindex(2);
  if (dev && (!dev->ieee80211_ptr || dev->ieee80211_ptr->wiphy == wiphy))
    return dev;
  return NULL;
}

/* ── IEEE 802.11 channel helpers ─────────────────────────────────────────── */

u32 ieee80211_channel_to_freq_khz(int chan, enum nl80211_band band) {
  if (chan <= 0)
    return 0;
  switch (band) {
  case NL80211_BAND_2GHZ:
    if (chan == 14)
      return MHZ_TO_KHZ(2484);
    if (chan < 14)
      return MHZ_TO_KHZ(2407 + chan * 5);
    break;
  case NL80211_BAND_5GHZ:
    if (chan >= 182 && chan <= 196)
      return MHZ_TO_KHZ(4000 + chan * 5);
    return MHZ_TO_KHZ(5000 + chan * 5);
  default:
    break;
  }
  return 0;
}

int ieee80211_freq_khz_to_channel(u32 freq) {
  u32 mhz = KHZ_TO_MHZ(freq);

  if (mhz == 2484)
    return 14;
  if (mhz < 2484 && mhz >= 2412)
    return (int)((mhz - 2407) / 5);
  if (mhz >= 4910 && mhz <= 4980)
    return (int)((mhz - 4000) / 5);
  if (mhz >= 5000 && mhz < 5900)
    return (int)((mhz - 5000) / 5);
  return 0;
}

struct ieee80211_channel *ieee80211_get_channel_khz(struct wiphy *wiphy,
                                                    u32 freq) {
  enum nl80211_band band;

  if (!wiphy)
    return NULL;
  for (band = 0; band < NUM_NL80211_BANDS; band++) {
    struct ieee80211_supported_band *sband = wiphy->bands[band];
    int i;
    if (!sband)
      continue;
    for (i = 0; i < sband->n_channels; i++) {
      struct ieee80211_channel *chan = &sband->channels[i];
      if (MHZ_TO_KHZ(chan->center_freq) + chan->freq_offset == freq)
        return chan;
    }
  }
  return NULL;
}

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

static size_t nl_begin_genl(struct nl_buf *b, u16 type, u16 flags, u32 seq,
                            u32 pid, u8 cmd, u8 version) {
  size_t start = b->pos;
  if (b->pos + sizeof(struct nl_hdr_min) + sizeof(struct genl_hdr_min) > b->cap)
    return start;
  struct nl_hdr_min *nl = (struct nl_hdr_min *)(b->data + b->pos);
  memset(nl, 0, sizeof(*nl));
  nl->nlmsg_type = type;
  nl->nlmsg_flags = flags;
  nl->nlmsg_seq = seq;
  nl->nlmsg_pid = pid;
  b->pos += sizeof(*nl);
  struct genl_hdr_min *gh = (struct genl_hdr_min *)(b->data + b->pos);
  gh->cmd = cmd;
  gh->version = version;
  gh->reserved = 0;
  b->pos += sizeof(*gh);
  return start;
}

static void nl_end_msg(struct nl_buf *b, size_t start) {
  struct nl_hdr_min *nl = (struct nl_hdr_min *)(b->data + start);
  nl->nlmsg_len = (u32)(b->pos - start);
}

static void nl_put_attr(struct nl_buf *b, u16 type, const void *val,
                        size_t len) {
  size_t total = sizeof(struct nla_min) + len;
  size_t aligned = NL_ALIGN4(total);
  if (b->pos + aligned > b->cap)
    return;
  struct nla_min *a = (struct nla_min *)(b->data + b->pos);
  a->nla_len = (u16)total;
  a->nla_type = type;
  if (len && val)
    memcpy(a + 1, val, len);
  if (aligned > total)
    memset(b->data + b->pos + total, 0, aligned - total);
  b->pos += aligned;
}

static void nl_put_u8(struct nl_buf *b, u16 type, u8 v) {
  nl_put_attr(b, type, &v, sizeof(v));
}

static void nl_put_u16(struct nl_buf *b, u16 type, u16 v) {
  nl_put_attr(b, type, &v, sizeof(v));
}

static void nl_put_u32(struct nl_buf *b, u16 type, u32 v) {
  nl_put_attr(b, type, &v, sizeof(v));
}

static void nl_put_u64(struct nl_buf *b, u16 type, u64 v) {
  nl_put_attr(b, type, &v, sizeof(v));
}

static void nl_put_flag(struct nl_buf *b, u16 type) {
  nl_put_attr(b, type, NULL, 0);
}

static void nl_put_str(struct nl_buf *b, u16 type, const char *s) {
  nl_put_attr(b, type, s, strlen(s) + 1);
}

static size_t nl_nest_start(struct nl_buf *b, u16 type) {
  size_t off = b->pos;
  if (b->pos + sizeof(struct nla_min) > b->cap)
    return (size_t)-1;
  struct nla_min *a = (struct nla_min *)(b->data + b->pos);
  a->nla_len = sizeof(struct nla_min);
  a->nla_type = type;
  b->pos += sizeof(struct nla_min);
  return off;
}

static void nl_nest_end(struct nl_buf *b, size_t off) {
  if (off == (size_t)-1 || off >= b->pos)
    return;
  struct nla_min *a = (struct nla_min *)(b->data + off);
  a->nla_len = (u16)(b->pos - off);
}

static const struct nla_min *nl_find_attr(const u8 *attrs, size_t len,
                                          u16 type) {
  size_t pos = 0;
  while (pos + sizeof(struct nla_min) <= len) {
    const struct nla_min *a = (const struct nla_min *)(attrs + pos);
    if (a->nla_len < sizeof(struct nla_min) || pos + a->nla_len > len)
      break;
    if ((a->nla_type & 0x3FFFU) == type)
      return a;
    pos += NL_ALIGN4(a->nla_len);
  }
  return NULL;
}

static const void *nla_data_ptr(const struct nla_min *a) {
  return (const void *)(a + 1);
}

static size_t nla_payload_len(const struct nla_min *a) {
  return a->nla_len > sizeof(struct nla_min)
             ? (size_t)(a->nla_len - sizeof(struct nla_min))
             : 0;
}

static void nl_send_ack(void *nsk, const struct nl_hdr_min *req, int err) {
  struct {
    struct nl_hdr_min hdr;
    int err;
    struct nl_hdr_min req;
  } msg = {
      .hdr = {.nlmsg_len = sizeof(msg),
              .nlmsg_type = 2, /* NLMSG_ERROR */
              .nlmsg_flags = 0x100, /* NLM_F_CAPPED */
              .nlmsg_seq = req->nlmsg_seq,
              .nlmsg_pid = req->nlmsg_pid},
      .err = err,
      .req = *req,
  };
  netlink_genl_unicast(nsk, &msg, sizeof(msg));
}

static void nl_send_done(void *nsk, u32 seq, u32 pid) {
  struct {
    struct nl_hdr_min hdr;
    int status;
  } done = {
      .hdr = {
          .nlmsg_len = sizeof(done),
          .nlmsg_type = 3, /* NLMSG_DONE */
          .nlmsg_flags = 2, /* NLM_F_MULTI */
          .nlmsg_seq = seq,
          .nlmsg_pid = pid,
      },
  };
  netlink_genl_unicast(nsk, &done, sizeof(done));
}

/* ── cfg80211 driver callbacks ───────────────────────────────────────────── */

void cfg80211_scan_done(struct cfg80211_scan_request *request,
                        struct cfg80211_scan_info *info) {
  unsigned long flags;
  struct wiphy *wiphy = NULL;
  struct net_device *dev;
  u8 buf[256];
  struct nl_buf b = {.data = buf, .pos = 0, .cap = sizeof(buf)};

  if (!request)
    return;
  spin_lock_irqsave(&cfg_lock, flags);
  for (int i = 0; i < MAX_KPI_WIPHYS; i++) {
    if (wiphy_slots[i].used && wiphy_slots[i].active_scan == request) {
      wiphy = wiphy_slots[i].wiphy;
      wiphy_slots[i].active_scan = NULL;
      break;
    }
  }
  spin_unlock_irqrestore(&cfg_lock, flags);
  if (!wiphy)
    return;
  bool aborted = info && info->aborted;
  kfree(request);

  dev = find_netdev_for_wiphy(wiphy);
  size_t s = nl_begin_genl(&b, GENL_NL80211_FAMILY_ID, 0, 0, 0,
                           aborted ? NL80211_CMD_SCAN_ABORTED
                                   : NL80211_CMD_NEW_SCAN_RESULTS,
                           1);
  nl_put_u32(&b, NL80211_ATTR_WIPHY, 0);
  if (dev)
    nl_put_u32(&b, NL80211_ATTR_IFINDEX, (u32)dev->ifindex);
  nl_end_msg(&b, s);
  netlink_genl_multicast(GENL_NL80211_GRP_SCAN, b.data, b.pos);
}

static struct cfg80211_bss *
cache_bss_locked(struct wiphy *wiphy, struct ieee80211_channel *channel,
                 const u8 *bssid, u64 tsf, u16 capability, u16 beacon_interval,
                 s32 signal_mbm, const u8 *ie, size_t ielen) {
  struct kpi_bss_entry *slot = NULL;
  for (int i = 0; i < MAX_KPI_BSS; i++) {
    if (bss_cache[i].used && bss_cache[i].wiphy == wiphy &&
        !memcmp(bss_cache[i].bssid, bssid, ETH_ALEN)) {
      slot = &bss_cache[i];
      break;
    }
    if (!bss_cache[i].used && !slot)
      slot = &bss_cache[i];
  }
  if (!slot)
    slot = &bss_cache[0];
  memset(slot, 0, sizeof(*slot));
  slot->used = true;
  slot->wiphy = wiphy;
  slot->channel = channel;
  memcpy(slot->bssid, bssid, ETH_ALEN);
  slot->tsf = tsf;
  slot->capability = capability;
  slot->beacon_interval = beacon_interval;
  slot->signal_mbm = signal_mbm;
  if (ie && ielen) {
    size_t cpy = ielen > MAX_KPI_BSS_IE ? MAX_KPI_BSS_IE : ielen;
    memcpy(slot->ies.data, ie, cpy);
    slot->ies.len = cpy;
  }
  slot->ies.tsf = tsf;
  slot->pub.channel = channel;
  memcpy(slot->pub.bssid, bssid, ETH_ALEN);
  slot->pub.capability = capability;
  slot->pub.beacon_interval = beacon_interval;
  slot->pub.signal = signal_mbm;
  slot->pub.ies = &slot->ies;
  return &slot->pub;
}

struct cfg80211_bss *
cfg80211_inform_bss_frame_data(struct wiphy *wiphy,
                               struct cfg80211_inform_bss *data,
                               struct ieee80211_mgmt *mgmt, size_t len,
                               gfp_t gfp) {
  unsigned long flags;
  struct cfg80211_bss *res;
  size_t hdr_len = offsetof(struct ieee80211_mgmt, u.beacon.variable);

  (void)gfp;
  if (!wiphy || !data || !mgmt || len < hdr_len)
    return NULL;
  spin_lock_irqsave(&cfg_lock, flags);
  res = cache_bss_locked(wiphy, data->chan, mgmt->bssid,
                         mgmt->u.beacon.timestamp, mgmt->u.beacon.capab_info,
                         mgmt->u.beacon.beacon_int, data->signal,
                         mgmt->u.beacon.variable, len - hdr_len);
  spin_unlock_irqrestore(&cfg_lock, flags);
  return res;
}

struct cfg80211_bss *
cfg80211_inform_bss_data(struct wiphy *wiphy,
                         struct cfg80211_inform_bss *data,
                         enum cfg80211_bss_frame_type ftype, const u8 *bssid,
                         u64 tsf, u16 capability, u16 beacon_interval,
                         const u8 *ie, size_t ielen, gfp_t gfp) {
  unsigned long flags;
  struct cfg80211_bss *res;

  (void)ftype;
  (void)gfp;
  if (!wiphy || !data || !bssid)
    return NULL;
  spin_lock_irqsave(&cfg_lock, flags);
  res = cache_bss_locked(wiphy, data->chan, bssid, tsf, capability,
                         beacon_interval, data->signal, ie, ielen);
  spin_unlock_irqrestore(&cfg_lock, flags);
  return res;
}

struct cfg80211_bss *__cfg80211_get_bss(struct wiphy *wiphy,
                                        struct ieee80211_channel *channel,
                                        const u8 *bssid, const u8 *ssid,
                                        size_t ssid_len,
                                        enum ieee80211_bss_type bss_type,
                                        enum ieee80211_privacy privacy,
                                        u32 use_for) {
  unsigned long flags;
  struct cfg80211_bss *res = NULL;

  (void)bss_type;
  (void)privacy;
  (void)use_for;
  spin_lock_irqsave(&cfg_lock, flags);
  for (int i = 0; i < MAX_KPI_BSS; i++) {
    struct kpi_bss_entry *e = &bss_cache[i];
    if (!e->used || e->wiphy != wiphy)
      continue;
    if (channel && e->channel != channel)
      continue;
    if (bssid && memcmp(e->bssid, bssid, ETH_ALEN) != 0)
      continue;
    if (ssid && ssid_len) {
      /* Find SSID IE (id 0) */
      bool matched = false;
      size_t p = 0;
      size_t ies_len = e->ies.len;
      while (p + 2 <= ies_len) {
        u8 id = e->ies.data[p];
        u8 l = e->ies.data[p + 1];
        if (p + 2 + l > ies_len)
          break;
        if (id == 0 && l == ssid_len &&
            memcmp(e->ies.data + p + 2, ssid, ssid_len) == 0) {
          matched = true;
          break;
        }
        p += 2 + l;
      }
      if (!matched)
        continue;
    }
    res = &e->pub;
    break;
  }
  spin_unlock_irqrestore(&cfg_lock, flags);
  return res;
}

void cfg80211_put_bss(struct wiphy *wiphy, struct cfg80211_bss *bss) {
  (void)wiphy;
  (void)bss;
}

void cfg80211_michael_mic_failure(struct net_device *dev, const u8 *addr,
                                  enum nl80211_key_type key_type, int key_id,
                                  const u8 *tsc, gfp_t gfp) {
  u8 buf[192];
  struct nl_buf b = {.data = buf, .pos = 0, .cap = sizeof(buf)};

  (void)tsc;
  (void)gfp;
  size_t s = nl_begin_genl(&b, GENL_NL80211_FAMILY_ID, 0, 0, 0,
                           NL80211_CMD_MICHAEL_MIC_FAILURE, 1);
  if (dev)
    nl_put_u32(&b, NL80211_ATTR_IFINDEX, (u32)dev->ifindex);
  if (addr)
    nl_put_attr(&b, NL80211_ATTR_MAC, addr, ETH_ALEN);
  nl_put_u32(&b, NL80211_ATTR_KEY_TYPE, (u32)key_type);
  nl_put_u8(&b, NL80211_ATTR_KEY_IDX, (u8)key_id);
  nl_end_msg(&b, s);
  netlink_genl_multicast(GENL_NL80211_GRP_MLME, b.data, b.pos);
}

void cfg80211_ibss_joined(struct net_device *dev, const u8 *bssid,
                          struct ieee80211_channel *channel, gfp_t gfp) {
  (void)dev;
  (void)bssid;
  (void)channel;
  (void)gfp;
}

static void set_associated_bssid(struct net_device *dev, const u8 *bssid) {
  struct wireless_dev *wdev = dev ? dev->ieee80211_ptr : NULL;
  if (!wdev || (wdev->iftype != NL80211_IFTYPE_STATION &&
                wdev->iftype != NL80211_IFTYPE_P2P_CLIENT))
    return;

  unsigned long flags;
  spin_lock_irqsave(&cfg_lock, flags);
  wdev->connected = bssid != NULL;
  if (bssid)
    memcpy(wdev->u.client.connected_addr, bssid, ETH_ALEN);
  spin_unlock_irqrestore(&cfg_lock, flags);
}

void cfg80211_connect_done(struct net_device *dev,
                           struct cfg80211_connect_resp_params *params,
                           gfp_t gfp) {
  u8 buf[1024];
  struct nl_buf b = {.data = buf, .pos = 0, .cap = sizeof(buf)};

  (void)gfp;
  if (!params)
    return;
  if (dev && params->status == 0) {
    set_associated_bssid(dev, params->links[0].bssid);
    netif_carrier_on(dev);
  }

  size_t s = nl_begin_genl(&b, GENL_NL80211_FAMILY_ID, 0, 0, 0,
                           NL80211_CMD_CONNECT, 1);
  nl_put_u32(&b, NL80211_ATTR_WIPHY, 0);
  if (dev)
    nl_put_u32(&b, NL80211_ATTR_IFINDEX, (u32)dev->ifindex);
  nl_put_u16(&b, NL80211_ATTR_STATUS_CODE, params->status);
  if (params->links[0].bssid)
    nl_put_attr(&b, NL80211_ATTR_MAC, params->links[0].bssid, ETH_ALEN);
  if (params->req_ie && params->req_ie_len)
    nl_put_attr(&b, NL80211_ATTR_REQ_IE, params->req_ie, params->req_ie_len);
  if (params->resp_ie && params->resp_ie_len)
    nl_put_attr(&b, NL80211_ATTR_RESP_IE, params->resp_ie, params->resp_ie_len);
  nl_end_msg(&b, s);
  netlink_genl_multicast(GENL_NL80211_GRP_MLME, b.data, b.pos);
}

void cfg80211_roamed(struct net_device *dev, struct cfg80211_roam_info *info,
                     gfp_t gfp) {
  u8 buf[1024];
  struct nl_buf b = {.data = buf, .pos = 0, .cap = sizeof(buf)};

  (void)gfp;
  if (!info)
    return;
  set_associated_bssid(dev, info->links[0].bssid);
  size_t s = nl_begin_genl(&b, GENL_NL80211_FAMILY_ID, 0, 0, 0,
                           NL80211_CMD_ROAM, 1);
  nl_put_u32(&b, NL80211_ATTR_WIPHY, 0);
  if (dev)
    nl_put_u32(&b, NL80211_ATTR_IFINDEX, (u32)dev->ifindex);
  if (info->links[0].bssid)
    nl_put_attr(&b, NL80211_ATTR_MAC, info->links[0].bssid, ETH_ALEN);
  if (info->req_ie && info->req_ie_len)
    nl_put_attr(&b, NL80211_ATTR_REQ_IE, info->req_ie, info->req_ie_len);
  if (info->resp_ie && info->resp_ie_len)
    nl_put_attr(&b, NL80211_ATTR_RESP_IE, info->resp_ie, info->resp_ie_len);
  nl_end_msg(&b, s);
  netlink_genl_multicast(GENL_NL80211_GRP_MLME, b.data, b.pos);
}

void cfg80211_disconnected(struct net_device *dev, u16 reason, const u8 *ie,
                           size_t ie_len, bool locally_generated, gfp_t gfp) {
  u8 buf[512];
  struct nl_buf b = {.data = buf, .pos = 0, .cap = sizeof(buf)};

  (void)gfp;
  if (dev) {
    set_associated_bssid(dev, NULL);
    netif_carrier_off(dev);
  }
  size_t s = nl_begin_genl(&b, GENL_NL80211_FAMILY_ID, 0, 0, 0,
                           NL80211_CMD_DISCONNECT, 1);
  nl_put_u32(&b, NL80211_ATTR_WIPHY, 0);
  if (dev)
    nl_put_u32(&b, NL80211_ATTR_IFINDEX, (u32)dev->ifindex);
  nl_put_u16(&b, NL80211_ATTR_REASON_CODE, reason);
  if (locally_generated)
    nl_put_flag(&b, NL80211_ATTR_DISCONNECTED_BY_AP);
  if (ie && ie_len)
    nl_put_attr(&b, NL80211_ATTR_IE, ie, ie_len);
  nl_end_msg(&b, s);
  netlink_genl_multicast(GENL_NL80211_GRP_MLME, b.data, b.pos);
}

void cfg80211_gtk_rekey_notify(struct net_device *dev, const u8 *bssid,
                               const u8 *replay_ctr, gfp_t gfp) {
  (void)dev;
  (void)bssid;
  (void)replay_ctr;
  (void)gfp;
}

void cfg80211_report_wowlan_wakeup(struct wireless_dev *wdev,
                                   struct cfg80211_wowlan_wakeup *wakeup,
                                   gfp_t gfp) {
  (void)wdev;
  (void)wakeup;
  (void)gfp;
}

/* ── nl80211 Generic Netlink handlers ────────────────────────────────────── */

static int emit_ctrl_nlctrl(void *nsk, u32 pid, const struct nl_hdr_min *req,
                            bool multi) {
  u8 buf[256];
  struct nl_buf b = {.data = buf, .pos = 0, .cap = sizeof(buf)};
  size_t s = nl_begin_genl(&b, GENL_ID_CTRL, multi ? 2 : 0, req->nlmsg_seq, pid,
                           CTRL_CMD_NEWFAMILY, 2);
  nl_put_str(&b, CTRL_ATTR_FAMILY_NAME, "nlctrl");
  nl_put_u16(&b, CTRL_ATTR_FAMILY_ID, GENL_ID_CTRL);
  nl_put_u32(&b, CTRL_ATTR_VERSION, 2);
  nl_put_u32(&b, CTRL_ATTR_HDRSIZE, 0);
  nl_put_u32(&b, CTRL_ATTR_MAXATTR, CTRL_ATTR_MAX);
  nl_end_msg(&b, s);
  return netlink_genl_unicast(nsk, b.data, b.pos);
}

static int handle_ctrl_getfamily(void *nsk, u32 pid,
                                 const struct nl_hdr_min *req,
                                 const u8 *attrs, size_t alen) {
  bool dump = (req->nlmsg_flags & 0x300) != 0;
  const char *fname = NULL;
  if (!dump) {
    const struct nla_min *name_attr = nl_find_attr(attrs, alen, CTRL_ATTR_FAMILY_NAME);
    if (!name_attr)
      return -2; /* -ENOENT */
    fname = (const char *)nla_data_ptr(name_attr);
    if (strcmp(fname, "nlctrl") == 0) {
      int err = emit_ctrl_nlctrl(nsk, pid, req, false);
      if (!err && (req->nlmsg_flags & 4))
        nl_send_ack(nsk, req, 0);
      return err;
    }
    if (strcmp(fname, "nl80211") != 0)
      return -2;
  } else {
    int err = emit_ctrl_nlctrl(nsk, pid, req, true);
    if (err)
      return err;
  }

  u8 buf[1024];
  struct nl_buf b = {.data = buf, .pos = 0, .cap = sizeof(buf)};
  size_t s = nl_begin_genl(&b, GENL_ID_CTRL, dump ? 2 : 0, req->nlmsg_seq, pid,
                           CTRL_CMD_NEWFAMILY, 2);
  nl_put_str(&b, CTRL_ATTR_FAMILY_NAME, "nl80211");
  nl_put_u16(&b, CTRL_ATTR_FAMILY_ID, GENL_NL80211_FAMILY_ID);
  nl_put_u32(&b, CTRL_ATTR_VERSION, 1);
  nl_put_u32(&b, CTRL_ATTR_HDRSIZE, 0);
  nl_put_u32(&b, CTRL_ATTR_MAXATTR, NL80211_ATTR_MAX);

  size_t mcast = nl_nest_start(&b, CTRL_ATTR_MCAST_GROUPS);
  const struct {
    const char *name;
    u32 id;
  } grps[] = {
      {"config", GENL_NL80211_GRP_CONFIG},
      {"scan", GENL_NL80211_GRP_SCAN},
      {"regulatory", GENL_NL80211_GRP_REGULATORY},
      {"mlme", GENL_NL80211_GRP_MLME},
  };
  for (size_t i = 0; i < sizeof(grps) / sizeof(grps[0]); i++) {
    size_t g = nl_nest_start(&b, (u16)(i + 1));
    nl_put_u32(&b, CTRL_ATTR_MCAST_GRP_ID, grps[i].id);
    nl_put_str(&b, CTRL_ATTR_MCAST_GRP_NAME, grps[i].name);
    nl_nest_end(&b, g);
  }
  nl_nest_end(&b, mcast);

  size_t ops = nl_nest_start(&b, CTRL_ATTR_OPS);
  static const u32 cmds[] = {
      NL80211_CMD_GET_WIPHY, NL80211_CMD_GET_INTERFACE,
      NL80211_CMD_SET_INTERFACE, NL80211_CMD_NEW_KEY,
      NL80211_CMD_SET_KEY, NL80211_CMD_DEL_KEY,
      NL80211_CMD_GET_SCAN, NL80211_CMD_TRIGGER_SCAN,
      NL80211_CMD_CONNECT, NL80211_CMD_DISCONNECT,
      NL80211_CMD_GET_REG, NL80211_CMD_SET_POWER_SAVE,
      NL80211_CMD_GET_PROTOCOL_FEATURES,
  };
  for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
    size_t op = nl_nest_start(&b, (u16)(i + 1));
    nl_put_u32(&b, CTRL_ATTR_OP_ID, cmds[i]);
    nl_put_u32(&b, CTRL_ATTR_OP_FLAGS, 0x1F);
    nl_nest_end(&b, op);
  }
  nl_nest_end(&b, ops);
  nl_end_msg(&b, s);
  int err = netlink_genl_unicast(nsk, b.data, b.pos);
  if (!err) {
    if (dump)
      nl_send_done(nsk, req->nlmsg_seq, pid);
    else if (req->nlmsg_flags & 4)
      nl_send_ack(nsk, req, 0);
  }
  return err;
}

static void append_wiphy_bands(struct nl_buf *b, struct wiphy *wiphy) {
  size_t bands_nest = nl_nest_start(b, NL80211_ATTR_WIPHY_BANDS);
  for (enum nl80211_band band = 0; band < NUM_NL80211_BANDS; band++) {
    struct ieee80211_supported_band *sb = wiphy->bands[band];
    if (!sb)
      continue;
    size_t bnest = nl_nest_start(b, (u16)band);
    size_t freqs = nl_nest_start(b, NL80211_BAND_ATTR_FREQS);
    for (int i = 0; i < sb->n_channels; i++) {
      size_t fn = nl_nest_start(b, (u16)(i + 1));
      nl_put_u32(b, NL80211_FREQUENCY_ATTR_FREQ, sb->channels[i].center_freq);
      if (sb->channels[i].flags & IEEE80211_CHAN_DISABLED)
        nl_put_flag(b, NL80211_FREQUENCY_ATTR_DISABLED);
      if (sb->channels[i].flags & IEEE80211_CHAN_NO_IR)
        nl_put_flag(b, NL80211_FREQUENCY_ATTR_NO_IR);
      nl_put_u32(b, NL80211_FREQUENCY_ATTR_MAX_TX_POWER,
                 (u32)(sb->channels[i].max_power * 100));
      nl_nest_end(b, fn);
    }
    nl_nest_end(b, freqs);

    size_t rates = nl_nest_start(b, NL80211_BAND_ATTR_RATES);
    for (int i = 0; i < sb->n_bitrates; i++) {
      size_t rn = nl_nest_start(b, (u16)(i + 1));
      nl_put_u32(b, NL80211_BITRATE_ATTR_RATE, sb->bitrates[i].bitrate);
      nl_nest_end(b, rn);
    }
    nl_nest_end(b, rates);
    nl_nest_end(b, bnest);
  }
  nl_nest_end(b, bands_nest);
}

static int handle_get_wiphy(void *nsk, u32 pid, const struct nl_hdr_min *req,
                            struct kpi_wiphy_slot *slot) {
  u8 *buf = kmalloc(4096, GFP_KERNEL);
  if (!buf)
    return -ENOMEM;
  struct nl_buf b = {.data = buf, .pos = 0, .cap = 4096};
  bool dump = (req->nlmsg_flags & 0x300) != 0;
  size_t s = nl_begin_genl(&b, GENL_NL80211_FAMILY_ID, dump ? 2 : 0,
                           req->nlmsg_seq, pid, NL80211_CMD_NEW_WIPHY, 1);
  nl_put_u32(&b, NL80211_ATTR_WIPHY, 0);
  nl_put_str(&b, NL80211_ATTR_WIPHY_NAME,
             dev_name(&slot->wiphy->dev) ? dev_name(&slot->wiphy->dev) : "phy0");
  nl_put_u8(&b, NL80211_ATTR_MAX_NUM_SCAN_SSIDS,
            slot->wiphy->max_scan_ssids ? slot->wiphy->max_scan_ssids : 4);
  nl_put_u16(&b, NL80211_ATTR_MAX_SCAN_IE_LEN,
             slot->wiphy->max_scan_ie_len ? slot->wiphy->max_scan_ie_len : 512);
  nl_put_u32(&b, NL80211_ATTR_FEATURE_FLAGS, slot->wiphy->features);

  static const u32 ciphers[] = {0x000FAC01, 0x000FAC05, 0x000FAC02, 0x000FAC04};
  nl_put_attr(&b, NL80211_ATTR_CIPHER_SUITES, ciphers, sizeof(ciphers));

  size_t iftypes = nl_nest_start(&b, NL80211_ATTR_SUPPORTED_IFTYPES);
  nl_put_flag(&b, NL80211_IFTYPE_STATION);
  nl_put_flag(&b, NL80211_IFTYPE_ADHOC);
  nl_nest_end(&b, iftypes);

  static const u32 sup_cmds[] = {
      NL80211_CMD_GET_WIPHY, NL80211_CMD_GET_INTERFACE,
      NL80211_CMD_SET_INTERFACE, NL80211_CMD_NEW_KEY,
      NL80211_CMD_SET_KEY, NL80211_CMD_DEL_KEY,
      NL80211_CMD_GET_SCAN, NL80211_CMD_TRIGGER_SCAN,
      NL80211_CMD_CONNECT, NL80211_CMD_DISCONNECT,
      NL80211_CMD_GET_REG, NL80211_CMD_SET_POWER_SAVE,
  };
  size_t cmds_nest = nl_nest_start(&b, NL80211_ATTR_SUPPORTED_COMMANDS);
  for (size_t i = 0; i < sizeof(sup_cmds) / sizeof(sup_cmds[0]); i++)
    nl_put_u32(&b, (u16)(i + 1), sup_cmds[i]);
  nl_nest_end(&b, cmds_nest);

  append_wiphy_bands(&b, slot->wiphy);
  nl_end_msg(&b, s);

  int err = netlink_genl_unicast(nsk, b.data, b.pos);
  kfree(buf);
  if (!err) {
    if (dump)
      nl_send_done(nsk, req->nlmsg_seq, pid);
    else if (req->nlmsg_flags & 4)
      nl_send_ack(nsk, req, 0);
  }
  return err;
}

static int handle_get_interface(void *nsk, u32 pid,
                                const struct nl_hdr_min *req,
                                struct kpi_wiphy_slot *slot) {
  struct net_device *dev = find_netdev_for_wiphy(slot->wiphy);
  bool dump = (req->nlmsg_flags & 0x300) != 0;
  if (!dev) {
    if (dump) {
      nl_send_done(nsk, req->nlmsg_seq, pid);
      return 0;
    }
    return -ENODEV;
  }

  u8 buf[512];
  struct nl_buf b = {.data = buf, .pos = 0, .cap = sizeof(buf)};
  size_t s = nl_begin_genl(&b, GENL_NL80211_FAMILY_ID, dump ? 2 : 0,
                           req->nlmsg_seq, pid, NL80211_CMD_NEW_INTERFACE, 1);
  nl_put_u32(&b, NL80211_ATTR_WIPHY, 0);
  nl_put_u32(&b, NL80211_ATTR_IFINDEX, (u32)dev->ifindex);
  nl_put_str(&b, NL80211_ATTR_IFNAME, dev->name);
  nl_put_u32(&b, NL80211_ATTR_IFTYPE,
             dev->ieee80211_ptr ? (u32)dev->ieee80211_ptr->iftype
                                : NL80211_IFTYPE_STATION);
  nl_put_u64(&b, NL80211_ATTR_WDEV, 1);
  nl_put_attr(&b, NL80211_ATTR_MAC, dev->dev_addr, ETH_ALEN);
  nl_end_msg(&b, s);

  int err = netlink_genl_unicast(nsk, b.data, b.pos);
  if (!err) {
    if (dump)
      nl_send_done(nsk, req->nlmsg_seq, pid);
    else if (req->nlmsg_flags & 4)
      nl_send_ack(nsk, req, 0);
  }
  return err;
}

static int handle_trigger_scan(void *nsk, const struct nl_hdr_min *req,
                               const u8 *attrs, size_t alen,
                               struct kpi_wiphy_slot *slot) {
  struct net_device *dev = find_netdev_for_wiphy(slot->wiphy);
  if (!dev || !dev->ieee80211_ptr || !slot->ops || !slot->ops->scan)
    return -EOPNOTSUPP;

  /* Count channels across bands */
  int n_chans = 0;
  for (enum nl80211_band band = 0; band < NUM_NL80211_BANDS; band++) {
    if (slot->wiphy->bands[band])
      n_chans += slot->wiphy->bands[band]->n_channels;
  }
  if (n_chans <= 0)
    return -EINVAL;

  const struct nla_min *ssids_attr = nl_find_attr(attrs, alen, NL80211_ATTR_SCAN_SSIDS);
  int n_ssids = 0;
  if (ssids_attr) {
    const u8 *p = (const u8 *)nla_data_ptr(ssids_attr);
    size_t rem = nla_payload_len(ssids_attr);
    size_t off = 0;
    while (off + sizeof(struct nla_min) <= rem) {
      const struct nla_min *a = (const struct nla_min *)(p + off);
      if (a->nla_len < sizeof(struct nla_min) || off + a->nla_len > rem)
        break;
      n_ssids++;
      off += NL_ALIGN4(a->nla_len);
    }
  }

  const struct nla_min *ie_attr = nl_find_attr(attrs, alen, NL80211_ATTR_IE);
  size_t ie_len = ie_attr ? nla_payload_len(ie_attr) : 0;

  size_t alloc_sz = sizeof(struct cfg80211_scan_request) +
                    (size_t)n_chans * sizeof(struct ieee80211_channel *) +
                    (size_t)n_ssids * sizeof(struct cfg80211_ssid) + ie_len;
  struct cfg80211_scan_request *sreq = kzalloc(alloc_sz, GFP_KERNEL);
  if (!sreq)
    return -ENOMEM;

  sreq->wiphy = slot->wiphy;
  sreq->wdev = dev->ieee80211_ptr;
  sreq->n_channels = (u32)n_chans;
  int idx = 0;
  for (enum nl80211_band band = 0; band < NUM_NL80211_BANDS; band++) {
    struct ieee80211_supported_band *sb = slot->wiphy->bands[band];
    if (!sb)
      continue;
    for (int i = 0; i < sb->n_channels; i++)
      sreq->channels[idx++] = &sb->channels[i];
  }

  u8 *tail = (u8 *)&sreq->channels[n_chans];
  if (n_ssids > 0 && ssids_attr) {
    sreq->ssids = (struct cfg80211_ssid *)tail;
    sreq->n_ssids = n_ssids;
    const u8 *p = (const u8 *)nla_data_ptr(ssids_attr);
    size_t rem = nla_payload_len(ssids_attr);
    size_t off = 0;
    int si = 0;
    while (off + sizeof(struct nla_min) <= rem && si < n_ssids) {
      const struct nla_min *a = (const struct nla_min *)(p + off);
      if (a->nla_len < sizeof(struct nla_min) || off + a->nla_len > rem)
        break;
      size_t sl = nla_payload_len(a);
      if (sl > IEEE80211_MAX_SSID_LEN)
        sl = IEEE80211_MAX_SSID_LEN;
      memcpy(sreq->ssids[si].ssid, nla_data_ptr(a), sl);
      sreq->ssids[si].ssid_len = (u8)sl;
      si++;
      off += NL_ALIGN4(a->nla_len);
    }
    tail += (size_t)n_ssids * sizeof(struct cfg80211_ssid);
  }
  if (ie_len && ie_attr) {
    sreq->ie = tail;
    sreq->ie_len = ie_len;
    memcpy((void *)sreq->ie, nla_data_ptr(ie_attr), ie_len);
  }

  unsigned long flags;
  spin_lock_irqsave(&cfg_lock, flags);
  if (slot->active_scan) {
    spin_unlock_irqrestore(&cfg_lock, flags);
    kfree(sreq);
    return -EBUSY;
  }
  slot->active_scan = sreq;
  spin_unlock_irqrestore(&cfg_lock, flags);

  int ret = slot->ops->scan(slot->wiphy, sreq);
  if (ret) {
    spin_lock_irqsave(&cfg_lock, flags);
    bool owned = slot->active_scan == sreq;
    if (owned)
      slot->active_scan = NULL;
    spin_unlock_irqrestore(&cfg_lock, flags);
    if (owned)
      kfree(sreq);
    return ret;
  }
  if (req->nlmsg_flags & 4 /* NLM_F_ACK */)
    nl_send_ack(nsk, req, 0);
  return 0;
}

static int handle_get_scan(void *nsk, u32 pid, const struct nl_hdr_min *req,
                           struct kpi_wiphy_slot *slot) {
  struct net_device *dev = find_netdev_for_wiphy(slot->wiphy);
  struct wireless_dev *wdev = dev ? dev->ieee80211_ptr : NULL;
  u8 *buf = kmalloc(2048, GFP_KERNEL);
  if (!buf)
    return -ENOMEM;

  unsigned long flags;
  spin_lock_irqsave(&cfg_lock, flags);
  for (int i = 0; i < MAX_KPI_BSS; i++) {
    struct kpi_bss_entry *e = &bss_cache[i];
    if (!e->used || e->wiphy != slot->wiphy)
      continue;
    struct nl_buf b = {.data = buf, .pos = 0, .cap = 2048};
    size_t s = nl_begin_genl(&b, GENL_NL80211_FAMILY_ID, 2 /* NLM_F_MULTI */,
                             req->nlmsg_seq, pid, NL80211_CMD_NEW_SCAN_RESULTS,
                             1);
    nl_put_u32(&b, NL80211_ATTR_WIPHY, 0);
    if (dev)
      nl_put_u32(&b, NL80211_ATTR_IFINDEX, (u32)dev->ifindex);
    size_t bss = nl_nest_start(&b, NL80211_ATTR_BSS);
    nl_put_attr(&b, NL80211_BSS_BSSID, e->bssid, ETH_ALEN);
    if (e->channel)
      nl_put_u32(&b, NL80211_BSS_FREQUENCY, e->channel->center_freq);
    nl_put_u64(&b, NL80211_BSS_TSF, e->tsf);
    nl_put_u16(&b, NL80211_BSS_BEACON_INTERVAL, e->beacon_interval);
    nl_put_u16(&b, NL80211_BSS_CAPABILITY, e->capability);
    nl_put_u32(&b, NL80211_BSS_SIGNAL_MBM, (u32)e->signal_mbm);
    if (e->ies.len)
      nl_put_attr(&b, NL80211_BSS_INFORMATION_ELEMENTS, e->ies.data,
                  e->ies.len);
    if (wdev && wdev->connected &&
        !memcmp(wdev->u.client.connected_addr, e->bssid, ETH_ALEN))
      nl_put_u32(&b, NL80211_BSS_STATUS, NL80211_BSS_STATUS_ASSOCIATED);
    nl_nest_end(&b, bss);
    nl_end_msg(&b, s);
    netlink_genl_unicast(nsk, b.data, b.pos);
  }
  spin_unlock_irqrestore(&cfg_lock, flags);
  kfree(buf);
  nl_send_done(nsk, req->nlmsg_seq, pid);
  return 0;
}

static int set_power_mgmt(struct kpi_wiphy_slot *slot, struct net_device *dev,
                          bool enabled) {
  if (!dev || !slot->ops || !slot->ops->set_power_mgmt)
    return -EOPNOTSUPP;

  wiphy_lock(slot->wiphy);
  int ret = slot->ops->set_power_mgmt(slot->wiphy, dev, enabled, -1);
  if (!ret)
    slot->power_mgmt_configured = true;
  wiphy_unlock(slot->wiphy);
  return ret;
}

static int handle_connect(void *nsk, const struct nl_hdr_min *req,
                          const u8 *attrs, size_t alen,
                          struct kpi_wiphy_slot *slot) {
  struct net_device *dev = find_netdev_for_wiphy(slot->wiphy);
  if (!dev || !slot->ops || !slot->ops->connect)
    return -EOPNOTSUPP;

  struct cfg80211_connect_params sme;
  memset(&sme, 0, sizeof(sme));

  const struct nla_min *a;
  if ((a = nl_find_attr(attrs, alen, NL80211_ATTR_SSID))) {
    sme.ssid = (const u8 *)nla_data_ptr(a);
    sme.ssid_len = nla_payload_len(a);
  }
  if ((a = nl_find_attr(attrs, alen, NL80211_ATTR_MAC)) &&
      nla_payload_len(a) >= ETH_ALEN) {
    sme.bssid = (const u8 *)nla_data_ptr(a);
  }
  if ((a = nl_find_attr(attrs, alen, NL80211_ATTR_WIPHY_FREQ)) &&
      nla_payload_len(a) >= 4) {
    u32 freq = *(const u32 *)nla_data_ptr(a);
    sme.channel = ieee80211_get_channel(slot->wiphy, freq);
  }
  if ((a = nl_find_attr(attrs, alen, NL80211_ATTR_AUTH_TYPE)) &&
      nla_payload_len(a) >= 4) {
    sme.auth_type = *(const u32 *)nla_data_ptr(a);
  }
  if ((a = nl_find_attr(attrs, alen, NL80211_ATTR_WPA_VERSIONS)) &&
      nla_payload_len(a) >= 4) {
    sme.crypto.wpa_versions = *(const u32 *)nla_data_ptr(a);
  }
  if ((a = nl_find_attr(attrs, alen, NL80211_ATTR_CIPHER_SUITES_PAIRWISE))) {
    size_t n = nla_payload_len(a) / sizeof(u32);
    if (n > NL80211_MAX_NR_CIPHER_SUITES)
      n = NL80211_MAX_NR_CIPHER_SUITES;
    sme.crypto.n_ciphers_pairwise = (int)n;
    memcpy(sme.crypto.ciphers_pairwise, nla_data_ptr(a), n * sizeof(u32));
  }
  if ((a = nl_find_attr(attrs, alen, NL80211_ATTR_CIPHER_SUITE_GROUP)) &&
      nla_payload_len(a) >= 4) {
    sme.crypto.cipher_group = *(const u32 *)nla_data_ptr(a);
  }
  if ((a = nl_find_attr(attrs, alen, NL80211_ATTR_AKM_SUITES))) {
    size_t n = nla_payload_len(a) / sizeof(u32);
    if (n > NL80211_MAX_NR_AKM_SUITES)
      n = NL80211_MAX_NR_AKM_SUITES;
    sme.crypto.n_akm_suites = (int)n;
    memcpy(sme.crypto.akm_suites, nla_data_ptr(a), n * sizeof(u32));
  }
  if ((a = nl_find_attr(attrs, alen, NL80211_ATTR_IE))) {
    sme.ie = (const u8 *)nla_data_ptr(a);
    sme.ie_len = nla_payload_len(a);
  }
  if (nl_find_attr(attrs, alen, NL80211_ATTR_PRIVACY))
    sme.privacy = true;

  /* This bridge has no cfg80211 NETDEV_UP notifier to apply the default. */
  if (slot->ops->set_power_mgmt) {
    wiphy_lock(slot->wiphy);
    if (!slot->power_mgmt_configured) {
      bool enabled = (slot->wiphy->flags & WIPHY_FLAG_PS_ON_BY_DEFAULT) != 0;
      int err = slot->ops->set_power_mgmt(slot->wiphy, dev, enabled, -1);
      if (!err)
        slot->power_mgmt_configured = true;
      else
        pr_warn("linuxkpi-cfg80211: could not set initial power save: %d\n", err);
    }
    wiphy_unlock(slot->wiphy);
  }

  int ret = slot->ops->connect(slot->wiphy, dev, &sme);
  if (ret)
    return ret;
  if (req->nlmsg_flags & 4)
    nl_send_ack(nsk, req, 0);
  return 0;
}

static int handle_key_cmd(void *nsk, const struct nl_hdr_min *req, u8 cmd,
                          const u8 *attrs, size_t alen,
                          struct kpi_wiphy_slot *slot) {
  struct net_device *dev = find_netdev_for_wiphy(slot->wiphy);
  if (!dev || !slot->ops)
    return -EOPNOTSUPP;

  const struct nla_min *nested = nl_find_attr(attrs, alen, NL80211_ATTR_KEY);
  const u8 *key_attrs = nested ? nla_data_ptr(nested) : attrs;
  size_t key_alen = nested ? nla_payload_len(nested) : alen;
  const struct nla_min *a;
  bool pairwise = false;
  const u8 *mac = NULL;
  struct key_params params = {};

  a = nl_find_attr(key_attrs, key_alen,
                   nested ? NL80211_KEY_IDX : NL80211_ATTR_KEY_IDX);
  if (!a || nla_payload_len(a) != sizeof(u8))
    return -EINVAL;
  u8 key_idx = *(const u8 *)nla_data_ptr(a);

  a = nl_find_attr(attrs, alen, NL80211_ATTR_MAC);
  if (a) {
    if (nla_payload_len(a) != ETH_ALEN)
      return -EINVAL;
    mac = nla_data_ptr(a);
    pairwise = true;
  }
  a = nl_find_attr(key_attrs, key_alen,
                   nested ? NL80211_KEY_TYPE : NL80211_ATTR_KEY_TYPE);
  if (a) {
    if (nla_payload_len(a) != sizeof(u32))
      return -EINVAL;
    u32 type = *(const u32 *)nla_data_ptr(a);
    if (type != NL80211_KEYTYPE_GROUP && type != NL80211_KEYTYPE_PAIRWISE)
      return -EINVAL;
    pairwise = type == NL80211_KEYTYPE_PAIRWISE;
  }
  if (nested) {
    a = nl_find_attr(key_attrs, key_alen, NL80211_KEY_MODE);
    if (a && (nla_payload_len(a) != sizeof(u8) ||
              *(const u8 *)nla_data_ptr(a) != NL80211_KEY_RX_TX))
      return -EOPNOTSUPP;
  }

  int ret = 0;
  if (cmd == NL80211_CMD_NEW_KEY) {
    if (!slot->ops->add_key)
      return -EOPNOTSUPP;
    a = nl_find_attr(key_attrs, key_alen,
                     nested ? NL80211_KEY_DATA : NL80211_ATTR_KEY_DATA);
    if (!a || !nla_payload_len(a))
      return -EINVAL;
    params.key = nla_data_ptr(a);
    params.key_len = (int)nla_payload_len(a);

    a = nl_find_attr(key_attrs, key_alen,
                     nested ? NL80211_KEY_CIPHER : NL80211_ATTR_KEY_CIPHER);
    if (!a || nla_payload_len(a) != sizeof(u32))
      return -EINVAL;
    params.cipher = *(const u32 *)nla_data_ptr(a);

    a = nl_find_attr(key_attrs, key_alen,
                     nested ? NL80211_KEY_SEQ : NL80211_ATTR_KEY_SEQ);
    if (a) {
      /* wl reads a six-byte receive sequence counter. */
      if (nla_payload_len(a) != 6)
        return -EINVAL;
      params.seq = nla_data_ptr(a);
      params.seq_len = 6;
    }
    ret = slot->ops->add_key(slot->wiphy, dev, -1, key_idx, pairwise, mac,
                             &params);
  } else if (cmd == NL80211_CMD_SET_KEY) {
    if (nl_find_attr(key_attrs, key_alen,
                     nested ? NL80211_KEY_DEFAULT_MGMT
                            : NL80211_ATTR_KEY_DEFAULT_MGMT)) {
      if (!slot->ops->set_default_mgmt_key)
        return -EOPNOTSUPP;
      ret = slot->ops->set_default_mgmt_key(slot->wiphy, dev, -1, key_idx);
    } else {
      if (!slot->ops->set_default_key ||
          (nested && nl_find_attr(key_attrs, key_alen, NL80211_KEY_DEFAULT_BEACON)))
        return -EOPNOTSUPP;
      bool unicast = true;
      bool multicast = true;
      a = nl_find_attr(key_attrs, key_alen,
                       nested ? NL80211_KEY_DEFAULT_TYPES
                              : NL80211_ATTR_KEY_DEFAULT_TYPES);
      if (a) {
        unicast = nl_find_attr(nla_data_ptr(a), nla_payload_len(a),
                               NL80211_KEY_DEFAULT_TYPE_UNICAST) != NULL;
        multicast = nl_find_attr(nla_data_ptr(a), nla_payload_len(a),
                                 NL80211_KEY_DEFAULT_TYPE_MULTICAST) != NULL;
      }
      ret = slot->ops->set_default_key(slot->wiphy, dev, -1, key_idx,
                                       unicast, multicast);
    }
  } else if (cmd == NL80211_CMD_DEL_KEY) {
    if (!slot->ops->del_key)
      return -EOPNOTSUPP;
    ret = slot->ops->del_key(slot->wiphy, dev, -1, key_idx, pairwise, mac);
  }
  if (ret)
    return ret;
  if (req->nlmsg_flags & 4)
    nl_send_ack(nsk, req, 0);
  return 0;
}

static int cfg80211_nl80211_rx(void *nsk, uint32_t portid, const void *msg,
                               size_t len) {
  if (!msg || len < sizeof(struct nl_hdr_min) + sizeof(struct genl_hdr_min))
    return -EINVAL;

  const struct nl_hdr_min *req = (const struct nl_hdr_min *)msg;
  const struct genl_hdr_min *gh = (const struct genl_hdr_min *)(req + 1);
  const u8 *attrs = (const u8 *)(gh + 1);
  size_t hdr_sz = sizeof(*req) + sizeof(*gh);
  size_t alen = req->nlmsg_len > hdr_sz ? req->nlmsg_len - hdr_sz : 0;

  if (req->nlmsg_type == GENL_ID_CTRL) {
    if (gh->cmd == CTRL_CMD_GETFAMILY)
      return handle_ctrl_getfamily(nsk, portid, req, attrs, alen);
    return -EOPNOTSUPP;
  }

  if (req->nlmsg_type != GENL_NL80211_FAMILY_ID)
    return -EOPNOTSUPP;

  if (gh->cmd == NL80211_CMD_GET_PROTOCOL_FEATURES) {
    u8 buf[128];
    struct nl_buf b = {.data = buf, .pos = 0, .cap = sizeof(buf)};
    size_t s = nl_begin_genl(&b, GENL_NL80211_FAMILY_ID, 0, req->nlmsg_seq,
                             portid, NL80211_CMD_GET_PROTOCOL_FEATURES, 1);
    nl_put_u32(&b, NL80211_ATTR_PROTOCOL_FEATURES, 0);
    nl_end_msg(&b, s);
    int err = netlink_genl_unicast(nsk, b.data, b.pos);
    if (!err && (req->nlmsg_flags & 4))
      nl_send_ack(nsk, req, 0);
    return err;
  }

  struct kpi_wiphy_slot *slot = find_wiphy_slot(0);
  if (!slot)
    return -ENODEV;

  int rc = -EOPNOTSUPP;
  switch (gh->cmd) {
  case NL80211_CMD_GET_WIPHY:
    rc = handle_get_wiphy(nsk, portid, req, slot);
    break;
  case NL80211_CMD_GET_INTERFACE:
    rc = handle_get_interface(nsk, portid, req, slot);
    break;
  case NL80211_CMD_SET_INTERFACE: {
    struct net_device *dev = find_netdev_for_wiphy(slot->wiphy);
    const struct nla_min *t = nl_find_attr(attrs, alen, NL80211_ATTR_IFTYPE);
    enum nl80211_iftype iftype =
        (t && nla_payload_len(t) >= 4)
            ? (enum nl80211_iftype)(*(const u32 *)nla_data_ptr(t))
            : NL80211_IFTYPE_STATION;
    int ret = 0;
    if (dev && slot->ops && slot->ops->change_virtual_intf)
      ret = slot->ops->change_virtual_intf(slot->wiphy, dev, iftype, NULL);
    if (ret) {
      rc = ret;
      break;
    }
    if (req->nlmsg_flags & 4)
      nl_send_ack(nsk, req, 0);
    rc = 0;
    break;
  }
  case NL80211_CMD_GET_REG: {
    u8 buf[256];
    struct nl_buf b = {.data = buf, .pos = 0, .cap = sizeof(buf)};
    size_t s = nl_begin_genl(&b, GENL_NL80211_FAMILY_ID, 0, req->nlmsg_seq,
                             portid, NL80211_CMD_GET_REG, 1);
    nl_put_str(&b, NL80211_ATTR_REG_ALPHA2, "00");
    size_t rules = nl_nest_start(&b, NL80211_ATTR_REG_RULES);
    size_t r1 = nl_nest_start(&b, 1);
    nl_put_u32(&b, NL80211_ATTR_FREQ_RANGE_START, 2402000);
    nl_put_u32(&b, NL80211_ATTR_FREQ_RANGE_END, 2482000);
    nl_put_u32(&b, NL80211_ATTR_FREQ_RANGE_MAX_BW, 40000);
    nl_put_u32(&b, NL80211_ATTR_POWER_RULE_MAX_EIRP, 2000);
    nl_nest_end(&b, r1);
    nl_nest_end(&b, rules);
    nl_end_msg(&b, s);
    rc = netlink_genl_unicast(nsk, b.data, b.pos);
    if (!rc && (req->nlmsg_flags & 4))
      nl_send_ack(nsk, req, 0);
    break;
  }
  case NL80211_CMD_TRIGGER_SCAN:
    rc = handle_trigger_scan(nsk, req, attrs, alen, slot);
    break;
  case NL80211_CMD_GET_SCAN:
    rc = handle_get_scan(nsk, portid, req, slot);
    break;
  case NL80211_CMD_CONNECT:
    rc = handle_connect(nsk, req, attrs, alen, slot);
    break;
  case NL80211_CMD_DISCONNECT: {
    struct net_device *dev = find_netdev_for_wiphy(slot->wiphy);
    const struct nla_min *r = nl_find_attr(attrs, alen, NL80211_ATTR_REASON_CODE);
    u16 reason = (r && nla_payload_len(r) >= 2) ? *(const u16 *)nla_data_ptr(r) : 3;
    int ret = 0;
    if (dev && slot->ops && slot->ops->disconnect)
      ret = slot->ops->disconnect(slot->wiphy, dev, reason);
    if (ret) {
      rc = ret;
      break;
    }
    if (req->nlmsg_flags & 4)
      nl_send_ack(nsk, req, 0);
    rc = 0;
    break;
  }
  case NL80211_CMD_NEW_KEY:
  case NL80211_CMD_SET_KEY:
  case NL80211_CMD_DEL_KEY:
    rc = handle_key_cmd(nsk, req, gh->cmd, attrs, alen, slot);
    break;
  case NL80211_CMD_SET_POWER_SAVE: {
    const struct nla_min *a = nl_find_attr(attrs, alen, NL80211_ATTR_PS_STATE);
    if (!a || nla_payload_len(a) != sizeof(u32)) {
      rc = -EINVAL;
      break;
    }
    u32 state = *(const u32 *)nla_data_ptr(a);
    if (state != NL80211_PS_DISABLED && state != NL80211_PS_ENABLED) {
      rc = -EINVAL;
      break;
    }
    rc = set_power_mgmt(slot, find_netdev_for_wiphy(slot->wiphy),
                        state == NL80211_PS_ENABLED);
    if (!rc && (req->nlmsg_flags & 4))
      nl_send_ack(nsk, req, 0);
    break;
  }
  case NL80211_CMD_SET_PMKSA:
  case NL80211_CMD_DEL_PMKSA:
  case NL80211_CMD_FLUSH_PMKSA:
    if (req->nlmsg_flags & 4)
      nl_send_ack(nsk, req, 0);
    rc = 0;
    break;
  default:
    rc = -EOPNOTSUPP;
    break;
  }
  pr_info("linuxkpi-nl80211: cmd=%u flags=0x%x -> %d\n", gh->cmd,
          req->nlmsg_flags, rc);
  return rc;
}
