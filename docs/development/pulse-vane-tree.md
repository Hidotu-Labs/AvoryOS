# PULSE VANE Tree — Engineering Report

Experimental exact-order runqueue backend for the PULSE scheduler
(`PULSE_RQ_BACKEND=vane`), designed, implemented, differentially validated
and benchmarked against the original PULSE RB-Tree backend.

**Default backend is unchanged** (`rbtree`). VANE is selectable and
experimental; this report recommends **not** promoting it to default yet
(see §14).

## 0. Scope, branch and configuration verification

- Branch: `Rewrite` @ `3f8c496e` (clean tree at audit start).
- Kernel build config verified in `kernel/GNUmakefile`:
  `SCHED_POLICY_BACKEND ?= pulse`, `PULSE_RQ_BACKEND ?= rbtree`,
  `PULSE_WINDOW ?= 1`, `SCHED_HRTICK ?= 0`. Selecting a backend sets
  exactly one of `PULSE_RQ_BACKEND_{RBTREE,BUCKET,VANE}`; a
  `SCHED_POLICY_STAMP` dependency rebuilds all native objects when the
  backend/window/hrtick selection changes.
- Host: AMD Ryzen 5 7600 (6c/12t), TSC ≈ 3.79 GHz, Linux host, `cc -O2`.
  Guest: QEMU/KVM (`-cpu host`), AvoryOS test harness
  (`scripts/tests/test_pulse7_bench_boot.py`, `boot_probe.run_probe`).

### 0.1 Pre-existing host-harness bug found and fixed (affects all baselines)

The host pulse tests were silently no-oping every enqueue:
`scripts/tests/pulse/Makefile` put `-Ishims` **after** `-Ikernel/include`,
so `<ascension/lib/kernel_address.h>` resolved to the real kernel header
(`KERNEL_ADDRESS_MIN=0xFFFF800000000000`) and `pulse_ptr_sane()` rejected
all host heap entities. Symptoms at audit time: `pulse_diff_test` abort
(`nice+19` runtime 0), `pulse_kern_test` abort, `pulse_bench` segfault —
all pre-existing on the clean tree. Fix: shims first
(`KERN_CFLAGS := -Ishims $(CFLAGS)`). After the fix, all pre-existing
host tests pass on all backends. **All numbers below use the fixed
harness**; any earlier PULSE host numbers produced with the broken
include order measured mostly no-op enqueues and should be discarded.

The "original RB-Tree baseline" below was built from a clean
`git worktree` of HEAD (`/tmp/opencode/orig`) with the shim fix applied
manually, so RB-opt changes in the working tree do not contaminate it.

## 1. Audit of the existing RB-Tree backend (Phase 0)

Files audited in full: `kernel/src/sched/pulse/pulse.c` (1118 lines),
`kernel/include/ascension/sched/pulse.h`, `sched_policy.h`,
`kernel/src/lib/rbtree.{h,c}`, `kernel/src/sched/core/sched.c` dispatch
paths, `scripts/tests/pulse/*` (bench/diff/kern/sim), RAVE tree
(`kernel/src/lib/rave_tree.{h,c}`, `docs/architecture/rave-tree.md`).

Measured/verified cost model of the original backend:

| Function | Original behaviour | Cost |
|---|---|---|
| `pulse_cmp_entity` | inline `(service, fifo_seq)` compare | ~2 branches, entities' keys in same cache line as `rb_node` |
| `pulse_insert_tree` | root-to-leaf descent + `rb_link_node` + `rb_insert_color` | O(log N) dependent loads; rotations/recolour amortized O(1) |
| `pulse_enqueue_entity` | fifo assign, optional dirty-node clear, insert, `nr++/on_rq/tokens`, floor update | insert-dominated |
| `pulse_dequeue_entity` | cached-leftmost successor, `rb_erase`, node clear | O(log N) |
| `pulse_update_curr` | accounting only; curr is **outside** the tree | O(1) (+ floor O(1)) |
| `pulse_prepare_requeue` / `pulse_put_prev_entity` | token clear / quantum reset; floor deliberately **not** advanced while prev is transiently absent | O(1) |
| `pulse_select_candidate` | early-outs (no tokens / low budget / min itself tokened), else up to `PULSE_LOOKAHEAD_K=4` `rb_next` successors within `PULSE_WINDOW_NS` | O(1) common, O(K·tree-step) windowed |
| `pulse_pick_next_entity` / `pulse_peek_next_entity` | cached `rb_leftmost` + select | O(1) / O(K steps) |
| `pulse_set_next_entity` | boosted check vs leftmost, token clear, dequeue, curr install, floor update | O(log N) dequeue |
| `pulse_maybe_rebase` | uniform subtract; rebuild only if clamping occurred | O(N) rare |
| `pulse_migrate_queued` | dequeue from src, service rebased to dst floor+debt (caller re-enqueues) | O(log N) |
| iteration/validate | `rb_first`/`rb_next` walk | O(N), ~10 cy/entity at N≤256 |

Scheduler core path (`sched_schedule`): `pick` → affinity/cgroup/dead
filtering loop (dequeues rejected candidates, re-enqueues throttled ones
after the loop) → `dispatch` (`set_next`). **Pick and set_next cannot be
fused**: filtering happens between them.

### 1.1 Existing optimizations already present (kept, not reinvented)

- Cached `rb_leftmost`: O(1) minimum, peek/pick and floor update.
- `wake_tokens` counter (Phase 8D): Window successor traversal skipped
  entirely when no queued entity can be boosted.
- `pulse_update_curr` nice-0 slice-restore skip and exact 1:4 budget
  refill remainder.
- Enqueue dirty-node clear was already conditional (see §2 for why it
  was still redundant).
- Bucket backend already had a promote-skip (Phase 8B); yield bypass was
  already removed for fairness (Phase 8A) — VANE preserves both lessons.

### 1.2 Candidate bottlenecks: verdicts after measurement

| Hypothesis | Verdict |
|---|---|
| Root-to-leaf traversal on every insert | **Confirmed, dominant at N≥64**: enq/deq pair 32 cy (N=1) → 51 cy (N=1024); full cycle 56 → 230 cy |
| Pointer chasing / dependent loads | Confirmed structurally (each tree level is a dependent load), but host-bench entities are a contiguous heap array, which flatters RB vs scattered kernel thread structs — treat host RB numbers as a *lower bound* on RB cost |
| Branch misprediction in traversal | Whole-program `perf`: RB 1.58M branch misses vs VANE 1.88M (VANE *higher* — see §10); not the RB bottleneck at these sizes |
| Rotations/recolouring | Amortized O(1); included in measured insert/erase cost, not separately dominant |
| Cache-line utilisation of `rb_node` | `rb_node` (24 B) + `service/fifo_seq` share the entity's first cache line — already good; `sizeof(pulse_entity)=104 B` |
| Redundant node init/clear | **Confirmed redundant** (§2) |
| Minimum removal / successor traversal | Leftmost is cached (O(1) identity); successor `rb_next` for Window measured ≈8 cy extra per pick (`pick_window` 17–18 cy vs plain pick 5–6 cy) |
| Repeated dequeue/enqueue in dispatch | Confirmed: full cycle ≈ pick + erase + insert + accounting; this is the operation VANE targets |
| Window candidate traversal | Confirmed measurable, fixed by front-residency (§4) |
| Lock hold duration | Not measured directly (host is lock-free); guest `rq_contention` proxy improved (§11) |
| Rebase/rebuild | O(N) but threshold is near `UINT64_MAX`; not a hot cost |
| Small-runqueue overhead | **Confirmed**: at N≤16 the RB fixed costs (descent setup, insert_color call, erase fixup) dominate; array front wins full-cycle there |
| Memory per entity/CPU | RB entity 104 B (shared), rq 96 B; Bucket rq 1128 B — see §5 |

## 2. Phase 2 — optimized RB-Tree variant (shipped in RB backend)

Evaluated independently, host-measured vs original RB (same harness):

1. **Cached rightmost + leftmost/rightmost fast paths** in
   `pulse_insert_tree` (and in VANE's backing insert): if the new key
   exceeds the cached maximum (resp. is below the cached minimum), the
   cached extreme node's outer child is NULL by definition, so the
   descent is O(1). Rightmost is maintained on erase
   (`rb_prev` before `rb_erase`) and on rebase rebuild; validate checks
   `rb_last == rb_rightmost`. Effect: enq/deq pair at N=64 46→37 cy;
   full cycle N=16 97→87 cy; roughly neutral elsewhere.
2. **Redundant dirty-node clear removed** from `pulse_enqueue_entity`.
   Proof: `rb_link_node()` (`kernel/src/lib/rbtree.h:57-63`)
   unconditionally writes `__rb_parent_color`, `rb_left`, `rb_right`
   before `rb_insert_color()` reads them, every insert goes through
   `pulse_insert_tree` → `rb_link_node`, and dequeue already clears the
   node. The conditional clear was dead work.
3. **Empty/singleton**: already O(1) (zero-iteration descent); no change.
4. **Finger search**: not shipped in RB — VANE's front buffer is the
   finger (see §3); a standalone RB finger would need parent-stack
   bookkeeping for little gain once the front exists.
5. **Field ordering**: `rb_node` must stay first — imported LinuxKPI code
   shares this exact layout (`rbtree.h` comment). No change possible.
6. **Combined pick+dispatch**: rejected — `sched_schedule` must filter
   candidates (affinity/cgroup/dead) between pick and set_next.

RB-opt is a modest, safe improvement and is kept in the default RB
backend. It does not change any scheduling decision (differential tests
in §8 run against it as reference).

## 3. Phase 3 — candidate architectures

| Candidate | Assessment |
|---|---|
| **A. Small sorted inline array + exact fallback tree** | **Selected in substance**: the whole queue is a sorted pointer array while N ≤ cap; beyond cap an exact RB backing tree holds the rest. Simplest structure that wins at desktop N=1…16 |
| B. Cache-conscious multiway tree, packed keys/leaves | Rejected: splits/merges and bitmap occupancy add hot-path complexity; packed-key entries measured *slower* (§4.2) |
| **C. Exact ordered front buffer (smallest K) + ordered backing** | **Selected**: PULSE needs min + ≤4 successors hot; front residency makes Window O(K) pointer reads. Combined with A (front == whole queue when N ≤ K) |
| D. RAVE-inspired adaptive multiway with occupancy bitmaps | Rejected: RAVE allocates nodes (forbidden under rq lock / hot path), and bitmap slot allocation does **not** give exact ordered insertion in O(1) — order still needs search/shift. Its occupancy/cooldown ideas survive only as the lazy-refill watermark |
| E. Circular-buffer front (head index, no min-removal shift) | Considered, not implemented: saves the ≤15-pointer min-removal shift but complicates every index computation; measured shifts are not the dominant term at cap=16 (boundary RB ops are) |

### 3.1 Selected VANE design

- **Front buffer**: `PULSE_VANE_FRONT_CAP = 16` entity pointers (8 B
  each, 128 B) in `struct pulse_rq`, strictly sorted by
  `(service, fifo_seq)`. Keys are read through the pointer (front
  entities are the recently dispatched/woken ones — warm lines).
- **Backing tree**: exact RB tree (reusing `rb_node`, leftmost+rightmost
  cached) for all entities beyond the front.
- **Insert**: front has slack and key precedes backing minimum → sorted
  front insert (min/append fast paths, else binary search + shift);
  front full and key < front maximum → front insert + evict front
  maximum to backing; otherwise backing insert (rightmost/leftmost fast
  paths). No allocation ever; backing nodes are embedded in entities,
  so there is **no storage-exhaustion case and no task-count limit**
  (validated to N=4096).
- **Remove**: front scan (pointer compare, front[0] hit for dispatch) +
  shift; lazy batch refill below (see hysteresis); else backing erase.
- **Refill hysteresis**: when a front removal drops `front_nr` below
  `PULSE_VANE_REFILL_AT = CAP/2`, promote backing minima in a batch
  until the front is full again. Between refills the front has slack,
  so requeues landing between front-max and backing-min append to the
  front with no RB eviction. The watermark (8) stays above
  `PULSE_LOOKAHEAD_K` (4), keeping Window successors front-resident.
- **Min/pick/peek**: `front[0]` (or backing leftmost if front empty).
  Window successors walk front pointers, then fall through to backing
  `rb_next`. Exact same candidate rules, limits and budget/token gates
  as RB (shared `pulse_select_candidate` policy).
- **Iteration**: front pointers in order, then backing in-order.
- **Rebase**: uniform shift updates both tiers; if clamping can
  reorder, all queued entities are detached onto an `rb_right`-threaded
  list (no stack array, no allocation) and re-inserted exactly.
- **Floor**: O(1) from front[0]/backing-leftmost + curr, identical rule
  to RB (and the same "never advance while prev is transiently absent"
  contract in `pulse_put_prev_entity`).

### 3.2 Variants measured and rejected

- **Packed-key entries** `(service, fifo, ptr)` = 24 B: enq/deq pair at
  N=16 was 60 cy vs 51 cy pointer-only; full cycle N=64 172 vs 151 cy.
  Shifting 24 B entries costs more than the saved dereferences at
  desktop sizes. Pointer-only also removes any mirrored-key invariant.
- **Cap sweep** (pointer-only, lazy refill): cap=8 spiked at N=16
  (refill churn, watermark 4 ≤ K); cap=32 lost on shift/refill costs at
  N≥8. **Cap=16 selected.**
- **Immediate refill** (refill on every front removal): full cycle
  N=64 151 cy vs lazy 157–166 cy in one sweep — within noise; lazy
  additionally avoids eviction RB ops for between-boundary requeues
  and bounds refill work per removal to one batch per watermark
  crossing. Lazy kept for the hysteresis property.
- **`__builtin_memmove` shifts**: faster on host for large shifts but
  slower for the common small shifts (call overhead), and the
  memmove-built guest kernel corrupted runqueues under QEMU
  (`rq_valid=0`, a spinning net-worker hogging CPU0 at ~0.3% duty for
  the probe thread) while the manual-loop build is clean at 1/2/4/8
  vCPUs. Suspected cause: freestanding `rep movsb` inlining interacting
  with DF state (the kernel's own `memmove` comment documents exactly
  this hazard class). Manual pointer loops are shipped; they also win
  the host measurements at cap=16. The memmove guest binary was
  discarded; all guest results below use the loop build.

## 4. Layout, memory and complexity

| Backend | `sizeof(pulse_entity)` | `sizeof(pulse_rq)` | Per-entity extra |
|---|---|---|---|
| RB (orig) | 104 B | 88 B | — (rb_node embedded) |
| RB (opt, shipped) | 104 B | 96 B | — |
| Bucket | 104 B | 1128 B | — |
| **VANE** | **104 B** | **232 B** | **none** (rb_node reused for backing) |
| EEVDF | 96 B | 64 B | — |

VANE rq overhead vs RB-opt: +136 B/CPU (16 B front header/trees +
128 B front pointers, partly absorbed by existing fields). Idle/small
queues still touch only the first cache lines of the front.

Complexity (N = queued, F = front size ≤16, B = backing size):

| Operation | RB | VANE |
|---|---|---|
| min / peek (no window token) | O(1) | O(1) |
| pick with Window | O(K) `rb_next` steps | O(K) pointer steps (+backing `rb_next` only past front) |
| enqueue | O(log N) | O(F) worst shift, O(1) append/min-only fast paths; O(log B) if spilled to backing; eviction O(log B) extra when front full |
| dequeue (arbitrary) | O(log N) | front: O(F) scan+shift; backing: O(log B); batch refill amortized O(log B) per promoted entity |
| dequeue-min (dispatch) | O(log N) | O(F) shift, or O(1) when front has 1 entry; refill amortized |
| iteration | O(N) | O(N), cheaper constant in front |
| migrate | dequeue+enqueue | same, on respective tiers |
| rebase | O(N), rebuild O(N log N) if clamped | O(N), rebuild O(N log N) if clamped |
| worst case | O(log N) | enqueue/dequeue O(F + log B); adversarial boundary churn can add one backing insert+erase per op (same order as RB, larger constant) |

No floating point, no SIMD, no allocation, no unbounded stack
(rebase rebuild uses an entity-threaded list), RB rotations only in
the backing tree beyond the front.

### 4.1 Correctness invariants (VANE)

1. Front strictly increasing by `(service, fifo_seq)`; no duplicates.
2. Every front key < every backing key.
3. Backing non-empty ⇒ `front_nr ≥ PULSE_VANE_REFILL_AT`.
4. Backing leftmost/rightmost caches equal `rb_first`/`rb_last`.
5. `front_nr + backing_count == nr_running`; curr is in neither tier.
6. Queued `(service, fifo_seq)` never mutate in place. Audit evidence:
   every in-kernel writer of `se->service` either runs on curr
   (`pulse_update_curr`), runs pre-enqueue (wake/place/migrate/critical
   paths dequeue first — verified at all `sched.c` call sites:
   `sched_update_priority`, `sched_set_slice`, weight syncs, steal and
   affinity-eviction migrations all dequeue before mutating), or is
   rebase (handled explicitly). `pulse_validate_rq` checks 1–5.

## 5. What was *not* changed

PULSE policy is byte-for-byte the same code path for all backends:
Window/`PULSE_LOOKAHEAD_K`, wake tokens, boost budget, weighted
fairness, virtual service, FIFO sequencing, remaining-quantum and yield
semantics, floor/rebase rules, migration, cgroup weights/quotas
(front/back-agnostic), preemption, HRTICK, affinity, SMP locking
contracts. The running entity remains outside the ordered structure;
no in-place requeue shortcut was introduced.

## 6. Correctness validation (Phase 5)

- **Differential harness** (`pulse_diff_test`, extended): identical
  deterministic traces replayed on RB-reference and VANE (and Bucket),
  compared **after every operation** on both CPUs: selected/curr
  identity, exact peek, full ordered-iteration hash (order-sensitive,
  includes service+fifo), `nr_running`, membership (`on_rq`), per-entity
  `service`/`fifo_seq`/runtime, floor, rebase count, boost budget.
  Operations: ticks (account+requeue/yield), wake/enqueue, block,
  migrate, reweight (nice), critical enter/exit, forced rebase.
  **Result: 4 seeds × 250,000 steps = 1,000,000 randomized ops, zero
  mismatches.** Pre-existing Bucket tests in the same binary also pass
  (Bucket is approximate: peek within 262,144 ns, observed max floor
  divergence vs RB 11,802,471 ns over its randomized trace — by design).
- **Structural/adversarial** (`pulse_vane_test`, model-checked sorted
  order after ops): empty/singleton, identical services (fifo
  tie-break), strictly increasing/decreasing, alternating min/max,
  100k random insert/remove churn at N≤200 with periodic full model
  checks (refill/eviction/boundary churn), Window K-boundary (token on
  successor #4 boosts, #5 does not), service-limit boundary, burst and
  budget gating, rebase uniform + white-box clamped rebuild, N=4096
  insert/validate/reverse-remove, migrate/wake/yield smoke. All pass.
- **Kernel unit tests** (`pulse_kern_test` compiled per-backend): all
  pass for RB, Bucket and VANE (note: these previously aborted on the
  §0.1 harness bug; they pass on the clean tree after the shim fix).
- **Sanitizers**: ASan+UBSan host builds of `pulse_vane_test` and the
  full 1M-op `pulse_diff_test` — clean, zero reports.
- **Fairness ratios** (`pulse_fair_ratio`, host simulation on real
  `pulse.c`, 20k×250 µs slices): RB and VANE produce *identical*
  achieved ratios — 1:1 1.0000, 2:1 1.9999, 4:1 4.0000, 10:1 9.9951,
  100:1 99.5025 (err ≤0.5%). Bucket differs only at 4:1 (3.9988).

## 7. Host benchmark methodology

Interleaved runs (orig → RB-opt → Bucket → VANE, ×3 rounds), identical
`-O2` flags/seeds per binary family. Primary tool:
`pulse7_host_bench` (batch-timed cycles/op, median of 7 trials × 3
runs = 21 samples/cell; `spread8ms` = services spread over 8 ms so the
queue is neither trivially ordered nor bucket-overflowing).
Auxiliary: new `pulse_rq_bench` (build/drain/iterate/migrate/mid-remove/
window-pick/peek, N∈{0…4096}, inc/dec/spread scenarios, insertion-rank
distribution) and `pulse_bench` single-op `rdtscp` percentiles
(quantised in ~38-cycle steps; includes measurement overhead — treat
ratios, not absolutes). Caveats: bench-populate clamps services below
the running floor-min (inherited from pulse7; identical trace for RB
and VANE, noted because it also makes many entities tie near the
floor); host entities are contiguous heap objects (flatters RB
pointer-chasing vs kernel thread structs); host ≠ guest ≠ bare metal.

## 8. Host results — pulse7 (primary, cycles/op, median)

Baseline = original RB-Tree (1.00×). Lower is better.

### spread8ms

| N | pick orig→VANE | enq+deq pair orig→VANE | full cycle orig→RB-opt→Bucket→VANE |
|---|---|---|---|
| 1 | 6→3 (0.50×) | 32→21 (0.65×) | 56→63→54→**48 (0.86×)** |
| 2 | 6→3 (0.50×) | 32→25 (0.77×) | 62→63→62→53 (0.85×) |
| 4 | 6→3 (0.50×) | 36→29 (0.81×) | 75→75→61→56 (0.74×) |
| 8 | 6→3 (0.50×) | 37→40 (1.08×) | 86→80→63→58 (0.67×) |
| 16 | 6→3 (0.50×) | 41→46 (1.11×) | 97→87→60→62 (0.64×) |
| 64 | 6→4 (0.58×) | 44→50 (1.15×) | 138→131→58→157 (1.14×) |
| 256 | 6→3 (0.50×) | 47→58 (1.22×) | 204→209→56→247 (1.21×) |
| 1024 | 6→3 (0.50×) | 51→59 (1.16×) | 230→227→55→256 (1.12×) |

`update_curr` is backend-independent (~1.00× everywhere, as expected).
EEVDF for reference (same binary): full cycle 58 cy @N=1 → 370 cy
@N=1024; pick 5→58 cy (eligibility scan grows with N).

### spread200ms (Bucket overflow territory)

Full cycle VANE/orig: 0.94× @64, 1.39× @256, 1.36× @1024.
Enq+deq pair: 1.08× / 1.19× / 1.11×. Bucket remains fastest here but
is approximate (its `pick` can return a non-minimum by up to a bucket
width; see §6 floor divergence).

### Window ablation

With Window off, pick is 3 cy (orig RB) vs 4 cy (VANE) — the Window-on
pick advantage (0.50×) is the cached-leftmost/front[0] vs
`rb_leftmost` deref difference plus token early-outs in both. Full
cycle win0 ≈ win1 for both backends at these token-free traces,
confirming the Window path itself is not the differentiator; the
front/back structure is.

## 9. Host results — extended bench (rqx, spread8ms, VANE vs RB-opt)

| Op | N=1 | N=8 | N=16 | N=32 | N=64 | N=256 | N=1024 | N=4096 |
|---|---|---|---|---|---|---|---|---|
| build/enq | 0.88× | 0.93× | 0.95× | 1.10× | 1.07× | 1.15× | 1.08× | 1.11× |
| drain/deq | 0.88× | **0.57×** | **0.59×** | 0.92× | 1.05× | 1.21× | 1.23× | 1.26× |
| iterate/ent | 1.00× | 0.60× | 0.60× | 0.80× | 1.00× | 1.11× | 1.00× | 1.09× |
| migrate pair | 0.65× | 0.86× | 0.90× | 0.77× | 0.74× | 0.72× | 0.73× | 1.02× |
| pick (Window token) | 1.25× | 0.56× | 0.56× | 0.59× | 0.53× | 0.50× | 0.56× | 0.53× |
| peek | 0.80× | 0.67× | 0.67× | 0.67× | 0.80× | 0.67× | 0.80× | 0.67× |
| enq+deq **mid** entity | 0.54× | 1.14× | 1.18× | **1.65×** | 0.98× | 1.18× | 1.31× | 1.16× |
| enq+deq **min** entity | 0.54× | 1.17× | 1.18× | 1.00× | 0.94× | 0.94× | 1.00× | 1.21× |

Insertion-rank distribution (spread8ms, intended services): overwhelmingly
mid-queue at large N (e.g. N=1024: 4 at-min, 7 at-max, 1013 mid), so
append/min fast paths are *not* what wins at scale — binary search +
small shifts are. At N≤16 most inserts land on the front half.

Single-op percentiles (`pulse_bench`, rdtscp-inclusive, ~38 cy quantum):
full-cycle p50 VANE 76 cy @N≤16 vs RB 114 cy; p99 at N=1024: VANE 608 cy
vs RB 380 cy vs Bucket 114 cy — the VANE p99 tail at large N is the
batch-refill spike (§12), invisible in batch medians.

Whole-program `perf stat` on `pulse_rq_bench` (1 run each, dominated by
the common populate/init work — treat as directional): cycles
RB 3.224e9 / VANE 3.122e9 (−3.2%) / Bucket 2.524e9; instructions
10.00e9 / 9.73e9 (−2.7%) / 8.40e9; branch-misses 1.58M / **1.88M (+19%)** /
0.67M; L1d load misses ≈equal (112.7M / 113.5M / 115.8M); LLC event not
supported by this PMU config. VANE does slightly less work but
mispredicts more (data-dependent binary-search/shift branches).

## 10. Guest / QEMU results (Phase 6)

Full existing suite `test_pulse7_bench_boot.py` (P7 bench: cpu-bound,
pipe/futex/yield ping-pong, wake latency, SMP scaling, compile-like,
mixed interactive, create/fork, migration, rq contention, sleep/idle,
nice fairness, cgroup quota+weight, exit/migration stress with
`/proc/sched_debug` rq-validity checks) at **4 vCPUs**, RB-opt kernel
vs VANE kernel (loop build): **both PASS, zero `P7FAIL`, `rq_valid=0`
everywhere (`final_rq.rq_invalid=0`, stress pre/post invalid=0, floor
monotonic)**. Medians RB → VANE:

| Bench | RB | VANE | Note |
|---|---|---|---|
| cpu_bound wall | 130.1 ms | 129.9 ms | parity (pure compute) |
| pipe pingpong µs/rtt | 0.948 | 0.893 | −6% |
| futex pingpong µs/rtt | 0.685 | 0.656 | −4% |
| yield switch | 0.160 µs | 0.156 µs | parity |
| wake latency p50 / p99 | 0.332 / 0.392 µs | 0.332 / 0.573 µs | p99 worse (single boot, noisy) |
| rq_contention ops/s (16 thr, 1 CPU) | 78.8M | 96.5M | **+22%** |
| mixed_interactive p50 | 7.41 µs | 12.36 µs | worse (single boot, KVM noise; treat as unresolved) |
| migration_self µs/setaffinity | 7.59 | 6.78 | −11% |
| create_join / fork_wait | 8.06 / 3.37 ms | 7.95 / 3.24 ms | parity/slightly better |
| compile_like (4 workers) | 44.1 ms | 41.7 ms | −5% |
| fairness nice0:nice10 ratio (ideal 9.31) | 9.527 (err 2.34%) | 9.346 (err 0.40%) | VANE closer |
| cgroup weight 400:100 (ideal 4) | 3.963 | 3.982 | parity |
| smp_scale 4 workers | 140.6 ms | 135.3 ms | −4% |

Additional guest validation with a minimal probe (loop timing +
yield + sleep accuracy + `/proc/sched_debug`): **VANE passes at
1, 2, 4 and 8 vCPUs** (`rq_valid=1` on all CPUs, loop wall ≈ cpu time,
no duty-cycle pathology). The earlier memmove-built VANE kernel failed
exactly here (net-worker hogging CPU0, `rq_valid=0` on CPU0/1,
probe thread at ~0.3% duty cycle) and was discarded (§3.2).

Not executed: bare-metal runs (none available), desktop GUI
responsiveness under QEMU (only the headless probe suite above),
per-CPU runnable-count distribution under a real desktop workload
(guest `rq_contention` with 16 threads on 1 CPU is the closest proxy),
LLC counters (unsupported event). QEMU numbers must not be read as
bare-metal performance.

## 11. Regressions and limitations (not hidden)

1. **Arbitrary-position enq+deq at N=8…32 is slower than RB**
   (1.08–1.65×, mid-entity worst at N=32). Two array shifts + scan beat
   one RB erase+insert only at very small N. Migrating/blocking
   mid-queue entities pay this; dispatch-cycle (min-out, prev-in) does
   not, which is why full-cycle still wins ≤16.
2. **N≥64 full cycle is 1.12–1.39× slower than orig RB** (spread200ms
   worst). Boundary crossings pay front shift + backing RB op where
   plain RB pays one RB op. Cap=16 limits but does not eliminate this.
3. **Batch-refill latency spikes**: crossing the watermark promotes up
   to 9 backing entities in one dequeue → single-op deq p99 at
   N≥64 is 304–380 cy vs RB 114–152 cy. Batch medians hide this.
4. **Branch misses +19%** whole-program (binary search + variable
   shifts vs tree descent).
5. Guest mixed-interactive p50 and wake p99 were worse in the single
   VANE boot; single-boot KVM noise is large, but these are recorded
   as unresolved rather than explained away.
6. `sizeof(pulse_rq)` 232 B vs RB-opt 96 B (+136 B/CPU). Per-entity
   cost unchanged (104 B, no extra fields) — preferred trade per spec.
7. Front scan on arbitrary removal is O(F) pointer compares; at
   cap=16 this is ≤16 compares in 2 cache lines, but it is real work
   RB does not do (RB erase is node-local given the pointer).

Measured against the aspirational targets (orig RB = 1.00×):
pick ≤1.00 ✓ (0.50×); enqueue/dequeue ≤0.70 ✓ only at N≤2 (0.65–0.77×),
✗ at 8–32; requeue/full-cycle ≤0.60 — 0.64× @16, 0.67× @8, 0.74× @4
(close, not met); mixed throughput ≥1.25× — guest rq_contention
+22% (close, single boot); p99 dispatch ≤0.75× ✓ at N≤16, ✗ at ≥64;
per-entity memory ✓ (no increase); exact equivalence ✓ 100% over
1M differential ops + sanitizers.

## 12. Recommendation

**Do not make VANE the default yet.** It is a clear win exactly where
PULSE spends its desktop life (full dispatch cycle at N=1…16:
0.64–0.86×; Window pick 0.53×; drain 0.57–0.59×; migrate pair
0.65–0.90×; guest rq_contention +22%, fairness err 0.4% vs 2.3%), with
bit-exact scheduling equivalence. It loses on arbitrary mid-queue
removal at N=8…32 and on almost everything at N≥64, and its batch
refill creates p99 spikes.

Recommended next steps before default promotion, in order:
(1) split batch refill across removals (bounded promotions/dequeue,
e.g. 2–4) to flatten p99 while keeping hysteresis;
(2) special-case min-removal (front[0] hit is already first in scan —
consider head-index/circular front only if (1) is insufficient);
(3) repeat guest mixed-interactive/wake-latency with multiple boots
to resolve the single-boot regressions;
(4) bare-metal host run if hardware becomes available.
The RB-opt improvements (rightmost cache, dead clear removal) are
safe wins and are already in the default RB backend.

Default remains `PULSE_RQ_BACKEND=rbtree`. Nothing was committed.

## 13. Changed files and reproduction

Source (kernel):

- `kernel/include/ascension/sched/pulse.h` — VANE types/cap/watermark,
  `rb_rightmost` (RB-opt), VANE iterator.
- `kernel/src/sched/pulse/pulse.c` — VANE backend (front+backing,
  insert/remove/refill/rebase/validate/iterate/window successors),
  RB rightmost fast paths, redundant-clear removal.
- `kernel/GNUmakefile` — `PULSE_RQ_BACKEND=vane` (+ optional
  `PULSE_VANE_FRONT_CAP=` override).

Tests/benches (`scripts/tests/pulse/`):

- `Makefile` — shim-first include fix (§0.1), VANE bench/kern/diff
  targets, `fair` target.
- `pulse_vane_test.c` (new) — structural/adversarial suite.
- `pulse_rq_bench.c` (new) — extended bench (build/drain/iterate/
  migrate/mid/min/window, N≤4096, distributions, 1-op percentiles).
- `pulse_fair_ratio.c` (new) — weighted-ratio check.
- `pulse_diff_driver.c/.h`, `pulse_diff_test.c` — third (VANE)
  backend in the differential harness, order-sensitive iteration
  hash, per-entity service/fifo comparison, 1M-op exact RB↔VANE test.
- `pulse7_host_bench.c`, `pulse_bench.c` — backend name strings.

Reproduce:

```sh
# host tests (fixed harness)
make -C scripts/tests/pulse pulse_vane_test pulse_diff_test \
     pulse_kern_test pulse_kern_test_bucket pulse_kern_test_vane
./scripts/tests/pulse/pulse_vane_test
./scripts/tests/pulse/pulse_diff_test          # incl. 1M-op exact VANE diff
make -C scripts/tests/pulse fair               # 1:1..100:1 ratios, all backends

# host benchmarks (interleave binaries; orig RB from a clean worktree)
make -C scripts/tests/pulse pulse7_bench_rb pulse7_bench_vane \
     pulse7_bench_bucket pulse_rq_bench_rb pulse_rq_bench_vane pulse_rq_bench_bucket
./scripts/tests/pulse/pulse7_bench_rb; ./scripts/tests/pulse/pulse7_bench_vane
./scripts/tests/pulse/pulse_rq_bench_vane

# kernel builds (stamp rebuilds native objects on backend switch)
make -C kernel -j12 PULSE_RQ_BACKEND=rbtree SCHED_POLICY_BACKEND=pulse
make -C kernel -j12 PULSE_RQ_BACKEND=vane   SCHED_POLICY_BACKEND=pulse
make -C kernel -j12 PULSE_RQ_BACKEND=bucket SCHED_POLICY_BACKEND=pulse
make -C kernel -j12 SCHED_POLICY_BACKEND=eevdf

# guest suite (KVM)
AVORY_TEST_KERNEL=kernel/bin-x86_64/kernel \
  python3 scripts/tests/test_pulse7_bench_boot.py --label vane --cpus 4
```

Sanitizers: build `pulse_vane_test`/`pulse_diff_test` drivers with
`-fsanitize=address,undefined` (all three diff drivers) as done for
§6 — clean.

---

## Phase 2 addendum — VANE v2 architectural optimization

Baselines in this section use **optimized RB as primary baseline**
(1.00×) per the Phase-2 brief; original RB is shown where useful.
VANE v1 numbers are the Phase-1 results above. Host runs are
interleaved with rotated candidate order and `taskset` pinning (the
earlier fixed-order runs showed order/thermal bias at the ~10% level).
Guest numbers are QEMU/KVM only — no bare-metal data was available.

### P2.1 Bottleneck findings (instrumented profile, per full dispatch)

Counters were added temporarily (`PULSE_VANE_STATS`, since removed)
and measured on the real `pulse.c`:

| Design | front-rm | promotions | back-rm | back-ins | front-ins | shifts/op |
|---|---|---|---|---|---|---|
| v1 batch refill, N≥32 | 1.00 | **0.995** | 0.995 | 0.995 | ~0.00 | **11.0** |
| v2 prefix, no refill, N≥32 | ~0.005 (drained) | 0 | 0.995 | 0.995 | ~0.005 | ~0.05 |
| v2 bounded refill (budget 2), N≥32 | 1.00 | **0.995** (amortized) | 0.999 | 0.999 | ~0.00 | 7.5 |
| subset front, N=32 / 64 / 256 | 0.50 / 0.25 / 0.06 | 0 | =front fraction | =front fraction | =front fraction | 7.6 / 3.8 / 1.1 |

Key findings:

1. **v1 refill promotes ~1 entity per dispatch in steady state**, not
   once per watermark crossing: every front-minimum removal is
   eventually replaced by an RB erase. Batch refill therefore adds a
   full RB erase + front shift to every dispatch, and concentrates
   9 erases into the crossing dequeue (the p99 spike: deq p99 380 cy
   at N=1024 vs RB 152 cy). Bounded budgets (1/2/4) smooth the spike
   but keep the same amortized promotion cost — measured worse than
   no-refill on every aggregate.
2. **No-refill prefix drains**: after ~16 dispatches the front is
   empty and the queue is pure backing RB (+ a lean empty-front fast
   path), with the front serving only later inserts whose keys precede
   the backing minimum (wake-at-floor, min requeues). This is the
   large-N win: fewer operations than v1, no thrashing.
3. **Subset front** (sorted hot set, merged global order, zero
   transitions) wins only the N=32 full-cycle cell (0.91–0.95×) and
   loses on min-pair at large N, Window pick (merge overhead:
   0.78–1.36× vs prefix 0.53–0.59× in screening), iteration, and —
   decisively — guest mixed-interactive (2 of 3 boots with p50 ≈
   1 ms; prefix/RB never showed that in the same sessions). Rejected.
4. **Arbitrary backing removal** in v1 paid a 16-entry front scan to
   discover the entity was not in the front. A tier tag in the
   entity's existing tail padding (104 B unchanged, offset 101) makes
   it O(1)-located. RB-opt mid-pair at N=32 was the worst v1 cell
   (1.52× after the tier fix; see §P2.6).
5. **Front shifts**: min-removal + min-insert at N=16 cost ~30 pointer
   moves in the linear array. The circular front (head index, shift
   the smaller side) makes both O(1); drain at N=16 improved
   0.76×→0.53× and build at N=8/16 improved in screening. Linear
   search and branchless-step search were both measured worse than
   plain binary search at cap 16 on this host; binary kept.
6. **Guest regressions from v1 were not reproducible as systematic
   effects**: across 5 boots/backend at 4 vCPUs, wake p50/p95/p99 for
   v2 are at or below RB-opt (0.90–0.97× medians, per-boot ranges
   overlap); mixed-interactive ~1 ms p50 episodes occur for RB too
   (at 2 and 8 vCPUs the single RB boots hit them while v2 did not).
   The v1 single-boot wake-p99 (+46%) and mixed-p50 (+67%) figures
   are classified as single-boot noise, with the p99.9 tail still
   noisy/unresolved for both backends (see §P2.5).

### P2.2 Selected VANE v2 architecture

- **Prefix front, circular, cap 16** (power of two), pointer-only
  entries, smaller-side shifts. Front may be partially populated or
  empty beside a non-empty backing tree.
- **No promotion on removal.** Entries enter the front only by
  insertion of a key preceding every backing key (or into an empty
  backing tree). A full front evicts its maximum to the backing tree
  (known-leftmost fast path) only for keys preceding that maximum.
- **Backing RB** with cached leftmost/rightmost, **cached
  backing-minimum key** (compared without dereferencing the minimum
  entity), caller-proven `NOT_LEFTMOST` hints to skip redundant
  extremum compares, and known-leftmost insertion for evictions.
- **Tier tag** in entity tail padding (`vane_in_front`, +
  validate-checked): backing removal skips the front scan.
- **Hot-first rq layout** (248 B): `front_nr`/back pointers/cached key/
  `floor`/`nr_running`/`wake_tokens` in cache line 0, `curr`/boost/
  accounting in line 1, front array after. Layout A/B was neutral
  within noise for prefix (geomean 0.877→0.867) and principled; kept.
- Min selection: front head if front non-empty (prefix invariant),
  else backing leftmost. Window successors: front entries in order,
  then backing in-order. Iteration likewise. All policy code shared
  with RB/Bucket unchanged.

Rejected after measurement: batch refill (v1), bounded refill
budgets 1/2/4 (amortized promotion cost persists), immediate refill,
subset front (above), packed-key entries (Phase-1), cap 8 (full-cycle
@16 regresses 0.68×→1.15×), linear search, branchless-step search,
`memmove` shifts (Phase-1 guest corruption; manual loops kept),
adaptive whole-queue mode switching (unnecessary: no-refill prefix
already degenerates to lean backing RB at large N without an O(F)
conversion or oscillation risk).

### P2.3 Host results — final v2 (pulse7, cycles/op medians, rotated ×3)

Baseline RB-opt = 1.00×. Original RB shown for continuity.

spread8ms full dispatch cycle:

| N | orig | RB-opt | Bucket | **VANE v2** | v2/RB-opt |
|---|---|---|---|---|---|
| 1 | 58 | 64 | 58 | **48** | 0.75× |
| 2 | 65 | 64 | 63 | 55 | 0.86× |
| 4 | 78 | 74 | 61 | **55** | 0.74× |
| 8 | 87 | 80 | 62 | **57** | 0.71× |
| 16 | 96 | 89 | 64 | **60** | 0.67× |
| 64 | 141 | 134 | 61 | 144 | 1.07× |
| 256 | 222 | 219 | 59 | 226 | 1.03× |
| 1024 | 236 | 239 | 57 | 247 | 1.03× |

Pick: 4 cy at every N (0.80× RB-opt, 0.67× orig). Enq+deq pair:
0.51× @1, 0.74× @2, 0.78× @4, then 1.11–1.27× @8–1024 (front
scan/shift + backing compares vs RB's shallow-tree pair; see §P2.6).
spread200ms full cycle v2/RB-opt: 0.79× @64, 1.04× @256, 1.08× @1024
(v1 was 0.94×/1.39×/1.36× vs orig — the large-N spread200 regression
is substantially reduced). EEVDF reference (same binary): pick
5→60 cy, full 60→384 cy from N=1→1024.

Extended bench (v2/RB-opt, spread8ms): drain 0.53–0.60× @8–17,
0.79–1.18× @32–4096; migrate pair 0.53–0.58× @24–1024 (0.98× @4096);
Window-token pick 0.78× (quantised); build/enq 0.82–1.02× @8–24,
1.08–1.68× @32+ (evictions during build; @64 is the worst cell —
see §P2.6); enq+deq-min 0.56–0.67× @32–1024 but 1.24–1.63× @8/12/15/16
(front-resident min pair; drain shows the same workload class at
0.53×+, so this is pair-sequence-specific); enq+deq-mid 0.91× @64,
1.06–1.62× elsewhere.

Single-op (`pulse_bench`, rdtscp-inclusive): full-cycle p50/p99 at
N=1–16 is 76/114 cy (RB 114/152–190); at N=1024 deq p99 is **190 cy**
(v1: 380 cy; RB: 152 cy) and full p99 418 cy (v1: 608; RB: 380) —
the refill spike is gone, a ~10% large-N tail overhead remains.

`perf stat` whole-program (pulse_rq_bench, directional): cycles
RB-opt 7.039e9 / v2 6.973e9 (−0.9%) / Bucket 5.333e9; instructions
23.55e9 / 23.12e9 / 20.00e9; branch-misses 2.79M / **2.95M (+5.7%)**
/ 1.65M (v1 was +19%); L1d misses ≈equal; LLC event unsupported.

### P2.4 Correctness (Phase-2 additions)

- **10,000,000-op differential** (`pulse_diff_test --long`, 10 seeds ×
  1M steps, state compared after every op on both CPUs): **zero
  mismatches**. Default 1M suite also passes.
- Structural suite adds **N=16384** build/exact-order/random-remove;
  all prior pattern/churn/window/rebase/migrate cases pass.
- ASan+UBSan clean: `pulse_vane_test` (incl. N=16384) and the 1M-op
  differential harness (all three backends linked).
- Kernel unit tests pass for RB, Bucket, VANE. Kernel builds pass for
  rbtree, bucket, vane, EEVDF, vane+Window-off.

### P2.5 Guest / SMP results (5 boots/backend at 4 vCPUs, medians)

Full P7 suite: **PASS, zero P7FAIL, rq_invalid=0 in all snapshots,**
for RB-opt and VANE v2 at 1, 2, 4 and 8 vCPUs (1 boot each at
1/2/8, 5 boots each at 4; minimal probe also passes at all counts).

| Bench (median of 5 boots) | RB-opt | VANE v2 | ratio |
|---|---|---|---|
| cpu_bound wall | 131.9 ms | 131.4 ms | 1.00× |
| pipe / futex pingpong | 0.975 / 0.705 µs | 0.940 / 0.675 µs | 0.96× |
| yield switch | 0.164 µs | 0.162 µs | 0.99× |
| wake p50 / p95 / p99 | 0.342 / 0.392 / 0.492 µs | 0.332 / 0.352 / 0.472 µs | 0.90–0.97× |
| wake p99.9 | 3.28 µs | 4.27 µs | 1.30× (noisy; see below) |
| rq_contention | 76.9M ops/s | 93.2M ops/s | **1.21×** (per-boot ranges disjoint) |
| mixed_interactive p50 | 7.43 µs | 7.70 µs | 1.04× (one v2 boot ≈1 ms; RB hits the same at 2/8 vCPU) |
| migration_self | 7.54 µs | 7.47 µs | 0.99× |
| create_join / fork_wait | 8.38 / 3.30 ms | 8.18 / 3.28 ms | ~1.00× |
| compile_like | 43.5 ms | 43.5 ms | 1.00× |
| fairness nice err | +0.40% | −0.45% | parity |
| cgroup weight ratio | 3.973 | 3.965 | parity (ideal 4) |

Wake p99.9 remains noisy for both backends (single-sample tails:
earlier single boots saw 17.7 us for RB and 13.1 us for v1; the
5-boot medians are 3.28 us RB vs 4.27 us v2). It is recorded as
unresolved rather than attributed to either backend. Mixed-
interactive ~1 ms p50 episodes likewise occur for both backends
across boots/vCPU counts and are treated as KVM/hog-scheduling
noise, not a backend effect, pending repeated bare-metal data.
Bare-metal testing was not available; no QEMU number here is a
bare-metal claim.

### P2.6 Targets, remaining regressions, recommendation

| Target (vs RB-opt) | Result |
|---|---|
| Pick/peek <= 0.65x | **Miss**: 0.80x pulse7 (0.67x vs orig); Window pick 0.78x |
| Full dispatch N=1-16 <= 0.75x | **Met** except N=2 (0.86x); stretch 0.60x missed |
| Full dispatch N=32-4096 <= 1.00x | **Miss (close)**: 1.03-1.07x pulse7; rqx @64 worse (1.59x, harness-specific RB baseline) |
| Arbitrary enq/deq <= 1.00x | **Miss** at several N (mid 1.06-1.62x, min-pair 1.24-1.63x at N=8-16; drain/migrate meet it) |
| Min-heavy dequeue <= 0.70x @8-16 | **Met** for drain (0.53-0.60x); missed for the repeated min-pair op (1.24-1.63x) |
| Migration pair <= 0.85x | **Met** @24-1024 (0.53-0.58x); 0.98x @4096, ~1.0x @16 |
| Dispatch p99 <= 1.00x all N | **Miss at large N** (~1.10x); met @<=16; v1 spike (608 cy) reduced to 418 cy @1024 |
| Branch misses <= RB-opt | **Miss**: +5.7% (was +19% in v1) |
| Guest contention >= 1.25x | **Close miss**: 1.21x median, per-boot ranges disjoint |
| Guest wake p99 <= RB-opt | **Met**: 0.96x median across 5 boots |
| Guest mixed-interactive <= RB-opt | **Parity**: p50 median 1.04x with ~1 ms episodes on both backends |
| Per-entity memory <= 104 B | **Met** (tier byte in existing padding; static-asserted) |
| Exact equivalence | **Met**: 10M differential ops, zero mismatches |

Remaining regressions: arbitrary mid/min-pair removal at N=8-64
(host heap layout flatters RB; guest contention still favors v2);
large-N full cycle +3-7% vs RB-opt; build evictions at N=32-64;
branch misses +5.7%; wake p99.9 unresolved.

**Recommendation: keep VANE v2 experimental; do not promote to
default yet.** It removes every v1 structural pathology (refill
spikes, promotion thrashing, large-N spread200 blow-up) and is
bit-exact, with guest contention +21% and wake/fairness parity.
But arbitrary-removal and large-N targets are not met on host
data. Promotion should wait for (a) a gap/segmented front design
or equivalent to fix mid-removal, and (b) repeated bare-metal
guest-equivalent latency data. Default remains rbtree. Nothing
was committed.

Raw artifacts (session-local): host `/tmp/opencode/phase2/final/`
(pulse7/rqx/pb/perf), profiles `/tmp/opencode/phase2/prof_*.jsonl`,
guest logs `/tmp/opencode/phase2/guest/`,
`/tmp/opencode/phase2/guestfinal/`, long differential log
`/tmp/opencode/phase2/diff_long.log`. Regenerate with the commands
in section 13, plus `./scripts/tests/pulse/pulse_diff_test --long`
for the 10M-op run.

---

## Phase 3 addendum — VANE v3 candidate evaluation

Baselines rebuilt and re-measured in-session (interleaved, rotated,
`taskset`-pinned; per-round medians then median across rounds —
one disturbed round was observed and is handled by that method).
v2 baseline preserved in `/tmp/opencode/vane-v2-preserved/` before
modification; in-tree v2 (`PULSE_VANE_OPT=0`) is unchanged.

### P3.1 Cost isolation (what actually dominates)

- **Pick**: v2 asm loads `front_nr` -> head byte -> `front[head]`
  (3 dependent loads) then inlined token checks.  A cached minimum
  pointer (rq offset 0/8) reduces this to 1 load + the wake-token
  gate: pulse7 pick 4cy -> 3cy (0.60x RB-opt).
- **Full dispatch cycle (N<=16)**: perf instruction counts per cycle
  at N=16: RB-opt 491, v2 333, segmented-v1 525, ordered-seg 527.
  Segmented designs lose on *instruction count* (segment choice +
  search + top upkeep + call layers), not on theory-level moves:
  their shift counts are smaller but each op touches more metadata.
- **rqx min/mid cells at N=8..16 are tie-artifact inflated**:
  bench populate clamps services to the running floor-min, creating
  a ~13-entity tie block at the minimum; the "min pair" is then a
  tie-boundary mid insert (59cy for v2, also reproduced standalone).
  With floor-reset populate (`pulse_scatter_bench`) true min-pair
  is 0.57-0.64x RB-opt for v2/E-trim and true mid-pair is 1.0-1.4x
  for every front design (shift-dominated).  Both traces are
  reported; neither is hidden.
- **N=64 primary-vs-extended discrepancy** is absolute-baseline
  only (pulse7 RB 129cy vs rqx RB 88cy; different now/floor traces).
  Ratios agree: v2 1.06-1.10x, E-trim 1.01-1.05x on both suites.

### P3.2 Candidates

| Cand | Design | Verdict (host, vs RB-opt) |
|---|---|---|
| A | 4x4 compact segments + lazy top-5 cache | Window fixed to 0.65x by top cache, but full@1-16 1.07-1.44x, drain 0.83x, build 1.1-1.7x. Instruction-bound. Rejected. |
| A' | 4x4 ordered segments, cascade+holes | Sequential Window/iterate OK (0.76x), but stats prove front drains to backing in steady state (hole pathology: mid keys cannot use early-segment holes). Full 1.10x. Rejected. |
| B | Gap segments (bitmap holes) | Build/migrate worst of all (1.2-1.9x); gaps rarely align at seg size 4. Rejected. |
| C | Segment-id tag in entity padding (slot-index rejected: per-shift scattered writes) | Adopted as a mechanism inside A/E analysis; full slot index not adopted. |
| D | Tournament groups (cached group minima) | Window 3-7x, iterate quadratic front, build@1024 1.6-1.9x. Successor extraction is fatal. Rejected. |
| E | Optimized circular v2 + unified cached minimum/extrema (full: 280B) and TRIMmed (256B: drops max-service caches + yield_skip) | **Selected.** Pick 0.60x, Window 0.47x, drain 0.47-0.59x, full@1-16 0.65-0.79x, full@17+ 0.96-1.07x, branch misses 0.88x. |

Segmented variants remain in-tree as `PULSE_RQ_BACKEND=vane3`
(variants 1-4, `PULSE_VANE3_NSEG`/`_SEG_SLOTS` configurable) for
reproduction; they are not the selected candidate.

### P3.3 Selected architecture (E-trim)

```
 rq (256 B)                         front (circular, cap 16)
 +-------------------------------+  +----------------------------+
 | vane_min_ent / vane_min_svc   |  | head-> [min ... max]       |
 | front_nr/head, back tree,     |  |   (prefix of global order) |
 | back_min cache, floor, curr   |  +----------------------------+
 | wake_tokens, boost, ...       |  backing RB (all keys > front max)
 +-------------------------------+  cached leftmost/rightmost +
                                      cached min (service,fifo),
                                      rightmost service (TRIM: deref)
```
- Prefix invariant, no refill/promotion (as v2): front holds the
  smallest queued entities; entries enter only via insertions that
  precede every backing key; a full front evicts its maximum
  (known-leftmost) only for keys below it.
- Unified cached minimum maintained at: front insert-at (idx 0),
  front remove-at (idx 0: new head or backing leftmost), eviction
  insert, backing leftmost insert/remove (front-empty case only),
  rebase (uniform: -=delta; clamped: reset + rebuild).  Validated
  after every operation in the differential harness.
- Backing-only fast path: cached extrema compares + always-inlined
  insert/remove chain (OPT); front_nr==0 steady state measured at
  1.04-1.07x RB-opt full cycle (close miss vs <=1.00x target).
- Window: front walk from head (circular indices) then backing
  `rb_next`; pick fast path returns the cached minimum directly
  when `wake_tokens==0`.

Complexity is unchanged from v2 (front ops O(cap) worst smaller-side
shift, O(1) min remove via head bump, backing O(log B)); constants
are lower on pick/Window/enqueue-floor paths, slightly higher on
backing extrema maintenance (measured net positive except mid-pair).

### P3.4 Validation summary

- E-trim: 50M-op RB differential (5x10M, `--50m`), zero mismatches;
  ASan/UBSan clean; kernel unit tests pass; fairness identical.
- Variants 1/2/3/4: 10M ops each, zero mismatches (three real bugs
  found and fixed by the harness during development: gap-compaction
  stale bitmap, ordered-seg hole bound, lazy-top refill search).
- Guest (QEMU/KVM P7): 24 boots PASS (5x4vCPU + 1/2/8vCPU per
  backend for RB-opt/v2/E-trim), rq_invalid=0 everywhere.
  Contention: RB 78.3M, v2 94.4M, E-trim 93.4M ops/s (disjoint
  per-boot ranges vs RB).  Wake p99: E-trim 0.88x RB (met);
  p99.9 median 1.21x with fully overlapping ranges (unresolved).
  Mixed-interactive ~1ms p50 episodes occur on all backends.

### P3.5 Bare-metal plan (unmeasured — no hardware available)

1. Build three kernels (rbtree / vane / vane+OPT+TRIM) with
   `SCHED_POLICY_BACKEND=pulse`, same config otherwise.
2. Boot P7 suite (`test_pulse7_bench_boot.py`) bare-metal via the
   ISO/USB image at 1/2/4/8 physical CPUs (or vCPUs with pinned
   host CPUs, isolcpus), >=10 boots/backend for wake/mixed.
3. Add `perf stat`/`perf record` on the guest bench binary for
   branch/cache counters; compare against host numbers herein.
4. Acceptance: contention >=1.25x with disjoint ranges, wake
   p99/p99.9 <=1.00x medians with non-overlapping IQRs, no
   rq_invalid, fairness err <=1%.

### P3.6 Recommendation

Keep default = rbtree.  E-trim is the strongest measured candidate
and the natural v3 baseline for the next experiment (slot-indexed
circular front to attack the true-mid-pair gap).  Do not promote
until bare-metal data exists.  Nothing was committed.

---

## Phase 4 addendum — VANE v4 final optimization

Baseline preserved in `/tmp/opencode/vane-v3-preserved/` (sources,
binaries, raw results, working-tree diff).  All v4 mechanisms are
macro-guarded and independently selectable
(`PULSE_VANE_SCANOPT` / `PULSE_VANE_FP` / `PULSE_VANE_IDX`, mutually
exclusive, each requiring `PULSE_VANE_OPT`); with none defined the
tree builds the exact v3 E-trim configuration.

**Arbitrary removal (Phase 1).**  Three independently benchmarked
candidates on the E-trim chassis, arbitrated by a focused
true-mid-pair probe (floor-reset populate, 3M iters, contiguous and
scattered placement) plus interleaved `pulse_rq_bench` sessions:

- *Slot-indexed* (physical slot+1 in the entity tag byte, maintained
  on every shift): mid@16 56-57cy vs control 56-63cy — the scan
  savings are exactly paid back in scattered entity-tag writes.
  Rejected (also the worst kernel-locality risk of the three).
- *Fingerprint* (rq-local `u16 fp[16]`, SWAR 4-lane lookup): mid@16
  82-115cy, min@16 38-46cy — fp maintenance on every shift plus the
  SWAR scan cost more than the pointer scan they replace; +32B rq.
  Rejected.
- *Optimized physical scan/shift (SCANOPT)*: cached-minimum-service
  head test (no head dereference except exact ties) plus explicit
  append/tail-removal paths.  ≈control standalone, best combined
  profile interleaved.  **Adopted** (zero size cost).

Remaining mid-pair cost is shift + search dereferences, shared by
every front design measured; no candidate met true-mid <=1.00x at
N=16 (best ≈1.03x in the focused probe).

**Large-N backing path (Phases 2-3).**  Instruction counts per full
cycle: RB 509 vs E-trim 521 @64 (516 vs 528 @1024).  The residual
~12 instructions are structural (tier-tag load from entity line 2,
cached-minimum compare, min-refresh stores); `rb_insert_color` /
`rb_erase` are ~42% of cycles and identical for all backends.
Build-time evictions amortize to ~3cy/enqueue at N=1024 and are not
the build-gap driver.  Full-cache OPT (280B) vs TRIM (256B)
interleaved: TRIM ≥ full overall; TRIM retained.

**Guest latency (Phase 4).**  10 boots/backend at 4 vCPUs resolve
the v3 open questions: wake p99.9 median 0.70x RB-opt for v4 (v2 is
systematically worst at 1.56x — per-boot distributions printed in
the txt), yield-switch 0.98x (v3's 5-boot 1.16x did not replicate),
contention 1.21x (9/10 v4 boots above every RB boot; one low outlier
boot overlaps).  Mixed-interactive ~1ms episodes occur on all
backends including RB (5/10 RB boots) — a KVM/hog artifact, not a
backend effect, now with per-boot evidence.

**Validation.**  100M-op differential (10×10M) zero mismatches for
E-trim+C; window-off differential PASS; ASan/UBSan clean; kernel
unit tests pass (window on); fairness identical; 44 guest boots
PASS with `rq_invalid=0`.

**Recommendation.**  Keep `rbtree` as default.  E-trim+C
(`PULSE_RQ_BACKEND=vane PULSE_VANE_OPT=1 PULSE_VANE_OPT_TRIM=1
PULSE_VANE_SCANOPT=1`, 104B entity / 256B rq) is the defensible v4
candidate; promotion gates remaining are true-mid-pair, contention
≥1.25x, and bare-metal validation (kit prepared in
`scripts/tests/pulse/baremetal/README.md`, status PENDING).

---

## Phase 5 addendum — modularization + final optimization

V4 monolith preserved in `/tmp/opencode/vane-v4-preserved/`.
`pulse.c` shrank 3874 -> 1205 lines.  New layout:

```
kernel/src/lib/vane_tree.h/.c            generic core (header-instantiated)
kernel/include/ascension/sched/pulse.h   entity, rq embedding, VANE_ENT_* hooks
kernel/include/ascension/sched/pulse_vane.h   adapter inlines (insert/remove/floor/iter/window)
kernel/src/sched/pulse/pulse_vane.c      adapter cold paths (rebase, validate, window decls)
kernel/src/sched/pulse/pulse_vane3.c/.h  segmented experiment (isolated)
kernel/src/sched/pulse/pulse.c           dispatch glue only
```

The core is compile-time specialized through adapter hooks
(`VANE_ENT_SVC/FIFO/TAG/SET_TAG/SET_SVC`, defined in pulse.h);
no callbacks, no allocation, intrusive `rb_node` at offset 0.
`struct vane_tree` embeds in `pulse_rq` (front array at rq+64 in
v5 vs rq+128 in v4; cached minimum stays at offset 8).  Sizes are
static-asserted per configuration (248/280/256B).  Acceptance:
50M-op differential identical decisions, pick asm hot-path
identical, interleaved modular-vs-monolith rqx within noise,
guest 10-boot medians matching monolith v4.

Phase-2 candidates on the modular base: stable-slots rejected
(min-removal regresses 3x — logical-order maintenance kills the
O(1) circular head bump; packed permutation converges to the same
cost), capacity sweep confirms 16 (8/12 fail @16, 32 fails size).
Large-N overhead (+12 instr/cycle) is structural (tier load +
cache maintenance) and accepted/documented.  Final config is
modular E-trim+C, validated at 100M ops.  Recommendation: keep
`rbtree` default; promote only after the bare-metal gates in
`scripts/tests/pulse/baremetal/README.md` (Ryzen 5 7600, Intel
i3-3110M, Lenovo G500) are met.  Nothing was committed.

---

## V6 note — default promotion + cleanup

Per explicit approval, VANE (OPT+TRIM+SCANOPT, modular core) is now
the default PULSE runqueue backend (`PULSE_RQ_BACKEND ?= vane` in
`kernel/GNUmakefile`; RB-tree remains selectable as fallback).
The experimental VANE3 segmented backend and the FP/IDX/STABLE
candidate paths were removed from the working tree (preserved in
`/tmp/opencode/vane-v3-preserved/` and `/tmp/opencode/vane-v4-preserved/`);
`pulse.c` keeps only backend dispatch glue.  `/proc/sched_debug`
now correctly reports "PULSE (VANE runqueue)".  Post-cleanup:
structural/kern tests pass on all remaining backends, 10M-op
differential passes on the final configuration (100M on identical
code paths pre-cleanup), and the default-config kernel boots
clean under QEMU/KVM.

---

## Phase 6 addendum — VANE v6 memory compression evaluation

Full report: `docs/development/pulse-vane-v6.md`. Baseline preserved in
`/tmp/opencode/vane-v5-preserved-v6start/` before modification. All V6
candidates are default-off experiments; the V5 core and the default
backend selection are unchanged, and **no V6 candidate is promoted**.

**Memory audit (Phase 1).** Compiler layouts for every configuration
(`scripts/tests/pulse/pulse_audit.c`): RB-opt 96B rq / 104B entity, RB′
(compact+slim, equivalents below) 80B/88B, V5 256B/104B, V6-I128 128B,
V6-I88c 88B/88B entity, V6-I88b 88B/80B, V6-Packed 272B. Two allocated-size
facts dominate everything else: `pulse_rq` is embedded in static
`cpu_info cpus[MAX_CPUS=16]` (pahole: 9792B V5 → 9664B V6-I88c; the rq
delta is partly absorbed by trailing alignment), and `pulse_entity` is
embedded in `struct thread` (12096B, 64B-aligned, `se` @8976), allocated
via `heap_big_alloc` at 3 pages per thread in *every* configuration —
entity compression (104→88→80B) therefore saves **0 allocated bytes**
today. Logical totals vs shipped RB-opt: V6-I88b wins at every entity
count (88+80N vs 96+104N, −23% asymptotic); vs equivalently-optimized
RB′ (80+88N / 80+80N bitpacked) V6 is always +8B/CPU worse (the
`front_head` pointer) with no break-even — honestly reported, no
universal-superiority claim.

**Candidates.** (1) *Compressed front references* (32-bit base-relative,
alignment-scaled, handles): implemented range checks host-side; rejected
for the kernel — the allocator gives no single-base range guarantee for
heap_big thread pages vs static-BSS rqs, checked fallback would collapse
front hit-rate exactly on large-RAM systems, and in-range decode already
costs more (pref32 min-cycle 26 vs 17 cy/op front-only). (2) *Packed
circular permutation*: implemented twice independently (integrated core
`lib/vane6_packed.h` + standalone bench with linear/circular/BMI2-PDEP-
PEXT/ref32/intrusive candidates, exhaustive boundary tests all pass).
Front-only random insert+remove improves 107→85 cy/op vs the V5 array
and circular min-removal beats linear register-shift 17 vs 31 cy/op, but
integrated it costs 272B rq (> V5), scatter true-mid stays 1.39× and
true-min 0.72× — **rejected after measurement**; BMI2 shows no gain on
Zen 4 (88 vs 85 cy/op). (3) *Intrusive front* (`lib/vane6_intrusive.h`,
front links in the entities' idle `rb_node`): rq 128B (I128) / 88B
(I88-slim, caches dropped). It is the only candidate that fixes true
mid-removal (scatter @16 **0.97×** vs V5 1.29×) and is best on drain,
but its linear insert walk regresses full-cycle in the realistic
scattered layout (rqx @16 1.10–1.12×, scatter @16 0.99×, @256 1.20×;
I88-slim build @1024 1.20× from the dropped back-min/rightmost caches).
A bidirectional-walk variant was measured and reverted (no consistent
gain). (4) *Entity compression* (backend-neutral): `fifo_seq` /
`exec_start_ns` / `block_debt` unioned into one slot (disjoint lifetimes,
audited at every site; two guarded fixes in pulse.c) → 88B, +bitpacked
flags → 80B; slim rq drops the always-NULL `yield_skip` (RB′ 80B rq).
Perf-neutral within ±5% noise, fairness bit-identical.

**Validation.** 200M-op differential PASS for V6-I88c (20×10M, vs stock
RB driver); 100M packed, 50M I88; 1M × six variants; window-off PASS;
ASan/UBSan clean (I88c, packed); kern tests pass in 8 configs; kernel
builds pass for V5 / V6-I88c / RB′ / V6-Packed; guest P7 suite PASS,
1 boot @4vCPU each for Packed and I88c (10-boot gate not run);
bare-metal still **pending**.

**Recommendation.** Keep the current default (V5, per the earlier
approval) and RB-opt fallback. No V6 candidate achieves both allocated
memory reduction and acceptable performance: intrusive-slim wins only
logical bytes vs the *shipped* layout while losing full-cycle in
scattered layouts; packed costs more memory than V5 without fixing
mid-removal. The backend-neutral RB′ pieces are validated and available
for separate review, but real allocated savings require slimming
`struct thread` (the 12096B/3-page allocation), after which the
compression here becomes byte-real. Nothing was committed.

---

## Phase 7 addendum — VANE v7 intrusive performance recovery

Full report: `docs/development/pulse-vane-v7.md`. V6 state preserved in
`/tmp/opencode/vane-v6-preserved-v7start/`. **V7a promoted to default by
explicit user approval** (superseding the engineering recommendation
below; known misses accepted). Plain `make -C kernel` now builds V7;
`PULSE_RQ_BACKEND=rbtree` still builds shipped RB-opt byte-for-byte,
and V5 E-trim+C remains selectable via the switches documented in
`kernel/GNUmakefile`.

**Root cause (measured, front-bench visit counters + cache-toggle
variants):** V6-I88c's large-N loss is dominated by the missing
rightmost fast path (~+0.15–0.20 at N=64), then the dropped back-min
cache, then the insert walk; its build loss is dominated by walking
≤16 links to find the front tail on every full-front insert decision.
Skip-list strides 2/3/4 measured *worse* than the walk (maintenance
13–35 visits/step vs 11 walk) and a treap micro-tree cost 166 cy/op at
4 visits (rotations dominate at cap 16) — both rejected on data.

**Selected candidate V7a** (`lib/vane7_intrusive.h`, T32+finger):
front links in entities (V6), insert search anchored at the last
insert predecessor ("finger") stored in the head entity's idle
`__rb_parent_color` word, new-minimum fast path before the anchor
walk, and the front tail pointer stored in the head entity's
`rb_left` word (NULL by list invariant) — O(1) eviction decisions at
zero runqueue cost. Window selection walks forward links (0.33–0.37×
RB′48; the indexed walk is kept for V5/packed after the iterator
rewrite regressed V5 window 0.47→0.74×). Sizes: **rq 80B / entity 80B**
(T32 tree 32B + slim48 pulse block 48B: i32 boost budget — clamped at
every store — and no diagnostic rebase_count; RB′48 fair baseline is
72B/80B, so V7a ties RB′56 and loses to RB′48 by 8B/CPU with no
break-even; V7b T24 ties RB′48 at 72B but pays drain/eviction walks).
Allocated memory is unchanged from V6's finding: thread = 3 pages in
all configs (see the thread audit in the V7 report §7 — 2-page thread
needs FPU-state externalization, a separate allocator project).

**Results (vs RB′48):** window 0.33–0.37×, full@16 0.60–0.76×
(V5-class recovered), true-mid 0.62–0.76× (V5: 1.26–1.40×), build@64
fixed by the stored tail (1.36→1.00× rqx). Remaining misses: full@64
1.07–1.23× (rightmost pointer does not fit the 80B budget alongside
head+leftmost; the T24R variant that carries it regresses build via
eviction leftmost walks), true-min pair 0.63–0.81× (target ≤0.58),
branch misses 1.04× whole-program. Capacity 16 retained (8/12 evict
at N=16; 32 neutral). Validation: 200M-op differential PASS (V7a,
bitpacked entity validated separately), window-off PASS, ASan/UBSan
clean, kern tests in all V7 configs, fairness identical, kernel
builds PASS (V7a/RB′48/V5), guest multi-boot in
`docs/development/pulse-vane-v7.md` §6. Engineering recommendation was
to keep V7a experimental (large-N misses, +8B/CPU vs RB′48); **the user
explicitly approved promotion regardless** — V7a is the default backend
as of this addendum, with the misses above accepted and documented.
Nothing was committed.
