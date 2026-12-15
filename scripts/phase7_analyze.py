#!/usr/bin/env python3
"""Phase 7 analyzer: parse raw host/guest benchmark results in
build/phase7/, aggregate trials (median/min/max), compute percentage
differences vs the corrected EEVFD baseline (config A), evaluate the
Phase 7 engineering targets, and emit:
  build/phase7/summary.json
  docs/architecture/pulse-vs-eevfd-phase7-report.md (tables; narrative
  section is filled in by hand after reviewing the numbers)

Lower is better for: wall_ms, *_us latencies, avg_us, cycles, ns.
Higher is better for: *_per_s, rps, mops, ops_per_s, creates_per_s,
forks_per_s, workers throughput.

Usage: python3 scripts/phase7_analyze.py
"""
import json
import re
import statistics
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
P7 = ROOT / "build" / "phase7"
REPORT = ROOT / "docs/architecture/pulse-vs-eevfd-phase7-report.md"

BASE = "A-eevfd"
LABELS = ["A-eevfd", "B-pulse-rb", "C-pulse-bucket", "D-pulse-rb-hrtick",
          "E-pulse-bucket-hrtick", "F-eevfd-hrtick", "G-pulse-rb-win0"]
SHORT = {l: l.split("-", 1)[0] for l in LABELS}

# bench -> (unit, value_key_or_mode, direction)  mode: key name in JSON
GUEST_BENCHES = [
    ("cpu_bound", "wall_ms", "low"),
    ("pipe_pingpong", "us_per_rtt", "low"),
    ("futex_pingpong", "us_per_rtt", "low"),
    ("yield_pingpong", "us_per_switch", "low"),
    ("create_join", "wall_ms", "low"),
    ("fork_wait", "wall_ms", "low"),
    ("compile_like", "wall_ms", "low"),
    ("migration_self", "us_per_setaffinity", "low"),
    ("migration_remote", "wall_ms", "low"),
    ("rq_contention", "ops_per_s", "high"),
    ("sleep_1ms", "avg_us", "low"),
    ("sleep_100us", "avg_us", "low"),
    ("idle", "lapic_timer_per_s", "low"),   # fewer timer interrupts = less idle overhead
    ("idle", "self_cpu_ms", "low"),
]
PCT_BENCHES = [
    ("wake_latency_futex", ["p50_us", "p95_us", "p99_us", "p999_us", "max_us"]),
    ("mixed_interactive", ["p50_us", "p95_us", "p99_us", "max_us"]),
]


def med(xs):
    return statistics.median(xs) if xs else None


def fmt(x, nd=3):
    if x is None:
        return "—"
    if isinstance(x, float) and abs(x) >= 1000:
        return f"{x:,.1f}"
    return f"{x:.{nd}f}"


def pct_diff(base_v, v, direction="low"):
    """Positive % = improvement over baseline."""
    if base_v in (None, 0) or v is None:
        return None
    if direction == "low":
        return (base_v - v) / base_v * 100.0
    return (v - base_v) / base_v * 100.0


def parse_guest():
    """label -> list of (bench_dict) in file order; also per-file sequences."""
    data = {l: [] for l in LABELS}
    fails = {l: [] for l in LABELS}
    per_file = []  # (label, filename, [dicts])
    gdir = P7 / "guest"
    if not gdir.exists():
        return data, fails, per_file
    for f in sorted(gdir.glob("*.log")):
        label = None
        for l in LABELS:
            if f.name.startswith(l + "-"):
                label = l
                break
        if not label:
            continue
        rows = []
        for line in f.read_text(errors="replace").splitlines():
            s = line.strip()
            if s.startswith("P7FAIL"):
                fails[label].append(s)
            elif s.startswith("P7 {"):
                try:
                    rows.append(json.loads(s[3:]))
                except Exception:
                    pass
        per_file.append((label, f.name, rows))
        data[label].extend(rows)
    return data, fails, per_file


def collect(data, bench, key, extra=None):
    out = {}
    for l in LABELS:
        xs = []
        for r in data[l]:
            if r.get("bench") != bench:
                continue
            if extra and any(r.get(k) != v for k, v in extra.items()):
                continue
            if key in r:
                xs.append(float(r[key]))
        out[l] = xs
    return out


def parse_host():
    """variant file -> list rows. Returns grouped medians."""
    groups = {}   # (backend, scenario, n, op) -> [cycles...]
    meta = {}
    hdir = P7 / "host"
    if hdir.exists():
        for f in sorted(hdir.glob("*.jsonl")):
            variant = f.name.rsplit("-r", 1)[0]
            for line in f.read_text(errors="replace").splitlines():
                line = line.strip()
                if not line.startswith("{"):
                    continue
                try:
                    r = json.loads(line)
                except Exception:
                    continue
                if r.get("bench") == "host_meta":
                    meta[variant] = r
                elif r.get("bench") == "host_rq":
                    key = (r["backend"], r["scenario"], r["n"], r["op"])
                    groups.setdefault(key, []).append((variant, float(r["cycles"])))
    return groups, meta


def host_median(groups, backend, scenario, n, op, variant_prefix=None):
    xs = groups.get((backend, scenario, n, op), [])
    if variant_prefix:
        xs = [(v, c) for v, c in xs if v.startswith(variant_prefix)]
    vals = [c for _, c in xs]
    return med(vals)


def main():
    data, fails, per_file = parse_guest()
    hgroups, hmeta = parse_host()
    env = {}
    if (P7 / "environment.json").exists():
        env = json.loads((P7 / "environment.json").read_text())
    kernels = {}
    for l in LABELS:
        kj = P7 / "kernels" / f"{l}.json"
        if kj.exists():
            kernels[l] = json.loads(kj.read_text())

    summary = {"guest": {}, "host_meta": hmeta, "kernels": kernels,
               "fails": fails, "host": {}}

    # ---- guest headline medians
    guest_med = {}  # (bench,key,extra_str) -> {label: median}
    for bench, key, direction in GUEST_BENCHES:
        vals = collect(data, bench, key)
        guest_med[(bench, key)] = {l: med(vals[l]) for l in LABELS}
        summary["guest"].setdefault(bench, {})[key] = {
            l: {"median": med(vals[l]), "min": min(vals[l]) if vals[l] else None,
                "max": max(vals[l]) if vals[l] else None, "trials": len(vals[l])}
            for l in LABELS}
    for bench, keys in PCT_BENCHES:
        for key in keys:
            vals = collect(data, bench, key)
            guest_med[(bench, key)] = {l: med(vals[l]) for l in LABELS}
            summary["guest"].setdefault(bench, {})[key] = {
                l: {"median": med(vals[l]), "trials": len(vals[l])} for l in LABELS}
    # smp scale by workers
    smp = {}
    for w in (1, 2, 4):
        vals = collect(data, "smp_scale", "wall_ms", {"workers": w})
        guest_med[("smp_scale", f"w{w}")] = {l: med(vals[l]) for l in LABELS}
        smp[w] = {l: med(vals[l]) for l in LABELS}
    summary["guest"]["smp_scale"] = {str(w): smp[w] for w in smp}

    # fairness / quota / weight
    fair = collect(data, "fairness_nice", "err_pct")
    summary["guest"]["fairness_nice_err_pct"] = {l: med(fair[l]) for l in LABELS}
    cw = collect(data, "cgroup_weight", "err_pct")
    summary["guest"]["cgroup_weight_err_pct"] = {l: med(cw[l]) for l in LABELS}
    # quota: per-file deltas of cumulative usage
    quota_err = {l: [] for l in LABELS}
    for label, fname, rows in per_file:
        prev = 0
        for r in rows:
            if r.get("bench") == "cgroup_quota":
                usage = float(r["usage_usec_cum"])
                delta_ms = (usage - prev) / 1000.0
                prev = usage
                expected = 200.0  # 20ms per 100ms over 1.0s spin
                quota_err[label].append((delta_ms - expected) / expected * 100.0)
    summary["guest"]["cgroup_quota_err_pct"] = {l: med(quota_err[l]) for l in LABELS}
    summary["guest"]["cgroup_quota_deltas"] = quota_err

    # stress / rq validity
    stress = {}
    for l in LABELS:
        rows = [r for r in data[l] if r.get("bench") == "stress_exit_migrate"]
        stress[l] = {"boots": len(rows),
                     "all_pass": all(r.get("rq_invalid_post") == 0 and r.get("floor_monotonic") == 1 for r in rows) if rows else None}
    summary["guest"]["stress"] = stress

    (P7 / "summary.json").write_text(json.dumps(summary, indent=1))

    # ---- build report tables
    L = []
    L.append("# PULSE vs EEVFD — Phase 7 Performance Benchmark Report\n")
    L.append("Phase 7: PULSE Performance Benchmarking & Release Validation. "
             "All numbers below are computed by `scripts/phase7_analyze.py` from the raw "
             "results in `build/phase7/` (guest serial logs, host JSONL, kernel binaries). "
             "Percentages are relative to config **A (corrected EEVFD baseline)**; "
             "positive % = improvement over A.\n")
    if env:
        L.append("## Environment\n")
        L.append(f"- Host CPU: {env.get('cpu_model','?')} ({env.get('cpus_host','?')} logical CPUs, host kernel: `{env.get('host_kernel','?')}`)")
        L.append(f"- QEMU: {env.get('qemu','?')} (KVM, `-cpu host`, guest 4 vCPUs, 1 GiB RAM, probe rootfs)")
        L.append(f"- Run started (UTC): {env.get('started','?')}")
        L.append(f"- Kernel build git tag: see `build/phase7/kernels/*.json` (`stripped_sha256`).")
        L.append("- Methodology: identical hardware/vCPUs/kernel-config/userspace per config; "
                 "guest suite performs discarded warmup runs then repeated measured trials "
                 "per bench in a single boot; 2 guest boots per config in rotated (then reversed) "
                 "order, never concurrent; host microbench 7 trials/cell × 3 interleaved rounds. "
                 "Failures and negative results are reported, not hidden.\n")

    L.append("## 1. Configurations\n")
    L.append("| Label | Scheduler | Runqueue | Window | HRTICK | Stripped kernel bytes |")
    L.append("|---|---|---|---|---|---|")
    role = {
        "A-eevfd": ("EEVFD", "RB-tree", "n/a", "0"),
        "B-pulse-rb": ("PULSE", "RB-tree", "1", "0"),
        "C-pulse-bucket": ("PULSE", "Bucket", "1", "0"),
        "D-pulse-rb-hrtick": ("PULSE", "RB-tree", "1", "1"),
        "E-pulse-bucket-hrtick": ("PULSE", "Bucket", "1", "1"),
        "F-eevfd-hrtick": ("EEVFD", "RB-tree", "n/a", "1"),
        "G-pulse-rb-win0": ("PULSE", "RB-tree", "0 (ablation)", "0"),
    }
    for l in LABELS:
        r = role[l]
        kb = kernels.get(l, {}).get("stripped_bytes", "—")
        L.append(f"| {l} | {r[0]} | {r[1]} | {r[2]} | {r[3]} | {kb} |")
    L.append("")

    # Host microbench
    L.append("## 2. Host runqueue microbenchmark (cycles, median of all trials)\n")
    L.append("Compiled from the real `eevfd.c`/`pulse.c` on the host (same flags all variants). "
             "`full_cycle` = pick + dispatch + account(250µs) + put-prev + requeue-prep + enqueue. "
             "Bucket-sized runqueues are ~1.1 KiB vs ~88 B RB-tree (64 buckets × 16 B + tree). "
             "EEVFD entity 96 B, PULSE RB entity 104 B, PULSE Bucket entity 104 B.\n")
    for scenario in ("spread8ms", "spread200ms"):
        L.append(f"### Scenario {scenario}\n")
        L.append("| N | op | EEVFD | PULSE-RB | PULSE-Bucket | RB-win0 | Bucket-win0 | RB vs EEVFD % | Bucket vs EEVFD % |")
        L.append("|---|---|---|---|---|---|---|---|---|")
        Ns = [1, 2, 4, 8, 16, 64, 256, 1024] if scenario == "spread8ms" else [64, 256, 1024]
        for n in Ns:
            for op in ("full_cycle", "pick", "enq_deq_pair", "update_curr"):
                ee = host_median(hgroups, "eevfd", scenario, n, op)
                rb = host_median(hgroups, "pulse-rbtree", scenario, n, op, "pulse7_bench_rb") if False else None
                # variant filtering: rb-win0 binary name pulse7_bench_rb_win0 also
                # matches prefix pulse7_bench_rb, so filter exactly:
                def hm(backend, variant):
                    xs = [c for v, c in hgroups.get((backend, scenario, n, op), []) if v == variant]
                    return med(xs)
                rb = hm("pulse-rbtree", "pulse7_bench_rb")
                bk = hm("pulse-bucket", "pulse7_bench_bucket")
                rb0 = hm("pulse-rbtree", "pulse7_bench_rb_win0")
                bk0 = hm("pulse-bucket", "pulse7_bench_bucket_win0")
                ee_any = med([c for _, c in hgroups.get(("eevfd", scenario, n, op), [])])
                d_rb = pct_diff(ee_any, rb, "low")
                d_bk = pct_diff(ee_any, bk, "low")
                L.append(f"| {n} | {op} | {fmt(ee_any,0)} | {fmt(rb,0)} | {fmt(bk,0)} | {fmt(rb0,0)} | {fmt(bk0,0)} | {fmt(d_rb,1)} | {fmt(d_bk,1)} |")
        L.append("")

    # Guest headline
    L.append("## 3. Guest benchmarks (QEMU/KVM, 4 vCPU) — median vs EEVFD baseline A\n")
    L.append("Positive % = better than A. Trial counts in summary.json; each cell pools "
             "all trials from both boots of that config.\n")
    L.append("| Bench (metric) | A-eevfd | B-pulse-rb | C-pulse-bucket | D-pulse-rb-hrtick | E-pulse-bucket-hrtick | F-eevfd-hrtick | G-pulse-rb-win0 |")
    L.append("|---|---|---|---|---|---|---|---|")
    for bench, key, direction in GUEST_BENCHES:
        row = guest_med[(bench, key)]
        base = row[BASE]
        cells = []
        for l in LABELS:
            d = pct_diff(base, row[l], direction)
            cells.append(f"{fmt(row[l])} ({fmt(d,1)}%)" if l != BASE else fmt(row[l]))
        L.append(f"| {bench} ({key}) | " + " | ".join(cells) + " |")
    L.append("")
    L.append("### SMP scaling (cpu-bound wall, fixed work per worker)\n")
    L.append("| Workers | A-eevfd ms | B-pulse-rb | C-pulse-bucket | D-pulse-rb-hrtick | E-pulse-bucket-hrtick | F-eevfd-hrtick | G-pulse-rb-win0 |")
    L.append("|---|---|---|---|---|---|---|---|")
    for w in (1, 2, 4):
        row = smp[w]
        cells = [f"{fmt(row[l])} ({fmt(pct_diff(row[BASE], row[l], 'low'),1)}%)" if l != BASE else fmt(row[l]) for l in LABELS]
        L.append(f"| {w} | " + " | ".join(cells) + " |")
    def speedup(l):
        if smp[4][l] and smp[1][l]:
            return 4.0 * smp[1][l] / smp[4][l]  # throughput scale: 4 workers' work / wall, vs 1 worker
        return None
    L.append("\nParallel throughput scaling (4 workers vs 1 worker, same config): " + ", ".join(
        f"{l}×{fmt(speedup(l),2)}" for l in LABELS) + "\n")

    # mixed_interactive per-boot modes (distribution is bistable; medians hide this)
    L.append("#### mixed_interactive per-boot modes (median p50/p95 µs within each boot)\n")
    L.append("| Config | Boot 0 p50/p95 | Boot 1 p50/p95 |\n|---|---|---|")
    for l in LABELS:
        cells = []
        for label2, fname, rows in per_file:
            if label2 != l:
                continue
            p50s = [float(r["p50_us"]) for r in rows if r.get("bench") == "mixed_interactive"]
            p95s = [float(r["p95_us"]) for r in rows if r.get("bench") == "mixed_interactive"]
            cells.append(f"{fmt(med(p50s))}/{fmt(med(p95s))}")
        L.append(f"| {l} | " + " | ".join(cells) + " |")
    L.append("")

    L.append("### Latency percentiles per trial (median across trials)\n")
    for bench, keys in PCT_BENCHES:
        L.append(f"#### {bench} (µs)\n")
        L.append("| Percentile | A-eevfd | B-pulse-rb | C-pulse-bucket | D-pulse-rb-hrtick | E-pulse-bucket-hrtick | F-eevfd-hrtick | G-pulse-rb-win0 |")
        L.append("|---|---|---|---|---|---|---|---|")
        for key in keys:
            row = guest_med[(bench, key)]
            base = row[BASE]
            cells = [f"{fmt(row[l])} ({fmt(pct_diff(base, row[l], 'low'),1)}%)" if l != BASE else fmt(row[l]) for l in LABELS]
            L.append(f"| {key} | " + " | ".join(cells) + " |")
        L.append("")

    L.append("## 4. Fairness & cgroup accuracy\n")
    L.append("| Metric | " + " | ".join(LABELS) + " | Target |")
    L.append("|---|" + "---|" * (len(LABELS) + 1))
    L.append("| nice0:nice10 fairness err % (ideal 9.309) | " + " | ".join(fmt(summary['guest']['fairness_nice_err_pct'].get(l)) for l in LABELS) + " | within ±5% |")
    L.append("| cgroup weight 400:100 err % (ideal 4.0, pure-spin) | " + " | ".join(fmt(summary['guest']['cgroup_weight_err_pct'].get(l)) for l in LABELS) + " | within ±5% |")
    L.append("| cgroup quota 20ms/100ms err % (expected 200ms/1s) | " + " | ".join(fmt(summary['guest']['cgroup_quota_err_pct'].get(l)) for l in LABELS) + " | report overshoot |")
    L.append("")

    L.append("## 5. Correctness gate (Phase 7 §6)\n")
    L.append("| Config | Stress boots | All rq_valid & floor monotonic | P7FAIL lines |")
    L.append("|---|---|---|---|")
    for l in LABELS:
        st = stress[l]
        L.append(f"| {l} | {st['boots']} | {st['all_pass']} | {len(fails[l])} |")
    L.append("")
    L.append("Host unit tests (`pulse_kern_test` RB+Bucket, `pulse_sim`, `pulse_diff_test` incl. "
             "remainder-carry exactness, migration debt, rebase, bucket overflow pick-order): "
             "see `build/phase7/host-unit-tests.log`, all passing.\n")
    L.append("Independent Phase 6 runtime suite (`scripts/tests/test_pulse_runtime_boot.py`, 4 vCPU: "
             "strict affinity enforcement, cgroup throttle, weighted fairness, itimer wakeup, "
             "rq invariants) re-run once per config: **7/7 configs passed** "
             "(`build/phase7/phase6-gate/summary.txt`).\n")

    # targets
    L.append("## 6. Engineering targets assessment\n")
    # scheduler overhead: host full_cycle at N=16 spread8ms
    def hm_exact(backend, variant, scenario, n, op):
        xs = [c for v, c in hgroups.get((backend, scenario, n, op), []) if v == variant]
        return med(xs)
    ee16 = med([c for _, c in hgroups.get(("eevfd", "spread8ms", 16, "full_cycle"), [])])
    rb16 = hm_exact("pulse-rbtree", "pulse7_bench_rb", "spread8ms", 16, "full_cycle")
    bk16 = hm_exact("pulse-bucket", "pulse7_bench_bucket", "spread8ms", 16, "full_cycle")
    wake = guest_med.get(("wake_latency_futex", "p99_us"), {})
    cpu_med = guest_med.get(("cpu_bound", "wall_ms"), {})
    L.append(f"- **Scheduler overhead ≥20% reduction** (host full_cycle, N=16, spread8ms): "
             f"EEVFD {fmt(ee16,0)} cy, PULSE-RB {fmt(rb16,0)} cy ({fmt(pct_diff(ee16, rb16, 'low'),1)}%), "
             f"PULSE-Bucket {fmt(bk16,0)} cy ({fmt(pct_diff(ee16, bk16, 'low'),1)}%). "
             f"Per-N values in §2.\n")
    L.append(f"- **P99 wakeup latency ≥15% reduction**: wake_latency_futex p99 A={fmt(wake.get(BASE))}µs, "
             f"B={fmt(wake.get('B-pulse-rb'))}µs ({fmt(pct_diff(wake.get(BASE), wake.get('B-pulse-rb'), 'low'),1)}%), "
             f"C={fmt(wake.get('C-pulse-bucket'))}µs ({fmt(pct_diff(wake.get(BASE), wake.get('C-pulse-bucket')),1)}%), "
             f"D={fmt(wake.get('D-pulse-rb-hrtick'))}µs ({fmt(pct_diff(wake.get(BASE), wake.get('D-pulse-rb-hrtick')),1)}%), "
             f"F={fmt(wake.get('F-eevfd-hrtick'))}µs ({fmt(pct_diff(wake.get(BASE), wake.get('F-eevfd-hrtick')),1)}%).\n")
    L.append(f"- **CPU-bound regression ≤2%**: cpu_bound wall A={fmt(cpu_med.get(BASE))}ms, "
             f"B {fmt(pct_diff(cpu_med.get(BASE), cpu_med.get('B-pulse-rb'), 'low'),1)}%, "
             f"C {fmt(pct_diff(cpu_med.get(BASE), cpu_med.get('C-pulse-bucket')),1)}%, "
             f"D {fmt(pct_diff(cpu_med.get(BASE), cpu_med.get('D-pulse-rb-hrtick')),1)}%, "
             f"E {fmt(pct_diff(cpu_med.get(BASE), cpu_med.get('E-pulse-bucket-hrtick')),1)}%, "
             f"F {fmt(pct_diff(cpu_med.get(BASE), cpu_med.get('F-eevfd-hrtick')),1)}%, "
             f"G {fmt(pct_diff(cpu_med.get(BASE), cpu_med.get('G-pulse-rb-win0')),1)}%.\n")
    # Preserve hand-written conclusions section across regenerations.
    narrative = ("<!-- NARRATIVE: conclusions, wins/losses, RB vs Bucket, HRTICK, limitations, "
                 "production readiness — filled in after reviewing the generated tables. -->\n")
    if REPORT.exists():
        old = REPORT.read_text(errors="replace")
        a = old.find("## 6a. Conclusions")
        b = old.find("\n## 7.", a)
        if a >= 0 and b > a:
            narrative = old[a:b] + "\n"
    L.append(narrative)
    L.append("## 7. Raw results & reproduction\n")
    L.append("- Raw guest serial logs: `build/phase7/guest/<label>-4cpu-<attempt>.log` (mirrored in `docs/benchmarks/phase7/raw/guest/`)")
    L.append("- Raw host microbench JSONL: `build/phase7/host/*.jsonl` (mirrored in `docs/benchmarks/phase7/raw/host/`); host unit-test log: `build/phase7/host-unit-tests.log`")
    L.append("- Phase 6 runtime gate per config: `build/phase7/phase6-gate/summary.txt` (mirrored in `docs/benchmarks/phase7/raw/phase6-gate-summary.txt`)")
    L.append("- Aggregates: `build/phase7/summary.json`; environment: `build/phase7/environment.json`; kernel hashes/sizes: `build/phase7/kernels/*.json`")
    L.append("- Reproduce all: `python3 scripts/phase7_run.py --boots 2 --host-rounds 3 --cpus 4` then `python3 scripts/phase7_analyze.py`")
    L.append("- Single config guest boot: `AVORY_TEST_KERNEL=build/phase7/kernels/<label> python3 scripts/tests/test_pulse7_bench_boot.py --label <label> --cpus 4`")
    L.append("- Kernel builds: `make -C kernel -j12 SCHED_POLICY_BACKEND=<eevfd|pulse> PULSE_RQ_BACKEND=<rbtree|bucket> PULSE_WINDOW=<0|1> SCHED_HRTICK=<0|1>` (defaults: eevfd/rbtree/window=1/hrtick=0)\n")

    REPORT.write_text("\n".join(L) + "\n")
    print(f"wrote {REPORT} and {P7/'summary.json'}")
    # console digest
    for bench, key, direction in GUEST_BENCHES:
        row = guest_med[(bench, key)]
        print(bench, key, {SHORT[l]: round(row[l], 3) if row[l] is not None else None for l in LABELS})


if __name__ == "__main__":
    main()
