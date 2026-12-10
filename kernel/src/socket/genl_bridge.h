#ifndef GENL_BRIDGE_H
#define GENL_BRIDGE_H

#include <stddef.h>
#ifndef __KERNEL__
#include <stdint.h>
#endif

/* Generic Netlink bridge between kernel/src/socket/af_netlink.c and
 * kernel/linuxkpi/src/cfg80211.c (nl80211). */

#define GENL_NL80211_FAMILY_ID 27
#define GENL_NL80211_GRP_CONFIG 1
#define GENL_NL80211_GRP_SCAN 2
#define GENL_NL80211_GRP_REGULATORY 3
#define GENL_NL80211_GRP_MLME 4

typedef int (*genl_nl80211_rx_fn)(void *nsk, unsigned int portid,
                                  const void *msg, size_t len);

void netlink_genl_register_nl80211(genl_nl80211_rx_fn handler);
int netlink_genl_unicast(void *nsk, const void *msg, size_t len);
void netlink_genl_multicast(unsigned int group_id, const void *msg, size_t len);

#endif
