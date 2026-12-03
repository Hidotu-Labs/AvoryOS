# Memory, SMP, and scheduling

The kernel's memory and CPU code is split across `kernel/src/mm/`,
`kernel/src/cpu/`, `kernel/src/smp/`, `kernel/src/apic/`, and
`kernel/src/sched/`.

## Memory management

- **Physical memory:** the PMM consumes the Limine memory map, tracks managed
  pages and references, and seeds buddy free lists. Bootloader-reclaimable
  pages are released only after the active page tables and kernel ranges are
  protected. Per-CPU page caches are initialized after AP startup to reduce
  allocator contention.
- **Virtual memory:** the VMM switches from Limine's page tables to a
  kernel-owned address space, manages process mappings and faults, and
  coordinates TLB invalidation across CPUs. PCID support is initialized
  separately when available.
- **Kernel allocation:** heap, slab-cache, and DMA allocation interfaces sit
  above physical-page management; they have different lifetime and
  addressability requirements.
- **Related facilities:** NUMA discovery/migration, page operations, shared
  memory, zero-page handling, deferred page-table reclamation, and zram.

The code is divided by responsibility rather than one monolithic allocator
file. For a memory fault, follow the VMA lookup in `mm/vma.c`, page-fault
handling in `mm/vmm_fault.c`, mapping updates in `mm/vmm_map.c`, and page
allocation through the PMM. This gives a useful path for tracing where a
failed user mapping is rejected.

## CPUs and scheduler

The x86_64 boot path configures CPU tables, interrupts, timers, APIC/IOAPIC,
and the scheduler. When ACPI exposes the required interrupt-controller
addresses, the kernel switches from legacy PIC mode, initializes APIC
timers/TLB coordination, and starts APs. It logs a warning and retains the
legacy path when APIC hardware is unavailable. The per-CPU page cache is
initialized after this AP bring-up and boot-memory reclamation.

The scheduler has per-CPU run queues and uses the EEVDF scheduling entity
implementation. Timer deadlines, wakeups, rescheduling IPIs, and process
reaping are managed in `kernel/src/sched/`; `procfs` exposes runtime
accounting. Lock diagnostics are available to report hangs and contention;
their options are described in [testing and diagnostics](../development/testing-diagnostics-and-benchmarks.md).

## Validation

Boot-time tests are opt-in through `boot_selftest=1`; normal boots do not run
the full stress/benchmark set. Userland tests for memory, SMP, TLB, and
scheduling behavior are built through the userland makefile.

Sources: [memory manager](../../kernel/src/mm/),
[scheduler](../../kernel/src/sched/),
[CPU and interrupt code](../../kernel/src/cpu/),
[SMP code](../../kernel/src/smp/),
[boot initialization](../../kernel/src/kernel.c).
