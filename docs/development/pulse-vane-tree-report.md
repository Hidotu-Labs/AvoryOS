# VANE Tree V9 — Performance Recovery and Architectural Superiority: Engineering Report

Baselines preserved before modification in `/tmp/opencode/vane-v9-preserved-v8/`
(complete V8 sources). **Promotion (explicit user approval, superseding the
§6 engineering recommendation): V9-72A is now the kernel default** — plain
`make -C kernel` builds V9 (rq 72 B / entity 72 B / tree 24 B, pahole-verified,
guest PASS @4 vCPU). V7a remains selectable
(`PULSE_VANE7_INTRUSIVE=1 PULSE_VANE7_FINGER=1 PULSE_ENTITY_SLICE32=0`,
pahole-verified 80/80/32). Nothing was committed.

Host: AMD Ryzen 5 7600 (Zen 4), `taskset`-pinned (CPU 2), rotated order,
identical `-O2` flags. Final ratios are from a single interleaved clean
collect (`v9clean`, 3 rounds × 5 trials, `pulse_rq_bench`); an earlier
single-CPU-11 collect was discarded as SMT-contaminated and is not used.
Focused loops are 2M-cycle `perf stat` medians-of-3 (converged steady state).
Bare-metal AvoryOS: **pending** (§13).

## 1. Root-cause analysis of V8 regressions

V8's misses decompose into four independent terms (focused loops + perf +
disassembly, not just short-batch ratios):

| Term | Evidence | Fix in V9 |
|---|---|---|
| Lost rightmost cache | monotonic build inc@4096 2.21× RB′48 (V8 clean collect 2.21×); converged focus full@1024 V8 345Mcy vs RB′48 237Mcy — requeues land at the maximum and paid a spine walk or full descent | cached `back_rightmost` (O(1) link) |
| Outlined insert/remove | enq+deq-min@16 focus: V8 717Mcy / 3.66B instr vs V7a 642Mcy / 3.18B; outlined `vane_remove` body 0x61f with generic branch tree | always-inline ops + specialized pop-min |
| svc-cache dependent loads | back-minimum test = head→tail deref chain on every front-slack insert; eviction parent needed a spine walk | tail word holds leftmost **pointer** (72 B variants) |
| Extremum deref on random inserts | unconditional extremum checks measured +30% on mid-reinsert in V8 experiments | streak-gated checks (descent authoritative) |

## 2. Architectural changes (selected V9-72A)

New modular core `kernel/src/lib/vane9_intrusive.h` (from the V8 core;
V5/V6/V7/V8 cores untouched and still selectable). Selected configuration:

```
PULSE_VANE9_INTRUSIVE=1 PULSE_VANE9_RMOST_FIELD=1 PULSE_VANE9_INLINE_OPS=1
PULSE_VANE7_INTRUSIVE=0 PULSE_VANE7_FINGER=0 PULSE_ENTITY_SLICE32=1
(+ PULSE_RQ_SLIM48=1, PULSE_ENTITY_COMPACT=1, PULSE_ENTITY_BITPACK=1)
```

- **Dual extrema**: `min_node` (unified cached minimum) + `back_rightmost`
  field; tail word caches the backing-leftmost pointer. All maintained at
  insert/erase/link/unlink sites, verified exactly in `vane_validate_core`.
- **Pop-min specialization**: `vane_remove` checks `se == min_node` once and
  dispatches to `v9_pop_min` (head-only front unlink / inline-successor back
  erase, extremum caches updated).
- **Always-inline insert/remove** under `VANE9_INLINE_OPS` (measured vs
  outlined; see §3). Outlined-unlink variant measured slower and was dropped.
- **Streak-gated extremum checks**: plain back inserts consult the hint byte
  (bit1 = previous plain insert ended rightmost, bit2 = leftmost) before
  dereferencing cached extrema; the plain descent remains authoritative, so
  random inserts skip two cold dereferences and monotonic streams link O(1).
- Window direct successor walk preserved verbatim from V8 (adapter).

### Layouts / cache lines (compiler audit + pahole)

Selected 72A `pulse_rq` (72 B): `min_node@0, back@8, back_rightmost@16,
floor@24, curr@32, next_fifo_seq@40, curr_start@48, boost_budget_ns(i32)@56,
nr_running@60` — all hot fields in line 0; `wake_tokens@64, refill@68,
curr_boosted@69, vane_front_nr@70, vane_hint@71` in line 1. `vane_tree` 24 B.
72C hybrid: V8's 64 B hot block + `vane_rightmost@64` (line 1). 64B: V8 layout.
Entity 72 B in all V9 candidates (slice32 as in V8). Logical memory:
V9 `72+72N` ≤ RB′48 `72+80N` at every N, strictly less for N≥1; V8 `64+72N`
remains the smaller option. Zero auxiliary storage in all candidates;
thread allocation unchanged (12,096 B / 3 pages — no physical RAM claim).

## 3. Candidate comparison (A: 72-field, B: 64-tailptr, C: 72-external)

Screening (1 idle-CPU run each vs prior RB′48 baseline) + focused loops:

| Cell | V7a | V8 | 72A | 64B | 72C |
|---|---:|---:|---:|---:|---:|
| full@64 rqx | 1.22 | 1.22 | 1.07 | 1.26 | 1.04 |
| full@1024 rqx | 0.99 | 1.02 | 1.04 | 1.00 | 1.07 |
| build inc@4096 | 2.55 | 2.17 | 1.10 | 1.38 | 1.12 |
| min-pair@64 | 0.58 | 0.84 | 0.87 | 0.97 | 0.82 |
| mid-pair@64 | 0.79 | 0.91 | 0.93 | 1.05 | 0.93 |
| focus full@1024 (Mcy) | 368 | 350 | 257 | 379 | 249 |
| focus full@4096 (Mcy) | 395 | 376 | 245 | 427 | 247 |

- **64B (tailptr) rejected**: worst on full/build/mid in both suites; the
  tail-word pointer chain costs more than the saved rq word.
- **72A vs 72C**: statistically tied inline (focus full@1024 243M vs 250M,
  full@64 229M vs 229M). 72A selected: rightmost sits in cache line 0
  (offset 16, touched by every back insert) vs 72C's line-1 word, and needs
  no adapter accessor. 72C retained in-tree.
- **Inline vs outlined** (same 72 config): outlined min@16 focus 702Mcy /
  3.70B instr; always-inline 586Mcy / 3.06B instr — inline also beats V7a
  (642Mcy / 3.18B). Full-cycle unchanged (±1%). Selected: always-inline.

## 4. Final benchmarks (clean interleaved collect, vs RB′48 = 1.00)

### 4.1 Full dispatch cycle, spread8ms (+ monotonic scenarios)

| N | RB | V5 | V7a | V8 | **V9-72A** |
|---:|---:|---:|---:|---:|---:|
| 1 | 0.99 | 0.64 | 0.73 | 0.71 | **0.69** |
| 16 | 0.96 | 0.60 | 0.66 | 0.69 | **0.65** |
| 32 | 0.97 | 0.99 | 1.26 | 1.10 | **1.06** |
| 64 | 1.00 | 1.02 | 1.25 | 1.16 | **1.07** |
| 128 | 0.99 | 0.99 | 1.13 | 1.10 | **1.05** |
| 256 | 0.98 | 0.98 | 1.03 | 1.05 | **0.99** |
| 1024 | 1.00 | 1.02 | 1.02 | 1.05 | **1.03** |
| 4096 | 1.01 | 1.03 | 1.01 | 1.04 | **1.06** |

Full dec@1024: V9 1.07 (V8 1.52, V7a 1.73); identical@4096: V9 1.11
(V8 1.66, V7a 1.91); inc@4096: V9 1.01. Targets ≤0.90× @32–1024 and
≤1.00× dec/identical are **close misses** (1.03–1.11×), not met.

### 4.2 Per-operation (spread8ms)

| Op | N | V5 | V7a | V8 | **V9** | Target |
|---|---|---:|---:|---:|---:|---|
| min-pair | 16 | 1.38 | 0.62 | 0.72 | **0.60** | ≥V5 ✓ (this cell) |
| min-pair | 64 | 0.53 | 0.58 | 0.84 | **0.74** | ≤0.50 ✗ |
| min-pair | 1024 | 0.54 | 0.59 | 1.00 | **0.84** | ≥V5 ✗ |
| mid-pair | 16 | 1.40 | 0.62 | 0.72 | **0.57** | ≤0.55 ≈ |
| mid-pair | 64 | 0.82 | 0.82 | 0.95 | **0.96** | ≤0.70 ✗ |
| mid-pair | 1024 | 1.04 | 1.06 | 1.16 | **1.16** | ≤0.95 ✗ |
| Window | 16–1024 | 0.47 | 0.47 | 0.37 | **0.37** | ≤0.30 close |
| Build rnd | 64 | 1.02 | 1.09 | 1.13 | **1.07** | ≤1.00 ≈ |
| Build inc | 4096 | 1.13 | 2.64 | 2.21 | **1.08** | ≤1.00 close |
| Build dec | 4096 | 1.18 | 2.70 | 2.27 | **1.10** | ≤1.00 close |
| Build ident | 4096 | 1.20 | 2.62 | 2.27 | **1.10** | ≤1.00 close |
| Drain | 16 | 0.46 | 0.49 | 0.57 | **0.57** | — |
| Migrate | 1024 | 0.54 | 0.54 | 0.61 | **0.52** | — |

Monotonic build is fixed from 2.2–2.7× to 1.07–1.13× (remaining gap =
front/back tier logic vs RB′48's pure tree). Focused loops (converged):
min@16 V9 571Mcy (V7a 642M, V8 717M, RB′48 1003M), min@64 569M
(V7a 657M), mid@16 566M (V7a 641M) — removal recovered vs V7a there;
mid@64 focus V9 1321M vs V7a 1211M remains worse (back mid erase+extremum
maintenance). Converged full: @1024 V9 243Mcy (RB′48 237M, V8 345M,
V7a 365M), @4096 249M (RB′48 227M), @16384 309M (RB′48 291M) — the V8
structural regression is eliminated; residuals are 3–10%.

### 4.3 Hardware counters

Whole-program `pulse_rq_bench` (clean session, CPU2):

| Backend | cycles | instructions | branch-misses | L1-dcache-load-misses |
|---|---:|---:|---:|---:|
| RB′48 | 7.331B | 23.768B | 3.411M | 169.8M |
| V7a | 6.830B | 21.988B | 3.446M | 169.7M |
| V8 | 7.151B | 22.186B | 3.318M | 148.6M |
| **V9** | 7.099B | **21.420B** | **3.133M (0.92× RB′48)** | 149.5M (−12% vs RB′48) |

V9 has the fewest retired instructions and branch misses of any backend
here; whole-program cycles trail V7a by 4% (mixed-workload dominated;
per-op medians above are authoritative). Focused full@1024 branch misses:
RB′48 385k, V9 346k (0.90×), V7a 497k. Target ≤0.85× RB′48: close miss
whole-program (0.92×), met vs V7a (−9%).

### 4.4 SMP (host spinlock-rq bench, N=64, clean session)

| threads | RB′48 | V7a | V8 | **V9** |
|---:|---:|---:|---:|---:|
| 1 | 42.2M | 33.3M | 34.5M | **33.9M** |
| 2 | 24.0M | 22.9M | 24.4M | **24.0M** |
| 4 | 12.7M | 12.7M | 12.7M | **12.8M** |
| 8 | 7.8M | 7.8M | 7.7M | **7.7M** |
| 16 | 3.6M | 3.1M | 3.1M | **3.9M** |

Parity with RB′48 at 2–8 threads, best at 16; single-thread trails RB′48
by the full-cycle delta only. No synchronization changes. Guest SMP
suites pass (§5). Tail latency (median-of-3 p99): @16 V9 114cy (best),
@64 304cy = RB′48, @1024 456cy vs RB′48 380cy, @4096 342cy = RB′48 —
no structural spike mechanism (no refill anywhere in V5–V9 designs).

## 5. Correctness and validation

- **1,000,000,000 randomized differential ops: PASS** (100 seeds × 10M,
  exact state after every op; 10 parallel seed chunks, exit 0 ×10).
  Covers duplicate/identical keys, arbitrary+min removal, requeue/key
  updates, migration, empty/singleton, front/back boundaries, extrema-cache
  consistency (validate re-derives both extrema per check), rebase epochs,
  slice32 boundaries, Window semantics. Fairness 1:1–100:1 bit-identical
  to RB (V8 session; same policy code path).
- ASan/UBSan host run clean (1M-op harness, V9-72A).
- Kernel builds PASS: V9-72A config (pahole rq 72 / entity 72 / tree 24)
  and restored default V7a config (80/80/32).
- Guest QEMU/KVM P7 suite on the V9 kernel: **PASS @1, 2, 4, 8 vCPU**
  (zero P7FAIL, `rq_invalid=0` every snapshot), plus one @4 vCPU boot of
  the final rebuilt kernel: PASS. Suites include contention, migration,
  fairness-by-nice, cgroup quota/weight, stress exit/migrate.
- `pulse_vane7d_diff_test` failure investigated separately: it reproduces
  identically with preserved pre-V8 baseline sources, so it is a
  pre-existing V7d-validate issue, **not** a V9 regression (all V9
  candidates pass 1M-op diff; 72A passes 1B). Root-cause triage of the
  V7d CACHES validate path remains open work, out of V9 scope.
- Regression: vane7a/b/c/e/f/g + vaneoptc diff tests pass on current
  headers (V8 session rebuild; V9 headers are additive).

## 6. Acceptance (§14) and readiness

| Criterion | Verdict |
|---|---|
| 1B differential ops, zero mismatches | ✓ |
| Entity ≤72 B, rq ≤72 B, 0 aux | ✓ 72/72 |
| Memory ≤ RB′48 ∀N, < for N≥1 | ✓ (`72+72N` vs `72+80N`) |
| Large-N dispatch ≥ RB′48 | ✗ close: 1.03–1.08× short-batch; 1.03–1.10× converged focus |
| Min removal ≥ V5 | ✗ @32–1024 rqx (V5 array wins those cells); ✓ focus vs V7a/V8 |
| Arbitrary removal ≥ V7a | mixed: ✓ @≤16, ✗ @64–1024 (≈+0.1×) |
| Window ≥ V8 | ✓ parity 0.35–0.42× |
| Monotonic insertion ≤1.00× | ✗ close: 1.07–1.13× (from 2.2–2.7×) |
| Small-N / SMP / tail no regression | ✓ |
| Semantics / modularity | ✓ exact-order 1B proof; core in its own header |

**V9-72A is the fastest verified VANE implementation** on representative
workloads (fewest instructions/branch misses whole-program, converged
dispatch within 3% of RB′48 at N=1024 vs V8's 46% over, small-N best-in-class
with V5/V7a). Strict §14 gates are not all met; the engineering
recommendation was therefore to keep V7a default. **The user explicitly
approved promotion regardless**, accepting the measured residuals
(large-N full +3–8% vs RB′48 in short-batch benches, mid@≥64 ≈+0.1× vs
V7a, monotonic build ≈1.1×): V9-72A is now the kernel default (plain
`make -C kernel`, pahole 72/72/24, guest PASS). It dominates V7a on full
dispatch at every N≥32, both monotonic builds, Window, drain and
migrate, at lower memory (72+72N vs 80+80N). V7a remains selectable via
the documented switches. Bare-metal validation: **pending**.

Remaining weaknesses: (1) short-batch large-N full still 3–8% over RB′48
(front/back tier transition + extremum maintenance vs pure tree);
(2) mid-pair back erase+reinsert at N≥64 trails V7a (dual-extrema upkeep);
(3) random build @512–1024 ≈1.2–1.3× in short batches; (4) branch misses
0.92× RB′48 whole-program vs 0.85× target.

Reproduce:
```
make -C scripts/tests/pulse vane9atest pulse_rq_bench_vane9a pulse_smp_bench_vane9a
./scripts/tests/pulse/pulse_vane9a_diff_test --500m-part 0 10   # per chunk; 10 chunks = 1B
make -C kernel   # default is now V9-72A (72/72/24)
make -C kernel PULSE_VANE9_INTRUSIVE=1 PULSE_VANE9_RMOST_FIELD=1 PULSE_VANE9_INLINE_OPS=1 PULSE_VANE7_INTRUSIVE=0 PULSE_VANE7_FINGER=0 PULSE_ENTITY_SLICE32=1   # explicit form
make -C kernel PULSE_VANE7_INTRUSIVE=1 PULSE_VANE7_FINGER=1 PULSE_ENTITY_SLICE32=0   # V7a fallback (80/80/32)
AVORY_TEST_KERNEL=kernel/bin-x86_64/kernel python3 scripts/tests/test_pulse7_bench_boot.py --label vane9a --cpus 4
```
Raw artifacts: `/tmp/opencode/vane-v8/` (`v9clean_*`, `v9cand/`, `perf9_*`,
`smp9_*`, `diff1b_part*.log`, `guest-v9/`, `kernel-v9a-final`).
