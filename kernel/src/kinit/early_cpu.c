#include "kinit.h"

#include "apic/lapic_timer.h"
#include "console/klog.h"
#include <ascension/cpu/features.h>
#include <ascension/fault/fault.h>
#include <ascension/arch/x86_64/gdt.h>
#include <ascension/arch/x86_64/idt.h>
#include <ascension/cpu/isr.h>
#include <ascension/cpu/tsc.h>
#include "drivers/input/keyboard.h"
#include "drivers/input/mouse.h"
#include "drivers/timer/pit.h"
#include "drivers/timer/rtc.h"
#include "hal/hal.h"
#include <ascension/socket/epoll.h>
#include <ascension/socket/socket.h>
#include <ascension/syscalls/syscall.h>
#include <ascension/cpu/pic.h>
#include <ascension/io/io.h>

extern void page_ops_init(void);

void kinit_early_cpu_interrupts(void) {
  gdt_init();
  cpu_features_init();
  page_ops_init();
  tsc_init();
  idt_init();
  syscall_init();
  socket_init();
  epoll_init();
  fault_init_exceptions();

  pic_remap(32, 40);
  outb(0x21, 0xF8);
  outb(0xA1, 0xEF);

  pit_init(100);
  rtc_init();
  kprintf("%s", (KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                           " Legacy PIC Remapped, PIT 100Hz and RTC started.\n"));

  keyboard_init();
  mouse_init();
  hal_irq_enable();
}