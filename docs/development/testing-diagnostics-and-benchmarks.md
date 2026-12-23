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

`scripts/tests/cpupower/run.sh` checks the frequency and idle-state decisions on
the host. It does not touch any MSR, so it cannot replace a run on hardware.

Userland tests are individual targets in
[`userland/GNUmakefile`](../../userland/GNUmakefile); the top-level makefile
selects some tests for the disk image. Results should include the kernel build tag, command line, QEMU settings or
hardware identity, and serial log when reporting a regression.

Sources: [kernel diagnostic options](../../kernel/GNUmakefile),
[boot test scripts](../../scripts/tests/),
[userland tests and benchmarks](../../userland/),
[top-level test targets](../../GNUmakefile).
