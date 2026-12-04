#include "early.h"
#include "early_net.h"
#include <ascension/arch/aarch64/virtio_mmio.h>

#include <ascension/drivers/virtio/virtio.h>
#include "hal/hal.h"
#include "lib/string.h"
#include "net/core.h"

#define VIRTIO_NET_DEVICE 1
#define VIRTIO_NET_MAC (1U << 5)
#define NET_QUEUE_SIZE 4
#define NET_HEADER_SIZE 12
#define ARP_BYTES 42
#define ETHERNET_MIN 60

struct net_queue {
    _Alignas(16) struct virtq_desc descriptor[NET_QUEUE_SIZE];
    _Alignas(4) volatile uint16_t available[2 + NET_QUEUE_SIZE + 1];
    _Alignas(4) volatile struct {
        uint16_t flags, index;
        struct virtq_used_elem ring[NET_QUEUE_SIZE];
        uint16_t avail_event;
    } used;
    uint16_t consumed;
};

static struct net_queue rx, tx;
static uint8_t rx_frame[NET_HEADER_SIZE + 1514];
static uint8_t tx_frame[NET_HEADER_SIZE + 1514];
static uint8_t guest_mac[6], gateway_mac[6];
static bool network_ready, rx_pending;
static uintptr_t registers;
static uint64_t physical_offset;
static uint64_t tick_hz;

static uint32_t read_reg(unsigned reg) {
    return *(volatile uint32_t *)(registers + reg);
}

static void write_reg(unsigned reg, uint32_t value) {
    *(volatile uint32_t *)(registers + reg) = value;
}

static void set_queue_address(unsigned reg, const volatile void *address) {
    uint64_t phys = (uintptr_t)address + physical_offset;
    write_reg(reg, phys);
    write_reg(reg + 4, phys >> 32);
}

static bool configure_queue(struct net_queue *queue, unsigned index) {
    write_reg(QUEUE_SEL, index);
    if (read_reg(QUEUE_READY) || read_reg(QUEUE_NUM_MAX) < NET_QUEUE_SIZE)
        return false;
    queue->available[0] = VIRTQ_AVAIL_F_NO_INTERRUPT;
    write_reg(QUEUE_NUM, NET_QUEUE_SIZE);
    set_queue_address(QUEUE_DESC, queue->descriptor);
    set_queue_address(QUEUE_DRIVER, queue->available);
    set_queue_address(QUEUE_DEVICE, &queue->used);
    asm volatile("dmb oshst" ::: "memory");
    write_reg(QUEUE_READY, 1);
    return read_reg(QUEUE_READY) == 1;
}

static bool start_device(void) {
    write_reg(STATUS, 0);
    uint64_t start = hal_cpu_cycle_count();
    while (read_reg(STATUS))
        if (hal_cpu_cycle_count() - start >= tick_hz)
            return false;

    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER;
    write_reg(STATUS, VIRTIO_STATUS_ACKNOWLEDGE);
    write_reg(STATUS, status);

    write_reg(DEVICE_FEATURES_SEL, 0);
    if (!(read_reg(DEVICE_FEATURES) & VIRTIO_NET_MAC))
        return false;
    write_reg(DEVICE_FEATURES_SEL, 1);
    if (!(read_reg(DEVICE_FEATURES) & (VIRTIO_F_VERSION_1 >> 32)))
        return false;

    write_reg(DRIVER_FEATURES_SEL, 0);
    write_reg(DRIVER_FEATURES, VIRTIO_NET_MAC);
    write_reg(DRIVER_FEATURES_SEL, 1);
    write_reg(DRIVER_FEATURES, VIRTIO_F_VERSION_1 >> 32);
    status |= VIRTIO_STATUS_FEATURES_OK;
    write_reg(STATUS, status);
    if (!(read_reg(STATUS) & VIRTIO_STATUS_FEATURES_OK) ||
        !configure_queue(&rx, 0) || !configure_queue(&tx, 1))
        return false;
    write_reg(STATUS, status | VIRTIO_STATUS_DRIVER_OK);
    return (read_reg(STATUS) & VIRTIO_STATUS_DRIVER_OK) != 0;
}

static void submit(struct net_queue *queue, unsigned index, void *buffer,
                   uint32_t length, unsigned flags) {
    uint16_t slot = queue->available[1];
    queue->descriptor[0] = (struct virtq_desc){
        .addr = (uintptr_t)buffer + physical_offset, .len = length, .flags = flags,
    };
    queue->available[2 + slot % NET_QUEUE_SIZE] = 0;
    asm volatile("dmb oshst" ::: "memory");
    queue->available[1] = slot + 1;
    asm volatile("dmb oshst" ::: "memory");
    write_reg(QUEUE_NOTIFY, index);
}

static bool complete(struct net_queue *queue, unsigned *length) {
    uint64_t start = hal_cpu_cycle_count();
    while (queue->used.index == queue->consumed) {
        if (hal_cpu_cycle_count() - start >= tick_hz)
            return false;
        hal_cpu_relax();
    }
    asm volatile("dmb oshld" ::: "memory");
    const volatile struct virtq_used_elem *entry =
        &queue->used.ring[queue->consumed % NET_QUEUE_SIZE];
    if (entry->id != 0 || queue->used.index != (uint16_t)(queue->consumed + 1))
        return false;
    *length = entry->len;
    ++queue->consumed;
    write_reg(INTERRUPT_ACK, read_reg(INTERRUPT_STATUS) & 3);
    return true;
}

static bool same_bytes(const uint8_t *a, const uint8_t *b, unsigned size) {
    for (unsigned i = 0; i < size; ++i)
        if (a[i] != b[i])
            return false;
    return true;
}

static bool exchange_arp(void) {
    static const uint8_t arp_request[] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, // Ethernet broadcast
        0, 0, 0, 0, 0, 0, 0x08, 0x06,
        0x00, 0x01, 0x08, 0x00, 6, 4, 0, 1, // Ethernet / IPv4 ARP request
        0, 0, 0, 0, 0, 0, 10, 0, 2, 15,    // Guest address
        0, 0, 0, 0, 0, 0, 10, 0, 2, 2,     // QEMU virtual gateway
    };
    for (unsigned i = 0; i < sizeof(guest_mac); ++i)
        guest_mac[i] = *(volatile uint8_t *)(registers + DEVICE_CONFIG + i);
    uint8_t *frame = tx_frame + NET_HEADER_SIZE;
    memcpy(frame, arp_request, sizeof(arp_request));
    memcpy(frame + 6, guest_mac, sizeof(guest_mac));
    memcpy(frame + 22, guest_mac, sizeof(guest_mac));
    submit(&rx, 0, rx_frame, sizeof(rx_frame), VIRTQ_DESC_F_WRITE);
    submit(&tx, 1, tx_frame, NET_HEADER_SIZE + ETHERNET_MIN, 0);

    unsigned length;
    if (!complete(&tx, &length) || length)
        return false;

    for (unsigned received = 0; received < 4; ++received) {
        if (!complete(&rx, &length) || length > sizeof(rx_frame))
            return false;
        const uint8_t *reply = rx_frame + NET_HEADER_SIZE;
        if (length >= NET_HEADER_SIZE + ARP_BYTES &&
            same_bytes(reply, guest_mac, sizeof(guest_mac)) &&
            same_bytes(reply + 12, arp_request + 12, 8) &&
            reply[20] == 0 && reply[21] == 2 &&
            same_bytes(reply + 28, arp_request + 38, 4) &&
            same_bytes(reply + 32, guest_mac, sizeof(guest_mac)) &&
            same_bytes(reply + 38, arp_request + 28, 4)) {
            memcpy(gateway_mac, reply + 22, sizeof(gateway_mac));
            return true;
        }
        submit(&rx, 0, rx_frame, sizeof(rx_frame), VIRTQ_DESC_F_WRITE);
    }
    return false;
}

static void arm_ipv4_input(struct net_packet *packet);

static int device_transmit(struct net_device *dev, const void *data, size_t length) {
    if (length > sizeof(tx_frame) - NET_HEADER_SIZE)
        return -1;
    memset(tx_frame, 0, NET_HEADER_SIZE);
    if (data != tx_frame + NET_HEADER_SIZE)
        memcpy(tx_frame + NET_HEADER_SIZE, data, length);
    submit(&tx, 1, tx_frame, NET_HEADER_SIZE + length, 0);
    unsigned used;
    if (!complete(&tx, &used) || used != 0) {
        ++dev->stats.tx_errors;
        return -1;
    }
    ++dev->stats.tx_packets;
    dev->stats.tx_bytes += length;
    return 0;
}

static bool device_link_up(struct net_device *dev) {
    (void)dev;
    return network_ready;
}

static void device_stop(struct net_device *dev) {
    (void)dev;
    network_ready = false;
    write_reg(STATUS, 0);
}

static const struct net_device_ops device_ops = {
    .transmit = device_transmit, .link_up = device_link_up, .stop = device_stop,
};
static struct net_device arm_device = {.ops = &device_ops, .persistent = true};

bool arm_net_probe(const struct arm_platform *platform, uint64_t image_offset) {
    uintptr_t mapped_page = 0;
    for (unsigned i = 0; i < platform->virtio_count; ++i) {
        registers = platform->virtio_mmio[i];
        uintptr_t page = registers & ~(ARM_PAGE_SIZE - 1UL);
        if (page != mapped_page) {
            if (mapped_page && !arm_unmap_page(mapped_page))
                return false;
            if (!arm_map_page(page, page, ARM_PAGE_DEVICE | ARM_PAGE_WRITE))
                return false;
            mapped_page = page;
        }

        if (read_reg(MAGIC) == 0x74726976 && read_reg(VERSION) == 2 &&
            read_reg(DEVICE_ID) == VIRTIO_NET_DEVICE) {
            physical_offset = image_offset;
            asm volatile("mrs %0, cntfrq_el0" : "=r"(tick_hz));
            bool passed = tick_hz && start_device() && exchange_arp();
            if (passed) {
                net_core_init();
                memcpy(arm_device.mac, guest_mac, sizeof(guest_mac));
                passed = net_device_register_early(&arm_device) == 0;
            }
            if (passed) {
                network_ready = true;
                net_set_rx_handler(arm_ipv4_input);
                arm_log("AArch64 shared network device core: PASS\n");
                arm_log("AArch64 virtio-net Ethernet and ARP: PASS\n");
            } else {
                write_reg(STATUS, 0);
                arm_unmap_page(mapped_page);
            }
            return passed;
        }
    }
    if (mapped_page)
        arm_unmap_page(mapped_page);
    return false;
}

// Bounded connected IPv4 sockets for the boot profile. The gateway and guest
// addresses match the isolated QEMU test network.
#define PEER_ADDRESS 0x0a000202U
#define GUEST_ADDRESS 0x0a00020fU
#define TCP_FIN 1
#define TCP_SYN 2
#define TCP_PUSH 8
#define TCP_ACK 16
#define NET_PAYLOAD_MAX 512
#define PROTO_TCP 6
#define PROTO_UDP 17

struct early_socket {
    unsigned protocol;
    uint16_t local_port, remote_port;
    uint32_t remote_ip, send_seq, recv_seq;
    uint32_t unacked_seq;
    unsigned unacked_len, retry_count, retry_total;
    uint8_t unacked[NET_PAYLOAD_MAX];
    uint8_t pending[NET_PAYLOAD_MAX + 60];
    unsigned pending_len;
    bool connected, eof;
};
static struct early_socket sockets[ARM_NET_SOCKET_COUNT];
static struct early_socket *active_socket;
#define socket_state (*active_socket)
static uint16_t next_port = 49152;

static uint16_t get16(const uint8_t *p) {
    return (uint16_t)p[0] << 8 | p[1];
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)get16(p) << 16 | get16(p + 2);
}

static void put16(uint8_t *p, uint16_t v) {
    p[0] = v >> 8;
    p[1] = v;
}

static void put32(uint8_t *p, uint32_t v) {
    put16(p, v >> 16);
    put16(p + 2, v);
}

static uint16_t checksum(const uint8_t *p, unsigned len, uint32_t sum) {
    while (len >= 2) {
        sum += get16(p);
        p += 2;
        len -= 2;
    }
    if (len)
        sum += (uint32_t)*p << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return ~sum;
}

static uint32_t pseudo_sum(uint32_t peer, unsigned protocol, unsigned length) {
    return (peer >> 16) + (peer & 0xffff) +
           (GUEST_ADDRESS >> 16) + (GUEST_ADDRESS & 0xffff) + protocol + length;
}

static void queue_receive(void) {
    if (!rx_pending) {
        submit(&rx, 0, rx_frame, sizeof(rx_frame), VIRTQ_DESC_F_WRITE);
        rx_pending = true;
    }
}

static bool transmit(unsigned flags, const void *data, unsigned length) {
    unsigned header = socket_state.protocol == PROTO_TCP ? 20 : 8;
    unsigned transport_size = header + length, ip_size = 20 + transport_size;
    unsigned wire = 14 + ip_size;
    if (wire < ETHERNET_MIN)
        wire = ETHERNET_MIN;
    memset(tx_frame, 0, NET_HEADER_SIZE + wire);
    uint8_t *eth = tx_frame + NET_HEADER_SIZE;
    uint8_t *ip = eth + 14, *packet = ip + 20;
    memcpy(eth, gateway_mac, 6);
    memcpy(eth + 6, guest_mac, 6);
    put16(eth + 12, 0x0800);
    ip[0] = 0x45;
    put16(ip + 2, ip_size);
    put16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = socket_state.protocol;
    put32(ip + 12, GUEST_ADDRESS);
    put32(ip + 16, socket_state.remote_ip);
    put16(ip + 10, checksum(ip, 20, 0));
    put16(packet, socket_state.local_port);
    put16(packet + 2, socket_state.remote_port);
    if (socket_state.protocol == PROTO_TCP) {
        put32(packet + 4, socket_state.send_seq);
        put32(packet + 8, socket_state.recv_seq);
        packet[12] = 5 << 4;
        packet[13] = flags;
        put16(packet + 14, NET_PAYLOAD_MAX);
    } else {
        put16(packet + 4, transport_size);
    }
    if (length)
        memcpy(packet + header, data, length);
    unsigned offset = socket_state.protocol == PROTO_TCP ? 16 : 6;
    uint16_t sum = checksum(packet, transport_size, pseudo_sum(socket_state.remote_ip, socket_state.protocol, transport_size));
    put16(packet + offset, sum ? sum : 0xffff);
    queue_receive();
    struct net_device *device = net_device_default();
    return device && device->ops->transmit(device, eth, wire) == 0;
}

static void arm_ipv4_input(struct net_packet *frame) {
    if (frame->length < 42)
        return;
    const uint8_t *eth = frame->data;
    const uint8_t *ip = eth + 14;
    unsigned ip_size = get16(ip + 2);
    unsigned proto = ip[9];
    unsigned required = proto == PROTO_TCP ? 20 : 8;
    uint32_t source = get32(ip + 12);
    if (get16(eth + 12) != 0x0800 || ip[0] != 0x45 || (get16(ip + 6) & 0x3fff) ||
        ip_size < 20 + required || ip_size > frame->length - 14U ||
        (proto != PROTO_TCP && proto != PROTO_UDP) ||
        get32(ip + 16) != GUEST_ADDRESS || checksum(ip, 20, 0))
        return;

    const uint8_t *packet = ip + 20;
    unsigned len = ip_size - 20;
    if ((proto == PROTO_UDP && get16(packet + 4) != len) ||
        ((proto == PROTO_TCP || get16(packet + 6)) &&
         checksum(packet, len, pseudo_sum(source, proto, len))))
        return;

    for (unsigned slot = 0; slot < ARM_NET_SOCKET_COUNT; ++slot) {
        struct early_socket *s = &sockets[slot];
        if (s->protocol != proto || s->remote_ip != source ||
            get16(packet) != s->remote_port || get16(packet + 2) != s->local_port)
            continue;
        if (!s->pending_len && len <= sizeof(s->pending)) {
            memcpy(s->pending, packet, len);
            s->pending_len = len;
        }
        break;
    }
}

static const uint8_t *receive(unsigned *size) {
    for (unsigned i = 0; i <= 8; ++i) {
        if (socket_state.pending_len) {
            *size = socket_state.pending_len;
            socket_state.pending_len = 0;
            return socket_state.pending;
        }
        if (i == 8)
            break;
        queue_receive();
        unsigned bytes;
        if (!complete(&rx, &bytes))
            return NULL;
        rx_pending = false;
        if (bytes <= NET_HEADER_SIZE || bytes > sizeof(rx_frame))
            continue;
        net_rx_dispatch_polled(&arm_device, rx_frame + NET_HEADER_SIZE,
                               bytes - NET_HEADER_SIZE);
    }
    return NULL;
}

static bool select_socket(int fd) {
    if (fd < ARM_NET_FD_BASE || fd >= ARM_NET_FD_BASE + ARM_NET_SOCKET_COUNT)
        return false;
    active_socket = &sockets[fd - ARM_NET_FD_BASE];
    return socket_state.protocol != 0;
}

int arm_net_socket(unsigned domain, unsigned type, unsigned protocol) {
    if (!network_ready || domain != 2 || (type != 1 && type != 2))
        return -97; // EAFNOSUPPORT
    unsigned selected = type == 1 ? PROTO_TCP : PROTO_UDP;
    if (protocol && protocol != selected)
        return -93; // EPROTONOSUPPORT
    for (unsigned slot = 0; slot < ARM_NET_SOCKET_COUNT; ++slot) {
        struct early_socket *s = &sockets[slot];
        if (!s->protocol) {
            s->protocol = selected;
            s->local_port = next_port++;
            if (next_port < 49152)
                next_port = 49152;
            return ARM_NET_FD_BASE + slot;
        }
    }
    return -24; // EMFILE
}

int arm_net_connect(int fd, uint32_t address, uint16_t port) {
    if (!select_socket(fd))
        return -9;
    if (!port || socket_state.connected)
        return -22;
    // The boot profile uses 10.0.2.15/24 and a single gateway. The gateway
    // is the only directly resolved host, and is the next hop off-subnet.
    if ((address & 0xffffff00U) == (GUEST_ADDRESS & 0xffffff00U) &&
        address != PEER_ADDRESS)
        return -113;
    if (!address || (address >> 24) >= 224 || (address >> 24) == 127)
        return -113;
    socket_state.remote_ip = address;
    socket_state.remote_port = port;
    if (socket_state.protocol == PROTO_TCP) {
        uint32_t initial = hal_cpu_cycle_count();
        socket_state.send_seq = initial;
        unsigned len;
        const uint8_t *packet = NULL;
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            if (attempt)
                ++socket_state.retry_total;
            if (!transmit(TCP_SYN, NULL, 0))
                return -5;
            packet = receive(&len);
            if (packet)
                break;
        }
        if (!packet || (packet[12] >> 4) < 5 || (packet[12] >> 4) * 4U > len ||
            (packet[13] & (TCP_SYN | TCP_ACK | 4)) != (TCP_SYN | TCP_ACK) ||
            get32(packet + 8) != initial + 1)
            return -110;
        socket_state.send_seq = initial + 1;
        socket_state.recv_seq = get32(packet + 4) + 1;
        if (!transmit(TCP_ACK, NULL, 0))
            return -5;
    }
    socket_state.connected = true;
    return 0;
}

int arm_net_send(int fd, const void *data, unsigned length) {
    if (!select_socket(fd) || !socket_state.connected)
        return -9;
    if (!length || length > NET_PAYLOAD_MAX)
        return -22;
    bool tcp = socket_state.protocol == PROTO_TCP;
    if (tcp && socket_state.unacked_len)
        return -11; // one outstanding segment per connection.
    if (!transmit(tcp ? TCP_ACK | TCP_PUSH : 0, data, length))
        return -5;
    if (tcp) {
        socket_state.unacked_seq = socket_state.send_seq;
        socket_state.unacked_len = length;
        socket_state.retry_count = 0;
        memcpy(socket_state.unacked, data, length);
        socket_state.send_seq += length;
    }
    return length;
}

int arm_net_recv(int fd, void *data, unsigned capacity) {
    if (!select_socket(fd) || !socket_state.connected)
        return -9;
    if (socket_state.eof || !capacity)
        return 0;
    for (unsigned i = 0; i < 8; ++i) {
        unsigned size;
        const uint8_t *packet = receive(&size);
        if (!packet) {
            if (!socket_state.unacked_len || socket_state.retry_count++ >= 2)
                return -110;
            uint32_t next = socket_state.send_seq;
            socket_state.send_seq = socket_state.unacked_seq;
            bool sent = transmit(TCP_ACK | TCP_PUSH, socket_state.unacked, socket_state.unacked_len);
            socket_state.send_seq = next;
            if (!sent)
                return -5;
            ++socket_state.retry_total;
            continue;
        }
        bool tcp = socket_state.protocol == PROTO_TCP;
        unsigned header = tcp ? (packet[12] >> 4) * 4U : 8;
        if (header > size || (tcp && header < 20))
            return -5;
        unsigned length = size - header;
        if (tcp) {
            unsigned flags = packet[13];
            if (flags & 4)
                return -104; // ECONNRESET
            if (get32(packet + 4) != socket_state.recv_seq || !(flags & TCP_ACK) ||
                get32(packet + 8) != socket_state.send_seq)
                continue;
            socket_state.unacked_len = 0;
            if (!length && !(flags & TCP_FIN))
                continue;
            if (length > capacity)
                return -90; // EMSGSIZE, the boot profile uses one segment per read.
            memcpy(data, packet + header, length);
            socket_state.eof = (flags & TCP_FIN) != 0;
            socket_state.recv_seq += length + socket_state.eof;
            if (!transmit(TCP_ACK, NULL, 0))
                return -5;
        } else {
            if (length > capacity)
                length = capacity;
            memcpy(data, packet + header, length);
        }
        return length;
    }
    return -110;
}

int arm_net_close(int fd) {
    if (!select_socket(fd))
        return -9;
    if (socket_state.connected && socket_state.protocol == PROTO_TCP)
        transmit(TCP_FIN | TCP_ACK, NULL, 0);
    if (socket_state.protocol == PROTO_TCP && socket_state.retry_total >= 2 &&
        socket_state.eof)
        arm_log("AArch64 TCP retransmission: PASS\n");
    memset(&socket_state, 0, sizeof(socket_state));
    return 0;
}
