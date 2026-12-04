#ifndef AVORY_AARCH64_EARLY_H
#define AVORY_AARCH64_EARLY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ARM_EXEC_PATH_MAX 64
#define ARM_RESCHEDULE_SGI 2
#define ARM_PAGE_SIZE 4096
#define ARM_VIRTIO_MMIO_MAX 32

struct arm_platform {
    uintptr_t uart;
    uintptr_t gicd;
    uintptr_t gicr;
    uint64_t ecam_base;
    uint64_t ecam_size;
    uint32_t timer_irq;
    unsigned virtio_count;
    uintptr_t virtio_mmio[ARM_VIRTIO_MMIO_MAX];
};

bool arm_discover(const void *blob, struct arm_platform *platform);
void arm_vm_init(uint64_t image_physical, uint64_t image_virtual);
struct cpu_info;
struct limine_mp_response;
void arm_set_cpu(struct cpu_info *cpu);
bool arm_smp_probe(const struct limine_mp_response *mp, const struct arm_platform *platform);
bool arm_smp_irq(uint64_t irq);
void arm_smp_kick(unsigned cpu_id);
struct cpu_info *arm_smp_cpu(unsigned id);
unsigned arm_smp_cpu_count(void);
void arm_vm_secondary_init(void);
void arm_vm_use_pmm(uintptr_t hhdm_offset);
enum arm_page_flags {
    ARM_PAGE_WRITE   = 1U << 0,
    ARM_PAGE_DEVICE  = 1U << 1,
    ARM_PAGE_USER    = 1U << 2,
    ARM_PAGE_EXECUTE = 1U << 3,
};

uint64_t arm_space_create(void);
void arm_space_activate(uint64_t root);
void arm_space_destroy(uint64_t root);
bool arm_space_map(uint64_t root, uintptr_t va, uint64_t pa, unsigned flags);
bool arm_space_unmap(uint64_t root, uintptr_t va);

bool arm_map_page(uintptr_t va, uint64_t pa, unsigned flags);
bool arm_protect_page(uintptr_t va, bool writable);
bool arm_unmap_page(uintptr_t va);
void arm_vectors_init(void);
bool arm_vm_probe(uint64_t page);
// Layout shared with the exception vectors.
struct frame {
    uint64_t x[31];
    uint64_t pc;
    uint64_t pstate;
    uint64_t padding;
};

struct arm_kthread;
struct arm_kthread *arm_kthread_create(void (*entry)(void *), void *argument);
struct arm_kthread *arm_kthread_create_on(struct cpu_info *cpu, void (*entry)(void *),
                                          void *argument);
struct arm_kthread *arm_kthread_create_balanced(void (*entry)(void *), void *argument);
struct arm_kthread *arm_kthread_create_hint(struct cpu_info *preferred,
                                            void (*entry)(void *), void *argument);
void arm_kthread_idle(void);
void arm_timer_start(void);
bool arm_gic_cpu_init(uintptr_t redistributor, uint32_t ppi, unsigned sgi_mask);
void arm_kthread_reap(struct arm_kthread *thread);
bool arm_kthread_done(const struct arm_kthread *thread);
struct frame *arm_schedule_tick(struct frame *frame, uint64_t now_ns);

bool arm_timer_probe(const struct arm_platform *platform);
bool arm_net_probe(const struct arm_platform *platform, uint64_t image_offset);
bool arm_block_init(const struct arm_platform *platform, uint64_t image_offset);
bool arm_block_probe(void);
bool arm_root_boot(const char *device, bool probe, bool bash);
void arm_root_set_boot_ticks(uint64_t ticks);
struct arm_root_disk_stats {
    uint64_t block_size, blocks, free_blocks, available_blocks, inodes, free_inodes;
};
bool arm_root_disk_stats(struct arm_root_disk_stats *stats);
struct arm_root_file {
    uint32_t inode;
    uint16_t mode;
    uint64_t size;
};
bool arm_root_lookup(const char *path, struct arm_root_file *file);
int arm_root_read(const struct arm_root_file *file, uint64_t offset, void *data, unsigned count);
int arm_root_rename(const char *source, const char *destination);
int arm_root_create(const char *path, unsigned mode, struct arm_root_file *file);
int arm_root_resize(struct arm_root_file *file, uint64_t size);
int arm_root_overwrite(const struct arm_root_file *file, uint64_t offset,
                       const void *data, unsigned count);
int arm_root_next(const struct arm_root_file *file, uint64_t *position, uint32_t *ino,
                  uint8_t *type, char name[256]);
const void *arm_root_exec(const char *path, uint64_t *size);
void arm_user_set_library(const void *file, uint64_t size);
void arm_user_set_interpreter(const void *file, uint64_t size);
bool arm_user_boot(const void *file, uint64_t size, const void *program, uint64_t program_size, bool bash);
struct frame *arm_user_fault(struct frame *frame);
struct frame *arm_user_syscall(struct frame *frame);
void arm_console_putc(char ch);
char arm_console_getc(void);
void arm_log(const char *str);
void arm_hex(uint64_t value);
void arm_power_off(void);

#endif
