#include "early.h"

#include "lib/string.h"
#include "lock/spinlock.h"
#include <ascension/mm/pmm.h>

#define TABLE_ENTRIES 512
#define ADDRESS_MASK 0x0000fffffffff000UL
#define VALID_PAGE 3UL
#define DEVICE (2UL << 2)
#define USER_ACCESS (1UL << 6)
#define READ_ONLY (1UL << 7)
#define INNER_SHAREABLE (3UL << 8)
#define ACCESS_FLAG (1UL << 10)
#define PRIVILEGED_XN (1UL << 53)
#define USER_XN (1UL << 54)

// Bootstrap storage stays part of the kernel image while Limine owns TTBR1.
_Alignas(ARM_PAGE_SIZE) static uint64_t tables[4][TABLE_ENTRIES];
static unsigned table_count = 1;
static uint64_t image_offset;
static uintptr_t direct_map;
static spinlock_t table_lock = SPINLOCK_INIT;

void arm_vm_use_pmm(uintptr_t hhdm_offset) {
    direct_map = hhdm_offset;
}

static uint64_t allocate_table(void) {
    if (direct_map) {
        uintptr_t phys = (uintptr_t)pmm_alloc_page();
        if (phys)
            memset((void *)(direct_map + phys), 0, ARM_PAGE_SIZE);
        return phys;
    }
    if (table_count == sizeof(tables) / sizeof(tables[0]))
        return 0;
    return (uintptr_t)tables[table_count++] + image_offset;
}

static uint64_t *leaf(uint64_t root, uintptr_t va, bool create) {
    if (va >= (1UL << 48) || va % ARM_PAGE_SIZE)
        return 0;

    uint64_t *table = root ? (uint64_t *)(root + direct_map) : tables[0];
    for (unsigned shift = 39; shift > 12; shift -= 9) {
        uint64_t *entry = &table[(va >> shift) & (TABLE_ENTRIES - 1)];
        if (!*entry) {
            if (!create)
                return 0;
            uint64_t phys = allocate_table();
            if (!phys)
                return 0;
            *entry = phys | VALID_PAGE;
        }
        table = (uint64_t *)((*entry & ADDRESS_MASK) +
                             (direct_map ? direct_map : -image_offset));
    }
    return &table[(va >> 12) & (TABLE_ENTRIES - 1)];
}

static void invalidate(uintptr_t va) {
    asm volatile("dsb ishst\n"
                 "tlbi vaae1is, %0\n"
                 "dsb ish\n"
                 "isb" :: "r"(va >> 12) : "memory");
}

void arm_vm_init(uint64_t image_physical, uint64_t image_virtual) {
    image_offset = image_physical - image_virtual;
    arm_vm_secondary_init();
}

void arm_vm_secondary_init(void) {
    uint64_t mair;
    asm volatile("mrs %0, mair_el1" : "=r"(mair));
    mair &= ~(0xffUL << 16); // MAIR index 2: Device-nGnRnE.
    asm volatile("dsb ishst\n"
                 "msr mair_el1, %0\n"
                 "msr ttbr0_el1, %1\n"
                 "isb\n"
                 "tlbi vmalle1\n"
                 "dsb ish\n"
                 "isb"
                 :: "r"(mair), "r"((uintptr_t)tables[0] + image_offset) : "memory");
}

bool arm_space_map(uint64_t root, uintptr_t va, uint64_t pa, unsigned flags) {
    if ((pa & ~ADDRESS_MASK) ||
        ((flags & ARM_PAGE_DEVICE) && (flags & (ARM_PAGE_USER | ARM_PAGE_EXECUTE))))
        return false;
    spinlock_acquire(&table_lock);
    uint64_t *entry = leaf(root, va, true);
    if (!entry || *entry) {
        spinlock_release(&table_lock);
        return false;
    }
    uint64_t attributes = VALID_PAGE | INNER_SHAREABLE | ACCESS_FLAG;
    if (flags & ARM_PAGE_DEVICE)
        attributes |= DEVICE;
    if (!(flags & ARM_PAGE_WRITE))
        attributes |= READ_ONLY;
    if (flags & ARM_PAGE_USER)
        attributes |= USER_ACCESS | PRIVILEGED_XN;
    else
        attributes |= USER_XN;
    if (!(flags & ARM_PAGE_EXECUTE))
        attributes |= PRIVILEGED_XN | USER_XN;
    *entry = pa | attributes;
    invalidate(va);
    spinlock_release(&table_lock);
    return true;
}

bool arm_protect_page(uintptr_t va, bool writable) {
    spinlock_acquire(&table_lock);
    uint64_t *entry = leaf(0, va, false);
    if (!entry || !*entry) {
        spinlock_release(&table_lock);
        return false;
    }
    *entry = (*entry & ~READ_ONLY) | (writable ? 0 : READ_ONLY);
    invalidate(va);
    spinlock_release(&table_lock);
    return true;
}

bool arm_space_unmap(uint64_t root, uintptr_t va) {
    spinlock_acquire(&table_lock);
    uint64_t *entry = leaf(root, va, false);
    if (!entry || !*entry) {
        spinlock_release(&table_lock);
        return false;
    }
    *entry = 0;
    invalidate(va);
    spinlock_release(&table_lock);
    return true;
}

bool arm_map_page(uintptr_t va, uint64_t pa, unsigned flags) {
    return arm_space_map(0, va, pa, flags);
}

bool arm_unmap_page(uintptr_t va) {
    return arm_space_unmap(0, va);
}

static void free_space_tables(uint64_t root, unsigned level) {
    if (level < 3) {
        const uint64_t *table = (const uint64_t *)(root + direct_map);
        for (unsigned i = 0; i < TABLE_ENTRIES; ++i)
            if (table[i])
                free_space_tables(table[i] & ADDRESS_MASK, level + 1);
    }
    pmm_free_page((void *)root);
}

static uint64_t copy_space_tables(const uint64_t *source, unsigned level) {
    uint64_t root = allocate_table();
    if (!root)
        return 0;
    uint64_t *copy = (uint64_t *)(root + direct_map);
    if (level == 3) {
        memcpy(copy, source, ARM_PAGE_SIZE);
        return root;
    }
    for (unsigned i = 0; i < TABLE_ENTRIES; ++i) {
        if (!source[i])
            continue;
        const uint64_t *child = (const uint64_t *)((source[i] & ADDRESS_MASK) + direct_map);
        uint64_t child_root = copy_space_tables(child, level + 1);
        if (!child_root) {
            free_space_tables(root, level);
            return 0;
        }
        copy[i] = child_root | VALID_PAGE;
    }
    return root;
}

uint64_t arm_space_create(void) {
    if (!direct_map)
        return 0;
    // Snapshot the privileged low MMIO mappings. Future EL0 mappings only
    // change the new tree. Limine's TTBR1 remains common to all CPUs.
    spinlock_acquire(&table_lock);
    uint64_t root = copy_space_tables(tables[0], 0);
    spinlock_release(&table_lock);
    return root;
}

void arm_space_activate(uint64_t root) {
    if (!root)
        root = (uintptr_t)tables[0] + image_offset;
    // All early spaces use ASID 0. Flush locally on every switch to avoid
    // retaining translations from the previous space on this CPU.
    asm volatile("dsb ishst\nmsr ttbr0_el1, %0\nisb\ntlbi vmalle1\ndsb ish\nisb"
                 :: "r"(root) : "memory");
}

void arm_space_destroy(uint64_t root) {
    if (root)
        free_space_tables(root, 0);
}
