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
  separately when available. Where the CPU enumerates INVPCID and
  `CR4.PCIDE` is enabled (`invpcid_usable()` in
  `kernel/src/mm/pcid/pcid.c`), local invalidations use it directly -
  type 0 for a single address (including for a PCID that is not loaded),
  type 1 for a whole context, and type 2 for a full flush - with INVLPG
  and flushing CR3 loads as the fallback elsewhere; the same helpers back
  `vmm_flush_tlb()` and the LinuxKPI `asc_invlpg()` bridge.
- **Kernel allocation:** heap, slab-cache, and DMA allocation interfaces sit
  above physical-page management; they have different lifetime and
  addressability requirements.
- **Related facilities:** NUMA discovery/migration, page operations, shared
  memory, zero-page handling, deferred page-table reclamation, and swap
  (below).

The code is divided by responsibility rather than one monolithic allocator
file. For a memory fault, follow the VMA lookup in `mm/vma.c`, page-fault
handling in `mm/vmm_fault.c`, mapping updates in `mm/vmm_map.c`, and page
allocation through the PMM. This gives a useful path for tracing where a
failed user mapping is rejected.

## Swap

`mm/zram/` moves cold private anonymous pages out of memory. A swapped page
leaves a non-present PTE that holds a slot number, and each such PTE owns one
reference to its slot. `store.c` keeps the slots, and `zram.c` has reclaim,
swap-in, and swapoff.

There are two areas:

- **zram** (`/dev/zram0`) stores LZ4-compressed pages in RAM. It is active from
  boot with priority 100. Boot options: `zram=0` leaves it out, `zram_mb=` sets
  its logical size, and `zram_limit_mb=` caps the memory it may use.
- **One disk partition** formatted by `mkswap`, activated by `swapon` with
  priority -2. It uses at most 4 GiB. Pages that do not compress, or do not fit
  in zram, go there.

`swapon -p` sets the priority, and the higher-priority area fills first.
`swapoff` reads every page of an area back before releasing it. It fails with
`ENOMEM` if they do not fit and `EINTR` on a signal; either way the area stays
active. Swap files are not supported.

`/proc/swaps` lists the areas, `/proc/meminfo` and `sysinfo()` add them up,
`/proc/vmstat` has `pswpin` and `pswpout`, and `/proc/zram` has the zram
counters. `scripts/tests/swap/run.sh` runs this code on the host.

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

### Native CPU drivers

- **`/dev/cpu/N/cpuid`** (`mode 0444`) exposes per-CPU CPUID records. The file
  offset is `(subleaf << 32) | leaf`; reads return 16-byte
  `{eax, ebx, ecx, edx}` records and require a 16-byte multiple.
- **`/dev/cpu/N/msr`** (`mode 0600`) reads/writes 8-byte MSR values at file
  offset equal to the MSR index. Access requires `CAP_SYS_RAWIO`; unsupported
  MSRs fail with `EIO` through `rdmsr_safe()`/`wrmsr_safe()`.
- Both devices dispatch each operation to logical CPU `N` with
  `smp_call_single()`, so APIC IDs and per-CPU MSRs are read on the requested
  core.
- **coretemp/k10temp** publish read-only `/sys/class/hwmon/hwmonN` temperature
  channels (`tempM_input`, `tempM_label`, and `tempM_crit` for coretemp) when
  the CPU and platform expose the required Digital Thermal Sensor MSRs or
  AMD SMN/PCI thermal register. ACPI thermal zones remain the fallback
  (`acpitz`) on platforms without these interfaces.

Sources: [CPU device drivers](../../kernel/src/drivers/cpu/cpu_devfs.c),
[temperature drivers](../../kernel/src/drivers/cpu/cpu_temp_coretemp.c),
[AMD temperature driver](../../kernel/src/drivers/cpu/cpu_temp_k10temp.c),
[inter-CPU call helper](../../kernel/src/smp/smp_call.c),
[MSR helpers](../../kernel/include/ascension/cpu/msr.h).

## Validation

Boot-time tests are opt-in through `boot_selftest=1`; normal boots do not run
the full stress/benchmark set. Userland tests for memory, SMP, TLB, and
scheduling behavior are built through the userland makefile.

Sources: [memory manager](../../kernel/src/mm/),
[scheduler](../../kernel/src/sched/),
[CPU and interrupt code](../../kernel/src/cpu/),
[SMP code](../../kernel/src/smp/),
[boot initialization](../../kernel/src/kernel.c).
