#ifndef LINUXKPI_NET_NETLINK_OVERLAY_H
#define LINUXKPI_NET_NETLINK_OVERLAY_H
#ifdef LINUXKPI_NET_FRONTEND
#include <linux/netlink.h>
static inline void *nlmsg_data(const struct nlmsghdr *nlh) {
  return (unsigned char *)nlh + NLMSG_HDRLEN;
}
static inline int nlmsg_len(const struct nlmsghdr *nlh) {
  return (int)nlh->nlmsg_len - NLMSG_HDRLEN;
}
#else
#include_next <net/netlink.h>
#endif
#endif
