# Networking

AvoryOS has a native networking stack in `kernel/src/net/` and socket-family
implementations in `kernel/src/socket/`. The native protocol code includes
IPv4, IPv6, TCP, UDP, and raw ICMP; address configuration (including DHCP
leases) is left to userspace. Socket families include Internet,
Unix-domain, packet, and netlink paths.

Native wired drivers include RTL8139, e1000, and e1000e. The LinuxKPI import
also has an r8169 build gate; the Realtek RTW88/RTW89 Wi-Fi gates are opt-in
and disabled by default. A compiled driver or protocol path should not be
treated as proof that a particular physical adapter has been validated.

The default QEMU workflow attaches a user-mode network device (QEMU's
user-network backend, not a bridged host interface). Select a different
emulated NIC or disable networking with `RUN_NIC`:

```sh
make run RUN_NIC=e1000
make run RUN_NIC=e1000e KERNEL_CMDLINE='e1000e_irq=intx'
make run RUN_NIC=both
make run RUN_NIC=both KERNEL_CMDLINE='net_default=eth1'
make run RUN_NIC=none
```

`RUN_NIC=both` attaches RTL8139 and e1000, with RTL8139 as the default
interface unless `net_default=` selects another registered interface.
`e1000e_irq=intx` forces legacy interrupt mode for the e1000e driver; the
driver otherwise selects its supported interrupt path.

The kernel starts protocol initialization after a usable interface is
registered. If multiple interfaces are present, `net_default=eth1` can select
the default interface by name. Userspace networking is responsible for
interface configuration, including DHCP leases: systemd-networkd or
NetworkManager on the desktop image, BusyBox udhcpc on the minimal image.
In the regular desktop image, the BusyBox init path starts the configured
NetworkManager/resolver services independently of systemd PID 1.

The QEMU systemd desktop test waits for a network-service startup marker; it
does not send traffic or prove end-to-end connectivity. Record NIC model,
QEMU backend, and selected interface when reporting network results.

Sources: [native network stack](../../kernel/src/net/),
[socket families](../../kernel/src/socket/),
[native network drivers](../../kernel/src/drivers/net/),
[LinuxKPI build gates](../../kernel/GNUmakefile),
[QEMU network options](../../GNUmakefile).
