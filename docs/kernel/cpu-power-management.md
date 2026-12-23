# CPU power management

Frequency scaling and idle states for x86_64, in
[`kernel/src/drivers/cpu/`](../../kernel/src/drivers/cpu/). Under a hypervisor
both stay off and idle CPUs use `HLT`, so QEMU does not exercise the hardware
paths.

## Frequency scaling

| Driver | CPUs | Who picks the frequency |
| --- | --- | --- |
| `avory-hwp` | Intel with Speed Shift (HWP) | the CPU, within a range and energy preference |
| `avory-pstate` | Intel client parts, Sandy Bridge to Comet Lake, without HWP | the kernel, from load measured over 10 ms windows |
| `avory-cppc` | AMD with CPPC MSRs | the CPU, as with HWP |

Settings are in `/sys/devices/system/cpu/cpuN/cpufreq/` (also `cpufreq/policyN`):

- `scaling_governor`: `ondemand` (default), `performance` (always the maximum),
  or `powersave` (scales with load, no turbo).
- `scaling_min_freq` and `scaling_max_freq`, in kHz.
- `scaling_cur_freq`: average over the last measured window while running. It
  is also the `cpu MHz` value in `/proc/cpuinfo`.

A change takes effect at the CPU's next timer tick or idle entry, within about
two seconds on an idle CPU. Maximum frequencies are estimates on AMD and on
Intel hybrid parts.

## Idle states

Known Intel models use `MWAIT`, by default no deeper than C1E. The depth depends
on the next timer and recent sleep lengths.

C3 to C7 are opt-in with `max_cstate=N`. They let the whole package enter a
low-power state, which i915 needs to hold off at times through
`cpu_latency_qos_*`; LinuxKPI does not implement those requests yet. They also
need an APIC timer and a TSC that keep running in deep sleep. C8 and deeper are
never used.

AMD and unlisted Intel models use `HLT` (C1). AMD deep idle would need the ACPI
`_CST` objects, which are not parsed yet.

`/sys/devices/system/cpu/cpuN/cpuidle/stateM/` has `usage`, `time` (µs) and a
writable `disable`.

## Boot options

- `cpufreq=off`: leave the frequency settings as the firmware set them.
- `cpuidle=off`: always use `HLT`.
- `max_cstate=N`: go no deeper than CN. The default is 1 (C1 and C1E);
  `max_cstate=7` allows every supported state.

## Not implemented

Passive cooling (`_PSV`), firmware frequency limits (`_PPC`), and frequency
scaling on AMD CPUs without CPPC MSRs.
