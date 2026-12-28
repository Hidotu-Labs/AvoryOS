#include "cfg80211_internal.h"

static struct kpi_wiphy_slot *find_wiphy_slot(u32 idx) {
  if (idx < MAX_KPI_WIPHYS && wiphy_slots[idx].used)
    return &wiphy_slots[idx];
  for (int i = 0; i < MAX_KPI_WIPHYS; i++) {
    if (wiphy_slots[i].used)
      return &wiphy_slots[i];
  }
  return NULL;
}

static void nl_put_u64(struct nl_buf *b, u16 type, u64 v) {
  nl_put_attr(b, type, &v, sizeof(v));
}

static size_t nla_payload_len(const struct nla_min *a) {
  return a->nla_len > sizeof(struct nla_min)
             ? (size_t)(a->nla_len - sizeof(struct nla_min))
             : 0;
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

int cfg80211_nl80211_rx(void *nsk, uint32_t portid, const void *msg,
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
