#include "smp_internal.h"
static bool trampoline_ready;
static int s3_park_vector = -1;
static bool s3_aps_quiesced;
static uint64_t s3_saved_bsp_cr3;
static uint64_t s3_saved_fs_base;
static uint64_t s3_saved_kernel_gs_base;
static uint64_t s3_saved_apic_base;

static void cpu_save_s3_mtrrs(void) {
  s3_mtrr_saved = false;
  s3_mtrr_fixed_valid = false;
  s3_mtrr_vcnt = 0;
  if (!cpu_supports_mtrr())
    return;
  uint64_t cap = rdmsr(MSR_MTRRCAP);
  s3_mtrr_def_type = rdmsr(MSR_MTRR_DEF_TYPE);
  if (cap & (1ULL << 8)) {
    s3_mtrr_fixed_valid = true;
    for (size_t i = 0; i < 11; i++)
      s3_mtrr_fixed[i] = rdmsr(s3_fixed_mtrr_msrs[i]);
  }
  uint32_t vcnt = (uint32_t)(cap & 0xFFU);
  if (vcnt > CPU_MAX_VAR_MTRRS)
    vcnt = CPU_MAX_VAR_MTRRS;
  s3_mtrr_vcnt = vcnt;
  for (uint32_t i = 0; i < vcnt; i++) {
    s3_mtrr_var_base[i] = rdmsr(MSR_MTRR_PHYSBASE(i));
    s3_mtrr_var_mask[i] = rdmsr(MSR_MTRR_PHYSMASK(i));
  }
  s3_mtrr_saved = true;
}

// ── AP startup ──────────────────────────────────────────────────────────────
//
// These helpers run before any AP is online, so they must not rely on IPIs,
// the scheduler, or the LAPIC timer (which may not have calibrated).  Delays
// are TSC busy-waits, paced with I/O port writes only if the TSC frequency is
// unknown.

static void ap_delay_us(uint32_t us) {
  uint64_t khz = tsc_get_freq_khz();
  if (khz != 0) {
    uint64_t cycles = (khz * (uint64_t)us) / 1000;
    uint64_t start = rdtsc();
    while (rdtsc() - start < cycles)
      hal_cpu_relax();
    return;
  }
  // No TSC timebase.  Port 0x80 is the legacy POST port; each write is a
  // few hundred nanoseconds on real hardware.  Crude, but bounded.
  for (uint64_t i = 0; i < (uint64_t)us * 10; i++)
    outb(0x80, 0);
}

static bool ap_wait_icr_idle(uint32_t timeout_us) {
  uint64_t khz = tsc_get_freq_khz();
  if (khz != 0) {
    uint64_t cycles = (khz * (uint64_t)timeout_us) / 1000;
    uint64_t start = rdtsc();
    while (rdtsc() - start < cycles) {
      if (lapic_icr_idle())
        return true;
      hal_cpu_relax();
    }
  } else {
    for (uint64_t i = 0; i < (uint64_t)timeout_us * 100; i++) {
      if (lapic_icr_idle())
        return true;
      hal_cpu_relax();
    }
  }
  return lapic_icr_idle();
}

static bool ap_is_online(const struct cpu_info *ap) {
  return __atomic_load_n(&ap->status, __ATOMIC_ACQUIRE) == CPU_STATUS_ONLINE;
}

static bool ap_wait_all_online(uint32_t timeout_ms) {
  uint64_t khz = tsc_get_freq_khz();
  uint64_t start = rdtsc();
  uint64_t cycles = khz ? khz * (uint64_t)timeout_ms : 0;
  uint64_t fallback_iterations = (uint64_t)timeout_ms * 200000;

  for (uint64_t iteration = 0;; iteration++) {
    bool all_online = true;
    for (uint32_t i = 1; i < cpu_count; i++) {
      if (smp_cpus[i].status != CPU_STATUS_BSP && smp_cpus[i].stack_top &&
          !ap_is_online(&smp_cpus[i])) {
        all_online = false;
        break;
      }
    }
    if (all_online)
      return true;
    if ((khz && rdtsc() - start >= cycles) ||
        (!khz && iteration >= fallback_iterations))
      return false;
    hal_cpu_relax();
  }
}

static inline bool cpu_is_ap_target(uint32_t i) {
  return smp_cpus[i].status != CPU_STATUS_BSP &&
         smp_cpus[i].apic_id != smp_cpus[0].apic_id &&
         smp_cpus[i].stack_top != 0;
}

// Put an AP back into wait-for-SIPI state after a timed-out batch startup.
static void ap_park(uint32_t apic_id) {
  lapic_write_icr(apic_id, LAPIC_ICR_INIT | LAPIC_ICR_LEVEL | LAPIC_ICR_ASSERT);
  (void)ap_wait_icr_idle(1000);
  ap_delay_us(10000);
  if (!lapic_is_x2apic()) {
    lapic_write_icr(apic_id, LAPIC_ICR_INIT | LAPIC_ICR_LEVEL | LAPIC_ICR_DEASSERT);
    (void)ap_wait_icr_idle(1000);
  }
}

void cpu_init_aps(void) {
  uint64_t tramp_phys = 0x8000;
  uint64_t tramp_virt = tramp_phys + pmm_get_hhdm_offset();
  size_t trampoline_size = (size_t)(trampoline_end - trampoline_start);
  if (trampoline_size > PAGE_SIZE ||
      !vmm_map_page(vmm_get_active_pml4(), tramp_phys, tramp_phys,
                    PAGE_FLAG_RW | PAGE_FLAG_PRESENT)) {
    kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
              " S3/AP low-memory trampoline setup failed.\n"));
    goto publish_gs_fastpath;
  }
  memcpy((void *)tramp_virt, trampoline_start, trampoline_size);
  trampoline_ready = true;

  // Start all APs from immutable per-CPU records. The SIPI trampoline can
  // therefore resolve each AP independently, while the BSP batches the
  // protocol's fixed waits instead of paying 10 ms per core.
  if (cpu_count > 1) {
    kprintf(KLOG_CLR_GREEN "[  OK  ]" KLOG_CLR_RESET
                                " Waking up Application Processors...\n");

    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));

    // Find offsets into the relocated low-memory copy.
    uint64_t cr3_offset = trampoline_data_cr3 - trampoline_start;
    uint64_t rip_offset = trampoline_data_rip - trampoline_start;
    uint64_t count_offset = trampoline_data_ap_count - trampoline_start;
    uint64_t records_offset = trampoline_ap_records - trampoline_start;

    volatile uint64_t *ptr_cr3 = (volatile uint64_t *)(tramp_virt + cr3_offset);
    volatile uint64_t *ptr_rip = (volatile uint64_t *)(tramp_virt + rip_offset);
    volatile uint32_t *ptr_ap_count =
        (volatile uint32_t *)(tramp_virt + count_offset);

    struct trampoline_ap_record {
      uint32_t apic_id;
      uint32_t reserved;
      uint64_t stack_top;
      uint64_t cpu_info;
    };
    _Static_assert(sizeof(struct trampoline_ap_record) == 24,
                   "trampoline AP record layout changed");
    struct trampoline_ap_record *records =
        (struct trampoline_ap_record *)(tramp_virt + records_offset);
    size_t record_capacity =
        (size_t)(trampoline_ap_records_end - trampoline_ap_records) /
        sizeof(*records);
    if (cpu_count - 1 > record_capacity) {
      kprintf("%s", (KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET
                " AP count exceeds trampoline handoff capacity.\n"));
      goto publish_gs_fastpath;
    }

    // These two values are identical for every AP in this startup batch.
    *ptr_cr3 = cr3;
    *ptr_rip = (uint64_t)ap_main;

    uint8_t vector = tramp_phys >> 12; // 0x08

    uint32_t record_count = 0;
    for (uint32_t i = 1; i < cpu_count; i++) {
      if (!cpu_is_ap_target(i))
        continue;
      records[record_count++] = (struct trampoline_ap_record){
          .apic_id = smp_cpus[i].apic_id,
          .reserved = 0,
          .stack_top = smp_cpus[i].stack_top,
          .cpu_info = (uint64_t)&smp_cpus[i],
      };
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    *ptr_ap_count = record_count;

    uint32_t hv_eax = 0, hv_ebx = 0, hv_ecx = 0, hv_edx = 0;
    __asm__ volatile("cpuid"
                     : "=a"(hv_eax), "=b"(hv_ebx), "=c"(hv_ecx), "=d"(hv_edx)
                     : "a"(1), "c"(0));
    bool in_hypervisor = (hv_ecx & (1U << 31)) != 0;

    // INIT is asserted for every AP first. The one mandatory 10 ms wait then
    // covers the whole machine, rather than being repeated for each AP.
    for (uint32_t i = 1; i < cpu_count; i++) {
      if (!cpu_is_ap_target(i))
        continue;
      lapic_write_icr(smp_cpus[i].apic_id,
                      LAPIC_ICR_INIT | LAPIC_ICR_LEVEL | LAPIC_ICR_ASSERT);
      ap_wait_icr_idle(1000);
    }
    ap_delay_us(in_hypervisor ? 100 : 10000);

    // INIT Level De-assert is only valid in xAPIC mode; Intel SDM §12.12.9
    // prohibits it in x2APIC mode.
    if (!lapic_is_x2apic()) {
      for (uint32_t i = 1; i < cpu_count; i++) {
        if (!cpu_is_ap_target(i))
          continue;
        lapic_write_icr(smp_cpus[i].apic_id,
                        LAPIC_ICR_INIT | LAPIC_ICR_LEVEL | LAPIC_ICR_DEASSERT);
        ap_wait_icr_idle(1000);
      }
      ap_delay_us(in_hypervisor ? 20 : 200);
    }

    for (uint32_t i = 1; i < cpu_count; i++) {
      if (!cpu_is_ap_target(i))
        continue;
      lapic_write_icr(smp_cpus[i].apic_id,
                      LAPIC_ICR_STARTUP | LAPIC_ICR_EDGE | vector);
      if (!ap_wait_icr_idle(1000))
        kprintf("[SMP] AP %u: first SIPI delivery status stuck busy\n",
                smp_cpus[i].cpu_id);
    }
    ap_delay_us(in_hypervisor ? 50 : 200);

    if (!in_hypervisor || !ap_wait_all_online(2)) {
      for (uint32_t i = 1; i < cpu_count; i++) {
        if (!cpu_is_ap_target(i))
          continue;
        lapic_write_icr(smp_cpus[i].apic_id,
                        LAPIC_ICR_STARTUP | LAPIC_ICR_EDGE | vector);
        if (!ap_wait_icr_idle(1000))
          kprintf("[SMP] AP %u: second SIPI delivery status stuck busy\n",
                  smp_cpus[i].cpu_id);
      }
      ap_delay_us(in_hypervisor ? 50 : 200);

      // All APs now have private stacks and records, so they can enter together.
      // Use one timeout for the batch, then park only APs that missed it.
      (void)ap_wait_all_online(1000);
    }

    uint32_t online = 1; // the BSP
    uint32_t failed = 0;

    for (uint32_t i = 1; i < cpu_count; i++) {
      if (smp_cpus[i].status == CPU_STATUS_BSP ||
          smp_cpus[i].apic_id == smp_cpus[0].apic_id)
        continue;
      if (ap_is_online(&smp_cpus[i])) {
        online++;
      } else {
        failed++;
        if (smp_cpus[i].stack_top)
          ap_park(smp_cpus[i].apic_id);
        console_puts(KLOG_CLR_RED "[ FAIL ]" KLOG_CLR_RESET " CPU ");
        print_uint32(smp_cpus[i].cpu_id);
        console_puts(" (APIC ID 0x");
        print_hex32(smp_cpus[i].apic_id);
        console_puts(") did not come online.\n");
      }
    }

    /* Every AP that came up is now spinning in tsc_sync_ap(); serve them one
     * at a time. Parked (failed) APs are skipped. */
    for (uint32_t i = 1; i < cpu_count; i++) {
      if (cpu_is_ap_target(i) && ap_is_online(&smp_cpus[i]))
        tsc_sync_serve(smp_cpus[i].cpu_id);
    }

    if (failed > 0) {
      /* A timed-out AP may have been reset while holding the early shared
       * init lock. Every AP still below ONLINE has now been parked, so clear
       * that abandoned lock before the BSP publishes the fast GS path. */
      __atomic_store_n(&ap_shared_init_lock, 0, __ATOMIC_RELEASE);
      console_puts(KLOG_CLR_YELLOW "[ WARN ]" KLOG_CLR_RESET " ");
      print_uint32(failed);
      console_puts(" Application Processor(s) failed to start; continuing with ");
      print_uint32(online);
      console_puts(" CPU(s).\n");
    }
  }

publish_gs_fastpath:
  /* The BSP and every AP that successfully started have their own GS base.
   * Keep using RDMSR during bootstrap, then publish the safe GS:0 fast path
   * once no additional AP can still be running with the trampoline GS state. */
  __atomic_store_n(&cpu_gs_installed, true, __ATOMIC_RELEASE);
  if (cpu_count > 1 && s3_park_vector < 0)
    s3_park_vector = interrupt_vector_alloc(cpu_s3_park_ipi);
}

uint32_t cpu_s3_wake_vector(void) {
  if (!trampoline_ready)
    return 0;
  return 0x8000u + (uint32_t)(trampoline_wake_entry - trampoline_start);
}

void cpu_save_s3_context(void) {
  uint64_t cr3;
  __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
  s3_saved_bsp_cr3 = cr3;
  s3_saved_fs_base = rdmsr(0xC0000100);
  s3_saved_kernel_gs_base = rdmsr(MSR_KERNEL_GS_BASE);
  s3_saved_apic_base = rdmsr(0x1B);
  cpu_save_s3_mtrrs();
}

bool cpu_prepare_s3_wake(uint64_t resume_rsp, uint64_t resume_rip) {
  uint32_t wake_vector = cpu_s3_wake_vector();
  if (!wake_vector || !resume_rsp || !resume_rip || !s3_aps_quiesced ||
      !acpi_s3_supported())
    return false;

  uint64_t tramp_virt = 0x8000u + pmm_get_hhdm_offset();
  volatile uint32_t *mode = (volatile uint32_t *)(tramp_virt +
      (uint64_t)(trampoline_data_mode - trampoline_start));
  volatile uint64_t *cr3_slot = (volatile uint64_t *)(tramp_virt +
      (uint64_t)(trampoline_data_cr3 - trampoline_start));
  volatile uint64_t *rsp_slot = (volatile uint64_t *)(tramp_virt +
      (uint64_t)(trampoline_data_resume_rsp - trampoline_start));
  volatile uint64_t *rip_slot = (volatile uint64_t *)(tramp_virt +
      (uint64_t)(trampoline_data_resume_rip - trampoline_start));
  volatile uint64_t *cr4_slot = (volatile uint64_t *)(tramp_virt +
      (uint64_t)(trampoline_data_resume_cr4 - trampoline_start));
  volatile uint64_t *cr0_slot = (volatile uint64_t *)(tramp_virt +
      (uint64_t)(trampoline_data_resume_cr0 - trampoline_start));
  volatile uint64_t *efer_slot = (volatile uint64_t *)(tramp_virt +
      (uint64_t)(trampoline_data_resume_efer - trampoline_start));
  uint64_t cr0, cr4;
  __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
  __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
  cpu_save_s3_context();
  *mode = 0;
  *cr3_slot = smp_cpus[0].kernel_cr3 & PAGE_MASK;
  *rsp_slot = resume_rsp;
  *rip_slot = resume_rip;
  *cr4_slot = cr4;
  *cr0_slot = cr0;
  *efer_slot = rdmsr(0xC0000080);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if (!acpi_set_waking_vector(wake_vector)) {
    *rsp_slot = 0;
    *rip_slot = 0;
    return false;
  }
  return true;
}

__attribute__((no_stack_protector)) void cpu_restore_s3_context(void) {
  cpu_set_gs_base(&smp_cpus[0]);
  cpu_restore_s3_mtrrs();
  cpu_set_active_cr3(s3_saved_bsp_cr3);
  __asm__ volatile("mov %0, %%cr3" : : "r"(s3_saved_bsp_cr3) : "memory");
  cpu_pcid_invalidate_all(&smp_cpus[0]);
  wrmsr(0xC0000100, s3_saved_fs_base);
  wrmsr(MSR_KERNEL_GS_BASE, s3_saved_kernel_gs_base);
  wrmsr(0x1B, s3_saved_apic_base);
  extern void fred_init_cpu(void);
  fred_init_cpu();
}

void cpu_cancel_s3_wake(void) {
  uint64_t tramp_virt = 0x8000u + pmm_get_hhdm_offset();
  if (trampoline_ready) {
    volatile uint32_t *mode = (volatile uint32_t *)(tramp_virt +
        (uint64_t)(trampoline_data_mode - trampoline_start));
    volatile uint64_t *rsp_slot = (volatile uint64_t *)(tramp_virt +
        (uint64_t)(trampoline_data_resume_rsp - trampoline_start));
    volatile uint64_t *rip_slot = (volatile uint64_t *)(tramp_virt +
        (uint64_t)(trampoline_data_resume_rip - trampoline_start));
    *mode = 0;
    *rsp_slot = 0;
    *rip_slot = 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
  }
  acpi_clear_waking_vector();
}

bool cpu_quiesce_aps(uint32_t timeout_ms) {
  if (cpu_count <= 1) {
    s3_aps_quiesced = true;
    return true;
  }
  if (!timeout_ms)
    return false;
  if (s3_park_vector < 0 || !lapic_is_ready())
    return false;

  uint64_t expected = 0;
  for (uint32_t i = 1; i < cpu_count; i++) {
    if (__atomic_load_n(&smp_cpus[i].status, __ATOMIC_ACQUIRE) == CPU_STATUS_ONLINE)
      expected |= 1ULL << i;
  }
  if (!expected) {
    s3_aps_quiesced = true;
    return true;
  }

  __atomic_store_n(&s3_park_ack_mask, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&s3_park_requested, true, __ATOMIC_RELEASE);
  for (uint32_t i = 1; i < cpu_count; i++)
    if (expected & (1ULL << i))
      lapic_send_ipi(smp_cpus[i].apic_id, (uint8_t)s3_park_vector);

  uint64_t khz = tsc_get_freq_khz();
  uint64_t start = rdtsc();
  uint64_t cycles = khz ? khz * (uint64_t)timeout_ms : 0;
  uint64_t max_iters = (uint64_t)timeout_ms * 200000;
  for (uint64_t it = 0;; it++) {
    uint64_t acked = __atomic_load_n(&s3_park_ack_mask, __ATOMIC_ACQUIRE);
    if ((acked & expected) == expected) {
      s3_aps_quiesced = true;
      return true;
    }
    if ((khz && rdtsc() - start >= cycles) ||
        (!khz && it >= max_iters))
      break;
    hal_cpu_relax();
  }

  cpu_release_aps();
  return false;
}

void cpu_release_aps(void) {
  uint64_t acked = __atomic_load_n(&s3_park_ack_mask, __ATOMIC_ACQUIRE);
  __atomic_store_n(&s3_park_requested, false, __ATOMIC_RELEASE);
  for (uint32_t i = 1; i < cpu_count; i++)
    if ((acked & (1ULL << i)) && s3_park_vector >= 0)
      lapic_send_ipi(smp_cpus[i].apic_id, (uint8_t)s3_park_vector);

  uint64_t khz = tsc_get_freq_khz();
  uint64_t start = rdtsc();
  uint64_t cycles = khz ? khz * 1000ULL : 0;
  for (uint64_t it = 0; it < 200000000ULL; it++) {
    bool online = true;
    for (uint32_t i = 1; i < cpu_count; i++) {
      if ((acked & (1ULL << i)) &&
          __atomic_load_n(&smp_cpus[i].status, __ATOMIC_ACQUIRE) != CPU_STATUS_ONLINE) {
        online = false;
        break;
      }
    }
    if (online || (khz && rdtsc() - start >= cycles))
      break;
    hal_cpu_relax();
  }
  __atomic_store_n(&s3_park_ack_mask, 0, __ATOMIC_RELEASE);
  s3_aps_quiesced = false;
}

void cpu_resume_aps(void) {
  // S3 firmware leaves application processors in their boot wait state. Reuse
  // the normal INIT/SIPI bring-up and per-CPU initialization path. The BSP is
  // still executing the suspend syscall under a process CR3, so run AP startup
  // with the permanent kernel page tables and restore the caller's CR3 after.
  __atomic_store_n(&s3_park_requested, false, __ATOMIC_RELEASE);
  __atomic_store_n(&s3_park_ack_mask, 0, __ATOMIC_RELEASE);
  s3_aps_quiesced = false;
  if (cpu_count > 1) {
    uint64_t saved_cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(saved_cr3));
    uint64_t kernel_cr3 = smp_cpus[0].kernel_cr3 & PAGE_MASK;
    bool switched = (saved_cr3 & PAGE_MASK) != kernel_cr3;
    if (switched) {
      cpu_set_active_cr3(kernel_cr3);
      __asm__ volatile("mov %0, %%cr3" : : "r"(kernel_cr3) : "memory");
    }
    cpu_init_aps();
    if (switched) {
      cpu_set_active_cr3(saved_cr3);
      __asm__ volatile("mov %0, %%cr3" : : "r"(saved_cr3) : "memory");
    }
  }
}
