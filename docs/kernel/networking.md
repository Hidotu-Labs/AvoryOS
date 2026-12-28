# Networking

AvoryOS has a native networking stack in `kernel/src/net/` and socket-family
implementations in `kernel/src/socket/`. The native protocol code includes
IPv4, IPv6, TCP, UDP, and raw ICMP; address configuration (including DHCP
leases) is left to userspace. Socket families include Internet,
Unix-domain, packet, and netlink paths.

Native wired drivers include RTL8139, e1000, and e1000e. The LinuxKPI import
also has an r8169 build gate. Wi-Fi works on the Broadcom BCM43142 through the
`wl` driver (see below); the Realtek RTW88/RTW89 Wi-Fi gates are opt-in and
disabled by default. A compiled driver or protocol path should not be
treated as proof that a particular physical adapter has been validated.

## Local connections

Packets for 127.0.0.1 and TCP packets for `::1` go through the receive queue.
Two workers empty it, so segments can arrive out of order: a client's first data
may come before the ACK that ends the handshake, and is accepted. When the
accept queue is full that ACK is ignored, and the repeated SYN+ACK finishes the
handshake once the program calls `accept()`.

The protocols and their workers start before the first program, so local TCP
works at once and without a network card. Network cards start later, in the
background. `scripts/tests/test_early_network_boot.py` checks this with and
without a card.

UDP datagrams for this machine (127.0.0.0/8, `::1`, its own IPv4 address) skip
the queue and go straight to the receiving socket, so they stay in order. A
connected IPv4 socket gets `ECONNREFUSED` when nobody listens.
`scripts/tests/test_local_udp_boot.py` checks this.

A datagram holds up to 65507 bytes. Over a network card, IPv4 sends anything
over 1472 bytes as fragments; a socket with `IP_MTU_DISCOVER` set to `DO` or
`PROBE` gets `EMSGSIZE` instead. `scripts/tests/test_udp_fragment_boot.py`
checks this against an echo server.

IPv6 datagrams hold up to 65527 bytes and are sent as fragments above 1452;
`IPV6_MTU_DISCOVER` and `IPV6_DONTFRAG` ask for `EMSGSIZE` instead. Four
datagrams can be reassembled at once, and a new one replaces the oldest.
Overlapping fragments drop the whole datagram, and neighbor discovery is not
accepted in fragments. `scripts/tests/test_ipv6_fragment_boot.py` checks this
with Linux as the peer, in a private network namespace.

A connection in TIME_WAIT that no program holds gives back its send and receive
buffers (320 KiB). When all 2048 connection slots are used, a new connection
takes the place of the TIME_WAIT one that would expire first.

`SO_RCVTIMEO` limits receive and `accept()`, `SO_SNDTIMEO` limits send and
`connect()`, on TCP as on UDP and Unix sockets (UDP: receive only). Accepted
connections inherit both. `connect()` gives up with `EINPROGRESS`, the others
with `EAGAIN`. A blocking stream send (TCP or Unix) waits until all data is
in the buffer; a timeout or signal ends it early with the number of bytes taken.
`scripts/tests/unix_send/run.sh` runs the real Unix send code on the host.
`scripts/tests/test_socket_timeout_boot.py` checks this, also with
the 8-byte values of 32-bit programs; with `--host` it runs on Linux.

`scripts/tests/tcp/run.sh` runs the real TCP code on the host with reordered
packets. `scripts/tests/test_local_tcp_boot.py` checks the same in a VM.

Steam accepts a local connection only when `lsof` names its owner and the
owner's parents, as given by `/proc/<pid>/stat`, lead back to steamwebhelper.
Otherwise it shows startup error 0x3008 (8 refused connections). So the parent
there must be a process id, never the id of the thread that called fork, and
`PR_SET_DUMPABLE 0` must end at exec. `scripts/tests/test_steam_lsof_boot.py`
repeats Steam's check with the real `lsof` and `bwrap`.

## Broadcom Wi-Fi (`wl`)

The Broadcom hybrid driver supports the BCM43142 (`14e4:4365`), the adapter in
the Lenovo G500. Other Broadcom adapters are not bound. The driver's
`cfg80211` interface is bridged to nl80211, so userspace manages it with
`wpa_supplicant`, `iw`, or NetworkManager.

`make kernel` runs `scripts/fetch-broadcom-wl.sh`, which downloads a pinned,
checksummed `broadcom-wl-dkms` package into `build/broadcom-wl-dkms`. The
package includes a precompiled Broadcom object. `KPI_BROADCOM_WL` defaults to
`1` when the package is present and `0` otherwise. If the download fails, the
kernel still builds, but without this driver.

The driver binds automatically at boot. Two kernel command-line options change
that:

- `kpi_broadcom_wl=0` disables it.
- `kpi_broadcom_wl_bdf=0000:BB:DD.F` limits it to the adapter at that PCI
  address.

## QEMU networking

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
[LinuxKPI build gates](../../kernel/linux-objects.mk),
[Broadcom package fetch](../../scripts/fetch-broadcom-wl.sh),
[cfg80211/nl80211 bridge](../../kernel/linuxkpi/src/cfg80211.c),
[QEMU network options](../../scripts/make/run.mk).
