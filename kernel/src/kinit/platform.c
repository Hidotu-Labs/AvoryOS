#include "kinit.h"

#include <ascension/acpi/acpi.h>
#include "console/console.h"
#include "console/klog.h"
#include "drivers/manager/device.h"
#include "drivers/manager/dtb.h"
#include "drivers/timer/hpet.h"
#include "fb/framebuffer.h"
#include "smp/smp.h"

extern void fb_bench_maybe_run(void);
extern void serial_bench_maybe_run(void);
extern void fred_init_cpu(void);

void kinit_platform_init(struct limine_framebuffer *fb,
                         struct limine_dtb_response *dtb,
                         struct limine_rsdp_response *rsdp, bool screenlog) {
  console_init(fb);
  if (screenlog) {
    klog_set_screen_logging(true);
    klog_set_console_sink(true);
    console_set_kernel_quiet(false);
  } else {
    klog_set_screen_logging(false);
    console_set_kernel_quiet(true);
  }

  fb_bench_maybe_run();
  serial_bench_maybe_run();

  dm_init();
  console_puts(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                              " Checking for platform DTB...\n");
  if (dtb && dtb->dtb_ptr) {
    dm_parse_dtb(dtb->dtb_ptr);
  } else {
    console_puts("      No platform DTB provided (standard for x86/ACPI).\n");
  }

  acpi_init(rsdp);
  hpet_init();
  acpi_parse_fadt();
  cpu_init();
  fred_init_cpu();
}