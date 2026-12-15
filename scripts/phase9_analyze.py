#!/usr/bin/env python3
"""Phase 9H analyzer: summarize build/phase9/final/ host + guest results.

Writes build/phase9/final/summary.json and prints markdown comparison tables.
"""
import json
import statistics
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
P9 = ROOT / "build/phase9/final"

LABELS = [
    "A9-eevfd",
    "B8-pulse-rb-opt",
    "B9-pulse-rb",
    "C8-pulse-bucket-opt",
    "C9-pulse-bucket",
]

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


def iqr(xs):
    if len(xs) < 4:
        return None
    qs = statistics.quantiles(xs, n=4)
    return qs[2] - qs[0]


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


def parse_guest(gdir):
    data = {l: [] for l in LABELS}
    fails = {l: 0 for l in LABELS}
    boots = {l: [] for l in LABELS}
    for l in LABELS:
        for p in sorted(gdir.glob(f"{l}-4cpu-*.log")):
            rows = []
            for line in p.read_text(errors="replace").splitlines():
                if line.startswith("P7FAIL"):
                    fails[l] += 1
                elif line.startswith("P7 {"):
                    try:
                        d = json.loads(line[3:])
                        rows.append(d)
                        data[l].append(d)
                    except json.JSONDecodeError:
                        pass
            boots[l].append((p.name, rows))
    return data, fails, boots


def parse_host(hdir):
    agg = defaultdict(list)
    for p in sorted(hdir.glob("*.jsonl")):
        for line in p.read_text(errors="replace").splitlines():
            if not line.startswith("{"):
                continue
            d = json.loads(line)
            if d.get("bench") == "host_rq":
                agg[(d["scenario"], d["n"], d["op"], d["backend"])].append(d["cycles"])
    return agg


def main():
    data, fails, boots = parse_guest(P9 / "guest")
    host = parse_host(P9 / "host")

    summary = {"labels": LABELS, "guest": {}, "pct": {}, "boots": {}, "host": {}, "fails": fails}

    print("### Guest Benchmarks (medians, % vs A9-eevfd)")
    print("| Bench | " + " | ".join(LABELS) + " |")
    print("|---|" + "|".join(["---"] * len(LABELS)) + "|")
    for bench, field, direction in GUEST_BENCHES:
        vals = {}
        for l in LABELS:
            xs = [r[field] for r in data[l] if r.get("bench") == bench and field in r]
            vals[l] = (med(xs), min(xs) if xs else None, max(xs) if xs else None, iqr(xs), len(xs))
        summary["guest"][f"{bench}.{field}"] = {
            l: {"med": vals[l][0], "min": vals[l][1], "max": vals[l][2], "iqr": vals[l][3], "n": vals[l][4]}
            for l in LABELS
        }
        base = vals[LABELS[0]][0]
        cells = []
        for l in LABELS:
            m = vals[l][0]
            if l == LABELS[0]:
                cells.append(fmt(m))
            else:
                d = pct_diff(base, m, direction)
                ds = f" ({d:+.1f}%)" if d is not None else ""
                cells.append(f"{fmt(m)}{ds}")
        print(f"| {bench} ({field}) | " + " | ".join(cells) + " |")

    for bench, fields in PCT_BENCHES:
        print(f"\n### {bench} percentiles (µs)")
        print("| Pct | " + " | ".join(LABELS) + " |")
        print("|---|" + "|".join(["---"] * len(LABELS)) + "|")
        summary["pct"][bench] = {}
        for f in fields:
            vals = {}
            for l in LABELS:
                xs = [r[f] for r in data[l] if r.get("bench") == bench and f in r]
                vals[l] = med(xs)
            summary["pct"][bench][f] = vals
            base = vals[LABELS[0]]
            cells = [fmt(vals[LABELS[0]])]
            for l in LABELS[1:]:
                d = pct_diff(base, vals[l], "low")
                ds = f" ({d:+.1f}%)" if d is not None else ""
                cells.append(f"{fmt(vals[l])}{ds}")
            print(f"| {f} | " + " | ".join(cells) + " |")

    print("\n### Per-boot mixed_interactive modes (p50 / p95 µs)")
    for l in LABELS:
        b_info = []
        for bname, rows in boots[l]:
            p50s = [r["p50_us"] for r in rows if r.get("bench") == "mixed_interactive"]
            p95s = [r["p95_us"] for r in rows if r.get("bench") == "mixed_interactive"]
            b_info.append({"boot": bname, "med_p50": med(p50s), "med_p95": med(p95s), "p50s": p50s})
            print(f"  {bname}: med_p50={fmt(med(p50s))} med_p95={fmt(med(p95s))} p50s={[round(x,1) for x in p50s]}")
        summary["boots"][l] = b_info

    print("\n### Host Microbenchmark (spread8ms, cycles median)")
    print("| N | op | EEVFD | PULSE-RB | PULSE-Bucket |")
    print("|---|---|---|---|---|")
    for n in (1, 2, 4, 16, 64, 256, 1024):
        for op in ("full_cycle", "pick", "enq_deq_pair", "update_curr"):
            e = med(host.get(("spread8ms", n, op, "eevfd"), []))
            rb = med(host.get(("spread8ms", n, op, "pulse-rbtree"), []))
            bk = med(host.get(("spread8ms", n, op, "pulse-bucket"), []))
            summary["host"][f"{n}.{op}"] = {"eevfd": e, "pulse-rbtree": rb, "pulse-bucket": bk}
            print(f"| {n} | {op} | {fmt(e, 1)} | {fmt(rb, 1)} | {fmt(bk, 1)} |")

    print("\n### Stress P7FAIL counts:", fails)
    (P9 / "summary.json").write_text(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
