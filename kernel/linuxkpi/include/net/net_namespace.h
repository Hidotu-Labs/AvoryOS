#ifndef LINUXKPI_NET_NAMESPACE_OVERLAY_H
#define LINUXKPI_NET_NAMESPACE_OVERLAY_H

#ifdef LINUXKPI_NET_FRONTEND
#define _NET_NET_NAMESPACE_H
struct net {
  int dummy;
};
extern struct net init_net;
typedef struct {
  struct net *net;
} possible_net_t;

static inline struct net *read_pnet(const possible_net_t *pnet) {
  return pnet->net ? pnet->net : &init_net;
}

static inline void write_pnet(possible_net_t *pnet, struct net *net) {
  pnet->net = net;
}
#else
#include_next <net/net_namespace.h>
#endif

#endif
