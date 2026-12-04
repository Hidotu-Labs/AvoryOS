#include "early.h"
#include <ascension/arch/aarch64/virtio_mmio.h>
#include <ascension/drivers/virtio/virtio.h>
#include "drivers/storage/block.h"
#include "lib/string.h"

enum block_operation { BLOCK_READ = 0, BLOCK_WRITE = 1, BLOCK_FLUSH = 4 };
#define QUEUE_SIZE 8
#define SECTOR_SIZE 512
#define TRANSFER_SECTORS 128
#define VIRTIO_BLK_F_RO (1U << 5)
#define VIRTIO_BLK_F_FLUSH (1U << 9)
#define FIXTURE_SECTOR 16384UL

static uintptr_t mmio;
static uint64_t dma_offset;
static uint64_t timeout_ticks;
static _Alignas(16) struct virtq_desc desc[QUEUE_SIZE];
static _Alignas(4) volatile uint16_t avail[2 + QUEUE_SIZE + 1];
static _Alignas(4) volatile struct {
    uint16_t flags, index;
    struct virtq_used_elem ring[QUEUE_SIZE];
    uint16_t avail_event;
} used;
static struct {
    uint32_t type, reserved;
    uint64_t sector;
} request;
static _Alignas(16) uint8_t sector_data[TRANSFER_SECTORS * SECTOR_SIZE];
static volatile uint8_t response;

static uint32_t read_reg(unsigned reg) {
    return *(volatile uint32_t *)(mmio + reg);
}

static void write_reg(unsigned reg, uint32_t value) {
    *(volatile uint32_t *)(mmio + reg) = value;
}

static uint64_t counter(void) {
    uint64_t value;
    asm volatile("isb\nmrs %0, cntvct_el0" : "=r"(value));
    return value;
}

static void set_queue_address(unsigned reg, const volatile void *ptr) {
    uint64_t addr = (uintptr_t)ptr + dma_offset;
    write_reg(reg, (uint32_t)addr);
    write_reg(reg + 4, (uint32_t)(addr >> 32));
}

static bool configure_queue(void) {
    write_reg(STATUS, 0);
    uint64_t start = counter();
    while (read_reg(STATUS)) {
        if (counter() - start >= timeout_ticks)
            return false;
    }

    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE;
    write_reg(STATUS, status);
    status |= VIRTIO_STATUS_DRIVER;
    write_reg(STATUS, status);

    write_reg(DEVICE_FEATURES_SEL, 0);
    uint32_t features = read_reg(DEVICE_FEATURES);
    if (!(features & VIRTIO_BLK_F_FLUSH) || (features & VIRTIO_BLK_F_RO))
        return false;
    write_reg(DEVICE_FEATURES_SEL, 1);
    if (!(read_reg(DEVICE_FEATURES) & (VIRTIO_F_VERSION_1 >> 32)))
        return false;
    write_reg(DRIVER_FEATURES_SEL, 0);
    write_reg(DRIVER_FEATURES, VIRTIO_BLK_F_FLUSH);
    write_reg(DRIVER_FEATURES_SEL, 1);
    write_reg(DRIVER_FEATURES, VIRTIO_F_VERSION_1 >> 32);
    status |= VIRTIO_STATUS_FEATURES_OK;
    write_reg(STATUS, status);
    if (!(read_reg(STATUS) & VIRTIO_STATUS_FEATURES_OK))
        return false;

    write_reg(QUEUE_SEL, 0);
    if (read_reg(QUEUE_READY) || read_reg(QUEUE_NUM_MAX) < QUEUE_SIZE)
        return false;
    write_reg(QUEUE_NUM, QUEUE_SIZE);
    avail[0] = VIRTQ_AVAIL_F_NO_INTERRUPT;
    set_queue_address(QUEUE_DESC, desc);
    set_queue_address(QUEUE_DRIVER, avail);
    set_queue_address(QUEUE_DEVICE, &used);
    asm volatile("dmb oshst" ::: "memory");
    write_reg(QUEUE_READY, 1);
    if (read_reg(QUEUE_READY) != 1)
        return false;
    write_reg(STATUS, status | VIRTIO_STATUS_DRIVER_OK);
    return (read_reg(STATUS) & VIRTIO_STATUS_DRIVER_OK) != 0;
}

static struct virtq_desc descriptor(const volatile void *ptr, uint32_t size,
                                    uint16_t flags, uint16_t next) {
    return (struct virtq_desc){(uintptr_t)ptr + dma_offset, size, flags, next};
}

static bool submit(enum block_operation op, uint64_t sector, uint32_t count) {
    request.type = op;
    request.sector = sector;
    response = 0xff;
    bool has_data = op != BLOCK_FLUSH;
    desc[0] = descriptor(&request, sizeof(request), VIRTQ_DESC_F_NEXT, has_data ? 1 : 2);
    if (has_data)
        desc[1] = descriptor(sector_data, count * SECTOR_SIZE,
                             VIRTQ_DESC_F_NEXT | (op == BLOCK_READ ? VIRTQ_DESC_F_WRITE : 0), 2);
    desc[2] = descriptor(&response, sizeof(response), VIRTQ_DESC_F_WRITE, 0);

    uint16_t index = avail[1];
    uint16_t next = index + 1;
    avail[2 + index % QUEUE_SIZE] = 0;
    asm volatile("dmb oshst" ::: "memory");
    avail[1] = next;
    asm volatile("dmb oshst" ::: "memory");
    write_reg(QUEUE_NOTIFY, 0);

    uint64_t start = counter();
    while (used.index == index) {
        if (counter() - start >= timeout_ticks)
            return false;
        asm volatile("yield");
    }
    asm volatile("dmb oshld" ::: "memory");
    write_reg(INTERRUPT_ACK, read_reg(INTERRUPT_STATUS) & 3);
    uint32_t expected_length = op == BLOCK_READ ? count * SECTOR_SIZE + 1 : 1;
    return used.index == next && used.ring[index % QUEUE_SIZE].id == 0 &&
           used.ring[index % QUEUE_SIZE].len == expected_length && response == 0;
}

static int block_read_sectors(struct block_device *dev, uint64_t lba, uint32_t count, void *buffer) {
    if (!buffer || !count || lba >= dev->total_sectors || count > dev->total_sectors - lba)
        return -1;
    for (uint32_t i = 0; i < count;) {
        uint32_t batch = count - i;
        if (batch > TRANSFER_SECTORS)
            batch = TRANSFER_SECTORS;
        if (!submit(BLOCK_READ, lba + i, batch))
            return -1;
        memcpy((uint8_t *)buffer + (uint64_t)i * SECTOR_SIZE, sector_data, batch * SECTOR_SIZE);
        i += batch;
    }
    block_stat_read(dev, count);
    return 0;
}

static int block_write_sectors(struct block_device *dev, uint64_t lba, uint32_t count,
                               const void *buffer) {
    if (!buffer || !count || lba >= dev->total_sectors || count > dev->total_sectors - lba)
        return -1;
    for (uint32_t i = 0; i < count;) {
        uint32_t batch = count - i;
        if (batch > TRANSFER_SECTORS)
            batch = TRANSFER_SECTORS;
        memcpy(sector_data, (const uint8_t *)buffer + (uint64_t)i * SECTOR_SIZE, batch * SECTOR_SIZE);
        if (!submit(BLOCK_WRITE, lba + i, batch))
            return -1;
        i += batch;
    }
    block_stat_write(dev, count);
    return 0;
}

static int flush_device(struct block_device *dev) {
    (void)dev;
    return submit(BLOCK_FLUSH, 0, 0) ? 0 : -1;
}

static struct block_device disk = {
    .name = "vda", .sector_size = SECTOR_SIZE,
    .read_sectors = block_read_sectors, .write_sectors = block_write_sectors,
    .flush = flush_device,
};

static bool register_device(void) {
    uint32_t generation = read_reg(CONFIG_GENERATION);
    uint64_t capacity = read_reg(DEVICE_CONFIG);
    capacity |= (uint64_t)read_reg(DEVICE_CONFIG + 4) << 32;
    if (generation != read_reg(CONFIG_GENERATION) || !capacity)
        return false;
    disk.total_sectors = capacity;
    return block_register_early(&disk) == 0;
}

static bool fixture_matches(const char *marker, unsigned length) {
    for (unsigned i = 0; i < SECTOR_SIZE; ++i) {
        if (sector_data[i] != (i < length ? (uint8_t)marker[i] : 0))
            return false;
    }
    return true;
}

static bool verify_fixture(void) {
    static const char fresh[] = "AVORYOS P4 FRESH";
    static const char persisted[] = "AVORYOS P4 PERSISTED";
    if (disk.total_sectors != FIXTURE_SECTOR + 1 ||
        !submit(BLOCK_READ, 2, 1) || sector_data[56] != 0x53 || sector_data[57] != 0xef ||
        !submit(BLOCK_READ, FIXTURE_SECTOR, 1))
        return false;
    if (fixture_matches(persisted, sizeof(persisted))) {
        arm_log("AArch64 block reboot persistence: PASS\n");
        return true;
    }
    if (!fixture_matches(fresh, sizeof(fresh)))
        return false;

    for (unsigned i = 0; i < SECTOR_SIZE; ++i)
        sector_data[i] = i < sizeof(persisted) ? (uint8_t)persisted[i] : 0;
    if (!submit(BLOCK_WRITE, FIXTURE_SECTOR, 1) || !submit(BLOCK_FLUSH, 0, 0) ||
        !submit(BLOCK_READ, FIXTURE_SECTOR, 1) || !fixture_matches(persisted, sizeof(persisted)))
        return false;
    arm_log("AArch64 block read/write/flush: PASS\n");
    return true;
}

bool arm_block_init(const struct arm_platform *platform, uint64_t image_offset) {
    uintptr_t mapped_page = 0;
    for (unsigned i = 0; i < platform->virtio_count; ++i) {
        mmio = platform->virtio_mmio[i];
        uintptr_t page = mmio & ~(ARM_PAGE_SIZE - 1UL);
        if (page != mapped_page) {
            if (mapped_page && !arm_unmap_page(mapped_page))
                return false;
            if (!arm_map_page(page, page, ARM_PAGE_DEVICE | ARM_PAGE_WRITE))
                return false;
            mapped_page = page;
        }
        if (read_reg(MAGIC) == 0x74726976 && read_reg(VERSION) == 2 && read_reg(DEVICE_ID) == 2) {
            dma_offset = image_offset;
            asm volatile("mrs %0, cntfrq_el0" : "=r"(timeout_ticks));
            if (timeout_ticks && configure_queue() && register_device())
                return true;
            write_reg(STATUS, read_reg(STATUS) | VIRTIO_STATUS_FAILED);
            return false;
        }
    }
    return !mapped_page || arm_unmap_page(mapped_page);
}

bool arm_block_probe(void) {
    return !disk.total_sectors || verify_fixture();
}
