#include <arpa/inet.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int connect_peer(int type, unsigned port, uint32_t ip) {
    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(ip),
    };
    int fd = socket(AF_INET, type, 0);
    if (fd < 0)
        return -1;
    if (connect(fd, (const struct sockaddr *)&address, sizeof(address))) {
        close(fd);
        return -1;
    }
    return fd;
}

static int dns_lookup(int *tcp) {
    static const uint8_t query[] = {
        0x41, 0x56, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0,
        5, 'a', 'v', 'o', 'r', 'y', 4, 't', 'e', 's', 't', 0, 0, 1, 0, 1,
    };
    static const uint8_t result[] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 10, 0, 2, 2};
    uint8_t response[128];
    int fd = connect_peer(SOCK_DGRAM, 53, 0x0a000202);
    if (fd < 0)
        return -1;
    ssize_t n = -1;
    if (send(fd, query, sizeof(query), 0) == sizeof(query)) {
        // Connect TCP while the DNS answer is queued. The kernel must
        // preserve the UDP reply while waiting for the TCP SYN-ACK.
        *tcp = connect_peer(SOCK_STREAM, 8080, 0xc6336402U);
        if (*tcp >= 0)
            n = recv(fd, response, sizeof(response), 0);
    }
    close(fd);
    if (n != sizeof(query) + sizeof(result) || response[0] != 0x41 || response[1] != 0x56 ||
        response[2] != 0x81 || response[3] != 0x80 || response[7] != 1 ||
        memcmp(response + 12, query + 12, sizeof(query) - 12) ||
        memcmp(response + sizeof(query), result, sizeof(result)))
        return -1;
    static const char message[] = "AArch64 userspace DNS over UDP: PASS\n";
    write(1, message, sizeof(message) - 1);
    return 0;
}

static int tcp_exchange(int fd) {
    static const char request[] = "avory-tcp";
    static const char expected[] = "avory-reply";
    char response[64];
    ssize_t n = send(fd, request, sizeof(request) - 1, 0) == sizeof(request) - 1 ?
                recv(fd, response, sizeof(response), 0) : -1;
    close(fd);
    if (n != sizeof(expected) - 1 || memcmp(response, expected, sizeof(expected) - 1))
        return -1;
    static const char message[] = "AArch64 userspace TCP request and reply: PASS\n";
    write(1, message, sizeof(message) - 1);
    return 0;
}

int main(void) {
    int tcp = -1;
    if (dns_lookup(&tcp)) {
        if (tcp >= 0)
            close(tcp);
        return 1;
    }
    return tcp_exchange(tcp) == 0 ? 7 : 1;
}
