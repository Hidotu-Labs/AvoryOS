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

### Contiguous allocations

`kmalloc()` above the slab size needs physically adjacent pages, which a busy
machine runs out of long before it runs out of memory. Buffers that only the CPU
touches should use `kmalloc_fallback()`: it maps single pages side by side when
no run is free, and `kfree()` takes either kind. Do not use it for memory whose
physical address is computed from the pointer, such as device buffers. The
kernel logs `[HEAP] big alloc failed` with the caller when `kmalloc()` gives up.

### Memory below 4 GB

Free lists keep blocks above 4 GB at the head and lower ones at the tail.
Ordinary allocations use high memory first, and a search for device memory
below 4 GB starts at the tail and stops at the first high block. It used to walk
the whole list with interrupts off, once for every Wi-Fi packet buffer. The
kernel self-test "DMA32 page search cost" fails above 10 us.

### Running out of memory

User page faults stop at a small reserve (1/512 of memory, 2 to 16 MiB) and wait
for reclaim, so the kernel can still allocate. If reclaim makes no progress,
`mm/vmm/vmm_oom.c` kills the process with the most memory in RAM and swap,
adjusted by `/proc/PID/oom_score_adj` as on Linux, and logs
`[OOM] killing pid`. PID 1 and processes at -1000 are never chosen.

An exited process gives its pages back before its parent waits for it: idle CPUs
look for such processes every 100 ms, and a thread that is out of memory asks
the reaper at once (`sched_free_zombie_memory()`). Without this, a parent that
needed memory to reach `wait()` could never free the memory it was waiting for.
`scripts/tests/test_zombie_memory_boot.py` checks it.

A user fault on a file page also waits and runs the instruction again when
memory is short or the page stays busy for too long. Only a failed read ends in
SIGSEGV.

fork, clone and exec wait for the reserve too, and fork and clone run again if
memory still runs out halfway.

### Freeing pages other CPUs may have mapped

`tlb_flush_deferred()` queues an invalidation on the current CPU and
`tlb_flush_deferred_drain()` carries it out. A page may be freed only after a
drain has returned true. The drain checks that the caller's own requests are
finished: the thread may have changed CPUs since it queued them, or another
thread may have taken them and still be waiting. In both cases it flushes again.
Frames parked with `vmm_defer_frame_free()` wait until nothing queued on that CPU
is outstanding (`tlb_flush_deferred_idle()`).

### Fork

`fork()` shares private pages copy-on-write, also in a process with several
threads. Those threads can still write through old translations until the flush
at the end of the clone, so copy-on-write faults wait for it
(`mm->fork_flushes`). A writable page with an extra reference is in use by a
driver and is copied.

`scripts/tests/test_fragmented_spawn_boot.py` covers all three.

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
The two vDSO frames are shared by every process and their mappings are not
counted. 64-bit processes map one at `VDSO_USER_BASE`, i386 processes the other
at `ELF32_SIGRETURN_PAGE`. They are pinned with `pmm_pin_forever()`, and code that
frees, copies, merges or swaps pages must skip them (`vmm_is_vdso_frame()`). `scripts/tests/swap/run.sh` has a `vdso` case for this.

`/proc/vmstat` has `pswpin` and `pswpout`, and `/proc/zram` has the zram
counters. `scripts/tests/swap/run.sh` runs this code on the host.

### Replacing a page that other CPUs use

Making a page read-only is not enough: until the TLB flush, other CPUs still
write to it through old translations. Code that write-protects pages and drops
`mm->lock` before the flush (fork, swap-out, page merging) must raise
`mm->cow_flushes` under the lock and lower it after the flush. Write faults
wait for it; without that, writes were lost.

A copy-on-write fault in a program with several threads maps the new frame
read-only first, flushes, and only then allows writes (`cow_install()` and
`cow_finish()` in `vmm_fault.c`). `mm->cow_pages` counts the pages in that
state. When no other CPU can hold the old translation, a local flush is enough
and the frame is writable at once (`tlb_flush_page_if_local()`). Swap-in
flushes a page first while `mm->swap_flushes` is set.
`scripts/tests/test_swap_write_loss_boot.py` checks both.

After fork, pages stay copy-on-write even when the child is gone. A write to
such a page that nobody shares any more also makes its unshared neighbours in
the same 64 KB block writable (`cow_unshare_around()`), which saves their
faults. It does nothing while `mm->cow_pages` is set: a neighbour could be a new
frame that still waits for its flush. `scripts/tests/test_cow_around_boot.py`
checks sharing, access rights and this case.

## When memory runs low

`kswapd` (`fs/core/page_cache.c`) wakes when less than 1/64 of memory is free
and stops at 1/40: about 64 and 100 MB on a 4 GB machine. It first asks the GPU
drivers to release buffers that programs marked as purgeable and their pools of
free pages (`linuxkpi_shrink_background()`, at most every 100 ms), then drops
clean file cache. The swap daemon starts at the same low mark. Memory in use by
the GPU cannot be swapped.

If that is not enough, `kswapd` unmaps file pages of private mappings, such as
library code, that no program used for at least 3 seconds
(`mm/vmm/vmm_file_reclaim.c`). The cache can then release them, and the next use
reads them back. Shared file mappings, locked memory and tmpfs are left alone.
`file_unmap_sweeps` and `file_unmapped_pages` in `/proc/vmstat` count this work.
`scripts/tests/file_reclaim/run.sh` runs it on the host.

Most cached pages belong to running programs, so a scan can cost far more than
it frees. `kswapd` leaves out files that had nothing to release for up to 31
passes, and after a pass that freed little it rests for nine times as long as
the pass took, at most 250 ms. `scripts/tests/test_kswapd_cost_boot.py` measures
its CPU time when nearly the whole cache is in use.

Threads that need a page call `mm_file_cache_reclaim()` themselves. It rests in
the same way and returns 0 while another thread scans. Use
`mm_file_cache_reclaim_now()` only before a request would otherwise fail.

Shared memory cannot be swapped, so it has to come back when programs release
it. `ftruncate`, `fallocate` with `FALLOC_FL_PUNCH_HOLE` (tmpfs and memfd only)
and `MADV_REMOVE` take pages out of the file and out of every program that maps
them (`mm/vmm/vmm_shmem_unmap.c`). A System V segment counts its mappings, so
it is also freed when its programs exit without `shmdt()`.
`scripts/tests/test_shmem_release_boot.py` checks all of this, and `--host` runs
the same checks on Linux.

The idle trim worker does the same earlier but more gently: when less than 1/8
of memory is free, it unmaps pages unused for 30 seconds, only as many as are
missing.

Free pages can still run out for a moment, when programs allocate faster than
the background frees. Page faults wait then, and kill a program as the last
resort. Code that can return an error calls `vmm_make_room_for_page()` first
(`mm/vmm/vmm_oom.c`): it frees memory and waits, and never kills. When nothing
can be freed for a second it gives up at twice the reserve of the page faults.
tmpfs uses it, so a write fails with "no space" only when the filesystem or the
memory is really full.

Each CPU caches free pages, some of them already zeroed. They count as free, so
`pmm_alloc_page()` takes them from any CPU when the free lists are empty, and
idle CPUs do not refill the zeroed ones while memory is low.
`scripts/tests/test_tmpfs_low_memory_boot.py` checks this.

The bootloader leaves a copy of the kernel file in memory (about 24 MB), which
the installer reads as `/proc/boot_kernel`. A boot without a root image module
and without `avory_installer` on the command line frees it, and the file does
not exist there. The log line is `[PMM] Boot copy of the kernel`.
`scripts/tests/boot_range/run.sh` checks the range handling.

## Kernel memory per thread and socket

`fpu_state` is the last field of `struct thread`, and threads are allocated with
only as much of it as the CPU's enabled XSAVE features need
(`THREAD_ALLOC_SIZE`, `cpu_fpu_area_size`). Never copy or clear a thread, or its
register area, by `sizeof`.

The receive ring of an `AF_UNIX` stream socket grows with the messages it gets.
The idle trim worker calls `unix_trim_idle_buffers()` every 5 seconds, which
frees rings that are empty and received nothing since the previous pass. The
next message allocates a new one. `scripts/tests/unix_trim/run.sh` tests this.

## Page merging

`ksmd` (`mm/ksm/ksm.c`) merges private anonymous pages with equal contents, and
pages full of zeros. The first cycle starts a minute after boot and only starts
the aging, so merging begins with the second. A cycle looks at every page that
stayed unused since the previous one and write-protects only those whose
contents it saw twice. Cycles run every minute, or up to every 8 minutes when
there is little to merge, in short slices at the lowest priority. While less
than half of the CPU time is idle, `ksmd` stops its cycle and tries again 10
seconds later, also when memory is short. `ksm=0` on
the kernel command line turns it off. A `[KSM] merged` line reports each
cycle. `scripts/tests/ksm/run.sh` runs it on the host.

## 32-bit programs

i386 programs have almost 4 GiB of addresses, as on 64-bit Linux. The constants
are in `sched/elf.h`. `mmap()` takes the lowest gap from `ELF32_MMAP_BASE` up to
16 MB below the stack, then the space above the heap. A file mapping holds its
range with a placeholder VMA until it is installed.

`[MMAP-FAIL]` lines from a 32-bit program with memory still free mean that it
ran out of addresses.

`scripts/tests/test_mmap32_boot.py` covers this section and the next one.

## The mapping tree

`mm/vma/vma.c` keeps each process's mappings in a balanced tree, changed only
under `mm->lock`. Every node also stores the range, height and largest gap of
its subtree. `munmap`, `mprotect` and merging change nodes in place, and `fork`
copies the tree with the same shape. Change a node's `start` or `end` only in
`vma.c`, and call `vma_recompute_path()` or `fix_path()` afterwards: updates stop
at the first level where nothing changed.

`scripts/tests/vma/run.sh` compares the tree with a plain page array on the host,
also when memory runs out. Run it after every change to the file.

## mremap

Private anonymous memory is moved by its page-table entries (`vmm_move.c`), not
copied, and memory added at the end is allocated on first use.
`scripts/tests/mremap/run.sh` runs the page mover on the host.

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

### Sharing CPUs between busy tasks

An idle CPU steals work. A busy CPU looks every 4 ms
(`sched_balance_due`) and pulls one task when another CPU has at least two more
runnable tasks, on two looks in a row. A difference of one task is left alone,
so 5 or 6 equal tasks on 4 CPUs still do not get equal shares.

### Hardware threads that share a core

`cpu_find_siblings()` reads the topology from CPUID and the APIC IDs, and
`smt_siblings` in `struct cpu_info` lists the other hardware threads of a CPU's
core. New and waking threads go to an idle CPU whose whole core is idle before
one whose core is busy. When two running threads share a core for two looks 4 ms
apart while another core is idle, `sched_smt_move_due` moves one of them.
Boot with `sched_smt=off` to treat every hardware thread as a core. The boot
log prints which CPUs share a core.

### CPU time

[`sched_cputime.c`](../../kernel/src/sched/core/sched_cputime.c) charges exact
TSC time at every tick and switch, so totals do not depend on when ticks come.
The user/system split is timestamped at kernel entry and exit while a small
budget lasts, and sampled by ticks for threads that enter the kernel more often.
The sampled split can be a few points off. `getrusage`, `times`, the CPU
clocks, `/proc/stat` and `/proc/PID/stat` all read these counters.

### Timed sleeps

Kernel threads that sleep for a while call `sched_prepare_sleep()` and then
`sched_yield()`. Do not set `state` and `wakeup_ticks` by hand: a timer tick that
preempts a sleeping thread before its wake time is set leaves it asleep forever.

### The one-shot timer

Each CPU has one LAPIC deadline. `lapic_timer_rearm_if_earlier()` records a
request until the next tick; a user that still waits then must ask again. The
scheduler's own deadline, set by `lapic_timer_arm_sched_ns()`, can also move the
timer back, at most once between two ticks and never past such a request. Under
KVM most EOI writes are replaced by a shared flag (PV EOI), as they leave the
guest otherwise.

### Reading the clock

`lapic_timer_get_ms()` and `lapic_timer_get_ns()` turn TSC cycles into time by
multiplying with a stored reciprocal (`lib/recip.h`), because a 64-bit division
is slow on older CPUs. The result is the same as a division gives, to the last
nanosecond. `scripts/tests/clock_math/run.sh` checks this, and the deadlines
of the timer.

### Cost of locks and wait queues

- `hal_irq_save()`, `hal_irq_restore()` and the rest are inline in x86-64 kernel
  code (`hal/hal.h`). Host tests are hosted builds and still supply their own.
- The hang report names the thread inside a wait queue's lock. Each CPU keeps
  its own short list for this (`lockdiag_wq_take()`), and its own counters.
  Do not add tables shared by all CPUs to these paths.

### Waiting for other CPUs

Code that sends IPIs and waits with interrupts masked must read its own CPU
number after masking them. Otherwise it can migrate in between and wait for
itself (`vfs_rcu_grace_period`, `smp_call_single`).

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

## Memory limits of cgroups

A page fault in a group with `memory.high` or `memory.max` needs the memory of
the whole group, which means walking the page tables of all its processes. The
kernel measures it at most every few faults: far from a limit once per 4096
faults or 100 ms, close to `memory.max` on every fault
(`fs/cgroup_mem_credit.h`). A group above `memory.high` gets one round of reclaim
per 100 ms. `scripts/tests/cgroup_mem/run.sh` checks the numbers.

## 2 MB pages

`/sys/kernel/mm/transparent_hugepage/enabled` (also `/proc/sys/vm/thp_enabled`)
takes `always`, `madvise` (default) or `never`. With `madvise`, programs that ask
get them, and so do private anonymous mappings of 64 MB or more (Java and game
heaps) while more than 1/16 of RAM is free. `MADV_NOHUGEPAGE`, `MAP_NORESERVE`
and stacks opt out of the second rule. None
are handed out while memory is short. Reclaim splits a 2 MB page that was not
used recently and swaps its 4 KB parts.

Windows games under Wine get memory in steps of 1 to 16 MB, so their regions
start with 4 KB pages. In `always` mode only, because the copy happens inside a
page fault and would stall programs while they start: in a process with 256 MB or more resident, a write fault
in a 2 MB region that is at least three quarters full copies it into one 2 MB
page, and every 32nd such fault also looks for a region filled earlier
(`mm/vmm/vmm_collapse.c`). The same RAM limits apply; `MAP_NORESERVE` does not
matter here, because the region is known to be used.
`scripts/tests/collapse/run.sh` runs it on the host against other CPUs.

`AnonHugePages` in `/proc/meminfo` and per range in `/proc/<pid>/smaps` shows
memory in 2 MB pages; the `meminfo` value is up to 500 ms old. `smaps` has no `Pss`.

A forked process may release or split its half of a shared 2 MB page, so code
that needs an exclusive one must check all 512 frames
(`vmm_huge_frames_shared()`), not the first.
