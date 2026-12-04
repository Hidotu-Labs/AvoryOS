"""Isolated Ethernet peer for the AArch64 virtio-net boot test."""
import socket
import struct
import sys
from pathlib import Path

MAC = bytes.fromhex("525400abcdef")
IP = bytes((10, 0, 2, 2))
GUEST = bytes((10, 0, 2, 15))
ROUTED = bytes((198, 51, 100, 2))


def checksum(data):
    if len(data) % 2:
        data += b"\0"
    words = struct.unpack(f"!{len(data) // 2}H", data)
    total = sum(words)
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return ~total & 0xFFFF


def wrap_ip(mac, proto, payload, source=IP):
    header = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), 0, 0x4000,
                         64, proto, 0, source, GUEST)
    header = header[:10] + struct.pack("!H", checksum(header)) + header[12:]
    return (mac + MAC + b"\x08\x00" + header + payload).ljust(60, b"\0")


def wrap_tcp(mac, port, seq, ack, flags, payload=b""):
    packet = struct.pack("!HHIIBBHHH", 8080, port, seq, ack, 0x50, flags, 512, 0, 0)
    packet += payload
    pseudo = ROUTED + GUEST + struct.pack("!BBH", 0, 6, len(packet))
    packet = packet[:16] + struct.pack("!H", checksum(pseudo + packet)) + packet[18:]
    return wrap_ip(mac, 6, packet, ROUTED)


def reply(data, dropped):
    if len(data) < 42:
        return None
    mac = data[6:12]
    if data[12:14] == b"\x08\x06" and data[20:22] == b"\x00\x01" and data[38:42] == IP:
        arp = data[14:20] + b"\x00\x02" + MAC + IP + mac + GUEST
        return (mac + MAC + b"\x08\x06" + arp).ljust(60, b"\0")
    if data[12:14] != b"\x08\x00" or data[26:30] != GUEST or data[30:34] not in (IP, ROUTED):
        return None
    end = 14 + struct.unpack_from("!H", data, 16)[0]
    packet = data[34:end]
    proto = data[23]
    port, target = struct.unpack_from("!HH", packet)
    if proto == 17 and target == 53 and data[30:34] == IP:
        q = packet[8:]
        if q[12:] != b"\x05avory\x04test\0\0\x01\0\x01":
            return None
        answer = q[:2] + b"\x81\x80\0\x01\0\x01\0\0\0\0" + q[12:]
        answer += b"\xc0\x0c\0\x01\0\x01\0\0\0\x3c\0\x04" + IP
        udp = struct.pack("!HHHH", 53, port, 8 + len(answer), 0) + answer
        return wrap_ip(mac, 17, udp)
    if proto == 6 and target == 8080 and len(packet) >= 20 and data[30:34] == ROUTED:
        seq, ack = struct.unpack_from("!II", packet, 4)
        flags = packet[13]
        if flags == 2:
            key = (port, "syn")
            if key not in dropped:
                dropped.add(key)
                return None
            return wrap_tcp(mac, port, 0x1000, (seq + 1) & 0xFFFFFFFF, 0x12)
        payload = packet[(packet[12] >> 4) * 4:]
        if flags == 0x18 and ack == 0x1001 and payload == b"avory-tcp":
            key = (port, "data")
            if key not in dropped:
                dropped.add(key)
                return None
            return wrap_tcp(mac, port, 0x1001, (seq + len(payload)) & 0xFFFFFFFF,
                            0x19, b"avory-reply")
    return None


def main():
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
        server.bind(sys.argv[1])
        server.listen(1)
        server.settimeout(45)
        Path(sys.argv[2]).touch()
        with server.accept()[0] as peer, peer.makefile("rb") as frames:
            peer.settimeout(45)
            dropped = set()
            while size_bytes := frames.read(4):
                if len(size_bytes) != 4:
                    raise SystemExit("Truncated QEMU frame length")
                size = struct.unpack("!I", size_bytes)[0]
                if not 14 <= size <= 1518:
                    raise SystemExit("Invalid QEMU frame length")
                packet = frames.read(size)
                if len(packet) != size:
                    raise SystemExit("Truncated QEMU frame")
                answer = reply(packet, dropped)
                if answer is not None:
                    peer.sendall(struct.pack("!I", len(answer)) + answer)


if __name__ == "__main__":
    main()
