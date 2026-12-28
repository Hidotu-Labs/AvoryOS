"""Boot-test /dev/video0 with a made-up USB camera.

FakeCamera speaks the usbredir protocol to QEMU's usb-redir device, so the
guest sees a high-speed UVC camera on a real (emulated) xHCI or EHCI
controller. The guest films, compares every byte, and then has the camera
unplugged and plugged in again."""

import argparse
import select
import socket
import struct
import threading
import time

from boot_probe import ROOT, run_probe

WIDTH, HEIGHT = 320, 240
FRAME = WIDTH * HEIGHT * 2
MAX_PACKET = 1024 | 2 << 11  # Three transactions of 1024 bytes
PATTERN = bytes((j * 7 + (j >> 8)) & 255 for j in range(FRAME + 31 * 256))

HELLO, CONNECT, DISCONNECT, RESET, INTERFACE_INFO, EP_INFO, SET_CONFIG = range(7)
CONFIG_STATUS, SET_ALT, ALT_STATUS = 8, 9, 11
START_ISO, STOP_ISO, ISO_STATUS = 12, 13, 14
CONTROL, ISO = 100, 102
# connect_device_version, ep_info_max_packet_size, 64bits_ids, 32bits_bulk_length
CAPS = 1 << 1 | 1 << 4 | 1 << 5 | 1 << 6


def descriptor(*body):
    data = b"".join(x if isinstance(x, bytes) else bytes([x]) for x in body)
    return bytes([len(data) + 1]) + data


def w(value):
    return struct.pack("<H", value)


def d(value):
    return struct.pack("<I", value)


def configuration():
    yuy2 = b"YUY2" + bytes.fromhex("000010008000 00aa00389b71")
    frame = descriptor(0x24, 5, 1, 0, w(WIDTH), w(HEIGHT), d(1000), d(1000),
                       d(FRAME), d(333333), 1, d(333333))
    fmt = descriptor(0x24, 4, 1, 1, yuy2, 16, 1, 0, 0, 0, 0)
    head = descriptor(0x24, 1, 1, w(14 + len(fmt) + len(frame)), 0x81, 0, 3, 0, 0,
                      0, 1, 0)
    body = (descriptor(11, 0, 2, 0x0E, 3, 0, 0) +
            descriptor(4, 0, 0, 0, 0x0E, 1, 0, 0) +
            descriptor(0x24, 1, w(0x110), w(24), d(48000000), 1, 1) +
            descriptor(0x24, 5, 2, 1, w(0), 2, w(1), 0) +
            descriptor(4, 1, 0, 0, 0x0E, 2, 0, 0) + head + fmt + frame +
            descriptor(4, 1, 1, 1, 0x0E, 2, 0, 0) +
            descriptor(5, 0x81, 5, w(MAX_PACKET), 1))
    return descriptor(2, w(9 + len(body)), 2, 1, 0, 0x80, 250) + body


DEVICE = descriptor(1, w(0x200), 0xEF, 2, 1, 64, w(0x1D6B), w(0x0102), w(0x100),
                    0, 2, 0, 1)


class FakeCamera(threading.Thread):
    """One plugged-in camera; closing the connection is not needed to unplug."""

    def __init__(self, path, serial_log):
        super().__init__(daemon=True)
        self.path, self.log = path, serial_log
        self.wide_ids = False
        self.alt = self.configured = 0
        self.probe = bytes(34)
        self.brightness = 0
        self.streaming = False
        self.error = None
        self.frames = 0
        self.plugged = False

    def run(self):
        try:
            self.serve()
        except (BrokenPipeError, ConnectionResetError):
            pass  # The virtual machine is gone
        except Exception as error:  # Reported by the main thread
            self.error = error

    def send(self, kind, body, ident=0):
        head = struct.pack("<IIQ" if self.wide_ids else "<III", kind, len(body), ident)
        self.sock.sendall(head + body)

    def receive(self, size):
        data = b""
        while len(data) < size:
            part = self.sock.recv(size - len(data))
            if not part:
                raise ConnectionResetError
            data += part
        return data

    def endpoints(self):
        kinds, intervals, sizes = [255] * 32, [0] * 32, [0] * 32
        kinds[0] = kinds[16] = 0
        sizes[0] = sizes[16] = 64
        interfaces = [0] * 32
        if self.alt:
            kinds[17], intervals[17], interfaces[17], sizes[17] = 1, 1, 1, MAX_PACKET
        self.send(EP_INFO, bytes(kinds) + bytes(intervals) + bytes(interfaces) +
                  struct.pack("<32H", *sizes))

    def plug(self):
        self.alt = self.configured = 0
        self.streaming = False
        pad = bytes(30)
        self.send(INTERFACE_INFO, d(2) + bytes([0, 1]) + pad + bytes([14, 14]) + pad +
                  bytes([1, 2]) + pad + bytes(32))
        self.endpoints()
        self.send(CONNECT, bytes([2, 0xEF, 2, 1]) + w(0x1D6B) + w(0x0102) + w(0x100))
        self.plugged = True

    def serve(self):
        deadline = time.monotonic() + 10
        while True:
            self.sock = socket.socket(socket.AF_UNIX)
            try:
                self.sock.connect(self.path)
                break
            except OSError:
                self.sock.close()
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.05)
        self.send(HELLO, b"avory fake camera".ljust(64, b"\0") + d(CAPS))
        kind, size, _ = struct.unpack("<III", self.receive(12))
        assert kind == HELLO and size >= 68, "no usbredir hello"
        caps = struct.unpack("<I", self.receive(size)[64:68])[0]
        assert caps & CAPS == CAPS, f"QEMU offers only {caps:#x}"
        self.wide_ids = True
        self.plug()
        unplugged_at = None
        next_check = 0
        while True:
            now = time.monotonic()
            if self.streaming:
                self.stream(now)
            if now >= next_check and unplugged_at is None:
                next_check = now + 0.1
                if self.log.exists() and b"USBCAM: UNPLUG" in self.log.read_bytes():
                    self.streaming = self.plugged = False
                    self.send(DISCONNECT, b"")
                    unplugged_at = now
            if unplugged_at and not self.plugged and now > unplugged_at + 1.5:
                self.plug()
            if select.select([self.sock], [], [], 0.002 if self.streaming else 0.05)[0]:
                self.handle()

    def stream(self, now):
        due = int((now - self.started) * 8000) - self.sent
        if due < 16:
            return
        out = []
        for _ in range(min(due, 400)):
            # 51 packets of picture, then headers until 1/30 s is over
            n = min(3060, max(0, FRAME - self.offset))
            info = 0x80 | self.frames & 1 | (2 if 0 < n == FRAME - self.offset else 0)
            data = bytes([12, info]) + bytes(10)
            if n:
                at = self.offset + self.frames % 256 * 31
                data += PATTERN[at:at + n]
            self.offset += n
            self.sent += 1
            self.slot += 1
            if self.slot == 266:
                self.slot = self.offset = 0
                self.frames += 1
            out.append(struct.pack("<IIQBBH", ISO, 4 + len(data), self.sent, 0x81, 0,
                                   len(data)) + data)
        self.sock.sendall(b"".join(out))

    def handle(self):
        kind, size, ident = struct.unpack("<IIQ", self.receive(16))
        body = self.receive(size)
        if kind == SET_CONFIG:
            self.configured = body[0]
            self.endpoints()
            self.send(CONFIG_STATUS, bytes([0, body[0]]), ident)
        elif kind == SET_ALT:
            assert body[0] == 1 and body[1] < 2, "wrong interface"
            self.alt = body[1]
            self.streaming = False
            self.endpoints()
            self.send(ALT_STATUS, bytes([0, body[0], body[1]]), ident)
        elif kind == START_ISO:
            assert body[0] == 0x81 and self.alt, "stream without bandwidth"
            self.streaming = True
            self.started, self.sent = time.monotonic(), 0
            self.slot = self.offset = 0
            self.send(ISO_STATUS, bytes([0, 0x81]), ident)
        elif kind == STOP_ISO:
            self.streaming = False
            self.send(ISO_STATUS, bytes([0, 0x81]), ident)
        elif kind == CONTROL and self.plugged:
            endpoint, request, rtype, _, value, index, length = struct.unpack(
                "<BBBBHHH", body[:10])
            reply = self.control(rtype, request, value, index, length, body[10:])
            status = 4 if reply is None else 0  # 4: stall
            data = (reply or b"")[:length] if rtype & 0x80 else b""
            done = len(data) if rtype & 0x80 else length
            self.send(CONTROL, struct.pack("<BBBBHHH", endpoint, request, rtype, status,
                                           value, index, done) + data, ident)

    def control(self, rtype, request, value, index, length, data):
        if rtype == 0x80 and request == 6:
            if value >> 8 == 1:
                return DEVICE
            if value >> 8 == 2:
                return configuration()
            if value == 0x300:
                return b"\x04\x03\x09\x04"
            if value == 0x302:
                text = "Avory Test Camera".encode("utf-16le")
                return bytes([len(text) + 2, 3]) + text
            return None
        if rtype == 0x80 and request == 0:
            return b"\0\0"
        if index == 1 and value in (0x100, 0x200):  # Probe and commit
            if rtype == 0x21 and request == 1:
                self.probe = data[:18] + d(FRAME) + d(3072) + data[26:]
                return b""
            return self.probe if request == 0x81 else None
        if index == 0x200 and value == 0x200:  # Brightness
            if request == 1:
                self.brightness = struct.unpack("<h", data)[0]
                return b""
            values = {0x81: self.brightness, 0x82: -10, 0x83: 10, 0x84: 1, 0x87: 0}
            return struct.pack("<h", values[request]) if request in values else None
        return None


GUEST = r"""
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define W 320
#define H 240
#define FRAME (W * H * 2)
#define YUYV 0x56595559u
static void die(int line, const char *what) {
    printf("USBCAM: FAIL line %d: %s (errno %d)\n", line, what, errno);
    fflush(stdout);
    reboot(RB_AUTOBOOT);
    for (;;) pause();
}
#define CHECK(c) do { if (!(c)) die(__LINE__, #c); } while (0)
static double seconds(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static void show(const char *path) {
    char line[256];
    FILE *f = fopen(path, "r");
    int on = 0;
    while (f && fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "USB cameras", 11)) on = 1;
        if (on) fputs(line, stdout);
    }
    if (f) fclose(f);
}
static int wait_for_node(int present) {
    for (int i = 0; i < 1000; i++) {
        struct stat st;
        if ((stat("/dev/video0", &st) == 0) == present) return 1;
        usleep(10000);
    }
    return 0;
}
static int is(const char *path, const char *want) {
    char buf[128] = "";
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    buf[n < 0 ? 0 : n] = 0;
    return !strcmp(buf, want);
}
static unsigned char expected[FRAME + 31 * 256], *map[4];
static struct vl_buffer buf(int i) {
    struct vl_buffer b = {.index = i, .type = 1, .memory = 1};
    return b;
}
static int start(void) {
    int fd = open("/dev/video0", O_RDWR), type = 1;
    CHECK(fd >= 0);
    struct vl_format f = {.type = 1};
    f.pix.width = W; f.pix.height = H; f.pix.pixelformat = YUYV;
    CHECK(!ioctl(fd, VL_S_FMT, &f) && f.pix.width == W && f.pix.sizeimage == FRAME);
    struct vl_requestbuffers r = {.count = 4, .type = 1, .memory = 1};
    CHECK(!ioctl(fd, VL_REQBUFS, &r) && r.count == 4);
    for (int i = 0; i < 4; i++) {
        struct vl_buffer b = buf(i);
        CHECK(!ioctl(fd, VL_QUERYBUF, &b));
        map[i] = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.offset);
        CHECK(map[i] != MAP_FAILED);
        CHECK(!ioctl(fd, VL_QBUF, &b));
    }
    CHECK(!ioctl(fd, VL_STREAMON, &type));
    return fd;
}
static void film(int fd, int pictures) {
    unsigned gaps = 0, last = 0;
    double begin = seconds();
    for (int n = 0; n < pictures; n++) {
        struct pollfd p = {fd, POLLIN, 0};
        int r = poll(&p, 1, 5000);
        if (r != 1) show("/proc/usb");
        CHECK(r == 1 && (p.revents & POLLIN));
        struct vl_buffer b = buf(0);
        CHECK(!ioctl(fd, VL_DQBUF, &b) && b.bytesused == FRAME);
        int same = 0;
        for (int shift = 0; shift < 256 && !same; shift++)
            same = !memcmp(map[b.index], expected + shift * 31, FRAME);
        CHECK(same);
        if (n) gaps += b.sequence - last - 1;
        last = b.sequence;
        CHECK(!ioctl(fd, VL_QBUF, &b));
    }
    printf("USBCAM: %d pictures, none damaged, %u missed, %.1f per second\n", pictures,
           gaps, pictures / (seconds() - begin));
}
int main(void) {
    mount("proc", "/proc", "proc", 0, 0);
    mount("sysfs", "/sys", "sysfs", 0, 0);
    mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
    int con = open("/dev/console", O_RDWR);
    if (con >= 0) { dup2(con, 1); dup2(con, 2); }
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("USBCAM: START\n");
    for (unsigned j = 0; j < sizeof(expected); j++)
        expected[j] = (unsigned char)(j * 7 + (j >> 8));
    if (!wait_for_node(1)) { show("/proc/usb"); CHECK(!"no /dev/video0"); }
    struct stat st;
    CHECK(!stat("/dev/video0", &st) && S_ISCHR(st.st_mode));
    CHECK(major(st.st_rdev) == 81 && minor(st.st_rdev) == 0);
    usleep(100000);
    CHECK(is("/sys/class/video4linux/video0/dev", "81:0\n"));
    CHECK(is("/sys/class/video4linux/video0/name", "Avory Test Camera\n"));
    CHECK(is("/sys/dev/char/81:0/uevent", "MAJOR=81\nMINOR=0\nDEVNAME=video0\n"));

    int fd = start();
    struct vl_capability cap;
    CHECK(!ioctl(fd, VL_QUERYCAP, &cap) && !strcmp((char *)cap.card, "Avory Test Camera"));
    struct vl_control c = {0x980900, 7};
    CHECK(!ioctl(fd, VL_S_CTRL, &c));
    c.value = 0;
    CHECK(!ioctl(fd, VL_G_CTRL, &c) && c.value == 7);
    film(fd, 150);
    show("/proc/usb");

    /* An empty queue: O_NONBLOCK returns, and a signal ends a blocking wait. */
    int type = 1;
    struct vl_buffer b = buf(0);
    CHECK(!ioctl(fd, VL_STREAMOFF, &type) && !ioctl(fd, VL_STREAMON, &type));
    CHECK(!fcntl(fd, F_SETFL, O_NONBLOCK));
    CHECK(ioctl(fd, VL_DQBUF, &b) == -1 && errno == EAGAIN);
    CHECK(!fcntl(fd, F_SETFL, 0));
    pid_t child = fork();
    if (!child) { ioctl(fd, VL_DQBUF, &b); _exit(1); }
    usleep(200000);
    int status;
    CHECK(!kill(child, SIGKILL) && waitpid(child, &status, 0) == child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);

    /* Killed in the middle of filming: the camera is free again afterwards. */
    for (int i = 0; i < 4; i++) munmap(map[i], FRAME);
    close(fd);
    child = fork();
    if (!child) { fd = start(); film(fd, 100000); _exit(1); }
    sleep(1);
    CHECK(!kill(child, SIGKILL) && waitpid(child, &status, 0) == child);
    usleep(300000);
    fd = start();
    film(fd, 30);

    printf("USBCAM: UNPLUG\n");
    double limit = seconds() + 10;
    int r;
    do {
        b = buf(0);
        r = ioctl(fd, VL_DQBUF, &b);
        if (!r) ioctl(fd, VL_QBUF, &b);
    } while (!r && seconds() < limit);
    CHECK(r == -1 && errno == ENODEV);
    CHECK(wait_for_node(0));
    close(fd);
    CHECK(map[0][100] == map[0][100]); /* Still mapped */
    for (int i = 0; i < 4; i++) munmap(map[i], FRAME);
    CHECK(wait_for_node(1));
    fd = start();
    film(fd, 60);
    printf("USBCAM: PASS\n");
    fflush(stdout);
    sync();
    reboot(RB_AUTOBOOT);
    for (;;) pause();
}
"""


def boot(controller, accel):
    name = f"usbcam-{controller}"
    out = ROOT / "build" / name
    out.mkdir(parents=True, exist_ok=True)
    path = out / "camera.sock"
    path.unlink(missing_ok=True)
    (out / "serial.log").unlink(missing_ok=True)
    abi = (ROOT / "kernel/src/drivers/usb/v4l2_abi.h").read_text()
    camera = FakeCamera(str(path), out / "serial.log")
    device = {"xhci": "qemu-xhci", "nec": "nec-usb-xhci", "ehci": "usb-ehci"}[controller]
    try:
        run_probe(name, "#include <signal.h>\n" + abi + GUEST, "USBCAM: PASS", timeout=60,
                  accel=accel, cpus=2, started=lambda process, out: camera.start(),
                  qemu_args=("-chardev", f"socket,id=cam,path={path},server=on,wait=off",
                             "-device", f"{device},id=usbtest",
                             "-device", "usb-redir,chardev=cam,bus=usbtest.0"))
    finally:
        if camera.error:
            print(f"fake camera failed: {camera.error!r}")
    for line in (out / "serial.log").read_text(errors="replace").splitlines():
        if "USBCAM:" in line or "[USB-VIDEO]" in line:
            print(f"  {controller}: {line.strip()}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--accel", default="kvm")
    parser.add_argument("--controller", choices=("xhci", "nec", "ehci"), action="append")
    args = parser.parse_args()
    for item in args.controller or ("xhci", "ehci"):
        boot(item, args.accel)
    print("USB_CAMERA_TEST: PASS")
