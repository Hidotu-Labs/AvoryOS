#include "early.h"

#include "drivers/storage/block.h"
#include <ascension/fs/ext4/ext4_extent.h>
#include "lib/string.h"
#include "hal/hal.h"
#include <ascension/mm/pmm.h>
#include "lock/spinlock.h"

#define ROOT_BLOCK_SIZE 4096
#define ROOT_SECTOR_SIZE 512
#define ROOT_SECTORS_PER_BLOCK (ROOT_BLOCK_SIZE / ROOT_SECTOR_SIZE)
#define ROOT_READ_BATCH_BLOCKS 16
#define ROOT_ELF_MAX (2 * 1024 * 1024)
#define ROOT_INTERP_MAX (1024 * 1024)

static struct {
    struct block_device *device;
    ext2_superblock_t super;
    uint8_t block[ROOT_BLOCK_SIZE];
} root_fs;
static uint8_t root_init_elf[ROOT_ELF_MAX];
static uint8_t root_hello_elf[ROOT_ELF_MAX];
static uint8_t root_interp[ROOT_INTERP_MAX];
static spinlock_t root_lock = SPINLOCK_INIT;

// Read-only proc files supported by the early AArch64 root.
enum {
    PROC_MEMINFO = UINT32_MAX - 15,
    PROC_CPUINFO,
    PROC_UPTIME,
    PROC_MOUNTS,
};

static uint64_t boot_ticks;

void arm_root_set_boot_ticks(uint64_t ticks) {
    boot_ticks = ticks;
}

static char *append_text(char *buffer, const char *text) {
    while (*text)
        *buffer++ = *text++;
    return buffer;
}

static char *append_decimal(char *buffer, uint64_t number) {
    char digits[20];
    unsigned length = 0;
    do {
        digits[length++] = '0' + number % 10;
        number /= 10;
    } while (number);
    while (length)
        *buffer++ = digits[--length];
    return buffer;
}

static unsigned proc_contents(uint32_t inode, char buffer[512]) {
    char *out = buffer;
    switch (inode) {
    case PROC_MEMINFO: {
        uint64_t total = pmm_get_usable_memory() / 1024;
        uint64_t free = pmm_get_free_pages_including_pcp() * (ARM_PAGE_SIZE / 1024);
        if (free > total)
            free = total;
        out = append_decimal(append_text(out, "MemTotal: "), total);
        out = append_decimal(append_text(out, " kB\nMemFree: "), free);
        out = append_decimal(append_text(out, " kB\nMemAvailable: "), free);
        out = append_text(out, " kB\nSwapTotal: 0 kB\nSwapFree: 0 kB\n");
        break;
    }
    case PROC_CPUINFO:
        for (unsigned cpu = 0; cpu < arm_smp_cpu_count(); ++cpu) {
            out = append_decimal(append_text(out, "processor\t: "), cpu);
            out = append_text(out, "\n\n");
        }
        out = append_text(out, "Hardware\t: QEMU virt (AArch64)\n");
        break;
    case PROC_UPTIME: {
        uint64_t frequency;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
        uint64_t ticks = hal_cpu_cycle_count() - boot_ticks;
        out = append_decimal(out, ticks / frequency);
        *out++ = '.';
        unsigned fraction = (ticks % frequency) * 100 / frequency;
        *out++ = '0' + fraction / 10;
        *out++ = '0' + fraction % 10;
        out = append_text(out, " 0.00\n");
        break;
    }
    case PROC_MOUNTS:
        out = append_text(out, "/dev/");
        out = append_text(out, root_fs.device->name);
        out = append_text(out, " / ext4 rw 0 0\n");
        break;
    }
    return out - buffer;
}

bool arm_root_disk_stats(struct arm_root_disk_stats *stats) {
    if (!root_fs.device)
        return false;
    const ext2_superblock_t *sb = &root_fs.super;
    uint64_t free = sb->s_free_blocks_count;
    *stats = (struct arm_root_disk_stats){
        .block_size = ROOT_BLOCK_SIZE,
        .blocks = sb->s_blocks_count,
        .free_blocks = free,
        .available_blocks = free > sb->s_r_blocks_count ? free - sb->s_r_blocks_count : 0,
        .inodes = sb->s_inodes_count,
        .free_inodes = sb->s_free_inodes_count,
    };
    return true;
}

static bool read_block(uint64_t block, void *buffer) {
    return block < root_fs.super.s_blocks_count &&
           root_fs.device->read_sectors(root_fs.device, block * ROOT_SECTORS_PER_BLOCK,
                                        ROOT_SECTORS_PER_BLOCK, buffer) == 0;
}

static bool open_root(struct block_device *device) {
    if (!device || device->sector_size != ROOT_SECTOR_SIZE ||
        device->read_sectors(device, 2, 2, &root_fs.super))
        return false;

    // The first root profile uses 4 KiB extents, 32-byte group descriptors,
    // linear directories, and clean media without a journal or metadata CRCs.
    const ext2_superblock_t *sb = &root_fs.super;
    const uint32_t incompatible = EXT4_FEATURE_INCOMPAT_FILETYPE | EXT4_FEATURE_INCOMPAT_EXTENTS;
    if (sb->s_magic != EXT2_MAGIC || sb->s_log_block_size != 2 ||
        sb->s_first_data_block || sb->s_state != 1 || sb->s_feature_compat ||
        sb->s_feature_incompat != incompatible || sb->s_feature_ro_compat ||
        !sb->s_inodes_per_group || !sb->s_blocks_per_group ||
        sb->s_inodes_count >= PROC_MEMINFO ||
        sb->s_inode_size < sizeof(ext2_inode_t) || ROOT_BLOCK_SIZE % sb->s_inode_size ||
        sb->s_blocks_count < 2 ||
        sb->s_blocks_count > device->total_sectors / ROOT_SECTORS_PER_BLOCK)
        return false;
    root_fs.device = device;
    return true;
}

static uint64_t inode_location(uint32_t number, unsigned *slot) {
    const ext2_superblock_t *sb = &root_fs.super;
    if (!number || number > sb->s_inodes_count)
        return false;
    uint32_t group = (number - 1) / sb->s_inodes_per_group;
    if ((uint64_t)group * sb->s_blocks_per_group >= sb->s_blocks_count)
        return false;
    uint64_t descriptor = (uint64_t)group * 32;
    if (!read_block(1 + descriptor / ROOT_BLOCK_SIZE, root_fs.block))
        return false;
    const ext2_bgd_t *bg = (const ext2_bgd_t *)(root_fs.block + descriptor % ROOT_BLOCK_SIZE);
    uint32_t table = bg->bg_inode_table;
    uint64_t offset = (uint64_t)((number - 1) % sb->s_inodes_per_group) * sb->s_inode_size;
    *slot = offset % ROOT_BLOCK_SIZE;
    return table > 1 ? table + offset / ROOT_BLOCK_SIZE : 0;
}

static bool read_inode(uint32_t number, ext2_inode_t *inode) {
    unsigned slot;
    uint64_t block = inode_location(number, &slot);
    if (!block || !read_block(block, root_fs.block))
        return false;
    memcpy(inode, root_fs.block + slot, sizeof(*inode));
    return inode->i_links_count && !inode->i_dtime;
}

static uint64_t file_block(const ext2_inode_t *inode, uint32_t logical) {
    const ext4_extent_header_t *header = (const ext4_extent_header_t *)inode->i_block;
    unsigned capacity = (sizeof(inode->i_block) - sizeof(*header)) / sizeof(ext4_extent_t);
    if (!(inode->i_flags & EXT4_EXTENTS_FL) || header->eh_magic != EXT4_EXT_MAGIC ||
        header->eh_depth || header->eh_entries > header->eh_max || header->eh_max > capacity)
        return UINT64_MAX;

    const ext4_extent_t *extent =
        (const ext4_extent_t *)((const uint8_t *)inode->i_block + sizeof(*header));
    for (unsigned i = 0; i < header->eh_entries; ++i) {
        unsigned length = extent[i].ee_len;
        if (!length || length > 0x8000 || logical < extent[i].ee_block)
            continue;
        uint32_t offset = logical - extent[i].ee_block;
        if (offset >= length)
            continue;
        uint64_t block = (uint64_t)extent[i].ee_start_hi << 32 | extent[i].ee_start_lo;
        return block > 1 && block + offset < root_fs.super.s_blocks_count ?
               block + offset : UINT64_MAX;
    }
    return 0;
}

static uint32_t lookup_child(const ext2_inode_t *directory, const char *name, unsigned length) {
    if ((directory->i_mode & 0xf000) != EXT2_S_IFDIR || (directory->i_flags & EXT2_INDEX_FL) ||
        !directory->i_size || directory->i_size % ROOT_BLOCK_SIZE)
        return 0;
    for (uint32_t index = 0; index < directory->i_size / ROOT_BLOCK_SIZE; ++index) {
        uint64_t block = file_block(directory, index);
        if (!block || !read_block(block, root_fs.block))
            return 0;
        unsigned offset = 0;
        while (offset + sizeof(ext2_dirent_t) <= ROOT_BLOCK_SIZE) {
            const ext2_dirent_t *entry = (const ext2_dirent_t *)(root_fs.block + offset);
            if (entry->rec_len < sizeof(*entry) || entry->rec_len % 4 ||
                entry->rec_len > ROOT_BLOCK_SIZE - offset ||
                entry->name_len > entry->rec_len - sizeof(*entry))
                return 0;
            if (entry->inode && entry->name_len == length && !strncmp(entry->name, name, length))
                return entry->inode;
            offset += entry->rec_len;
        }
        if (offset != ROOT_BLOCK_SIZE)
            return 0;
    }
    return 0;
}

static bool find_child(const ext2_inode_t *directory, const char *name, unsigned length,
                       ext2_inode_t *inode) {
    return read_inode(lookup_child(directory, name, length), inode);
}

static unsigned read_elf(const ext2_inode_t *directory, const char *name, unsigned length,
                         uint8_t *buffer, unsigned capacity) {
    ext2_inode_t inode;
    uint32_t number = lookup_child(directory, name, length);
    if (!read_inode(number, &inode) || (inode.i_mode & 0xf000) != EXT2_S_IFREG ||
        inode.i_dir_acl || !inode.i_size || inode.i_size > capacity)
        return 0;
    const struct arm_root_file file = { .inode = number, .mode = inode.i_mode, .size = inode.i_size };
    return arm_root_read(&file, 0, buffer, inode.i_size) == (int)inode.i_size ? inode.i_size : 0;
}

static bool verify_root_file(const ext2_inode_t *directory) {
    static const char before[] = "avory-initial\n";
    static const char after[] = "avory-written\n";
    _Static_assert(sizeof(before) == sizeof(after), "overwrite keeps the inode size");
    ext2_inode_t state;
    if (!find_child(directory, "p4-state", 8, &state) ||
        (state.i_mode & 0xf000) != EXT2_S_IFREG || state.i_dir_acl ||
        state.i_size != sizeof(before) - 1)
        return false;
    uint64_t block = file_block(&state, 0);
    if (!block || !read_block(block, root_fs.block))
        return false;
    if (!strncmp((const char *)root_fs.block, after, sizeof(after) - 1)) {
        arm_log("AArch64 ext4 file reboot persistence: PASS\n");
        return true;
    }
    if (strncmp((const char *)root_fs.block, before, sizeof(before) - 1))
        return false;

    // Overwrite data in an already allocated extent. The on-disk directory,
    // inode size, and allocation metadata need no updates.
    memcpy(root_fs.block, after, sizeof(after) - 1);
    if (root_fs.device->write_sectors(root_fs.device, block * ROOT_SECTORS_PER_BLOCK,
                                       1, root_fs.block) || block_flush(root_fs.device))
        return false;
    arm_log("AArch64 ext4 file write and flush: PASS\n");
    return true;
}

static bool lookup_path(const char *path, struct arm_root_file *file) {
    if (!root_fs.device || !*path)
        return false;
    static const char *const proc_paths[] = {
        "proc/meminfo", "proc/cpuinfo", "proc/uptime", "proc/mounts",
    };
    const char *relative = *path == '/' ? path + 1 : path;
    for (unsigned i = 0; i < sizeof(proc_paths) / sizeof(proc_paths[0]); ++i) {
        if (!strcmp(relative, proc_paths[i])) {
            *file = (struct arm_root_file){ .inode = PROC_MEMINFO + i, .mode = EXT2_S_IFREG | 0444 };
            return true;
        }
    }
    ext2_inode_t inode;
    uint32_t number = EXT2_ROOT_INODE;
    if (!read_inode(number, &inode))
        return false;
    while (*path) {
        while (*path == '/')
            ++path;
        if (!*path)
            break;
        const char *part = path;
        while (*path && *path != '/')
            ++path;
        number = lookup_child(&inode, part, path - part);
        if (!read_inode(number, &inode))
            return false;
    }
    unsigned kind = inode.i_mode & 0xf000;
    if (kind != EXT2_S_IFREG && kind != EXT2_S_IFDIR)
        return false;
    file->inode = number;
    file->mode = inode.i_mode;
    file->size = inode.i_size;
    if (kind == EXT2_S_IFREG)
        file->size |= (uint64_t)inode.i_dir_acl << 32;
    return true;
}

bool arm_root_lookup(const char *path, struct arm_root_file *file) {
    spinlock_acquire(&root_lock);
    bool found = lookup_path(path, file);
    spinlock_release(&root_lock);
    return found;
}

int arm_root_read(const struct arm_root_file *file, uint64_t offset, void *data, unsigned count) {
    if ((file->mode & 0xf000) != EXT2_S_IFREG)
        return -21; // EISDIR
    if (file->inode >= PROC_MEMINFO) {
        char contents[512];
        unsigned length = proc_contents(file->inode, contents);
        if (offset >= length)
            return 0;
        if (count > length - offset)
            count = length - offset;
        memcpy(data, contents + offset, count);
        return count;
    }
    spinlock_acquire(&root_lock);
    ext2_inode_t inode;
    unsigned copied = 0;
    if (read_inode(file->inode, &inode)) {
        uint64_t size = inode.i_size | ((uint64_t)inode.i_dir_acl << 32);
        if (offset >= size)
            count = 0;
        else if (count > size - offset)
            count = size - offset;
        while (copied < count) {
            uint64_t position = offset + copied;
            if (position / ROOT_BLOCK_SIZE > UINT32_MAX)
                break;
            unsigned in_block = position % ROOT_BLOCK_SIZE;
            unsigned len = ROOT_BLOCK_SIZE - in_block;
            if (len > count - copied)
                len = count - copied;
            uint32_t logical = position / ROOT_BLOCK_SIZE;
            uint64_t block = file_block(&inode, logical);
            uint8_t *out = (uint8_t *)data + copied;
            if (!block) {
                memset(out, 0, len);
            } else if (!in_block && len == ROOT_BLOCK_SIZE) {
                unsigned blocks = 1;
                while (blocks < ROOT_READ_BATCH_BLOCKS &&
                       blocks < (count - copied) / ROOT_BLOCK_SIZE &&
                       logical <= UINT32_MAX - blocks &&
                       file_block(&inode, logical + blocks) == block + blocks)
                    ++blocks;
                if (block >= root_fs.super.s_blocks_count ||
                    blocks > root_fs.super.s_blocks_count - block ||
                    root_fs.device->read_sectors(root_fs.device, block * ROOT_SECTORS_PER_BLOCK,
                                                 blocks * ROOT_SECTORS_PER_BLOCK, out))
                    break;
                len = blocks * ROOT_BLOCK_SIZE;
            } else {
                if (!read_block(block, root_fs.block))
                    break;
                memcpy(out, root_fs.block + in_block, len);
            }
            copied += len;
        }
    }
    spinlock_release(&root_lock);
    return copied || !count ? (int)copied : -5;
}

// The early ext4 reader can update initialized data without changing metadata.
int arm_root_overwrite(const struct arm_root_file *file, uint64_t offset,
                       const void *data, unsigned count) {
    if (file->inode >= PROC_MEMINFO || (file->mode & 0xf000) != EXT2_S_IFREG)
        return -30; // EROFS
    spinlock_acquire(&root_lock);
    int result = -5;
    ext2_inode_t inode;
    if (!root_fs.device || !read_inode(file->inode, &inode))
        goto out;
    uint64_t size = inode.i_size | ((uint64_t)inode.i_dir_acl << 32);
    if (offset > size || count > size - offset || count > ROOT_BLOCK_SIZE ||
        offset / ROOT_BLOCK_SIZE > UINT32_MAX ||
        count > ROOT_BLOCK_SIZE - offset % ROOT_BLOCK_SIZE) {
        result = -27; // EFBIG
        goto out;
    }
    if (!count) {
        result = 0;
        goto out;
    }
    uint64_t block = file_block(&inode, offset / ROOT_BLOCK_SIZE);
    if (!block) {
        result = -30;
        goto out;
    }
    if (!read_block(block, root_fs.block))
        goto out;
    memcpy(root_fs.block + offset % ROOT_BLOCK_SIZE, data, count);
    if (!root_fs.device->write_sectors(root_fs.device, block * ROOT_SECTORS_PER_BLOCK,
                                      ROOT_SECTORS_PER_BLOCK, root_fs.block) &&
        !block_flush(root_fs.device))
        result = count;
out:
    spinlock_release(&root_lock);
    return result;
}

// Resize a file within its existing first extent. Keeping the extent
// allocated lets a subsequent write regrow the file without bitmap updates.
int arm_root_resize(struct arm_root_file *file, uint64_t size) {
    if (file->inode >= PROC_MEMINFO || (file->mode & 0xf000) != EXT2_S_IFREG)
        return -30;
    if (size > ROOT_BLOCK_SIZE)
        return -27;
    spinlock_acquire(&root_lock);
    int result = -5;
    ext2_inode_t inode;
    if (!root_fs.device || !read_inode(file->inode, &inode))
        goto out;
    if (inode.i_size == size && !inode.i_dir_acl) {
        result = 0;
        goto out;
    }
    uint64_t block = file_block(&inode, 0);
    if (inode.i_dir_acl || inode.i_size > ROOT_BLOCK_SIZE ||
        inode.i_blocks != ROOT_SECTORS_PER_BLOCK || !block || block == UINT64_MAX) {
        result = -27;
        goto out;
    }
    if (size > inode.i_size) {
        if (!read_block(block, root_fs.block))
            goto out;
        memset(root_fs.block + inode.i_size, 0, size - inode.i_size);
        if (root_fs.device->write_sectors(root_fs.device, block * ROOT_SECTORS_PER_BLOCK,
                                         ROOT_SECTORS_PER_BLOCK, root_fs.block))
            goto out;
    }
    unsigned slot;
    block = inode_location(file->inode, &slot);
    if (!block || !read_block(block, root_fs.block))
        goto out;
    inode.i_size = size;
    memcpy(root_fs.block + slot, &inode, sizeof(inode));
    if (!root_fs.device->write_sectors(root_fs.device, block * ROOT_SECTORS_PER_BLOCK,
                                      ROOT_SECTORS_PER_BLOCK, root_fs.block) &&
        !block_flush(root_fs.device))
        result = 0;
out:
    if (!result)
        file->size = size;
    spinlock_release(&root_lock);
    return result;
}

static bool write_block(uint64_t block, const void *data) {
    return block < root_fs.super.s_blocks_count &&
           root_fs.device->write_sectors(root_fs.device, block * ROOT_SECTORS_PER_BLOCK,
                                         ROOT_SECTORS_PER_BLOCK, data) == 0;
}

static uint32_t find_free_bit(const uint8_t *bitmap, uint32_t first, uint32_t count) {
    for (uint32_t bit = first; bit < count; ++bit)
        if (!(bitmap[bit / 8] & (1U << (bit % 8))))
            return bit;
    return UINT32_MAX;
}

// Allocation for the single-group, non-journaled early root profile.
// Keep the superblock dirty if any metadata write fails.
int arm_root_create(const char *path, unsigned mode, struct arm_root_file *file) {
    const char *name = path;
    if (*name == '/')
        ++name;
    unsigned length = 0;
    while (length < 256 && name[length])
        ++length;
    if (!length || length > 255 || !strcmp(name, ".") || !strcmp(name, ".."))
        return -22;
    for (unsigned i = 0; i < length; ++i)
        if (name[i] == '/')
            return -95;

    spinlock_acquire(&root_lock);
    int result = -30;
    ext2_superblock_t *sb = &root_fs.super;
    if (!root_fs.device || sb->s_state != 1 ||
        sb->s_blocks_count > sb->s_blocks_per_group ||
        sb->s_blocks_count > ROOT_BLOCK_SIZE * 8 ||
        sb->s_inodes_count > sb->s_inodes_per_group ||
        sb->s_inodes_count > ROOT_BLOCK_SIZE * 8 || sb->s_first_ino < 11)
        goto out;

    result = -5;
    ext2_inode_t directory;
    if (!read_inode(EXT2_ROOT_INODE, &directory))
        goto out;
    if (lookup_child(&directory, name, length)) {
        result = -17;
        goto out;
    }
    if (directory.i_size != ROOT_BLOCK_SIZE || (directory.i_flags & EXT2_INDEX_FL)) {
        result = -95;
        goto out;
    }

    // All buffers are protected by root_lock and kept off the exception stack.
    static uint8_t dir_data[ROOT_BLOCK_SIZE], descriptor[ROOT_BLOCK_SIZE];
    static uint8_t inode_bitmap[ROOT_BLOCK_SIZE], block_bitmap[ROOT_BLOCK_SIZE];
    static uint8_t inode_data[ROOT_BLOCK_SIZE], zero[ROOT_BLOCK_SIZE];
    uint64_t dir_block = file_block(&directory, 0);
    if (!dir_block || !read_block(dir_block, dir_data) || !read_block(1, descriptor))
        goto out;
    ext2_bgd_t *group = (ext2_bgd_t *)descriptor;
    if (!read_block(group->bg_inode_bitmap, inode_bitmap) ||
        !read_block(group->bg_block_bitmap, block_bitmap))
        goto out;
    uint32_t bit = find_free_bit(inode_bitmap, sb->s_first_ino - 1, sb->s_inodes_count);
    uint32_t data_block = find_free_bit(block_bitmap, 2, sb->s_blocks_count);
    result = -28;
    if (bit == UINT32_MAX || data_block == UINT32_MAX ||
        !group->bg_free_blocks_count || !group->bg_free_inodes_count ||
        !sb->s_free_blocks_count || !sb->s_free_inodes_count)
        goto out;

    ext2_dirent_t *entry = NULL;
    unsigned needed = (sizeof(*entry) + length + 3) & ~3U;
    for (unsigned off = 0; off + sizeof(*entry) <= ROOT_BLOCK_SIZE;) {
        ext2_dirent_t *candidate = (ext2_dirent_t *)(dir_data + off);
        unsigned span = candidate->rec_len;
        if (span < sizeof(*entry) || span % 4 || span > ROOT_BLOCK_SIZE - off ||
            candidate->name_len > span - sizeof(*entry)) {
            result = -5;
            goto out;
        }
        unsigned used = candidate->inode ?
            (sizeof(*entry) + candidate->name_len + 3) & ~3U : 0;
        if (span >= used + needed) {
            if (used)
                candidate->rec_len = used;
            entry = (ext2_dirent_t *)(dir_data + off + used);
            memset(entry, 0, span - used);
            entry->rec_len = span - used;
            break;
        }
        off += span;
    }
    if (!entry)
        goto out;
    uint32_t number = bit + 1;
    unsigned slot;
    uint64_t table = inode_location(number, &slot);
    result = -5;
    if (!table || !read_block(table, inode_data))
        goto out;
    memset(inode_data + slot, 0, sb->s_inode_size);
    ext2_inode_t *inode = (ext2_inode_t *)(inode_data + slot);
    inode->i_mode = EXT2_S_IFREG | (mode & 0777);
    inode->i_links_count = 1;
    inode->i_flags = EXT4_EXTENTS_FL;
    inode->i_blocks = ROOT_SECTORS_PER_BLOCK;
    ext4_extent_header_t header = {.eh_magic = EXT4_EXT_MAGIC, .eh_entries = 1, .eh_max = 4};
    ext4_extent_t extent = {.ee_len = 1, .ee_start_lo = data_block};
    memcpy(inode->i_block, &header, sizeof(header));
    memcpy((uint8_t *)inode->i_block + sizeof(header), &extent, sizeof(extent));
    entry->inode = number;
    entry->name_len = length;
    entry->file_type = EXT2_FT_REG_FILE;
    memcpy(entry->name, name, length);
    inode_bitmap[bit / 8] |= 1U << (bit % 8);
    block_bitmap[data_block / 8] |= 1U << (data_block % 8);
    --group->bg_free_blocks_count;
    --group->bg_free_inodes_count;
    --sb->s_free_blocks_count;
    --sb->s_free_inodes_count;

    sb->s_state = 0;
    if (root_fs.device->write_sectors(root_fs.device, 2, 2, sb) ||
        block_flush(root_fs.device) || !write_block(data_block, zero) ||
        !write_block(group->bg_block_bitmap, block_bitmap) ||
        !write_block(group->bg_inode_bitmap, inode_bitmap) ||
        !write_block(table, inode_data) || !write_block(1, descriptor) ||
        !write_block(dir_block, dir_data) || block_flush(root_fs.device))
        goto out;
    sb->s_state = 1;
    if (root_fs.device->write_sectors(root_fs.device, 2, 2, sb) || block_flush(root_fs.device)) {
        sb->s_state = 0;
        goto out;
    }
    *file = (struct arm_root_file){.inode = number, .mode = inode->i_mode};
    result = 0;
out:
    spinlock_release(&root_lock);
    return result;
}

int arm_root_rename(const char *source, const char *destination) {
    if (*source == '/')
        ++source;
    if (*destination == '/')
        ++destination;
    unsigned length = 0, old_length = 0;
    while (length < 256 && destination[length] && destination[length] != '/')
        ++length;
    while (old_length < 256 && source[old_length] && source[old_length] != '/')
        ++old_length;
    if (!length || !old_length || length >= 256 || old_length >= 256 ||
        destination[length] || source[old_length] || !strcmp(source, ".") ||
        !strcmp(source, "..") || !strcmp(destination, ".") || !strcmp(destination, ".."))
        return -95;

    spinlock_acquire(&root_lock);
    int result = -30;
    if (!root_fs.device || root_fs.super.s_state != 1)
        goto out;
    ext2_inode_t directory;
    result = -5;
    if (!read_inode(EXT2_ROOT_INODE, &directory))
        goto out;
    uint32_t number = lookup_child(&directory, source, old_length);
    result = -2;
    if (!number)
        goto out;
    result = 0;
    if (!strcmp(source, destination))
        goto out;
    result = -17;
    if (lookup_child(&directory, destination, length))
        goto out;

    result = -95;
    if (directory.i_size != ROOT_BLOCK_SIZE || (directory.i_flags & EXT2_INDEX_FL))
        goto out;
    uint64_t block = file_block(&directory, 0);
    result = -5;
    if (!block || !read_block(block, root_fs.block))
        goto out;
    ext2_dirent_t *old = NULL, *space = NULL;
    unsigned space_used = 0;
    unsigned needed = (sizeof(*old) + length + 3) & ~3U;
    for (unsigned offset = 0; offset < ROOT_BLOCK_SIZE;) {
        if (ROOT_BLOCK_SIZE - offset < sizeof(*old))
            goto out;
        ext2_dirent_t *entry = (ext2_dirent_t *)(root_fs.block + offset);
        unsigned span = entry->rec_len;
        if (span < sizeof(*entry) || span % 4 || span > ROOT_BLOCK_SIZE - offset ||
            entry->name_len > span - sizeof(*entry))
            goto out;
        if (entry->inode == number && entry->name_len == old_length &&
            !strncmp(entry->name, source, old_length))
            old = entry;
        unsigned used = entry->inode ? (sizeof(*entry) + entry->name_len + 3) & ~3U : 0;
        if (!space && span >= used + needed) {
            space = entry;
            space_used = used;
        }
        offset += span;
    }
    if (!old)
        goto out;
    ext2_dirent_t *renamed = old;
    if (old->rec_len < needed) {
        result = -28;
        if (!space)
            goto out;
        unsigned span = space->rec_len - space_used;
        if (space_used)
            space->rec_len = space_used;
        renamed = (ext2_dirent_t *)((uint8_t *)space + space_used);
        memset(renamed, 0, span);
        renamed->rec_len = span;
        renamed->inode = old->inode;
        renamed->file_type = old->file_type;
        old->inode = 0;
    }
    renamed->name_len = length;
    memset(renamed->name, 0, renamed->rec_len - sizeof(*renamed));
    memcpy(renamed->name, destination, length);
    result = write_block(block, root_fs.block) && !block_flush(root_fs.device) ? 0 : -5;
out:
    spinlock_release(&root_lock);
    return result;
}

int arm_root_next(const struct arm_root_file *file, uint64_t *position, uint32_t *ino,
                  uint8_t *type, char name[256]) {
    if ((file->mode & 0xf000) != EXT2_S_IFDIR)
        return -20; // ENOTDIR
    spinlock_acquire(&root_lock);
    ext2_inode_t inode;
    int result = -5;
    if (!read_inode(file->inode, &inode) || (inode.i_flags & EXT2_INDEX_FL))
        goto out;
    while (*position < file->size) {
        uint64_t block = file_block(&inode, *position / ROOT_BLOCK_SIZE);
        unsigned offset = *position % ROOT_BLOCK_SIZE;
        if (!block || offset > ROOT_BLOCK_SIZE - sizeof(ext2_dirent_t) ||
            !read_block(block, root_fs.block))
            goto out;
        const ext2_dirent_t *de = (const ext2_dirent_t *)(root_fs.block + offset);
        if (de->rec_len < sizeof(*de) || de->rec_len % 4 ||
            de->rec_len > ROOT_BLOCK_SIZE - offset || de->name_len > de->rec_len - sizeof(*de))
            goto out;
        *position += de->rec_len;
        if (!de->inode)
            continue;
        *ino = de->inode;
        static const uint8_t types[] = {0, 8, 4, 2, 6, 1, 12, 10};
        *type = de->file_type < sizeof(types) ? types[de->file_type] : 0;
        memcpy(name, de->name, de->name_len);
        name[de->name_len] = 0;
        result = de->name_len;
        goto out;
    }
    result = 0;
out:
    spinlock_release(&root_lock);
    return result;
}

const void *arm_root_exec(const char *path, uint64_t *size) {
    struct arm_root_file file;
    if (!arm_root_lookup(path, &file) || file.size > sizeof(root_hello_elf))
        return NULL;
    int bytes = arm_root_read(&file, 0, root_hello_elf, file.size);
    if (bytes <= 0 || (uint64_t)bytes != file.size)
        return NULL;
    *size = bytes;
    return root_hello_elf;
}

bool arm_root_boot(const char *name, bool probe, bool bash) {
    struct block_device *device = block_get_by_name(name);
    if (!device) {
        arm_log("AArch64 root device unavailable: ");
        arm_log(name);
        arm_log("\n");
        return false;
    }
    bool bootable = false;
    if (!open_root(device)) {
        arm_log("AArch64 root has unsupported ext4 geometry or features\n");
    } else {
        ext2_inode_t root, bin;
        unsigned init_size, hello_size;
        if (read_inode(EXT2_ROOT_INODE, &root) &&
            (init_size = read_elf(&root, "init", 4, root_init_elf, sizeof(root_init_elf))) &&
            (!probe || (find_child(&root, "bin", 3, &bin) &&
                        (hello_size = read_elf(&bin, "hello", 5, root_hello_elf, sizeof(root_hello_elf))) &&
                        verify_root_file(&root)))) {
            static const char interp_name[] = "ld-musl-aarch64.so.1";
            ext2_inode_t lib;
            if (find_child(&root, "lib", 3, &lib)) {
                unsigned interp_size = read_elf(&lib, interp_name, sizeof(interp_name) - 1,
                                                root_interp, sizeof(root_interp));
                if (interp_size)
                    arm_user_set_interpreter(root_interp, interp_size);
            }
            arm_log("AArch64 ext4 root on ");
            arm_log(name);
            arm_log(probe ? ": loaded /init and /bin/hello\n" : ": loaded /init\n");
            bootable = arm_user_boot(root_init_elf, init_size, NULL, 0, bash);
        }
        if (!bootable)
            arm_log("AArch64 ext4 root files missing or invalid\n");
    }
    root_fs.device = NULL;
    block_put(device);
    return bootable;
}
