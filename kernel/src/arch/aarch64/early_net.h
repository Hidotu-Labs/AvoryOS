#ifndef AVORY_AARCH64_EARLY_NET_H
#define AVORY_AARCH64_EARLY_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ARM_NET_FD_BASE 32
#define ARM_NET_SOCKET_COUNT 4

int arm_net_socket(unsigned domain, unsigned type, unsigned protocol);
int arm_net_connect(int fd, uint32_t address, uint16_t port);
int arm_net_send(int fd, const void *data, unsigned length);
int arm_net_recv(int fd, void *data, unsigned capacity);
int arm_net_close(int fd);

#endif
