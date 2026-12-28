#include "cfg80211_internal.h"

static void nl_put_u8(struct nl_buf *b, u16 type, u8 v) {
  nl_put_attr(b, type, &v, sizeof(v));
}

static void nl_put_flag(struct nl_buf *b, u16 type) {
  nl_put_attr(b, type, NULL, 0);
}

size_t nl_nest_start(struct nl_buf *b, u16 type) {
  size_t off = b->pos;
  if (b->pos + sizeof(struct nla_min) > b->cap)
    return (size_t)-1;
  struct nla_min *a = (struct nla_min *)(b->data + b->pos);
  a->nla_len = sizeof(struct nla_min);
  a->nla_type = type;
  b->pos += sizeof(struct nla_min);
  return off;
}

const struct nla_min *nl_find_attr(const u8 *attrs, size_t len,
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

void nl_send_ack(void *nsk, const struct nl_hdr_min *req, int err) {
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

void nl_send_done(void *nsk, u32 seq, u32 pid) {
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

int handle_ctrl_getfamily(void *nsk, u32 pid,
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

int handle_get_wiphy(void *nsk, u32 pid, const struct nl_hdr_min *req,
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
