#include "net_frontend_internal.h"

static struct frontend_napi *find_polling_napi_locked(struct net_device *dev,
                                                      void *thread) {
  if (!dev || !thread)
    return NULL;
  for (unsigned i = 0; i < FRONTEND_NAPI_SLOTS; i++)
    if (net_frontend_napis[i].used && !net_frontend_napis[i].removing && net_frontend_napis[i].dev == dev &&
        __atomic_load_n(&net_frontend_napis[i].poll_thread, __ATOMIC_ACQUIRE) == thread)
      return &net_frontend_napis[i];
  return NULL;
}

static struct frontend_napi *frontend_napi_get(struct napi_struct *napi) {
  unsigned long irq_flags;
  spin_lock_irqsave(&frontend_lock, irq_flags);
  struct frontend_napi *entry = find_napi_locked(napi);
  if (entry)
    __atomic_add_fetch(&entry->references, 1, __ATOMIC_RELAXED);
  spin_unlock_irqrestore(&frontend_lock, irq_flags);
  return entry;
}

void napi_disable(struct napi_struct *napi) {
  if (!napi)
    return;
  unsigned long irq_flags;
  spin_lock_irqsave(&frontend_lock, irq_flags);
  set_bit(NAPI_STATE_DISABLE, &napi->state);
  spin_unlock_irqrestore(&frontend_lock, irq_flags);
  struct frontend_napi *entry = frontend_napi_get(napi);
  if (entry) {
    hrtimer_cancel(&entry->defer_timer);
    entry->defer_hard_irqs_count = 0;
  }
  struct linuxkpi_native_napi *native = entry ? entry->native : NULL;
  if (native)
    linuxkpi_native_napi_disable(native);
  if (entry)
    hrtimer_cancel(&entry->defer_timer);
  clear_bit(NAPI_STATE_SCHED, &napi->state);
  clear_bit(NAPI_STATE_MISSED, &napi->state);
  frontend_napi_put(entry);
}

gro_result_t gro_receive_skb(struct gro_node *gro, struct sk_buff *skb) {
  (void)gro;
  if (!skb)
    return GRO_NORMAL;
  netif_receive_skb(skb);
  return GRO_NORMAL;
}

int netif_receive_skb(struct sk_buff *skb) {
  if (!skb)
    return -EINVAL;
  struct net_device *dev = skb->dev;
  unsigned char *mac = skb_mac_header_was_set(skb) ? skb_mac_header(skb)
                                                   : skb->data;
  unsigned char *tail = skb_tail_pointer(skb);
  if (tail < mac) {
    kfree_skb(skb);
    return -EINVAL;
  }
  unsigned long frame_len = (unsigned long)(tail - mac);

  void *self = linuxkpi_current_thread();
  unsigned long irq_flags;
  spin_lock_irqsave(&frontend_lock, irq_flags);
  struct frontend_netdev *entry = find_netdev_locked(dev);
  struct linuxkpi_native_net *native = entry ? entry->native : NULL;
  if (!entry || !native) {
    spin_unlock_irqrestore(&frontend_lock, irq_flags);
    kfree_skb(skb);
    return -ENODEV;
  }
  struct frontend_napi *napi_entry = find_polling_napi_locked(dev, self);
  if (napi_entry) {
    if (napi_entry->rx_batch_count == 0) {
      napi_entry->rx_batch_netdev = entry;
      napi_entry->rx_batch_native = native;
      __atomic_add_fetch(&entry->rx_inflight, 1, __ATOMIC_ACQUIRE);
    } else if (napi_entry->rx_batch_netdev != entry) {
      spin_unlock_irqrestore(&frontend_lock, irq_flags);
      frontend_napi_flush_rx(napi_entry);
      spin_lock_irqsave(&frontend_lock, irq_flags);
      entry = find_netdev_locked(dev);
      native = entry ? entry->native : NULL;
      if (!entry || !native) {
        spin_unlock_irqrestore(&frontend_lock, irq_flags);
        kfree_skb(skb);
        return -ENODEV;
      }
      napi_entry->rx_batch_netdev = entry;
      napi_entry->rx_batch_native = native;
      __atomic_add_fetch(&entry->rx_inflight, 1, __ATOMIC_ACQUIRE);
    }
    unsigned int idx = napi_entry->rx_batch_count++;
    napi_entry->rx_batch_skbs[idx] = skb;
    napi_entry->rx_batch_frames[idx].data = mac;
    napi_entry->rx_batch_frames[idx].length = frame_len;
    bool full = napi_entry->rx_batch_count == LINUXKPI_NATIVE_RX_BATCH_MAX;
    spin_unlock_irqrestore(&frontend_lock, irq_flags);
    if (full)
      frontend_napi_flush_rx(napi_entry);
    return 0;
  }
  __atomic_add_fetch(&entry->rx_inflight, 1, __ATOMIC_ACQUIRE);
  spin_unlock_irqrestore(&frontend_lock, irq_flags);

  int ret = linuxkpi_native_net_rx(native, mac, frame_len);
  __atomic_sub_fetch(&entry->rx_inflight, 1, __ATOMIC_RELEASE);
  kfree_skb(skb);
  return ret;
}

int __netif_rx(struct sk_buff *skb) { return netif_receive_skb(skb); }
int netif_rx(struct sk_buff *skb) { return netif_receive_skb(skb); }

__be16 eth_type_trans(struct sk_buff *skb, struct net_device *dev) {
  if (!skb || skb->len < ETH_HLEN)
    return 0;
  skb->dev = dev;
  skb_reset_mac_header(skb);
  __be16 protocol = *(__be16 *)(skb->data + 12);
  skb_pull(skb, ETH_HLEN);
  skb->network_header = (u16)(skb->data - skb->head);
  return protocol;
}

void netdev_stats_to_stats64(void *out,
                             const struct net_device_stats *in) {
  u64 *stats = out;
#define COPY_NET_STAT(index, name) stats[index] = in->name
  COPY_NET_STAT(0, rx_packets); COPY_NET_STAT(1, tx_packets);
  COPY_NET_STAT(2, rx_bytes); COPY_NET_STAT(3, tx_bytes);
  COPY_NET_STAT(4, rx_errors); COPY_NET_STAT(5, tx_errors);
  COPY_NET_STAT(6, rx_dropped); COPY_NET_STAT(7, tx_dropped);
  COPY_NET_STAT(8, multicast); COPY_NET_STAT(9, collisions);
  COPY_NET_STAT(10, rx_length_errors); COPY_NET_STAT(11, rx_over_errors);
  COPY_NET_STAT(12, rx_crc_errors); COPY_NET_STAT(13, rx_frame_errors);
  COPY_NET_STAT(14, rx_fifo_errors); COPY_NET_STAT(15, rx_missed_errors);
  COPY_NET_STAT(16, tx_aborted_errors); COPY_NET_STAT(17, tx_carrier_errors);
  COPY_NET_STAT(18, tx_fifo_errors); COPY_NET_STAT(19, tx_heartbeat_errors);
  COPY_NET_STAT(20, tx_window_errors); COPY_NET_STAT(21, rx_compressed);
  COPY_NET_STAT(22, tx_compressed);
#undef COPY_NET_STAT
  /* These two fields follow the legacy `net_device_stats` members in the
   * pinned v6.18 `rtnl_link_stats64` UAPI layout and have no legacy source. */
  stats[23] = 0;
  stats[24] = 0;
}

void dev_fetch_sw_netstats(void *out,
                           const struct pcpu_sw_netstats *software) {
  u64 *stats = out;
  stats[0] = __atomic_load_n(&software->rx_packets, __ATOMIC_RELAXED);
  stats[2] = __atomic_load_n(&software->rx_bytes, __ATOMIC_RELAXED);
  stats[1] = __atomic_load_n(&software->tx_packets, __ATOMIC_RELAXED);
  stats[3] = __atomic_load_n(&software->tx_bytes, __ATOMIC_RELAXED);
}

bool is_valid_ether_addr(const u8 *addr) {
  if (!addr || (addr[0] & 1U))
    return false;
  u8 nonzero = 0;
  for (unsigned int i = 0; i < ETH_ALEN; i++)
    nonzero |= addr[i];
  return nonzero != 0;
}

void eth_hw_addr_set(struct net_device *dev, const u8 *addr) {
  if (dev && dev->dev_addr && addr)
    memcpy(dev->dev_addr, addr, ETH_ALEN);
}

int eth_mac_addr(struct net_device *dev, void *p) {
  struct frontend_sockaddr { unsigned short family; unsigned char data[14]; };
  if (!dev || !p)
    return -EINVAL;
  const struct frontend_sockaddr *sa = p;
  if (!is_valid_ether_addr(sa->data))
    return -EADDRNOTAVAIL;
  eth_hw_addr_set(dev, sa->data);
  return 0;
}

int eth_validate_addr(struct net_device *dev) {
  return dev && is_valid_ether_addr(dev->dev_addr) ? 0 : -EADDRNOTAVAIL;
}

int eth_platform_get_mac_address(struct device *dev, u8 *addr) {
  (void)dev;
  (void)addr;
  /* This platform has no firmware-node MAC property service. */
  return -ENOENT;
}

void eth_random_addr(u8 *addr) {
  if (!addr)
    return;
  /* MAC address randomization is not secret material. Use the existing
   * hardware-RNG-first identifier byte source, then enforce local-unicast. */
  linuxkpi_guid_bytes(addr, ETH_ALEN);
  addr[0] = (addr[0] & 0xfeU) | 0x02U;
}

struct sk_buff *__alloc_skb(unsigned int size, gfp_t priority, int flags,
                            int node) {
  (void)flags;
  (void)node;
  size_t requested = size ? (size_t)size : 1;
  if (requested > (size_t)~0U - SKB_DATA_ALIGN(sizeof(struct skb_shared_info)) - 15U)
    return NULL;
  size_t aligned = SKB_DATA_ALIGN(requested);
  if (aligned > (size_t)~0U)
    return NULL;
  size_t total = aligned + SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
  struct sk_buff *skb = kzalloc(sizeof(*skb), GFP_ATOMIC);
  if (!skb)
    return NULL;
  if (priority & GFP_DMA32) {
    skb->dma32_head = alloc_pages(priority, get_order(total));
    if (skb->dma32_head)
      skb->head = page_address(skb->dma32_head);
  } else {
    skb->head = kmalloc(total, GFP_ATOMIC);
  }
  if (!skb->head) {
    if (skb->dma32_head)
      __free_pages(skb->dma32_head, get_order(total));
    kfree(skb);
    return NULL;
  }
  memset(skb->head + aligned, 0, sizeof(struct skb_shared_info));
  skb->data = skb->head;
  skb->tail = 0;
  skb->end = (sk_buff_data_t)aligned;
  skb->truesize = (unsigned int)(sizeof(*skb) + total);
  refcount_set(&skb->users, 1);
  skb_shinfo(skb)->nr_frags = 0;
  atomic_set(&skb_shinfo(skb)->dataref, 1);
  skb->mac_header = (u16)~0U;
  skb->network_header = (u16)~0U;
  skb->transport_header = (u16)~0U;
  return skb;
}

void __kfree_skb(struct sk_buff *skb) {
  if (!skb)
    return;
  if (skb->dma32_head)
    __free_pages(skb->dma32_head,
                 get_order(skb->end + SKB_DATA_ALIGN(sizeof(struct skb_shared_info))));
  else
    kfree(skb->head);
  kfree(skb);
}

void sk_skb_reason_drop(struct sock *sk, struct sk_buff *skb,
                        enum skb_drop_reason reason) {
  (void)sk;
  (void)reason;
  __kfree_skb(skb);
}

void dev_kfree_skb_any_reason(struct sk_buff *skb,
                              enum skb_drop_reason reason) {
  sk_skb_reason_drop(NULL, skb, reason);
}

void ether_setup(struct net_device *dev) {
  if (!dev)
    return;
  dev->type = ARPHRD_ETHER;
  dev->addr_len = ETH_ALEN;
  dev->mtu = ETH_DATA_LEN;
  dev->dev_addr = dev->perm_addr;
  dev->flags = IFF_BROADCAST | IFF_MULTICAST;
  INIT_LIST_HEAD(&dev->mc_list);
  set_bit(__LINK_STATE_PRESENT, &dev->state);
  memset(dev->broadcast, 0xff, ETH_ALEN);
  set_bit(__LINK_STATE_NOCARRIER, &dev->state);
}

struct net_device *alloc_netdev_mqs(int sizeof_priv, const char *name,
                                    unsigned char name_assign_type,
                                    void (*setup)(struct net_device *),
                                    unsigned int txqs, unsigned int rxqs) {
  (void)name_assign_type;
  if (sizeof_priv < 0 || txqs == 0 || rxqs == 0 || txqs > 16 || rxqs > 16)
    return NULL;
  size_t size = sizeof(struct net_device) + (size_t)sizeof_priv;
  struct net_device *dev = kzalloc(size, GFP_KERNEL);
  if (!dev)
    return NULL;
  device_initialize(&dev->dev);
  dev->tstats = &dev->tstats_storage;
  dev->ethtool = kzalloc(sizeof(*dev->ethtool), GFP_KERNEL);
  if (!dev->ethtool) {
    devres_release_all(&dev->dev);
    kfree(dev);
    return NULL;
  }
  xa_init(&dev->ethtool->rss_ctx);
  mutex_init(&dev->ethtool->rss_lock);
  dev->priv = (char *)dev + sizeof(*dev);
  dev->dev_addr = dev->perm_addr;
  set_bit(__LINK_STATE_PRESENT, &dev->state);
  dev->num_tx_queues = txqs;
  dev->real_num_tx_queues = txqs;
  dev->num_rx_queues = rxqs;
  dev->real_num_rx_queues = rxqs;
  dev->tx_queue_len = 1000;
  dev->_tx = kcalloc(txqs, sizeof(*dev->_tx), GFP_KERNEL);
  if (!dev->_tx) {
    xa_destroy(&dev->ethtool->rss_ctx);
    kfree(dev->ethtool);
    devres_release_all(&dev->dev);
    kfree(dev);
    return NULL;
  }
  mutex_init(&dev->lock);
  for (unsigned int i = 0; i < txqs; i++) {
    dev->_tx[i].dev = dev;
    dev->_tx[i].xmit_lock_owner = -1;
    spin_lock_init(&dev->_tx[i]._xmit_lock);
  }
  if (name)
    strscpy(dev->name, name, sizeof(dev->name));
  if (setup)
    setup(dev);
  return dev;
}

struct net_device *alloc_etherdev_mqs(int sizeof_priv, unsigned int txqs,
                                      unsigned int rxqs) {
  return alloc_netdev_mqs(sizeof_priv, "eth%d", NET_NAME_ENUM, ether_setup,
                          txqs, rxqs);
}

static void frontend_devm_free_netdev(void *data) { free_netdev(data); }

struct net_device *devm_alloc_etherdev_mqs(struct device *parent,
                                           int sizeof_priv,
                                           unsigned int txqs,
                                           unsigned int rxqs) {
  if (!parent)
    return NULL;
  struct net_device *dev = alloc_etherdev_mqs(sizeof_priv, txqs, rxqs);
  if (!dev)
    return NULL;
  dev->dev.parent = parent;
  if (devm_add_action_or_reset(parent, frontend_devm_free_netdev, dev))
    return NULL;
  return dev;
}

void free_netdev(struct net_device *dev) {
  if (!dev)
    return;
  if (linuxkpi_netdev_is_bound(dev))
    unregister_netdev(dev);
  devres_release_all(&dev->dev);
  if (dev->ethtool) {
    xa_destroy(&dev->ethtool->rss_ctx);
    kfree(dev->ethtool);
  }
  kfree(dev->_tx);
  kfree(dev);
}

void netif_device_detach(struct net_device *dev) {
  if (dev)
    clear_bit(__LINK_STATE_PRESENT, &dev->state);
}

void netif_device_attach(struct net_device *dev) {
  if (dev)
    set_bit(__LINK_STATE_PRESENT, &dev->state);
}

void synchronize_net(void) {
  while (__atomic_load_n(&frontend_tx_active, __ATOMIC_ACQUIRE) != 0)
    msleep(1);
}

int netdev_update_features(struct net_device *dev) {
  if (!dev)
    return -EINVAL;
  netdev_features_t features = dev->features;
  if (dev->netdev_ops && dev->netdev_ops->ndo_fix_features)
    features = dev->netdev_ops->ndo_fix_features(dev, features);
  features &= NETIF_F_HIGHDMA;
  if (features == dev->features)
    return 0;
  if (dev->netdev_ops && dev->netdev_ops->ndo_set_features) {
    int ret = dev->netdev_ops->ndo_set_features(dev, features);
    if (ret)
      return ret;
  }
  dev->features = features;
  return 1;
}

void netdev_reset_queue(struct net_device *dev) {
  if (dev && dev->_tx)
    clear_bit(__QUEUE_STATE_DRV_XOFF, &dev->_tx[0].state);
}

void dev_consume_skb_any(struct sk_buff *skb) { kfree_skb(skb); }

bool __netdev_sent_queue(struct net_device *dev, unsigned int bytes, bool more) {
  (void)dev;
  (void)bytes;
  (void)more;
  /* BQL accounting is not enabled; always ring the device doorbell. */
  return true;
}

void netdev_sw_irq_coalesce_default_on(struct net_device *dev) {
  if (!dev)
    return;
#ifndef CONFIG_PREEMPT_RT
  dev->gro_flush_timeout = 20000;
  dev->napi_defer_hard_irqs = 1;
#endif
}

int netif_set_real_num_tx_queues(struct net_device *dev, unsigned int count) {
  if (!dev || count == 0 || count > dev->num_tx_queues)
    return -EINVAL;
  dev->real_num_tx_queues = count;
  return 0;
}

int netif_set_real_num_rx_queues(struct net_device *dev, unsigned int count) {
  if (!dev || count == 0 || count > dev->num_rx_queues)
    return -EINVAL;
  dev->real_num_rx_queues = count;
  return 0;
}
