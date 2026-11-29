#include "boot/multiboot2.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MB2_MAX_MEMMAP_ENTRIES 128
#define MB2_MAX_MODULES        16
#define MB2_CMDLINE_MAX        1024
#define MB2_MOD_CMDLINE_MAX    256

extern char __kernel_start[];
extern char __kernel_end[];

static struct limine_hhdm_response mb2_hhdm_resp;
static struct limine_paging_mode_response mb2_paging_resp;

static struct limine_memmap_entry mb2_mmap_entries[MB2_MAX_MEMMAP_ENTRIES];
static struct limine_memmap_entry *mb2_mmap_ptrs[MB2_MAX_MEMMAP_ENTRIES];
static struct limine_memmap_response mb2_mmap_resp;
static size_t mb2_mmap_count;

static struct limine_framebuffer mb2_fb;
static struct limine_framebuffer *mb2_fb_ptrs[1];
static struct limine_framebuffer_response mb2_fb_resp;

static uint8_t mb2_rsdp_buf[64];
static struct limine_rsdp_response mb2_rsdp_resp;

static struct limine_executable_address_response mb2_exec_addr_resp;

static char mb2_cmdline_buf[MB2_CMDLINE_MAX];
static struct limine_executable_cmdline_response mb2_cmdline_resp;

static struct limine_file mb2_mod_files[MB2_MAX_MODULES];
static struct limine_file *mb2_mod_ptrs[MB2_MAX_MODULES];
static char mb2_mod_cmdlines[MB2_MAX_MODULES][MB2_MOD_CMDLINE_MAX];
static struct limine_module_response mb2_mod_resp;

__attribute__((no_stack_protector)) static void
mb2_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) {
        d[i] = s[i];
    }
}

__attribute__((no_stack_protector)) static void
mb2_memset(void *dst, uint8_t val, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) {
        d[i] = val;
    }
}

__attribute__((no_stack_protector)) static void
mb2_strcpy_trunc(char *dst, size_t dst_sz, const char *src, size_t src_max) {
    if (dst_sz == 0)
        return;
    size_t i = 0;
    while (i + 1 < dst_sz && i < src_max && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

__attribute__((no_stack_protector)) static uint64_t
mb2_map_mem_type(uint32_t mb2_type) {
    switch (mb2_type) {
    case MB2_MMAP_AVAILABLE:
        return LIMINE_MEMMAP_USABLE;
    case MB2_MMAP_ACPI_RECLAIMABLE:
        return LIMINE_MEMMAP_ACPI_RECLAIMABLE;
    case MB2_MMAP_NVS:
        return LIMINE_MEMMAP_ACPI_NVS;
    case MB2_MMAP_BADRAM:
        return LIMINE_MEMMAP_BAD_MEMORY;
    default:
        return LIMINE_MEMMAP_RESERVED;
    }
}

__attribute__((no_stack_protector)) static void
mb2_add_memmap_entry(uint64_t base, uint64_t length, uint64_t type) {
    if (length == 0 || mb2_mmap_count >= MB2_MAX_MEMMAP_ENTRIES)
        return;
    mb2_mmap_entries[mb2_mmap_count].base = base;
    mb2_mmap_entries[mb2_mmap_count].length = length;
    mb2_mmap_entries[mb2_mmap_count].type = type;
    mb2_mmap_count++;
}

/* Carve [r_base, r_base + r_len) out of any USABLE entries and optionally
 * record the carved span under new_type. */
__attribute__((no_stack_protector)) static void
mb2_carve_usable(uint64_t r_base, uint64_t r_len, uint64_t new_type, bool add_entry) {
    if (r_len == 0)
        return;

    uint64_t start = r_base & ~0xFFFULL;
    uint64_t end = (r_base + r_len + 0xFFFULL) & ~0xFFFULL;
    if (end <= start)
        return;

    size_t orig_count = mb2_mmap_count;
    for (size_t i = 0; i < orig_count; i++) {
        if (mb2_mmap_entries[i].type != LIMINE_MEMMAP_USABLE)
            continue;
        uint64_t e_start = mb2_mmap_entries[i].base;
        uint64_t e_end = e_start + mb2_mmap_entries[i].length;
        if (end <= e_start || start >= e_end)
            continue;

        if (start > e_start && end < e_end) {
            mb2_mmap_entries[i].length = start - e_start;
            mb2_add_memmap_entry(end, e_end - end, LIMINE_MEMMAP_USABLE);
        } else if (start <= e_start && end >= e_end) {
            mb2_mmap_entries[i].length = 0;
        } else if (start <= e_start) {
            mb2_mmap_entries[i].base = end;
            mb2_mmap_entries[i].length = e_end - end;
        } else {
            mb2_mmap_entries[i].length = start - e_start;
        }
    }

    size_t write_idx = 0;
    for (size_t i = 0; i < mb2_mmap_count; i++) {
        if (mb2_mmap_entries[i].length != 0) {
            mb2_mmap_entries[write_idx++] = mb2_mmap_entries[i];
        }
    }
    mb2_mmap_count = write_idx;

    if (add_entry) {
        mb2_add_memmap_entry(start, end - start, new_type);
    }
}

__attribute__((no_stack_protector)) static void
mb2_sort_memmap(void) {
    for (size_t i = 1; i < mb2_mmap_count; i++) {
        struct limine_memmap_entry key = mb2_mmap_entries[i];
        size_t j = i;
        while (j > 0 && mb2_mmap_entries[j - 1].base > key.base) {
            mb2_mmap_entries[j] = mb2_mmap_entries[j - 1];
            j--;
        }
        mb2_mmap_entries[j] = key;
    }
    for (size_t i = 0; i < mb2_mmap_count; i++) {
        mb2_mmap_ptrs[i] = &mb2_mmap_entries[i];
    }
}

__attribute__((no_stack_protector)) void
mb2_boot_main(uint64_t mbi_phys, uint64_t kernel_phys_base) {
    mb2_memset(&mb2_hhdm_resp, 0, sizeof(mb2_hhdm_resp));
    mb2_memset(&mb2_paging_resp, 0, sizeof(mb2_paging_resp));
    mb2_memset(&mb2_mmap_entries, 0, sizeof(mb2_mmap_entries));
    mb2_memset(&mb2_mmap_resp, 0, sizeof(mb2_mmap_resp));
    mb2_memset(&mb2_fb, 0, sizeof(mb2_fb));
    mb2_memset(&mb2_fb_resp, 0, sizeof(mb2_fb_resp));
    mb2_memset(&mb2_rsdp_buf, 0, sizeof(mb2_rsdp_buf));
    mb2_memset(&mb2_rsdp_resp, 0, sizeof(mb2_rsdp_resp));
    mb2_memset(&mb2_exec_addr_resp, 0, sizeof(mb2_exec_addr_resp));
    mb2_memset(&mb2_cmdline_buf, 0, sizeof(mb2_cmdline_buf));
    mb2_memset(&mb2_cmdline_resp, 0, sizeof(mb2_cmdline_resp));
    mb2_memset(&mb2_mod_files, 0, sizeof(mb2_mod_files));
    mb2_memset(&mb2_mod_resp, 0, sizeof(mb2_mod_resp));
    mb2_mmap_count = 0;

    const uint8_t *mbi = (const uint8_t *)(mbi_phys + MB2_HHDM_OFFSET);
    uint32_t mbi_total_size = *(const uint32_t *)mbi;

    bool have_fb = false;
    uint64_t fb_phys = 0;
    uint64_t fb_size = 0;
    bool have_rsdp_new = false;
    bool have_rsdp = false;
    bool have_cmdline = false;

    uint32_t mod_ranges[MB2_MAX_MODULES][2];
    size_t mod_count = 0;

    uint32_t off = 8;
    while (off + sizeof(struct mb2_tag) <= mbi_total_size) {
        const struct mb2_tag *tag = (const struct mb2_tag *)(mbi + off);
        if (tag->type == MB2_INFO_END)
            break;
        if (tag->size < sizeof(struct mb2_tag) || off + tag->size > mbi_total_size)
            break;

        switch (tag->type) {
        case MB2_INFO_CMDLINE: {
            const struct mb2_tag_string *s = (const struct mb2_tag_string *)tag;
            size_t str_len = tag->size - sizeof(struct mb2_tag);
            mb2_strcpy_trunc(mb2_cmdline_buf, sizeof(mb2_cmdline_buf), s->string, str_len);
            have_cmdline = true;
            break;
        }
        case MB2_INFO_MODULE: {
            if (tag->size >= sizeof(struct mb2_tag_module) && mod_count < MB2_MAX_MODULES) {
                const struct mb2_tag_module *m = (const struct mb2_tag_module *)tag;
                size_t cmd_len = tag->size - sizeof(struct mb2_tag_module);
                mb2_strcpy_trunc(mb2_mod_cmdlines[mod_count], MB2_MOD_CMDLINE_MAX,
                                 m->cmdline, cmd_len);
                mb2_mod_files[mod_count].revision = 0;
                mb2_mod_files[mod_count].address =
                    (void *)((uint64_t)m->mod_start + MB2_HHDM_OFFSET);
                mb2_mod_files[mod_count].size =
                    (m->mod_end >= m->mod_start) ? (uint64_t)(m->mod_end - m->mod_start) : 0;
                mb2_mod_files[mod_count].path = mb2_mod_cmdlines[mod_count];
                mb2_mod_files[mod_count].string = mb2_mod_cmdlines[mod_count];
                mb2_mod_ptrs[mod_count] = &mb2_mod_files[mod_count];
                mod_ranges[mod_count][0] = m->mod_start;
                mod_ranges[mod_count][1] = m->mod_end;
                mod_count++;
            }
            break;
        }
        case MB2_INFO_MMAP: {
            if (tag->size >= sizeof(struct mb2_tag_mmap)) {
                const struct mb2_tag_mmap *mm = (const struct mb2_tag_mmap *)tag;
                if (mm->entry_size >= sizeof(struct mb2_mmap_entry)) {
                    for (uint32_t eoff = sizeof(struct mb2_tag_mmap);
                         eoff + mm->entry_size <= tag->size;
                         eoff += mm->entry_size) {
                        const struct mb2_mmap_entry *ent =
                            (const struct mb2_mmap_entry *)((const uint8_t *)tag + eoff);
                        mb2_add_memmap_entry(ent->addr, ent->len, mb2_map_mem_type(ent->type));
                    }
                }
            }
            break;
        }
        case MB2_INFO_FRAMEBUFFER: {
            if (tag->size >= sizeof(struct mb2_tag_framebuffer)) {
                const struct mb2_tag_framebuffer *fb =
                    (const struct mb2_tag_framebuffer *)tag;
                if (fb->framebuffer_type == MB2_FB_TYPE_RGB && fb->framebuffer_addr != 0) {
                    mb2_fb.address = (void *)(fb->framebuffer_addr + MB2_HHDM_OFFSET);
                    mb2_fb.width = fb->framebuffer_width;
                    mb2_fb.height = fb->framebuffer_height;
                    mb2_fb.pitch = fb->framebuffer_pitch;
                    mb2_fb.bpp = fb->framebuffer_bpp;
                    mb2_fb.memory_model = LIMINE_FRAMEBUFFER_RGB;
                    mb2_fb.red_mask_shift = fb->red_field_position;
                    mb2_fb.red_mask_size = fb->red_mask_size;
                    mb2_fb.green_mask_shift = fb->green_field_position;
                    mb2_fb.green_mask_size = fb->green_mask_size;
                    mb2_fb.blue_mask_shift = fb->blue_field_position;
                    mb2_fb.blue_mask_size = fb->blue_mask_size;
                    fb_phys = fb->framebuffer_addr;
                    fb_size = (uint64_t)fb->framebuffer_height * fb->framebuffer_pitch;
                    have_fb = true;
                }
            }
            break;
        }
        case MB2_INFO_ACPI_OLD:
        case MB2_INFO_ACPI_NEW: {
            bool is_new = (tag->type == MB2_INFO_ACPI_NEW);
            if ((is_new || !have_rsdp_new) && tag->size > sizeof(struct mb2_tag)) {
                const struct mb2_tag_acpi *ac = (const struct mb2_tag_acpi *)tag;
                size_t copy_len = tag->size - sizeof(struct mb2_tag);
                if (copy_len > sizeof(mb2_rsdp_buf))
                    copy_len = sizeof(mb2_rsdp_buf);
                mb2_memset(mb2_rsdp_buf, 0, sizeof(mb2_rsdp_buf));
                mb2_memcpy(mb2_rsdp_buf, ac->rsdp, copy_len);
                have_rsdp = true;
                if (is_new)
                    have_rsdp_new = true;
            }
            break;
        }
        default:
            break;
        }

        off += (tag->size + 7U) & ~7U;
    }

    uint64_t kernel_mem_size = (uint64_t)__kernel_end - (uint64_t)__kernel_start;
    mb2_carve_usable(kernel_phys_base, kernel_mem_size,
                     LIMINE_MEMMAP_EXECUTABLE_AND_MODULES, true);

    for (size_t i = 0; i < mod_count; i++) {
        uint64_t mlen = (mod_ranges[i][1] >= mod_ranges[i][0])
                            ? (uint64_t)(mod_ranges[i][1] - mod_ranges[i][0])
                            : 0;
        mb2_carve_usable((uint64_t)mod_ranges[i][0], mlen,
                         LIMINE_MEMMAP_EXECUTABLE_AND_MODULES, true);
    }

    mb2_carve_usable(mbi_phys, mbi_total_size,
                     LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE, true);

    if (have_fb && fb_size > 0) {
        mb2_carve_usable(fb_phys, fb_size, LIMINE_MEMMAP_FRAMEBUFFER, true);
        mb2_fb_ptrs[0] = &mb2_fb;
        mb2_fb_resp.revision = 0;
        mb2_fb_resp.framebuffer_count = 1;
        mb2_fb_resp.framebuffers = mb2_fb_ptrs;
    }

    mb2_sort_memmap();
    mb2_mmap_resp.revision = 0;
    mb2_mmap_resp.entry_count = mb2_mmap_count;
    mb2_mmap_resp.entries = mb2_mmap_ptrs;

    mb2_hhdm_resp.revision = 0;
    mb2_hhdm_resp.offset = MB2_HHDM_OFFSET;

    mb2_paging_resp.revision = 0;
    mb2_paging_resp.mode = LIMINE_PAGING_MODE_X86_64_4LVL;

    mb2_exec_addr_resp.revision = 0;
    mb2_exec_addr_resp.physical_base = kernel_phys_base;
    mb2_exec_addr_resp.virtual_base = (uint64_t)__kernel_start;

    if (have_rsdp) {
        mb2_rsdp_resp.revision = 0;
        mb2_rsdp_resp.address = mb2_rsdp_buf;
    }

    if (have_cmdline) {
        mb2_cmdline_resp.revision = 0;
        mb2_cmdline_resp.cmdline = mb2_cmdline_buf;
    }

    if (mod_count > 0) {
        mb2_mod_resp.revision = 0;
        mb2_mod_resp.module_count = mod_count;
        mb2_mod_resp.modules = mb2_mod_ptrs;
    }

    kernel_set_boot_responses(
        &mb2_hhdm_resp,
        &mb2_paging_resp,
        &mb2_mmap_resp,
        have_fb ? &mb2_fb_resp : NULL,
        have_rsdp ? &mb2_rsdp_resp : NULL,
        &mb2_exec_addr_resp,
        have_cmdline ? &mb2_cmdline_resp : NULL,
        mod_count > 0 ? &mb2_mod_resp : NULL);

    kmain();
}
