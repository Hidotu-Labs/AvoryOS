#include "procfs_internal.h"

#include "net/core.h"
#include "net/ipv4.h"
#include "net/tcp.h"
#include "net/udp.h"

// Linux prints the stored IPv4 address as a native little-endian integer.
static void fmt_ipv4_hex(char *out, uint32_t ip) {
    ip = __builtin_bswap32(ip);
    const char *hex = "0123456789ABCDEF";
    for (int i = 7; i >= 0; i--) {
        out[i] = hex[ip & 0xF];
        ip >>= 4;
    }
    out[8] = '\0';
}

// Helper: format port as 4-char uppercase hex.
static void fmt_port_hex(char *out, uint16_t port) {
    const char *hex = "0123456789ABCDEF";
    out[0] = hex[(port >> 12) & 0xF];
    out[1] = hex[(port >>  8) & 0xF];
    out[2] = hex[(port >>  4) & 0xF];
    out[3] = hex[(port      ) & 0xF];
    out[4] = '\0';
}

// Map enum tcp_state → Linux /proc/net/tcp state byte.
static uint8_t tcp_state_to_linux(uint8_t s) {
    // Linux numbering (1-based):
    //  01 ESTABLISHED  02 SYN_SENT  03 SYN_RECV  04 FIN_WAIT1
    //  05 FIN_WAIT2    06 TIME_WAIT 07 CLOSE      08 CLOSE_WAIT
    //  09 LAST_ACK     0A LISTEN    0B CLOSING
    switch (s) {
    case 0:  return 0x07; // TCP_CLOSED     → CLOSE
    case 1:  return 0x0A; // TCP_LISTEN     → LISTEN
    case 2:  return 0x02; // TCP_SYN_SENT
    case 3:  return 0x03; // TCP_SYN_RECEIVED
    case 4:  return 0x01; // TCP_ESTABLISHED
    case 5:  return 0x04; // TCP_FIN_WAIT_1
    case 6:  return 0x05; // TCP_FIN_WAIT_2
    case 7:  return 0x08; // TCP_CLOSE_WAIT
    case 8:  return 0x09; // TCP_LAST_ACK
    case 9:  return 0x06; // TCP_TIME_WAIT
    default: return 0x07;
    }
}

// ---- /proc/net/dev ----------------------------------------------------------
// Format:
//   Inter-|   Receive                                                ...
//    face |bytes    packets errs drop ...
//      lo:      0       0    0    0 ...
//    eth0:   1234      10    0    0 ...

static uint32_t procfs_private_net_read(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer,
                                         const char *data) {
  uint32_t length = (uint32_t)strlen(data);
  node->length = length;
  if (offset >= length) return 0;
  if (size > length - offset) size = length - offset;
  memcpy(buffer, data + offset, size); return size;
}

static uint32_t procfs_net_dev_read(vfs_node_t *node, uint32_t offset,
                                    uint32_t size, uint8_t *buffer) {
    if (sched_get_current() && sched_get_current()->net_ns)
      return procfs_private_net_read(node, offset, size, buffer, "Inter-|   Receive                                                |  Transmit\n face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n    lo: 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    char *buf = kmalloc(2048);
    if (!buf) return 0;

    int pos = snprintf(buf, 2048,
        "Inter-|   Receive                                                |  Transmit\n"
        " face |bytes    packets errs drop fifo frame compressed multicast|"
        "bytes    packets errs drop fifo colls carrier compressed\n");

    // Loopback stub
    pos += snprintf(buf + pos, 2048 - pos,
        "    lo:       0       0    0    0    0     0          0         0"
        "        0       0    0    0    0     0       0          0\n");

    struct net_device *dev = net_device_default_acquire();
    bool have_dev = dev != NULL;
    char dev_name[16] = {0};
    uint64_t rx_bytes = 0, rx_packets = 0, rx_errors = 0, rx_dropped = 0;
    uint64_t tx_bytes = 0, tx_packets = 0, tx_errors = 0, tx_dropped = 0;
    if (dev) {
        memcpy(dev_name, dev->name, sizeof(dev_name));
#define SNAP_STAT(dst, field) dst = __atomic_load_n(&dev->stats.field, __ATOMIC_RELAXED)
        SNAP_STAT(rx_bytes, rx_bytes);
        SNAP_STAT(rx_packets, rx_packets);
        SNAP_STAT(rx_errors, rx_errors);
        SNAP_STAT(rx_dropped, rx_dropped);
        SNAP_STAT(tx_bytes, tx_bytes);
        SNAP_STAT(tx_packets, tx_packets);
        SNAP_STAT(tx_errors, tx_errors);
        SNAP_STAT(tx_dropped, tx_dropped);
        uint64_t rx_overflows =
            __atomic_load_n(&dev->stats.rx_overflows, __ATOMIC_RELAXED);
#undef SNAP_STAT
        rx_errors += rx_overflows;
        net_device_put(dev);
    }
    if (have_dev) {
        pos += snprintf(buf + pos, 2048 - pos,
            "%6s: %llu %llu %llu %llu    0     0          0         0"
            " %llu %llu %llu %llu    0     0       0          0\n",
            dev_name,
            (unsigned long long)rx_bytes,
            (unsigned long long)rx_packets,
            (unsigned long long)rx_errors,
            (unsigned long long)rx_dropped,
            (unsigned long long)tx_bytes,
            (unsigned long long)tx_packets,
            (unsigned long long)tx_errors,
            (unsigned long long)tx_dropped);
    }

    node->length = (uint32_t)pos;
    if (offset >= (uint32_t)pos) { kfree(buf); return 0; }
    if (offset + size > (uint32_t)pos) size = (uint32_t)pos - offset;
    memcpy(buffer, buf + offset, size);
    kfree(buf);
    return size;
}

// ---- /proc/net/tcp ----------------------------------------------------------
// Each line: sl  local_address  rem_address  st  tx_queue:rx_queue  ...

static uint32_t procfs_net_tcp_read(vfs_node_t *node, uint32_t offset,
                                    uint32_t size, uint8_t *buffer) {
    if (sched_get_current() && sched_get_current()->net_ns)
      return procfs_private_net_read(node, offset, size, buffer, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
    struct tcp_entry_snapshot *snaps = kmalloc_fallback(sizeof(struct tcp_entry_snapshot) * TCP_MAX_CONNECTIONS);
    if (!snaps) return 0;
    int n = tcp_get_snapshot(snaps, TCP_MAX_CONNECTIONS);

    char *buf = kmalloc_fallback(256 + n * 176);
    if (!buf) {
        kfree(snaps);
        return 0;
    }

    int pos = snprintf(buf, 256,
        "  sl  local_address rem_address   st tx_queue rx_queue "
        "tr tm->when retrnsmt   uid  timeout inode\n");

    char lip[9], rip[9], lport[5], rport[5];
    int slot = 0;
    for (int i = 0; i < n; i++) {
        if (snaps[i].address_family != 4)
            continue;
        fmt_ipv4_hex(lip,   snaps[i].local_ip);
        fmt_ipv4_hex(rip,   snaps[i].remote_ip);
        fmt_port_hex(lport, snaps[i].local_port);
        fmt_port_hex(rport, snaps[i].remote_port);
        uint8_t st = tcp_state_to_linux(snaps[i].state);
        pos += snprintf(buf + pos, 176,
            "%4d: %s:%s %s:%s %02X %08X:%08X 00:00000000 %08llX %u 0 %u\n",
            slot++, lip, lport, rip, rport, st,
            snaps[i].tx_queued, snaps[i].rx_queued,
            (unsigned long long)snaps[i].retransmits,
            snaps[i].uid, snaps[i].inode);
    }
    kfree(snaps);

    node->length = (uint32_t)pos;
    if (offset >= (uint32_t)pos) { kfree(buf); return 0; }
    if (offset + size > (uint32_t)pos) size = (uint32_t)pos - offset;
    memcpy(buffer, buf + offset, size);
    kfree(buf);
    return size;
}

// ---- /proc/net/udp ----------------------------------------------------------

static uint32_t procfs_net_udp_read(vfs_node_t *node, uint32_t offset,
                                    uint32_t size, uint8_t *buffer) {
    if (sched_get_current() && sched_get_current()->net_ns)
      return procfs_private_net_read(node, offset, size, buffer, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode ref pointer drops\n");
    struct udp_entry_snapshot *snaps =
        kmalloc_fallback(sizeof(struct udp_entry_snapshot) * UDP_MAX_SOCKETS);
    if (!snaps) return 0;
    int n = udp_get_snapshot(snaps, UDP_MAX_SOCKETS);

    char *buf = kmalloc_fallback(256 + n * 128);
    if (!buf) {
        kfree(snaps);
        return 0;
    }

    int pos = snprintf(buf, 256,
        "  sl  local_address rem_address   st tx_queue rx_queue "
        "tr tm->when retrnsmt   uid  timeout inode ref pointer drops\n");

    char lip[9], rip[9], lport[5], rport[5];
    for (int i = 0; i < n; i++) {
        fmt_ipv4_hex(lip,   snaps[i].local_ip);
        fmt_ipv4_hex(rip,   snaps[i].remote_ip);
        fmt_port_hex(lport, snaps[i].local_port);
        fmt_port_hex(rport, snaps[i].remote_port);
        // UDP state: 07 = CLOSE (unconnected), 01 = ESTABLISHED (connected)
        uint8_t st = snaps[i].connected ? 0x01 : 0x07;
        pos += snprintf(buf + pos, 128,
            "%4d: %s:%s %s:%s %02X 00000000:00000000 00 00000000 0 0 0 0\n",
            i, lip, lport, rip, rport, st);
    }
    kfree(snaps);

    node->length = (uint32_t)pos;
    if (offset >= (uint32_t)pos) { kfree(buf); return 0; }
    if (offset + size > (uint32_t)pos) size = (uint32_t)pos - offset;
    memcpy(buffer, buf + offset, size);
    kfree(buf);
    return size;
}

// ---- /proc/net/route --------------------------------------------------------
// Iface  Destination  Gateway  Flags  RefCnt  Use  Metric  Mask  MTU  Window  IRTT

static uint32_t procfs_net_route_read(vfs_node_t *node, uint32_t offset,
                                      uint32_t size, uint8_t *buffer) {
    if (sched_get_current() && sched_get_current()->net_ns)
      return procfs_private_net_read(node, offset, size, buffer, "Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\tMTU\tWindow\tIRTT\n");
    char buf[512];

    int pos = snprintf(buf, sizeof(buf),
        "Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\t"
        "MTU\tWindow\tIRTT\n");

    const struct ipv4_config *cfg = ipv4_get_config();
    struct net_device *dev = net_device_default_acquire();
    char ifname[16] = "eth0";
    if (dev) {
        memcpy(ifname, dev->name, sizeof(ifname));
        net_device_put(dev);
    }

    if (cfg && cfg->address) {
        // Network route: destination = address & mask, gateway = 0.0.0.0
        uint32_t net_dst = cfg->address & cfg->netmask;
        pos += snprintf(buf + pos, (int)sizeof(buf) - pos,
            "%s\t%08X\t%08X\t0001\t0\t0\t0\t%08X\t0\t0\t0\n",
            ifname, net_dst, 0U, cfg->netmask);

        // Default route: destination = 0.0.0.0, gateway = gateway
        if (cfg->gateway) {
            pos += snprintf(buf + pos, (int)sizeof(buf) - pos,
                "%s\t%08X\t%08X\t0003\t0\t0\t100\t%08X\t0\t0\t0\n",
                ifname, 0U, cfg->gateway, 0U);
        }
    }

    node->length = (uint32_t)pos;
    if (offset >= (uint32_t)pos) return 0;
    if (offset + size > (uint32_t)pos) size = (uint32_t)pos - offset;
    memcpy(buffer, buf + offset, size);
    return size;
}

// ---- /proc/net/if_inet6 -----------------------------------------------------
// One line per IPv6-capable interface. We only have loopback for now.
// Format: addr devindex prefixlen scope flags ifname

static uint32_t procfs_net_if_inet6_read(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer) {
    if (sched_get_current() && sched_get_current()->net_ns)
      return procfs_private_net_read(node, offset, size, buffer, "");
    (void)node;
    // Loopback ::1 only
    const char *data =
        "00000000000000000000000000000001 01 80 10 80       lo\n";
    uint32_t len = (uint32_t)strlen(data);
    if (offset >= len) return 0;
    if (offset + size > len) size = len - offset;
    memcpy(buffer, data + offset, size);
    return size;
}

// ---- /proc/net/sockstat -----------------------------------------------------

static uint32_t procfs_net_sockstat_read(vfs_node_t *node, uint32_t offset,
                                         uint32_t size, uint8_t *buffer) {
    if (sched_get_current() && sched_get_current()->net_ns)
      return procfs_private_net_read(node, offset, size, buffer, "sockets: used 0\nTCP: inuse 0 orphan 0 tw 0 alloc 0 mem 0\nUDP: inuse 0 mem 0\nRAW: inuse 0\nFRAG: inuse 0 memory 0\n");
    struct tcp_entry_snapshot *tcp_snaps = kmalloc_fallback(sizeof(struct tcp_entry_snapshot) * TCP_MAX_CONNECTIONS);
    int tcp_n = 0;
    if (tcp_snaps) {
        tcp_n = tcp_get_snapshot(tcp_snaps, TCP_MAX_CONNECTIONS);
    }

    struct udp_entry_snapshot *udp_snaps =
        kmalloc_fallback(sizeof(struct udp_entry_snapshot) * UDP_MAX_SOCKETS);
    int udp_n = 0;
    if (udp_snaps)
        udp_n = udp_get_snapshot(udp_snaps, UDP_MAX_SOCKETS);

    // Count established TCP connections
    int tcp_estab = 0;
    for (int i = 0; i < tcp_n; i++)
        if (tcp_state_to_linux(tcp_snaps[i].state) == 0x01)
            tcp_estab++;

    if (tcp_snaps) kfree(tcp_snaps);

    char buf[256];
    int len = snprintf(buf, sizeof(buf),
        "sockets: used %d\n"
        "TCP: inuse %d orphan 0 tw 0 alloc %d mem 0\n"
        "UDP: inuse %d mem 0\n"
        "RAW: inuse 0\n"
        "FRAG: inuse 0 memory 0\n",
        tcp_n + udp_n,
        tcp_estab, tcp_n,
        udp_n);

    node->length = (uint32_t)len;
    if (udp_snaps) kfree(udp_snaps);
    if (offset >= (uint32_t)len) return 0;
    if (offset + size > (uint32_t)len) size = (uint32_t)len - offset;
    memcpy(buffer, buf + offset, size);
    return size;
}

// ---- wire everything into a /proc/net/ directory ----------------------------

void procfs_net_init(vfs_node_t *procfs_root) {
    // Create the /proc/net directory node
    vfs_node_t *net_dir = kmalloc(sizeof(vfs_node_t));
    if (!net_dir) return;
    procfs_node_init(net_dir);
    strcpy(net_dir->name, "net");
    net_dir->flags = FS_DIRECTORY | FS_PERSISTENT;
    net_dir->mask  = 0555;
    ramfs_mount_on(net_dir);

    // Helper macro to reduce boilerplate
#define ADD_NET_FILE(fname, rfunc, flen)                      \
    do {                                                       \
        vfs_node_t *_n = kmalloc(sizeof(vfs_node_t));         \
        if (_n) {                                              \
            procfs_node_init(_n);                                 \
            strncpy(_n->name, fname, 127);                     \
            _n->flags  = FS_FILE | FS_PERSISTENT;              \
            _n->mask   = 0444;                                 \
            _n->read   = rfunc;                                \
            _n->length = flen;                                 \
            ramfs_mount_node(net_dir, _n);                     \
        }                                                      \
    } while (0)

    ADD_NET_FILE("dev",      procfs_net_dev_read,      2048);
    ADD_NET_FILE("tcp",      procfs_net_tcp_read,      4096);
    ADD_NET_FILE("udp",      procfs_net_udp_read,      4096);
    ADD_NET_FILE("route",    procfs_net_route_read,     512);
    ADD_NET_FILE("if_inet6", procfs_net_if_inet6_read,  128);
    ADD_NET_FILE("sockstat", procfs_net_sockstat_read,  256);

#undef ADD_NET_FILE

    ramfs_mount_node(procfs_root, net_dir);
}

// =============================================================================
// /proc/sys/
// =============================================================================
