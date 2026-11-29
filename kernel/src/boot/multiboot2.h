#ifndef AVORY_BOOT_MULTIBOOT2_H
#define AVORY_BOOT_MULTIBOOT2_H

#include <limine.h>
#include <stdint.h>

#define MB2_HHDM_OFFSET 0xffff800000000000ULL

#define MB2_INFO_END          0
#define MB2_INFO_CMDLINE      1
#define MB2_INFO_LOADER_NAME  2
#define MB2_INFO_MODULE       3
#define MB2_INFO_BASIC_MEM    4
#define MB2_INFO_BOOTDEV      5
#define MB2_INFO_MMAP         6
#define MB2_INFO_VBE          7
#define MB2_INFO_FRAMEBUFFER  8
#define MB2_INFO_ELF_SECTIONS 9
#define MB2_INFO_APM          10
#define MB2_INFO_EFI32        11
#define MB2_INFO_EFI64        12
#define MB2_INFO_SMBIOS       13
#define MB2_INFO_ACPI_OLD     14
#define MB2_INFO_ACPI_NEW     15

#define MB2_MMAP_AVAILABLE        1
#define MB2_MMAP_RESERVED         2
#define MB2_MMAP_ACPI_RECLAIMABLE 3
#define MB2_MMAP_NVS              4
#define MB2_MMAP_BADRAM           5

#define MB2_FB_TYPE_INDEXED 0
#define MB2_FB_TYPE_RGB     1
#define MB2_FB_TYPE_TEXT    2

struct mb2_tag {
    uint32_t type;
    uint32_t size;
} __attribute__((packed));

struct mb2_tag_string {
    uint32_t type;
    uint32_t size;
    char string[];
} __attribute__((packed));

struct mb2_tag_module {
    uint32_t type;
    uint32_t size;
    uint32_t mod_start;
    uint32_t mod_end;
    char cmdline[];
} __attribute__((packed));

struct mb2_mmap_entry {
    uint64_t addr;
    uint64_t len;
    uint32_t type;
    uint32_t zero;
} __attribute__((packed));

struct mb2_tag_mmap {
    uint32_t type;
    uint32_t size;
    uint32_t entry_size;
    uint32_t entry_version;
} __attribute__((packed));

struct mb2_tag_framebuffer {
    uint32_t type;
    uint32_t size;
    uint64_t framebuffer_addr;
    uint32_t framebuffer_pitch;
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;
    uint8_t framebuffer_bpp;
    uint8_t framebuffer_type;
    uint16_t reserved;
    uint8_t red_field_position;
    uint8_t red_mask_size;
    uint8_t green_field_position;
    uint8_t green_mask_size;
    uint8_t blue_field_position;
    uint8_t blue_mask_size;
} __attribute__((packed));

struct mb2_tag_acpi {
    uint32_t type;
    uint32_t size;
    uint8_t rsdp[];
} __attribute__((packed));

void kernel_set_boot_responses(
    struct limine_hhdm_response *hhdm,
    struct limine_paging_mode_response *paging,
    struct limine_memmap_response *memmap,
    struct limine_framebuffer_response *fb,
    struct limine_rsdp_response *rsdp,
    struct limine_executable_address_response *exec_addr,
    struct limine_executable_cmdline_response *cmdline,
    struct limine_module_response *modules);

void kmain(void);

#endif /* AVORY_BOOT_MULTIBOOT2_H */
