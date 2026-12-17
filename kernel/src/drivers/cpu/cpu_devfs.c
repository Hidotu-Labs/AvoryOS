/*
 * Native /dev/cpu/N/{cpuid,msr} character devices.
 *
 * ABI follows Linux's x86 cpuid/msr drivers:
 *   cpuid: file offset = (subleaf << 32) | leaf; reads 16-byte
 *          {eax, ebx, ecx, edx} records and requires a 16-byte multiple.
 *   msr:   file offset = MSR index; reads/writes 8-byte values and requires
 *          an 8-byte multiple.  Writes and reads need CAP_SYS_RAWIO, and
 *          accesses are executed on the requested logical CPU.
 *
 * The nodes are mode 0444 (cpuid) and 0600 (msr) under /dev/cpu/N for every
 * online CPU.  Unsupported MSRs fail with EIO via rdmsr_safe()/wrmsr_safe().
 */

#include <ascension/cpu/smp_call.h>
#include <ascension/cpu/features.h>
#include <ascension/cpu/msr.h>
#include <ascension/fs/devfs.h>
#include <ascension/fs/vfs.h>
#include <ascension/sched/capability.h>
#include <ascension/sched/sched.h>
#include <ascension/mm/heap.h>
#include "../../console/klog.h"
#include "../../lib/string.h"
#include "../../lock/spinlock.h"
#include "smp/smp.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CPUID_MAJOR 203u
#define MSR_MAJOR 202u
#define CPU_NODE_MAX_DEPTH 16u

struct cpu_dev_ctx {
  uint32_t cpu_id;
};

static struct cpu_dev_ctx cpu_cpuid_ctx[MAX_CPUS];
static struct cpu_dev_ctx cpu_msr_ctx[MAX_CPUS];
static volatile bool cpu_dev_ready;

struct cpuid_call {
  uint32_t leaf;
  uint32_t subleaf;
  uint32_t regs[4];
};

struct msr_call {
  uint32_t msr;
  uint64_t value;
  bool write;
  bool failed;
};

static void cpuid_on_cpu(void *arg) {
  struct cpuid_call *call = arg;
  uint32_t a = call->leaf, b = 0, c = call->subleaf, d = 0;
  __asm__ volatile("cpuid"
                   : "+a"(a), "=b"(b), "+c"(c), "=d"(d)
                   :
                   : "memory");
  call->regs[0] = a;
  call->regs[1] = b;
  call->regs[2] = c;
  call->regs[3] = d;
}

static void msr_on_cpu(void *arg) {
  struct msr_call *call = arg;
  if (call->write) {
    call->failed = !wrmsr_safe(call->msr, call->value);
  } else {
    call->failed = !rdmsr_safe(call->msr, &call->value);
  }
}

static uint64_t cpuid_dev_size(vfs_node_t *node) {
  (void)node;
  return 0;
}

static uint32_t cpuid_dev_read(vfs_node_t *node, uint64_t offset,
                               uint32_t size, uint8_t *buffer) {
  struct cpu_dev_ctx *ctx = node ? node->device : NULL;
  if (!ctx || !buffer || size == 0)
    return 0;
  if (size % 16u)
    return (uint32_t)-22; /* EINVAL */

  uint32_t done = 0;
  while (done < size) {
    struct cpuid_call call;
    call.leaf = (uint32_t)offset;
    call.subleaf = (uint32_t)(offset >> 32);
    int rc = smp_call_single(ctx->cpu_id, cpuid_on_cpu, &call);
    if (rc)
      return done ? done : (uint32_t)rc;
    memcpy(buffer + done, call.regs, sizeof(call.regs));
    done += sizeof(call.regs);
    offset = ((uint64_t)call.subleaf << 32) | (uint32_t)(call.leaf + 1u);
  }
  return done;
}

static uint64_t msr_dev_size(vfs_node_t *node) {
  (void)node;
  return 0;
}

static bool msr_access_allowed(void) {
  return capability_has_init_ns(sched_get_current(), CAP_SYS_RAWIO);
}

static uint32_t msr_dev_read(vfs_node_t *node, uint64_t offset, uint32_t size,
                             uint8_t *buffer) {
  struct cpu_dev_ctx *ctx = node ? node->device : NULL;
  if (!ctx || !buffer || size == 0)
    return 0;
  if (!msr_access_allowed())
    return (uint32_t)-1; /* EPERM */
  if (size % 8u)
    return (uint32_t)-22; /* EINVAL */
  if (offset > 0xFFFFFFFFULL)
    return (uint32_t)-22;

  uint32_t done = 0;
  for (; done < size; done += 8) {
    struct msr_call call = {
        .msr = (uint32_t)offset,
        .write = false,
    };
    int rc = smp_call_single(ctx->cpu_id, msr_on_cpu, &call);
    if (rc)
      return done ? done : (uint32_t)rc;
    if (call.failed)
      return done ? done : (uint32_t)-5; /* EIO */
    memcpy(buffer + done, &call.value, sizeof(call.value));
  }
  return done;
}

static uint32_t msr_dev_write(vfs_node_t *node, uint64_t offset, uint32_t size,
                              uint8_t *buffer) {
  struct cpu_dev_ctx *ctx = node ? node->device : NULL;
  if (!ctx || !buffer || size == 0)
    return 0;
  if (!msr_access_allowed())
    return (uint32_t)-1; /* EPERM */
  if (size % 8u)
    return (uint32_t)-22; /* EINVAL */
  if (offset > 0xFFFFFFFFULL)
    return (uint32_t)-22;

  uint32_t done = 0;
  for (; done < size; done += 8) {
    struct msr_call call = {
        .msr = (uint32_t)offset,
        .write = true,
    };
    memcpy(&call.value, buffer + done, sizeof(call.value));
    int rc = smp_call_single(ctx->cpu_id, msr_on_cpu, &call);
    if (rc)
      return done ? done : (uint32_t)rc;
    if (call.failed)
      return done ? done : (uint32_t)-5; /* EIO */
  }
  return done;
}

static const struct vfs_io64 cpu_cpuid_io64 = {
    .size = cpuid_dev_size,
    .read = cpuid_dev_read,
};

static const struct vfs_io64 cpu_msr_io64 = {
    .size = msr_dev_size,
    .read = msr_dev_read,
    .write = msr_dev_write,
};

static vfs_node_t *cpu_make_node(const char *leaf, uint16_t mode,
                                 const struct vfs_io64 *ops, void *ctx,
                                 uint32_t rdev) {
  vfs_node_t *node = kmalloc(sizeof(*node));
  if (!node)
    return NULL;
  vfs_node_init(node);
  strncpy(node->name, leaf, sizeof(node->name) - 1);
  node->name[sizeof(node->name) - 1] = '\0';
  node->flags = FS_CHARDEV | FS_PERSISTENT;
  node->mask = mode;
  node->uid = 0;
  node->gid = 0;
  node->inode = rdev;
  node->device = ctx;
  node->io64 = ops;
  return node;
}

static bool cpu_dir_ensure(vfs_node_t *parent, const char *name) {
  if (!parent)
    return false;
  vfs_node_t *existing = vfs_finddir(parent, (char *)name);
  if (existing) {
    bool is_dir = (existing->flags & FS_TYPE_MASK) == FS_DIRECTORY;
    vfs_close(existing);
    return is_dir;
  }
  return vfs_mkdir(parent, (char *)name, 0755) == 0;
}

void cpu_devfs_init(void) {
  if (__atomic_load_n(&cpu_dev_ready, __ATOMIC_ACQUIRE))
    return;

  vfs_node_t *dev_dir = vfs_resolve_path("/dev");
  if (!dev_dir)
    return;
  bool ok = cpu_dir_ensure(dev_dir, "cpu");
  vfs_close(dev_dir);
  if (!ok) {
    kprintf("%s", "[CPU] cannot create /dev/cpu\n");
    return;
  }

  uint32_t count = cpu_get_count();
  uint32_t created = 0;
  for (uint32_t i = 0; i < count; i++) {
    struct cpu_info *info = cpu_get_info(i);
    uint8_t state = info ? __atomic_load_n(&info->status, __ATOMIC_ACQUIRE)
                         : CPU_STATUS_OFFLINE;
    if (state != CPU_STATUS_BSP && state != CPU_STATUS_ONLINE)
      continue;

    char path[64];
    char dirname[CPU_NODE_MAX_DEPTH];
    char reg[96];
    snprintf(path, sizeof(path), "/dev/cpu/%u", i);
    struct vfs_node *cpu_root = vfs_resolve_path("/dev/cpu");
    if (!cpu_root)
      break;
    snprintf(dirname, sizeof(dirname), "%u", i);
    if (!cpu_dir_ensure(cpu_root, dirname)) {
      vfs_close(cpu_root);
      continue;
    }
    vfs_close(cpu_root);

    vfs_node_t *cdir = vfs_resolve_path(path);
    if (!cdir)
      continue;

    cpu_cpuid_ctx[i].cpu_id = i;
    cpu_msr_ctx[i].cpu_id = i;

    snprintf(reg, sizeof(reg), "cpu/%u/cpuid", i);
    vfs_node_t *cpuid_node =
        cpu_make_node("cpuid", 0444, &cpu_cpuid_io64, &cpu_cpuid_ctx[i],
                      (CPUID_MAJOR << 8) | (i & 0xFFu));
    if (cpuid_node)
      devfs_register_node(reg, cpuid_node);

    snprintf(reg, sizeof(reg), "cpu/%u/msr", i);
    vfs_node_t *msr_node =
        cpu_make_node("msr", 0600, &cpu_msr_io64, &cpu_msr_ctx[i],
                      (MSR_MAJOR << 8) | (i & 0xFFu));
    if (msr_node)
      devfs_register_node(reg, msr_node);

    vfs_close(cdir);
    created++;
  }

  __atomic_store_n(&cpu_dev_ready, true, __ATOMIC_RELEASE);
  kprintf("[OK] CPU devices: /dev/cpu/0..%u/{cpuid,msr} (%u CPU(s))\n",
          count ? count - 1u : 0u, created);
}
