#include <limine.h>

#define SECTION(name) __attribute__((used, section(name)))
#define REQUEST SECTION(".limine_requests")

SECTION(".limine_requests_start")
static volatile uint64_t start[] = LIMINE_REQUESTS_START_MARKER;
REQUEST static volatile uint64_t base[] = LIMINE_BASE_REVISION(6);
REQUEST static volatile struct limine_memmap_request memmap = { .id = LIMINE_MEMMAP_REQUEST_ID };
REQUEST static volatile struct limine_hhdm_request hhdm = { .id = LIMINE_HHDM_REQUEST_ID };
REQUEST static volatile struct limine_executable_address_request image = { .id = LIMINE_EXECUTABLE_ADDRESS_REQUEST_ID };
REQUEST static volatile struct limine_paging_mode_request paging = { .id = LIMINE_PAGING_MODE_REQUEST_ID };
REQUEST static volatile struct limine_dtb_request dtb = { .id = LIMINE_DTB_REQUEST_ID };
REQUEST static volatile struct limine_mp_request mp = { .id = LIMINE_MP_REQUEST_ID };
SECTION(".limine_requests_end")
static volatile uint64_t end[] = LIMINE_REQUESTS_END_MARKER;

static void log(const char *message) {
    register uint64_t op asm("x0") = 4;
    register const char *arg asm("x1") = message;
    asm volatile("hlt #0xf000" : "+r"(op) : "r"(arg) : "memory");
}

static void number(const char *label, uint64_t value) {
    char digits[20] = "0x";
    for (int i = 0; i < 16; ++i)
        digits[i + 2] = "0123456789abcdef"[(value >> (60 - 4 * i)) & 15];
    digits[18] = '\n';
    log(label);
    log(digits);
}

static uint32_t aps;
static void secondary(struct limine_mp_info *cpu) {
    if (cpu->extra_argument == 0x5040)
        __atomic_fetch_add(&aps, 1, __ATOMIC_RELEASE);
    for (;;) asm volatile("wfe");
}

void _start(void) {
    uint64_t el;
    asm volatile("mrs %0, CurrentEL" : "=r"(el));
    number("EL=", el >> 2);
    number("BASE_SUPPORTED=", LIMINE_BASE_REVISION_SUPPORTED(base));
    number("BASE_LOADED=", LIMINE_LOADED_BASE_REVISION(base));
    number("MEMMAP_COUNT=", memmap.response ? memmap.response->entry_count : 0);
    number("HHDM=", hhdm.response ? hhdm.response->offset : 0);
    number("IMAGE_VA=", image.response ? image.response->virtual_base : 0);
    number("PAGING=", paging.response ? paging.response->mode : UINT64_MAX);
    const uint8_t *fdt = dtb.response ? dtb.response->dtb_ptr : 0;
    number("DTB_MAGIC=", fdt ? ((uint64_t)fdt[0] << 24) | ((uint64_t)fdt[1] << 16) |
                               ((uint64_t)fdt[2] << 8) | fdt[3] : 0);
    struct limine_mp_response *cpus = mp.response;
    number("CPU_COUNT=", cpus ? cpus->cpu_count : 0);
    if (cpus) {
        for (uint64_t i = 0; i < cpus->cpu_count; ++i) {
            struct limine_mp_info *cpu = cpus->cpus[i];
            if (cpu->mpidr != cpus->bsp_mpidr) {
                cpu->extra_argument = 0x5040;
                __atomic_store_n(&cpu->goto_address, secondary, __ATOMIC_RELEASE);
            }
        }
        for (uint64_t i = 0; i < 10000000; ++i) {
            if (__atomic_load_n(&aps, __ATOMIC_ACQUIRE) == cpus->cpu_count - 1)
                break;
            asm volatile("yield");
        }
    }
    number("AP_ACKS=", __atomic_load_n(&aps, __ATOMIC_ACQUIRE));
    uint64_t status[2] = { 0x20026, 0 };
    register uint64_t op asm("x0") = 0x20;
    register uint64_t *arg asm("x1") = status;
    asm volatile("hlt #0xf000" : "+r"(op) : "r"(arg) : "memory");
    for (;;) asm volatile("wfe");
}
