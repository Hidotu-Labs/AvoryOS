#include "cfg80211_internal.h"

/* AvoryOS LinuxKPI cfg80211/wiphy + nl80211 bridge for LINUXKPI_NET_FRONTEND.
 * Connects wiphy/cfg80211_ops drivers (such as Broadcom wl) to userspace
 * wpa_supplicant/iw over NETLINK_GENERIC (nl80211). */

struct net init_net;

DEFINE_SPINLOCK(cfg_lock);
struct kpi_wiphy_slot wiphy_slots[MAX_KPI_WIPHYS];
struct kpi_bss_entry bss_cache[MAX_KPI_BSS];
static bool nl80211_registered;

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

size_t nl_begin_genl(struct nl_buf *b, u16 type, u16 flags, u32 seq,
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

void nl_put_attr(struct nl_buf *b, u16 type, const void *val,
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
