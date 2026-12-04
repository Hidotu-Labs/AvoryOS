#include "early.h"

enum fdt_token {
    FDT_BEGIN_NODE = 1,
    FDT_END_NODE = 2,
    FDT_PROP = 3,
    FDT_NOP = 4,
    FDT_END = 9,
};

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | p[3];
}

static uint64_t be64(const uint8_t *p) {
    return (uint64_t)be32(p) << 32 | be32(p + 4);
}

static bool range_inside(uint32_t offset, uint32_t length, uint32_t size) {
    return offset <= size && length <= size - offset;
}

static const uint8_t *next_string(const uint8_t *p, const uint8_t *end) {
    while (p < end) {
        if (!*p++)
            return p;
    }
    return 0;
}

static bool equal(const uint8_t *p, const char *name) {
    while (*name && *p == (uint8_t)*name) {
        ++p;
        ++name;
    }
    return *p == 0 && *name == 0;
}

static bool has_compatible(const uint8_t *list, uint32_t size, const char *name) {
    const uint8_t *end = list + size;
    while (list < end) {
        const uint8_t *next = next_string(list, end);
        if (!next)
            break;
        if (equal(list, name))
            return true;
        list = next;
    }
    return false;
}

bool arm_discover(const void *blob, struct arm_platform *platform) {
    const uint8_t *fdt = blob;
    if (!fdt || be32(fdt) != 0xd00dfeed)
        return false;

    uint32_t size = be32(fdt + 4);
    if (size < 40)
        return false;
    uint32_t structure = be32(fdt + 8), strings = be32(fdt + 12);
    uint32_t strings_size = be32(fdt + 32), structure_size = be32(fdt + 36);
    if (structure % 4 || structure_size % 4 ||
        !range_inside(structure, structure_size, size) ||
        !range_inside(strings, strings_size, size))
        return false;

    const uint8_t *pos = fdt + structure;
    const uint8_t *end = pos + structure_size;
    const uint8_t *names = fdt + strings;
    const uint8_t *compat = 0, *reg = 0, *irqs = 0;
    uint32_t compat_size = 0, reg_size = 0, irqs_size = 0;
    uint32_t address_cells = 0, size_cells = 0;
    unsigned depth = 0;
    bool dma_coherent = false;

    while (end - pos >= 4) {
        uint32_t token = be32(pos);
        pos += 4;
        switch (token) {
        case FDT_BEGIN_NODE:
            pos = next_string(pos, end);
            if (!pos)
                return false;
            pos = fdt + (((uintptr_t)(pos - fdt) + 3) & ~3UL);
            if (++depth == 2) {
                compat = reg = irqs = 0;
                dma_coherent = false;
            }
            break;
        case FDT_END_NODE:
            if (!depth)
                return false;
            if (depth == 2 && compat) {
                if (reg && reg_size >= 16 &&
                    has_compatible(compat, compat_size, "arm,pl011"))
                    platform->uart = be64(reg);
                if (reg && reg_size >= 32 &&
                    has_compatible(compat, compat_size, "arm,gic-v3")) {
                    platform->gicd = be64(reg);
                    platform->gicr = be64(reg + 16);
                }
                if (reg && reg_size >= 16 &&
                    has_compatible(compat, compat_size, "pci-host-ecam-generic")) {
                    platform->ecam_base = be64(reg);
                    platform->ecam_size = be64(reg + 8);
                }
                if (dma_coherent && reg && reg_size >= 16 &&
                    be64(reg + 8) >= 0x200 && be64(reg) % 0x200 == 0 &&
                    has_compatible(compat, compat_size, "virtio,mmio")) {
                    if (platform->virtio_count == ARM_VIRTIO_MMIO_MAX)
                        return false;
                    platform->virtio_mmio[platform->virtio_count++] = be64(reg);
                }
                // QEMU's armv8-timer tuples are secure physical, non-secure
                // physical, virtual, and hypervisor. Use the virtual PPI.
                if (irqs && irqs_size >= 36 && be32(irqs + 24) == 1 &&
                    be32(irqs + 28) < 16 &&
                    has_compatible(compat, compat_size, "arm,armv8-timer"))
                    platform->timer_irq = 16 + be32(irqs + 28);
            }
            --depth;
            break;
        case FDT_PROP: {
            if (end - pos < 8)
                return false;
            uint32_t length = be32(pos), name_offset = be32(pos + 4);
            pos += 8;
            if (length > (uint64_t)(end - pos) || name_offset >= strings_size ||
                !next_string(names + name_offset, names + strings_size))
                return false;
            const uint8_t *name = names + name_offset;
            if (depth == 1 && length == 4 && equal(name, "#address-cells"))
                address_cells = be32(pos);
            else if (depth == 1 && length == 4 && equal(name, "#size-cells"))
                size_cells = be32(pos);
            else if (depth == 2 && equal(name, "compatible")) {
                compat = pos;
                compat_size = length;
            } else if (depth == 2 && equal(name, "reg")) {
                reg = pos;
                reg_size = length;
            } else if (depth == 2 && !length && equal(name, "dma-coherent")) {
                dma_coherent = true;
            } else if (depth == 2 && equal(name, "interrupts")) {
                irqs = pos;
                irqs_size = length;
            }
            pos += ((uint64_t)length + 3) & ~3UL;
            break;
        }
        case FDT_NOP:
            break;
        case FDT_END:
            return depth == 0 && address_cells == 2 && size_cells == 2 &&
                   platform->uart && platform->gicd && platform->gicr &&
                   platform->timer_irq && platform->ecam_base && platform->ecam_size;
        default:
            return false;
        }
    }
    return false;
}
