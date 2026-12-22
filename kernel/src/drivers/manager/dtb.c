#include "drivers/manager/dtb.h"
#include "drivers/manager/device.h"
#include "console/klog.h"
#include "lib/string.h"

static uint32_t fdt_swap32(uint32_t val) {
    return ((val << 24) & 0xFF000000) |
           ((val <<  8) & 0x00FF0000) |
           ((val >>  8) & 0x0000FF00) |
           ((val >> 24) & 0x000000FF);
}

void dm_parse_dtb(void *fdt_blob) {
    if (!fdt_blob) return;

    /* The caller passes no blob length, so totalsize is the only bound
     * available: validate it and every offset/size against it before
     * dereferencing anything past the header, and keep the token walk
     * strictly inside [off_dt_struct, off_dt_struct+size_dt_struct).
     * A lying totalsize larger than the real allocation remains the
     * caller's responsibility. */
    struct fdt_header *header = (struct fdt_header *)fdt_blob;
    if (fdt_swap32(header->magic) != 0xd00dfeed) {
        kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " DTB: Invalid magic - not a valid DTB blob.\n"));
        return;
    }
    if (fdt_swap32(header->version) < 17) {
        kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " DTB: Unsupported FDT version.\n"));
        return;
    }

    const uint32_t totalsize = fdt_swap32(header->totalsize);
    const uint32_t struct_off = fdt_swap32(header->off_dt_struct);
    const uint32_t struct_size = fdt_swap32(header->size_dt_struct);
    const uint32_t strings_off = fdt_swap32(header->off_dt_strings);
    const uint32_t strings_size = fdt_swap32(header->size_dt_strings);
    if (totalsize < sizeof(struct fdt_header) ||
        struct_off > totalsize || struct_size > totalsize - struct_off ||
        strings_off > totalsize || strings_size > totalsize - strings_off ||
        (struct_off & 3u)) {
        kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " DTB: Inconsistent header offsets/sizes.\n"));
        return;
    }

    kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " DTB: Found valid blob. Parsing...\n"));

    uint32_t *p = (uint32_t *)((uint8_t *)fdt_blob + struct_off);
    const uint32_t *pend = p + struct_size / 4;
    const char *str_tab = (const char *)((uint8_t *)fdt_blob + strings_off);

    struct device *current_parent = device_find_by_path("/");

    while (p < pend) {
        uint32_t token = fdt_swap32(*p++);

        if (token == FDT_END) {
            break;
        } else if (token == FDT_BEGIN_NODE) {
            /* Name must be NUL-terminated inside the struct block. */
            const uint8_t *name_bytes = (const uint8_t *)p;
            const uint8_t *name_end =
                (const uint8_t *)fdt_blob + struct_off + struct_size;
            size_t len = 0;
            while (name_bytes + len < name_end && name_bytes[len] != '\0')
                len++;
            if (name_bytes + len >= name_end) {
                kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " DTB: Unterminated node name.\n"));
                return;
            }
            const char *name = (const char *)p;
            if (len == 0) name = "root";

            // Advance p past the name (null-terminated, aligned to 4 bytes)
            p += (len + 4) / 4;
            if (p > pend) {
                kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " DTB: Node name overruns struct block.\n"));
                return;
            }

            struct device *new_dev = device_create(current_parent, name);
            if (new_dev) {
                current_parent = new_dev;
            }
        } else if (token == FDT_END_NODE) {
            if (current_parent && current_parent->parent) {
                current_parent = current_parent->parent;
            }
        } else if (token == FDT_PROP) {
            if (pend - p < 2) {
                kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " DTB: Truncated property header.\n"));
                return;
            }
            uint32_t data_len = fdt_swap32(*p++);
            uint32_t name_off = fdt_swap32(*p++);
            if (name_off >= strings_size) {
                kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " DTB: Property name offset out of range.\n"));
                return;
            }
            const char *prop_name = str_tab + name_off;
            (void)prop_name; /* unused for now */

            /*
             * For now, we don't do much with properties, but we could
             * extract "reg" for resources.
             */

            // Advance p past the property data (aligned to 4 bytes)
            uint64_t data_words = ((uint64_t)data_len + 3) / 4;
            if (data_words > (uint64_t)(pend - p)) {
                kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " DTB: Property data overruns struct block.\n"));
                return;
            }
            p += (uint32_t)data_words;
        } else if (token == FDT_NOP) {
            // Skip
        }
        /* Unknown tokens: p already advanced past the token, keep going. */
    }

    kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET " DTB: Parsing complete.\n"));
}
