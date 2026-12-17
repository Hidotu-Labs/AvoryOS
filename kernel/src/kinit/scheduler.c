#include "boot_prof.h"
#include "kinit.h"

#include <ascension/acpi/acpi.h>
#include <ascension/apic/ioapic.h>
#include "apic/lapic.h"
#include "apic/lapic_timer.h"
#include "console/klog.h"
#include <ascension/cpu/features.h>
#include <ascension/cpu/irq.h>
#include <ascension/cpu/isr.h>
#include <ascension/cpu/tsc.h>
#include "drivers/timer/hpet.h"
#include "hal/hal.h"
#include "lock/lockdiag.h"
#include <ascension/mm/tlb_shootdown.h>
#include <ascension/sched/sched.h>
#include "smp/smp.h"
#include <ascension/cpu/pic.h>

extern void test_smep_smap(void);
extern void test_fred(void);

void kinit_scheduler_and_apic(uint32_t lapic_base, uint32_t ioapic_base,
                              bool run_selftests) {
  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Initializing Scheduler...\n"));
  sched_init();

  if (run_selftests)
    test_smep_smap();

  if (!lapic_base || !ioapic_base) {
    kprintf("%s", (KLOG_CLR_YELLOW "[ WARN ]" KLOG_CLR_RESET
                              " APIC hardware not detected - staying with legacy PIC.\n\n"));
    return;
  }

  kprintf("%s", ("\n" KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
            " Switching to APIC interrupt mode...\n"));
  hal_irq_disable();
  pic_disable();
  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Legacy 8259 PIC disabled.\n"));

  lapic_init((uint64_t)lapic_base);
  ioapic_init((uint64_t)ioapic_base, acpi_get_ioapic_gsi_base());
  irq_manager_sync();
  isr_set_apic_mode(true);
  hal_irq_enable();

  if (run_selftests || cpu_has_fred_flag)
    test_fred();

  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " APIC interrupt mode ACTIVE.\n\n"));

  tsc_recalibrate_hpet();
  boot_prof_mark("tsc_recalibrate_hpet_done");
  lapic_timer_init();
  boot_prof_mark("lapic_timer_init_done");
  kprintf("%s", "[BOOT] LAPIC timer init done\n");

  if (hpet_is_backup_available())
    kprintf("%s", (KLOG_CLR_BLUE "[ INFO ]" KLOG_CLR_RESET
                            " HPET available as backup timer.\n"));

  tlb_shootdown_init();
  kprintf("%s", "[BOOT] TLB shootdown init done\n");

  lockdiag_init();
  kprintf("%s", "[BOOT] lockdiag init done\n");

  cpu_init_aps();
  boot_prof_mark("cpu_init_aps_done");
  kprintf("%s", "[BOOT] cpu_init_aps done\n");
}