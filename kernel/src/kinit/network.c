#include "kinit.h"

#include "console/klog.h"
#include <ascension/fs/sysfs.h>
#include "lib/string.h"
#include "net/core.h"
#include "net/ipv4.h"
#include "net/ipv6.h"
#include "net/tcp.h"
#include "net/udp.h"

extern const char *kernel_boot_cmdline;

/* Runs before the first program: this clears the socket tables, and local
 * connections must work without waiting for a network card. */
void kinit_network_protocols(void) {
  net_phase4_init();
  net_phase6_init();
  ipv4_set_tcp_handler(tcp_input_ipv4);
  ipv6_init();
  net_core_start_worker();
  net_phase8_init();
}

/* Starts the network cards, usually while programs already run. */
void kinit_network_start(void) {
  static bool initialized;
  if (initialized)
    return;
  initialized = true;
  if (net_devices_start()) {
    const char *option = strstr(kernel_boot_cmdline, "net_default=");
    if (option && (option == kernel_boot_cmdline || option[-1] == ' ')) {
      option += strlen("net_default=");
      char name[16];
      size_t i = 0;
      while (option[i] && option[i] != ' ' && i < sizeof(name) - 1) {
        name[i] = option[i];
        i++;
      }
      name[i] = 0;
      if (!net_device_set_default(name))
        kprintf("[NET] requested default %s unavailable; keeping working NIC\n",
              name);
    }
    struct net_device *default_netdev = net_device_default_acquire();
    if (default_netdev) {
      kprintf("[NET] default interface: %s\n", default_netdev->name);
      net_device_put(default_netdev);
    }
    net_phase11_init();
    sysfs_populate_network();
  } else {
    kprintf("%s", ("[NET] no usable network device; local connections only\n"));
  }
}