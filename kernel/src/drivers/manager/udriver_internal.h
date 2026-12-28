/* Shared by udriver.c and the files split from it. Not for use elsewhere. */
#ifndef SRC_DRIVERS_MANAGER_UDRIVER_INTERNAL_H
#define SRC_DRIVERS_MANAGER_UDRIVER_INTERNAL_H

#include "drivers/manager/udriver.h"
#include "apic/lapic.h"
#include "console/klog.h"
#include <ascension/cpu/irq.h>
#include "drivers/manager/device.h"
#include "drivers/pci/pci.h"
#include "drivers/pci/pci_irq.h"
#include <ascension/fs/devfs.h>
#include <ascension/fs/sysfs_pci.h>
#include <ascension/fs/vfs.h>
#include <ascension/io/io.h>
#include "lib/string.h"
#include <ascension/mm/heap.h>
#include <ascension/mm/dma_alloc.h>
#include "arch/uaccess.h"
#include <ascension/mm/pmm.h>
#include <ascension/mm/vmm.h>
#include "net/core.h"
#include <ascension/sched/capability.h>
#include <ascension/sched/sched.h>
#include <ascension/sched/wait.h>
#include <ascension/socket/epoll.h>

#define UDRIVER_MAX_CLAIMS 16U
#define UDRIVER_MAX_MAPPINGS 32U
#define UDRIVER_MAX_IRQ_DISPATCH 64U
#define UDRIVER_MAX_DMA_BUFFERS 16U
#define UDRIVER_NET_TX_DEPTH 16U

struct udriver_session;

struct udriver_net_endpoint {
  struct udriver_session *session;
  struct device *device;
  struct net_device netdev;
  struct udrv_net_frame tx[UDRIVER_NET_TX_DEPTH];
  uint32_t tx_head;
  uint32_t tx_tail;
  bool active;
  bool link_up;
};

struct udriver_dma_buffer {
  struct device *device;
  dma_buffer_t *buffer;
  uint32_t flags;
  uint16_t handle;
};

struct udriver_irq_binding {
  struct udriver_session *session;
  struct device *device;
  struct pci_device *pci;
  struct pci_irq irq;
  uint64_t pending;
  uint64_t total;
  uint32_t mode;
  uint8_t vector;
  bool active;
  bool legacy;
  bool masked;
  bool overflow;
  bool hardware_backed;
};

struct udriver_session {
  uint32_t owner_tgid;
  bool registered;
  char driver_name[UDRV_NAME_LEN];
  char bus_name[UDRV_BUS_LEN];
  char id_names[UDRV_MAX_IDS][UDRV_DEVICE_LEN];
  struct device_id ids[UDRV_MAX_IDS];
  struct driver driver;
  struct device *claims[UDRIVER_MAX_CLAIMS];
  uint16_t claim_tokens[UDRIVER_MAX_CLAIMS];
  bool claim_bus_master[UDRIVER_MAX_CLAIMS];
  uint16_t next_token;
  uint16_t next_dma_handle;
  size_t claim_count;
  struct {
    struct device *device;
    uint64_t address;
    uint64_t length;
    uint64_t *pml4;
    uint16_t dma_handle;
  } mappings[UDRIVER_MAX_MAPPINGS];
  struct udriver_irq_binding irqs[UDRIVER_MAX_CLAIMS];
  struct udriver_dma_buffer dma[UDRIVER_MAX_DMA_BUFFERS];
  uint64_t dma_total;
  struct udriver_net_endpoint net;
  wait_queue_t irq_waitq;
  vfs_node_t *control_node;
  spinlock_t lock;
};

static bool session_is_owner(struct udriver_session *session);

struct pci_device *pci_for_device(struct device *device);
struct udriver_session *udriver_session_create(uint32_t owner_tgid);
int udriver_session_register(struct udriver_session *session,
                             const struct udrv_register *request);
int udriver_session_claim(struct udriver_session *session,
                          const char *device_name);
int udriver_session_release(struct udriver_session *session,
                            const char *device_name);
int udriver_session_status(struct udriver_session *session,
                           struct udrv_status *status);
void udriver_session_destroy(struct udriver_session *session);
struct device *claimed_device(struct udriver_session *session,
                                     const char *name, uint16_t *token);
struct pci_device *claimed_pci(struct udriver_session *session,
                                      const char *name);
void release_irq_binding(struct udriver_irq_binding *binding);
int irq_setup(struct udriver_session *session,
                     struct udrv_irq_setup *request);
int irq_control(struct udriver_session *session,
                       struct udrv_irq_control *request);
int net_register_endpoint(struct udriver_session *session,
                                 const struct udrv_net_register *request);
uint32_t driverctl_read(vfs_node_t *node, uint32_t offset,
                               uint32_t size, uint8_t *buffer);
void revoke_dma_mappings(struct udriver_session *session,
                                uint16_t handle);
int bus_master_control_for_device(
    struct udriver_session *session, struct device *device,
    struct pci_device *pci, struct udrv_bus_master *request, bool execute);

static inline bool bounded_name(const char *name, size_t capacity) {
  if (!name || !name[0])
    return false;
  for (size_t i = 0; i < capacity; i++)
    if (name[i] == '\0')
      return true;
  return false;
}

static inline uint64_t resource_length(const struct resource *resource) {
  return resource && resource->end >= resource->start
             ? resource->end - resource->start + 1
             : 0;
}

static inline bool session_is_owner(struct udriver_session *session) {
  struct thread *current = sched_get_current();
  return session && current && current->tgid == session->owner_tgid;
}

#endif
