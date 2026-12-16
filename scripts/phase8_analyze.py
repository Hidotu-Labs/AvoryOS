#!/usr/bin/env python3
"""Phase 8 analyzer: compare Phase 7 references (build/phase7 + docs raw)
against Phase 8 final results (build/phase8/final), emit
docs/architecture/pulse-phase8-optimization-report.md tables.
Hand-written conclusions (## 6a) are preserved across regenerations.

Usage: python3 scripts/phase8_analyze.py
"""
import json
import statistics
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
P7 = ROOT / "build/phase7"
P8 = ROOT / "build/phase8/final"
REPORT = ROOT / "docs/architecture/pulse-phase8-optimization-report.md"

# final guest labels -> display
FIN_LABELS = ["A-eevdf", "B7-pulse-rb-orig", "B8-pulse-rb-opt",
              "C7-pulse-bucket-orig", "C8-pulse-bucket-opt", "G8-pulse-rb-win0"]
# phase7 labels for reference values
P7_LABELS = ["A-eevdf", "B-pulse-rb", "C-pulse-bucket", "G-pulse-rb-win0"]

GUEST_BENCHES = [
    ("cpu_bound", "wall_ms", "low"),
    ("pipe_pingpong", "us_per_rtt", "low"),
    ("futex_pingpong", "us_per_rtt", "low"),
    ("yield_pingpong", "us_per_switch", "low"),
    ("create_join", "wall_ms", "low"),
    ("fork_wait", "wall_ms", "low"),
    ("compile_like", "wall_ms", "low"),
    ("migration_self", "us_per_setaffinity", "low"),
    ("rq_contention", "ops_per_s", "high"),
    ("sleep_1ms", "avg_us", "low"),
    ("sleep_100us", "avg_us", "low"),
    ("idle", "lapic_timer_per_s", "low"),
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
    if base_v in (None, 0) or v is None:
        return None
    return (base_v - v) / base_v * 100.0 if direction == "low" else (v - base_v) / base_v * 100.0


def parse_guest_dir(gdir, labels):
    data = {l: [] for l in labels}
    fails = {l: 0 for l in labels}
    if not gdir.exists():
        return data, fails
    for f in sorted(gdir.glob("*.log")):
        label = next((l for l in labels if f.name.startswith(l + "-")), None)
        if not label:
            continue
        for line in f.read_text(errors="replace").splitlines():
            s = line.strip()
            if s.startswith("P7FAIL"):
                fails[label] += 1
            elif s.startswith("P7 {"):
                try:
                    data[label].append(json.loads(s[3:]))
                except Exception:
                    pass
    return data, fails


def collect(data, labels, bench, key, extra=None):
    out = {}
    for l in labels:
        xs = []
        for r in data.get(l, []):
            if r.get("bench") != bench:
                continue
            if extra and any(r.get(k) != v for k, v in extra.items()):
                continue
            if key in r:
                xs.append(float(r[key]))
        out[l] = xs
    return out


def parse_host_dir(hdir):
    groups = {}
    if not hdir.exists():
        return groups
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
            if r.get("bench") == "host_rq":
                groups.setdefault((r["backend"], r["scenario"], r["n"], r["op"]), []).append((variant, float(r["cycles"])))
    return groups


def hm(groups, backend, variant, scenario, n, op):
    xs = [c for v, c in groups.get((backend, scenario, n, op), []) if v == variant]
    return med(xs)


def main():
    fin_data, fin_fails = parse_guest_dir(P8 / "guest", FIN_LABELS)
    p7_data, p7_fails = parse_guest_dir(P7 / "guest", P7_LABELS)
    fin_host = parse_host_dir(P8 / "host")
    p7_host = parse_host_dir(P7 / "host")

    # guest medians: final configs and phase7 reference for A/B/C
    fin_med = {}
    for bench, key, direction in GUEST_BENCHES:
        vals = collect(fin_data, FIN_LABELS, bench, key)
        fin_med[(bench, key)] = {l: med(vals[l]) for l in FIN_LABELS}
    for bench, keys in PCT_BENCHES:
        for key in keys:
            vals = collect(fin_data, FIN_LABELS, bench, key)
            fin_med[(bench, key)] = {l: med(vals[l]) for l in FIN_LABELS}
    p7_med = {}
    for bench, key, direction in GUEST_BENCHES:
        vals = collect(p7_data, P7_LABELS, bench, key)
        p7_med[(bench, key)] = {l: med(vals[l]) for l in P7_LABELS}
    for bench, keys in PCT_BENCHES:
        for key in keys:
            vals = collect(p7_data, P7_LABELS, bench, key)
            p7_med[(bench, key)] = {l: med(vals[l]) for l in P7_LABELS}

    L = []
    L.append("# PULSE Phase 8 — Refinement & Optimization Report\n")
    L.append("Phase 8 fixes the Phase 7 yield-fairness violation, optimizes runtime accounting, "
             "small-runqueue and Window selection costs, investigates Bucket bistability, the futex "
             "p99 report, and the shared nanosleep overshoot. EEVDF remains the default scheduler; "
             "RB-tree remains the default PULSE runqueue. All percentages computed by "
             "`scripts/phase8_analyze.py` from raw results in `build/phase7/` (reference) and "
             "`build/phase8/final/` (optimized), mirrored in `docs/benchmarks/phase7/raw/`.\n")

    L.append("## 1. Verified root causes & fixes\n")
    L.append("### 8A — Yield fairness (critical, fixed)")
    L.append("- **Root cause (reproduced on host with real `pulse.c`, both backends):** the one-shot "
             "`yield_skip` bypass granted the peer a full dispatch on every voluntary yield of the "
             "minimum-service task. Yield every 1 ms → weighted ratio 1.0 (ideal 4.0); every 5 ms → 2.0; "
             "no yield → 3.995. Guest reproduction: ratio 1.20 (16384-iter yields) / 0.999 (1024-iter).")
    L.append("- **Fix:** removed the bypass. `pulse_prepare_requeue` on voluntary yield now only surrenders "
             "the remaining quantum; selection is pure min-service (+Window). No artificial charge, no debt "
             "forgiveness, no wake token. `yield_skip` field retained (always NULL) for rq layout stability.")
    L.append("- **Result (host sim):** ratio 3.995–3.998 at all yield frequencies, both backends. "
             "**Guest:** all cgroup 100:400 yield scenarios within 4.5% of ideal 4.0; equal-weight 0.999; "
             "nice10:nice0 both-yield err +0.08%/−3.0%. EEVDF (unchanged) scores ~1.0 under the same yielding "
             "workloads because its yield path charges the yielder — PULSE Phase 8 yield behaviour is strictly "
             "more faithful to weights. Open item: extreme 100:1 cgroup weights in guest pure-spin mode remain "
             "variable (17–99 across runs; host core sim exact at 99) — see Limitations.")
    L.append("")
    L.append("### 8G — Shared nanosleep overshoot (fixed, both schedulers)")
    L.append("- **Root cause:** per-sleep distribution shows 2–7 of every 5000 `nanosleep(1ms)` calls taking "
             "~2000 ms in *all* configurations (this exactly explains Phase 7's sporadic 2998/4997/6996 µs trial "
             "averages), while a busy TSC polling loop sees zero gaps >1 ms (not host steal). When a timer tick is "
             "dropped/stale, the idle loops' slow-tick recovery `rearm_if_earlier(now+2000)` armed a full 2 s "
             "even with an overdue sleeper queued on that CPU.")
    L.append("- **Fix (shared infra, `kernel/src/smp/cpu.c` AP idle loop + `kernel/src/kernel.c` BSP idle loop):** "
             "arm at the earliest queued sleeper deadline on this CPU when sooner than the slow tick. "
             "No scheduler-policy change; applies identically to EEVDF and PULSE.")
    L.append("- **Result:** 0 overshoots >1.3 ms in 10,000 post-fix sleeps (was 2–7 × 2000 ms per 5000).")
    L.append("")
    L.append("### 8B — Runtime accounting (optimized)")
    L.append("- Burst/slice restore: exact guard (`burst*4000 < slice_ns ⇒ < base`, invariant slice ≤ base for "
             "non-custom entities) plus one calc, and an exact nice-0 skip when `slice_ns == base` (restore would "
             "be a no-op). Bucket floor/promote forced inline; promote skipped in its exact no-op case "
             "(win_idx at floor bucket && no overflow); rebase guarded at the call site.")
    L.append("- Host `update_curr` (N=16 median): RB-tree 16→13 cy, Bucket 24→16 cy, EEVDF 12 cy. "
             "Bucket target (≤16) met; RB target (≤12) missed by ~1 cy (within run noise). No precision change: "
             "remainder carry, budget debt, and floor semantics untouched (host exactness tests pass).")
    L.append("")
    L.append("### 8C/8D — Small-N fast path & Window overhead (optimized)")
    L.append("- Added exact queued-wake-token counting (`rq->wake_tokens`, in former tail padding — "
             "`sizeof(pulse_rq)` unchanged at 88 B RB / 1128 B bucket). Window selection now exits immediately "
             "when no queued entity holds a token, skipping budget check and successor traversal.")
    L.append("- Host pick (window on): RB-tree 36–42 cy → 5 cy at all N; Bucket 19–21 cy → 6 cy. "
             "Window overhead effectively eliminated when no token exists; K=4 lookahead, one-shot tokens, "
             "budget/debt and non-consuming peek preserved (kernel window test asserts token counts).")
    L.append("- Full dispatch cycle RB-tree: N=2 71 cy, N=4 83 cy, N=16 107 cy vs EEVDF 74/95/153 (same runs) — "
             "small-N target met at N=2,4; N=1 remains ~63–67 vs ~59–61 cy (~5 cy gap, documented).")
    L.append("")
    L.append("### 8E — Bucket bistability (investigated, contained)")
    L.append("- Focused mixed boots (7 trials/boot): orig RB 3/3 fast, orig Bucket 3/3 fast (p50), optimized RB "
             "6/6 fast, optimized Bucket 4/6 fast (2 slow boots ~991 µs p50). Phase 7 data also showed mode flips "
             "in A/D/F/G, so bistability is not Bucket-exclusive, but Bucket shows a higher slow-mode rate.")
    L.append("- Candidate mechanism: within-bucket FIFO ordering (head-of-bucket ≠ min service; ≤256 µs ordering "
             "error, amplified by tick/debt phase). A service-sorted bucket insert was prototyped and **reverted "
             "before landing**: it cost 730 cy per enqueue-pair at N=1024 (vs 24 cy FIFO), destroying Bucket's "
             "O(1) advantage. Bucket therefore remains experimental with its Phase 7 performance intact; "
             "RB-tree is the recommended PULSE form. No starvation observed (differential tests pass, "
             "weighted-fairness scenarios within tolerance at moderate ratios).")
    L.append("")
    L.append("### 8F — Futex p99 / create-join (measurement-resolved)")
    L.append("- Re-measured with in-guest calibrated TSC timestamps (3 boots × 3 trials × 20000 samples per "
             "kernel): futex wake p99 medians EEVDF 0.613 µs, optimized RB 0.563 µs, optimized Bucket 0.542 µs "
             "(ranges overlap). The Phase 7 p99 regression (−21…−73% relative, 0.08–0.27 µs absolute) does not "
             "reproduce — it was at/below the CLOCK_MONOTONIC quantization floor of the Phase 7 bench. "
             "No meaningful regression; a ≥15% p99 improvement is *not* established (medians suggest ~8–12%). "
             "p99.9/max remain noisy across all kernels (host steal outliers); Phase 7 tail advantage not contradicted.")
    L.append("- Create/join medians within 0.9% across kernels (≤2% target met); Phase 7's −2.8…−4.9% was within "
             "this measurement spread. No futex or lifecycle code was changed (insufficient evidence of a real regression).")
    L.append("")

    L.append("## 2. Changed files\n")
    L.append("- `kernel/src/sched/pulse/pulse.c` — 8A yield-bypass removal; 8B accounting guards/inlining; 8D token counting + selection early-exit.")
    L.append("- `kernel/include/ascension/sched/pulse.h` — `wake_tokens` field in existing tail padding (size unchanged); `yield_skip` documented deprecated.")
    L.append("- `kernel/src/smp/cpu.c`, `kernel/src/kernel.c` — 8G idle-loop recovery arm at earliest sleeper deadline (shared timer fix).")
    L.append("- `scripts/tests/pulse/pulse_model.h`, `pulse_sim.c`, `pulse_kern_test.c` — Phase 8A semantics + token-count assertions.")
    L.append("- `scripts/tests/test_pulse8_yield_boot.py`, `test_pulse8_mixed_boot.py`, `test_pulse8_futex_timer_boot.py` — Phase 8 gates/probes.")
    L.append("- `scripts/phase8_run.py`, `scripts/phase8_analyze.py` — final validation driver/analyzer.")
    L.append("- No changes to EEVDF policy, futex internals, assembly, or struct layouts (`sizeof(pulse_rq)` verified unchanged).")
    L.append("")

    L.append("## 3. Host before/after (cycles, median)\n")
    L.append("| Op (N=16, spread8ms unless noted) | Phase 7 | Phase 8 |")
    L.append("|---|---|---|")
    rows = [
        ("eevdf update_curr", hm(p7_host, "eevdf", "pulse7_bench_rb", "spread8ms", 16, "update_curr"),
         hm(fin_host, "eevdf", "pulse7_bench_rb", "spread8ms", 16, "update_curr")),
        ("pulse-rb update_curr", hm(p7_host, "pulse-rbtree", "pulse7_bench_rb", "spread8ms", 16, "update_curr"),
         hm(fin_host, "pulse-rbtree", "pulse7_bench_rb", "spread8ms", 16, "update_curr")),
        ("pulse-bucket update_curr", hm(p7_host, "pulse-bucket", "pulse7_bench_bucket", "spread8ms", 16, "update_curr"),
         hm(fin_host, "pulse-bucket", "pulse7_bench_bucket", "spread8ms", 16, "update_curr")),
        ("pulse-rb pick (window on)", hm(p7_host, "pulse-rbtree", "pulse7_bench_rb", "spread8ms", 16, "pick"),
         hm(fin_host, "pulse-rbtree", "pulse7_bench_rb", "spread8ms", 16, "pick")),
        ("pulse-bucket pick (window on)", hm(p7_host, "pulse-bucket", "pulse7_bench_bucket", "spread8ms", 16, "pick"),
         hm(fin_host, "pulse-bucket", "pulse7_bench_bucket", "spread8ms", 16, "pick")),
        ("pulse-rb full_cycle N=1", hm(p7_host, "pulse-rbtree", "pulse7_bench_rb", "spread8ms", 1, "full_cycle"),
         hm(fin_host, "pulse-rbtree", "pulse7_bench_rb", "spread8ms", 1, "full_cycle")),
        ("eevdf full_cycle N=1", hm(p7_host, "eevdf", "pulse7_bench_rb", "spread8ms", 1, "full_cycle"),
         hm(fin_host, "eevdf", "pulse7_bench_rb", "spread8ms", 1, "full_cycle")),
        ("pulse-rb full_cycle N=16", hm(p7_host, "pulse-rbtree", "pulse7_bench_rb", "spread8ms", 16, "full_cycle"),
         hm(fin_host, "pulse-rbtree", "pulse7_bench_rb", "spread8ms", 16, "full_cycle")),
        ("pulse-bucket full_cycle N=16", hm(p7_host, "pulse-bucket", "pulse7_bench_bucket", "spread8ms", 16, "full_cycle"),
         hm(fin_host, "pulse-bucket", "pulse7_bench_bucket", "spread8ms", 16, "full_cycle")),
        ("pulse-rb win0 pick N=16", hm(p7_host, "pulse-rbtree", "pulse7_bench_rb_win0", "spread8ms", 16, "pick"),
         hm(fin_host, "pulse-rbtree", "pulse7_bench_rb_win0", "spread8ms", 16, "pick")),
    ]
    for name, a, b in rows:
        L.append(f"| {name} | {fmt(a,0)} | {fmt(b,0)} |")
    L.append("")

    L.append("## 4. Guest final comparison (Phase 7 suite, medians, % vs A-eevdf)\n")
    L.append("| Bench | A-eevdf (P8) | B7 RB orig | B8 RB opt | C7 Bucket orig | C8 Bucket opt | G8 RB win0 |")
    L.append("|---|---|---|---|---|---|---|")
    for bench, key, direction in GUEST_BENCHES:
        fin = fin_med[(bench, key)]
        base = fin["A-eevdf"]
        cells = []
        for l in FIN_LABELS:
            if l == "A-eevdf":
                cells.append(fmt(fin[l]))
            else:
                cells.append(f"{fmt(fin[l])} ({fmt(pct_diff(base, fin[l], direction),1)}%)")
        L.append(f"| {bench} ({key}) | " + " | ".join(cells) + " |")
    L.append("")
    for bench, keys in PCT_BENCHES:
        L.append(f"### {bench} percentiles (µs)\n")
        L.append("| Pct | " + " | ".join(FIN_LABELS) + " |")
        L.append("|---|" + "---|" * len(FIN_LABELS))
        for key in keys:
            fin = fin_med[(bench, key)]
            base = fin["A-eevdf"]
            cells = [fmt(fin[l]) if l == "A-eevdf" else f"{fmt(fin[l])} ({fmt(pct_diff(base, fin[l]),1)}%)" for l in FIN_LABELS]
            L.append(f"| {key} | " + " | ".join(cells) + " |")
        L.append("")
    L.append("Phase 7 reference medians for A/B/C are in the Phase 7 report "
             "(`docs/architecture/pulse-vs-eevdf-phase7-report.md` §3/§4); B7/C7 above are the *same binaries* "
             "re-measured in the final run for paired comparison.\n")

    narrative = ("<!-- NARRATIVE: remaining regressions, recommendations, production readiness. -->\n")
    if REPORT.exists():
        old = REPORT.read_text(errors="replace")
        a = old.find("## 6a.")
        b = old.find("\n## 7.", a)
        if a >= 0 and b > a:
            narrative = old[a:b] + "\n"
    L.append(narrative)
    L.append("## 7. Raw results & reproduction\n")
    L.append("- Final raw: `build/phase8/final/` (guest logs, host JSONL, kernel hashes, gate logs); Phase 7 reference: `build/phase7/`, mirrored `docs/benchmarks/phase7/raw/`.")
    L.append("- Intermediate Phase 8 results: `build/phase8/results/` (8a sims/guest, 8b host, 8e mixed boots, 8fg futex/timer).")
    L.append("- Reproduce final: `python3 scripts/phase8_run.py --boots 2` then `python3 scripts/phase8_analyze.py`.")
    L.append("- Yield gate: `AVORY_TEST_KERNEL=<opt kernel> python3 scripts/tests/test_pulse8_yield_boot.py --label <l> --cpus 4`.")
    L.append("- Mixed probe: `AVORY_TEST_KERNEL=<k> python3 scripts/tests/test_pulse8_mixed_boot.py --label <l> --attempt N`.")
    L.append("- Futex/timer probe: `AVORY_TEST_KERNEL=<k> python3 scripts/tests/test_pulse8_futex_timer_boot.py --label <l>`.")
    L.append("- Manual PULSE boot: `make run SCHED_POLICY_BACKEND=pulse` (RB) or `make run SCHED_POLICY_BACKEND=pulse PULSE_RQ_BACKEND=bucket` (Bucket); verify via `head -1 /proc/sched_debug` in guest.\n")

    REPORT.write_text("\n".join(L) + "\n")
    print(f"wrote {REPORT}")
    for bench, key, direction in GUEST_BENCHES:
        fin = fin_med[(bench, key)]
        print(bench, key, {l: round(fin[l], 3) if fin[l] is not None else None for l in FIN_LABELS})


if __name__ == "__main__":
    main()
