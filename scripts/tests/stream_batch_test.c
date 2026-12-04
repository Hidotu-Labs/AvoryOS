#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void)
{
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) < 0) {
        perror("socketpair");
        return 1;
    }

    static char first[512 * 1024];
    memset(first, 'A', sizeof(first));
    char second = 'B';
    struct iovec vectors[] = {
        { .iov_base = first, .iov_len = sizeof(first) },
        { .iov_base = &second, .iov_len = 1 },
    };
    struct mmsghdr messages[] = {
        { .msg_hdr = { .msg_iov = &vectors[0], .msg_iovlen = 1 } },
        { .msg_hdr = { .msg_iov = &vectors[1], .msg_iovlen = 1 } },
    };

    int count = sendmmsg(pair[0], messages, 2, MSG_DONTWAIT | MSG_NOSIGNAL);
    unsigned sent = messages[0].msg_len;
    if (count != 1 || sent == 0 || sent >= sizeof(first) || messages[1].msg_len) {
        fprintf(stderr, "expected one short message, got %d (%u, %u bytes)\n",
                count, sent, messages[1].msg_len);
        return 1;
    }

    size_t received = 0;
    char buffer[4096];
    ssize_t size;
    while ((size = recv(pair[1], buffer, sizeof(buffer), 0)) > 0) {
        if (memchr(buffer, 'B', (size_t)size)) {
            fprintf(stderr, "second message overtook the remainder of the first\n");
            return 1;
        }
        received += (size_t)size;
    }

    int receive_error = errno;
    close(pair[0]);
    close(pair[1]);
    if (size != -1 || receive_error != EAGAIN || received != sent) {
        fprintf(stderr, "expected %u bytes on the stream, received %zu\n",
                sent, received);
        return 1;
    }
    printf("STREAM_BATCH short write stopped batch after %u bytes\n", sent);
    return 0;
}
