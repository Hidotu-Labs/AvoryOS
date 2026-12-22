# PULSE bare-metal validation kit (VANE v4) — PENDING, not yet run

Status: **bare-metal validation is PENDING.** No physical hardware
was available during the VANE v4/v5 phases; every number in
`docs/development/pulse-vane-benchmark-results.txt` is host (Linux)
or QEMU/KVM guest data. Do not cite any bare-metal result until
this kit has been executed on real hardware.

Target machines (run the full kit on each when available):

- AMD Ryzen 5 7600 desktop (primary; Zen 4, 6c/12t)
- Intel Core i3-3110M (Ivy Bridge mobile, 2c/4t — portability and
  older-microarchitecture branch-predictor behavior)
- Lenovo G500 laptop (Celeron/Pentium-era mobile platform —
  sustained-load thermals and long-duration stability)

## What to run

Three kernels, identical config except the runqueue backend:

```sh
make -C kernel -j$(nproc) PULSE_RQ_BACKEND=rbtree SCHED_POLICY_BACKEND=pulse
cp kernel/bin-x86_64/kernel /tmp/kernel_rb
make -C kernel -j$(nproc) PULSE_RQ_BACKEND=vane SCHED_POLICY_BACKEND=pulse
cp kernel/bin-x86_64/kernel /tmp/kernel_vane2
make -C kernel -j$(nproc) PULSE_RQ_BACKEND=vane PULSE_VANE_OPT=1 \
     PULSE_VANE_OPT_TRIM=1 PULSE_VANE_SCANOPT=1 SCHED_POLICY_BACKEND=pulse
cp kernel/bin-x86_64/kernel /tmp/kernel_vaneoptc   # VANE v4 candidate
```

For each kernel: build the bootable image (`./create_dist_usb.sh
/tmp/avoryos-<backend>.iso` after copying the kernel to
`kernel/bin-x86_64/kernel`), boot it on physical hardware (UEFI USB
or PXE/iPXE with the ISO), and let the P7 probe-init run to
`P7BENCH PASS` on the console. Capture the full console log
(serial header, or the framebuffer/grabbed console text).

The P7 guest program source is embedded in
`scripts/tests/test_pulse7_bench_boot.py` (`INIT`); on bare metal it
runs as `/bin/probe-init` exactly as in the QEMU harness
(`scripts/tests/boot_probe.py::run_probe` shows how it is packaged).

## Measurements to report (per backend, >=10 boots at max CPUs)

- `rq_contention.ops_per_s` median + per-boot range (target >=1.25x RB-opt)
- `wake_latency_futex` p50/p95/p99/p999 per boot (targets <=0.90x / <=0.85x)
- `yield_pingpong.us_per_switch`, `mixed_interactive` p50/p95/p99
  (report per-boot values; ~1ms p50 episodes exist on all backends
  under KVM — check whether they persist on bare metal)
- `pipe_pingpong`, `futex_pingpong`, `migration_self`, `cpu_bound`,
  `compile_like`, `smp_scale`, `create_join`, `fork_wait`
- `fairness_nice.err_pct`, `cgroup_weight.err_pct` (must stay <=1%)
- `final_rq.rq_invalid == 0`, `stress_exit_migrate.rq_invalid_* == 0`,
  `floor_monotonic == 1` in every boot
- Interactivedesktop feel is not captured by P7; add a manual
  checklist (window drag latency, app launch, audio/video smoothness)
  recorded per backend, blinded order if possible.

## Companion host-side checks on the same machine

```sh
# After booting each kernel is impractical for host benches; instead
# run the host microbenchmarks on the Linux host for reference:
make -C scripts/tests/pulse pulse7_bench_rb pulse7_bench_vaneopt_trim \
     pulse_rq_bench_rb pulse_rq_bench_vaneopt_trim pulse_scatter_rb \
     pulse_scatter_vaneopt
taskset -c 2 ./scripts/tests/pulse/pulse7_bench_vaneopt_trim
taskset -c 2 ./scripts/tests/pulse/pulse_rq_bench_vaneopt_trim
taskset -c 2 ./scripts/tests/pulse/pulse_scatter_vaneopt scattered cold
perf stat -e cycles,instructions,branch-misses \
  ./scripts/tests/pulse/pulse_rq_bench_vaneopt_trim
```

## Acceptance gates for default promotion (from the v4 brief)

- Contention >=1.25x RB-opt median with disjoint per-boot ranges
- Wake p99 <=0.90x and p99.9 <=1.00x medians at 4+ CPUs (10 boots)
- Yield-switch and mixed-interactive <=1.00x medians
- Zero rq_invalid / zero P7FAIL / fairness err <=1% in all boots

Until these are met on bare metal, the default backend stays
`rbtree` and VANE remains experimental (`PULSE_RQ_BACKEND=vane`
with `PULSE_VANE_OPT=1 PULSE_VANE_OPT_TRIM=1 PULSE_VANE_SCANOPT=1`).
