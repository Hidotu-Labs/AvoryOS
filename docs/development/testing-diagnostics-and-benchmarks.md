# Testing, diagnostics, and benchmarks

AvoryOS uses kernel boot self-tests, userland test programs, and QEMU-based
integration scripts. Normal boots do not run the full diagnostic suite.

## Kernel boot options

Add `boot_selftest=1` to the kernel command line to run the opt-in memory,
CPU, scheduler, and LinuxKPI tests at their initialization stages. Other
targeted options include:

- `screenlog` — keep kernel boot logging on the framebuffer.
- `vfs_selftest=1` and `vfs_bench=1` — exercise or measure VFS paths.
- `fb_bench=1`, `tlb_bench=1`, and `rcu_bench=1` — run targeted benchmarks.
- `usbdump` — print USB diagnostics during boot.
- `cpu_driver_selftest=1` — run the CPU driver self-test (temperature
  decoding, cross-CPU dispatch and hwmon sysfs plumbing); also included in
  `boot_selftest=1`.
- `cpufreq=off`, `cpuidle=off`, `max_cstate=N` — turn off or limit CPU power
  management; see [CPU power management](../kernel/cpu-power-management.md).

Syscall tracing is a build-time option, not a boot argument. Build the kernel
with one of the following settings:

```sh
make -C kernel SYSCALL_LOG=1
make -C kernel SYSCALL_LOG=browser
make -C kernel SYSCALL_LOG=sddm
```

`1` traces every process and is very noisy; the filtered modes trace the
Badwolf/WebKit/bwrap or SDDM/Xorg/greeter process trees. The kernel makefile
also supports enlarging the trace ring, for example
`SYSCALL_LOG=browser KLOG_RING_KB=8192`.

Build-time diagnostics such as lock and NVMe self-tests are controlled by
variables documented in `kernel/GNUmakefile`. `NVME_SELFTEST_DATA=1` enables
destructive storage self-tests and must only be used with scratch media.
Lock diagnostics are enabled by default; `LOCKDIAG_OWNER=1` adds detailed
spinlock ownership tracking at additional runtime cost.

## CPU usage: AvoryOS against Linux

`bench_cpuusage` ([source](../../userland/benchmarks/cpuusage.c)) does the same
work on both systems and reports the CPU it costs. It is one static binary, so
run the same file on each and compare the saved results (about 45 s per run):

```sh
make -C userland bench_cpuusage.elf
./userland/bench_cpuusage.elf -o linux.log        # on Linux
bench_cpuusage -o /root/avory.log                 # on AvoryOS
./userland/bench_cpuusage.elf compare linux.log avory.log
```

`real %` in the fixed-rate section is the main figure. A low-priority spinner
measures it from the TSC, without the kernel's own accounting. Use the same
machine and CPU count for both runs (`-j N` lowers the count), and close other
programs. A guest against its bare host also measures the VM's overhead.
`python3 scripts/tests/test_cpuusage_boot.py avory` (then `linux`) runs it in
identical VMs instead; see the [saved results](cpu-usage-benchmark-avory-vs-linux.txt).

## Integration tests

Representative commands:

```sh
python3 scripts/tests/test_exfat_read_boot.py
python3 scripts/tests/test_cpu_drivers_boot.py
make test-benchmarks
make test-systemd
```

The exFAT test boots a QEMU setup and exercises filesystem operations. The
systemd test is an experimental boot check; it defaults to TCG and uses a
snapshot of `disk.img`, so guest writes do not alter the source image.
`make test-systemd` enables the test's desktop/network readiness checks. The
benchmark test boots QEMU and verifies the userland benchmark suite. Other
boot scripts cover tmpfs mounting and AVM/IPI behavior; the CPU-driver probe
exercises `/dev/cpu/N/{cpuid,msr}`, per-CPU dispatch, permissions and the
kernel temperature/hwmon self-test (defaults to KVM when `/dev/kvm` exists;
pass `--accel tcg` for TCG). The scripts test specific boot/service markers,
not full network throughput or broad hardware compatibility.

Scheduler, timer and accounting boot tests (`scripts/tests/test_NAME_boot.py`,
4 CPUs, KVM):

| Test | Checks |
| --- | --- |
| `fair_share` | more tasks than CPUs get equal shares, weights hold, no throughput loss |
| `smt_placement` | busy threads use separate cores before sharing one; compares `sched_smt=off` |
| `kswapd_cost` | CPU time of `kswapd` while nearly all cached pages are in use and memory is low |
| `shmem_release` | shared memory is freed in every way programs release it; `--host` runs it on Linux |
| `zombie_memory` | an exited process frees its memory before its parent waits for it, also after an out-of-memory kill |
| `cmdline` | `/proc/PID/cmdline` shows arguments a program changed after it started, in full; children made with `clone()` keep the arguments and auxiliary vector, and fault counts are sane |
| `gpu_frames` | `/proc/gpu_frames` reads and writes work without an AMD GPU |
| `dir_index` | ext2/ext4 names against a model, inode reuse, creators racing lookups; prints the cost of an absent name |
| `fallocate` | reserved ext4 space against a model on a disk full of junk, full disk, e2fsck, and Linux reading the files back |
| `umount_busy` | ext4 disks can be unmounted, and e2fsck finds no leak or shared block, after threads using them end normally, by SIGKILL, `exit_group` or `execve`; the parent gets every exit status |
| `root_disk` | the root disk is found among other ext2 disks on NVMe, SATA and USB |
| `epoll_idle_cost` | CPU time of a waiting epoll set: files that never have events, FIFOs, an audio-like timer |
| `proc_readings` | memory in `/proc/<pid>/stat`, load averages in `/proc/loadavg` and `sysinfo()` |
| `huge_pages` | 2 MB pages: heaps that grow in 1 MB steps, counters in `meminfo` and `smaps`, policy files, fork sharing, partial release, swapping, speed |
| `cputime` | getrusage, clocks, `/proc/stat` and `/proc/PID/stat` against TSC-timed work |
| `timer_spread` | tasks woken together spread over idle CPUs; idle time; no lost wakeups |
| `timer_requests` | interval timers, POSIX timers and timerfd fire on time, also 300 timerfds at once |
| `socket_timeout` | receive and send timeouts of TCP, UDP and Unix sockets |
| `ipi_migration` | IPI waits survive migration of the waiting thread |
| `tmpfs_race` | tmpfs reads during writes and truncates |

`scripts/tests/uaccess/run.sh` runs the user-copy routines on the host, with
faults, and checks that the SMAP window is always closed again.

`scripts/tests/cpupower/run.sh` checks the frequency and idle-state decisions on
the host. It does not touch any MSR, so it cannot replace a run on hardware.

`scripts/tests/vdso32/run.sh`, `seccomp/run.sh` and `cgroup_mem/run.sh` check the
i386 clock page, the filter memory and the group limits on the host.
`test_syscall_cost_boot.py` checks all three in a guest.

`scripts/tests/clock_math/run.sh` compares the kernel clock and the timer
deadlines with plain division.

`scripts/tests/preempt_count/run.sh` checks the preemption count that every
driver spinlock changes, with a timer signal standing in for interrupts.

`test_membarrier_boot.py` checks that `membarrier()` orders memory across CPUs,
and first that the machine reorders without it. `--host` runs it on Linux.

Userland tests are individual targets in
[`userland/GNUmakefile`](../../userland/GNUmakefile); the top-level makefile
selects some tests for the disk image. Results should include the kernel build tag, command line, QEMU settings or
hardware identity, and serial log when reporting a regression.

Sources: [kernel diagnostic options](../../kernel/GNUmakefile),
[boot test scripts](../../scripts/tests/),
[userland tests and benchmarks](../../userland/),
[top-level test targets](../../GNUmakefile).

## Kernel panic screen

With i915, a panic is drawn in the boot console's buffer, which stays pinned
for this, and the display plane is pointed at it
(`kernel/linuxkpi/src/i915_panic.c`). `panic screen ready` in the kernel log
means it is armed. It is not available where i915 uses display page tables
(Alder Lake and later). Without it, the panic is drawn on the firmware
framebuffer, which other DRM drivers may no longer show.

The hang report (right Ctrl three times) uses the same buffer and stays on the
screen over running programs until Esc is pressed.

To check it on a machine, save your work and crash the kernel on purpose:
`sync; echo c | sudo tee /proc/sysrq-trigger`. The machine halts and has to be
switched off with the power button.
