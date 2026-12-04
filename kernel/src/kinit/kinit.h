#ifndef KINIT_KINIT_H
#define KINIT_KINIT_H

#include <stdbool.h>
#include <stdint.h>

struct limine_dtb_response;
struct limine_framebuffer;
struct limine_module_response;
struct limine_rsdp_response;

void kinit_early_cpu_interrupts(void);
void kinit_virtual_memory(bool run_selftests);
void kinit_scheduler_and_apic(uint32_t lapic_base, uint32_t ioapic_base,
							  bool run_selftests);
void kinit_post_smp_memory(uint64_t kernel_physical_base,
						   struct limine_module_response *modules,
						   bool run_selftests);
void kinit_probe_hardware(bool dump_usb);
bool kinit_usb_is_done(void);
void kinit_wait_usb_ready(void);
bool kinit_storage_is_done(void);
void kinit_wait_storage_ready(void);
bool kinit_mount_root(void);
void kinit_root_services(bool run_selftests);
void kinit_network_start(bool enable_dhcp);
void kinit_late_devices(bool net_core_initialized, bool enable_dhcp,
                        bool async_ok);
void kinit_wait_late_devices(void);
void kinit_platform_init(struct limine_framebuffer *fb,
						 struct limine_dtb_response *dtb,
						 struct limine_rsdp_response *rsdp, bool screenlog);

#endif