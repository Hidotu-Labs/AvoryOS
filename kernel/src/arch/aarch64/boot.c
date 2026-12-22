#include "early.h"

#include <limine.h>
#include "font/font.h"
#include "lib/string.h"
#include <ascension/mm/numa.h>
#include <ascension/mm/pmm.h>

#define SECTION(name) __attribute__((used, section(name)))
#define REQUEST SECTION(".limine_requests")

SECTION(".limine_requests_start")
static volatile uint64_t requests_start[] = LIMINE_REQUESTS_START_MARKER;

REQUEST static volatile uint64_t base_revision[] = LIMINE_BASE_REVISION(6);
REQUEST static volatile struct limine_executable_address_request executable = {
    .id = LIMINE_EXECUTABLE_ADDRESS_REQUEST_ID,
};
REQUEST static volatile struct limine_hhdm_request hhdm = {
    .id = LIMINE_HHDM_REQUEST_ID,
};
REQUEST static volatile struct limine_paging_mode_request paging = {
    .id = LIMINE_PAGING_MODE_REQUEST_ID,
    .revision = 1,
    .mode = LIMINE_PAGING_MODE_AARCH64_4LVL,
    .max_mode = LIMINE_PAGING_MODE_AARCH64_4LVL,
    .min_mode = LIMINE_PAGING_MODE_AARCH64_4LVL,
};
REQUEST static volatile struct limine_memmap_request memmap = {
    .id = LIMINE_MEMMAP_REQUEST_ID,
};
REQUEST static volatile struct limine_dtb_request dtb = {
    .id = LIMINE_DTB_REQUEST_ID,
};

REQUEST static volatile struct limine_module_request init_module = {
    .id = LIMINE_MODULE_REQUEST_ID,
};

REQUEST static volatile struct limine_executable_cmdline_request cmdline = {
    .id = LIMINE_EXECUTABLE_CMDLINE_REQUEST_ID,
};

REQUEST static volatile struct limine_framebuffer_request framebuffer = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID,
};

REQUEST static volatile struct limine_mp_request processors = {
    .id = LIMINE_MP_REQUEST_ID,
};

SECTION(".limine_requests_end")
static volatile uint64_t requests_end[] = LIMINE_REQUESTS_END_MARKER;

// Fixed addresses for the pinned QEMU virt profile. The DTB confirms the early UART address.
#define PL011_BASE 0x09000000UL
#define PL011_DR 0x00
#define PL011_FR 0x18
#define PL011_FR_BUSY (1U << 3)
#define PL011_FR_RXFE (1U << 4)
#define PL011_FR_TXFF (1U << 5)

static volatile uint32_t *uart_register(unsigned offset) {
    return (volatile uint32_t *)(PL011_BASE + offset);
}

static void uart_putc(char ch) {
    while (*uart_register(PL011_FR) & PL011_FR_TXFF)
        asm volatile("yield");
    *uart_register(PL011_DR) = (uint8_t)ch;
}

void arm_console_putc(char ch) {
    if (ch == '\n')
        uart_putc('\r');
    uart_putc(ch);
}

char arm_console_getc(void) {
    while (*uart_register(PL011_FR) & PL011_FR_RXFE)
        asm volatile("yield");
    return (uint8_t)*uart_register(PL011_DR);
}

void arm_log(const char *str) {
    while (*str)
        arm_console_putc(*str++);
}

void arm_hex(uint64_t value) {
    static const char digits[] = "0123456789abcdef";
    arm_log("0x");
    for (int shift = 60; shift >= 0; shift -= 4)
        uart_putc(digits[(value >> shift) & 0xf]);
}

static bool print_usable_memory(void) {
    const struct limine_memmap_response *memory = memmap.response;
    if (!memory)
        return 0;

    bool found = false;
    for (uint64_t i = 0; i < memory->entry_count; ++i) {
        const struct limine_memmap_entry *entry = memory->entries[i];
        if (entry->type != LIMINE_MEMMAP_USABLE || !entry->length)
            continue;
        arm_log("Usable RAM base=");
        arm_hex(entry->base);
        arm_log(" size=");
        arm_hex(entry->length);
        arm_log("\n");
        found = true;
    }
    return found;
}

void arm_power_off(void) {
    while (*uart_register(PL011_FR) & PL011_FR_BUSY)
        asm volatile("yield");
    // PSCI SYSTEM_OFF, using the HVC conduit of the pinned EL1 QEMU profile.
    register uint64_t function asm("x0") = 0x84000008;
    asm volatile("hvc #0" : "+r"(function) :: "memory");
}

static void draw_boot_screen(void) {
    static const char title[] = "AvoryOS AArch64";
    static const char hint[] = "See the launching terminal for serial output";
    const struct limine_framebuffer_response *response = framebuffer.response;
    if (!response || !response->framebuffer_count)
        return;

    const struct limine_framebuffer *fb = response->framebuffers[0];
    /* Firmware pitch/height are untrusted: cap the total framebuffer
     * size (512 MiB is far beyond any boot display) and reject an
     * address range that would wrap, before any row arithmetic. */
    if (!fb->pitch || !fb->height ||
        fb->pitch > (512ULL << 20) / fb->height ||
        (uintptr_t)fb->address > UINT64_MAX - fb->pitch * fb->height)
        return;
    if (!fb->address || fb->memory_model != LIMINE_FRAMEBUFFER_RGB || fb->bpp != 32 ||
        fb->red_mask_size != 8 || fb->green_mask_size != 8 || fb->blue_mask_size != 8 ||
        fb->red_mask_shift > 24 || fb->green_mask_shift > 24 || fb->blue_mask_shift > 24 ||
        fb->pitch % sizeof(uint32_t) || fb->width > fb->pitch / sizeof(uint32_t) ||
        fb->width < 40 + (sizeof(hint) - 1) * FONT_WIDTH || fb->height < 110)
        return;

    const uint32_t background = (12U << fb->red_mask_shift) |
                                (20U << fb->green_mask_shift) |
                                (34U << fb->blue_mask_shift);
    const uint32_t accent = (164U << fb->green_mask_shift) | (243U << fb->blue_mask_shift);
    const uint32_t white = (255U << fb->red_mask_shift) |
                           (255U << fb->green_mask_shift) |
                           (255U << fb->blue_mask_shift);
    for (uint64_t y = 0; y < fb->height; ++y) {
        volatile uint32_t *row = (volatile uint32_t *)((uintptr_t)fb->address + y * fb->pitch);
        for (uint64_t x = 0; x < fb->width; ++x)
            row[x] = y < 6 ? accent : background;
    }

    const char *lines[] = {title, hint};
    const unsigned tops[] = {32, 76};
    const unsigned scales[] = {2, 1};
    for (unsigned line = 0; line < 2; ++line) {
        unsigned scale = scales[line];
        for (unsigned ch = 0; lines[line][ch]; ++ch) {
            const uint8_t *glyph = font_get_glyph((uint8_t)lines[line][ch]);
            for (unsigned y = 0; y < FONT_HEIGHT * scale; ++y) {
                volatile uint32_t *row = (volatile uint32_t *)
                    ((uintptr_t)fb->address + (tops[line] + y) * fb->pitch);
                for (unsigned x = 0; x < FONT_WIDTH * scale; ++x) {
                    if (glyph[y / scale] & (0x80U >> (x / scale)))
                        row[20 + ch * FONT_WIDTH * scale + x] = line ? white : accent;
                }
            }
        }
    }
    asm volatile("dsb oshst" ::: "memory");
    arm_log("AArch64 boot framebuffer initialized\n");
}

void aarch64_boot(void) {
    uint64_t ticks;
    asm volatile("mrs %0, cntvct_el0" : "=r"(ticks));
    arm_root_set_boot_ticks(ticks);
    uint64_t current_el;
    asm volatile("mrs %0, CurrentEL" : "=r"(current_el));
    if (current_el != 4 || !LIMINE_BASE_REVISION_SUPPORTED(base_revision) ||
        !executable.response)
        return;

    arm_vm_init(executable.response->physical_base, executable.response->virtual_base);
    if (!arm_map_page(PL011_BASE, PL011_BASE, ARM_PAGE_DEVICE | ARM_PAGE_WRITE))
        return;
    arm_vectors_init();
    arm_log("\nAvoryOS AArch64 kernel entry at EL1\n");

    draw_boot_screen();

    static struct arm_platform platform;
    if (!hhdm.response || !paging.response ||
        paging.response->mode != LIMINE_PAGING_MODE_AARCH64_4LVL) {
        arm_log("Missing Limine direct map or four-level paging\n");
    } else if (!arm_discover(dtb.response ? dtb.response->dtb_ptr : 0, &platform) ||
               platform.uart != PL011_BASE) {
        arm_log("Missing or unsupported Limine device tree\n");
    } else {
        arm_log("PCI ECAM base=");
        arm_hex(platform.ecam_base);
        arm_log(" size=");
        arm_hex(platform.ecam_size);
        arm_log("\n");
        uint64_t probe_page = 0;
        if (print_usable_memory()) {
            numa_init(NULL, hhdm.response->offset);
            pmm_init(memmap.response, hhdm.response->offset);
            arm_vm_use_pmm(hhdm.response->offset);
            probe_page = (uintptr_t)pmm_alloc_page();
        }
        if (!probe_page)
            arm_log("Limine reported no usable memory\n");
        else if (!arm_vm_probe(probe_page))
            arm_log("AArch64 VM probe failed\n");
        else {
            pmm_free_page((void *)probe_page);
            arm_log("AArch64 VM probe: PASS\n");
            if (!arm_timer_probe(&platform)) {
                arm_log("AArch64 timer preemption failed\n");
            } else if (!arm_smp_probe(processors.response, &platform)) {
                arm_log("AArch64 SMP probe failed\n");
            } else {
                arm_log("AArch64 timer preemption: PASS\n");
                uint64_t image_offset = executable.response->physical_base -
                                        executable.response->virtual_base;
                const char *args = cmdline.response ? cmdline.response->cmdline : NULL;
                const struct limine_module_response *modules = init_module.response;
                if (!arm_block_init(&platform, image_offset)) {
                    arm_log("AArch64 block initialization failed\n");
                } else if (args && !strcmp(args, "net-probe") &&
                           !arm_net_probe(&platform, image_offset)) {
                    arm_log("AArch64 Ethernet probe failed\n");
                } else if (args && !strncmp(args, "root=", 5)) {
                    arm_root_boot(args + 5, true, false);
                } else if (args && !strncmp(args, "root-disk=", 10)) {
                    arm_root_boot(args + 10, false, false);
                } else if (args && !strncmp(args, "root-bash=", 10)) {
                    arm_root_boot(args + 10, false, true);
                } else if (!arm_block_probe()) {
                    arm_log("AArch64 block probe failed\n");
                } else if (!modules || (modules->module_count < 2 || modules->module_count > 4)) {
                    arm_log("Expected Limine /init and /bin/hello modules\n");
                } else {
                    const struct limine_file *init = modules->modules[0];
                    const struct limine_file *program = modules->modules[1];
                    if (modules->module_count >= 3) {
                        const struct limine_file *interp = modules->modules[2];
                        arm_user_set_interpreter(interp->address, interp->size);
                    }
                    if (modules->module_count == 4) {
                        const struct limine_file *library = modules->modules[3];
                        arm_user_set_library(library->address, library->size);
                    }
                    if (!arm_user_boot(init->address, init->size, program->address, program->size, false))
                        arm_log("Rejected AArch64 /init ELF\n");
                }
            }
        }
    }
    arm_power_off();
}
