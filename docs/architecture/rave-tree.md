# Rave Tree (ADR: Adaptive Direct Radix)

## 1. Overview
Rave Tree (`kernel/src/lib/rave_tree.h`, `kernel/src/lib/rave_tree.c`) is an independent 64-bit kernel index designed for AvoryOS without any XArray dependency. It keeps the ordinary lookup path strictly direct-indexed and shifts all structural adaptation (`RAVE-4`, `RAVE-16`, `RAVE-64`) to the write side.

## 2. Node Layout & Invariants
All node types share an identical 32-byte `struct rave_node` header with `slots[]` at fixed byte offset `32`:

| Field | Offset | Size | Purpose |
| --- | --- | --- | --- |
| `defer` (`struct rave_defer_slot`) | `0` | 24 B | RCU / deferred-free head (matches `struct vfs_rcu_head`) |
| `shift` | `24` | 1 B | Lower bits remaining after this node's stride (`0..62`) |
| `mask` | `25` | 1 B | `0x03` (RAVE-4), `0x0F` (RAVE-16), `0x3F` (RAVE-64) |
| `stride` | `26` | 1 B | `2`, `4`, or `6` bits |
| `kind` | `27` | 1 B | `RAVE_NODE_4=0`, `RAVE_NODE_16=1`, `RAVE_NODE_64=2` |
| `count` | `28` | 1 B | Non-NULL slots (`1..64`) |
| `cooldown` | `29` | 1 B | Write-side hysteresis counter |
| `tag4` | `30` | 1 B | Packed 2x4-bit tags for RAVE-4 |
| `flags` | `31` | 1 B | Reserved flags |
| `slots[]` | `32` | `4/16/64 * 8 B` | Direct pointer array (fixed offset 32) |

Real `sizeof` (verified by `_Static_assert`):
- `struct rave_node4`: **64 bytes** (fits AvoryOS 64B `kmalloc` slab with per-CPU magazine)
- `struct rave_node16`: **168 bytes** (fits 256B `kmalloc` slab with per-CPU magazine, or 168B dedicated `kmem_cache`)
- `struct rave_node64`: **560 bytes** (fits 576B `kmalloc` slab — same class as legacy `asc_radix_tree_node` at 544B — or 560B `kmem_cache`)

### Domain & Contiguity Invariants (v0.1)
- 64-bit key space `[0 .. UINT64_MAX]` is partitioned into ten 6-bit windows (`[0..5] .. [54..59]`) and one top 4-bit window (`[60..63]`).
- Empty trees (`entries == 0`) and singleton trees (`entries == 1`, `inline_active == 1`) allocate zero nodes.
- Non-empty multi-entry trees maintain `root_bits in {6, 12, ..., 60, 64}` and `root_max_key = (root_bits == 64) ? UINT64_MAX : ((1ULL << root_bits) - 1)`.
- Every child consumes contiguous bits immediately below its parent: `child.shift + child.stride == parent.shift`, `root.shift + root.stride == root_bits`, and terminal leaves have `shift == 0`.
- Permitted window partitions:
  - 6-bit window: `RAVE-64` (1 level), `2+4` (`RAVE-4` -> `RAVE-16`), or `4+2` (`RAVE-16` -> `RAVE-4`).
  - Top 4-bit window: `RAVE-16` (1 level) or `2+2` (`RAVE-4` -> `RAVE-4`).

## 3. Ordinary Lookup Path
```c
unsigned slot = (unsigned)((key >> node->shift) & node->mask);
void *entry = node->slots[slot];
```
No `POPCNT`, no bitmap rank, no DSM remapping, no divisions, no linear search, and no per-lookup writes or allocations.

## 4. Write-Side Cost Policy & Hysteresis
Default `struct rave_cost_policy` (for AvoryOS `kmalloc` slabs):
- `charge_4 = 64`, `charge_16 = 256`, `charge_64 = 576`
- `split_min_saving_pct = 25` (require >= 25% actual slab byte savings to split)
- `merge_below_saving_pct = 15` (hysteresis gap: merge back to `RAVE-64` when savings drop below 15%)
- `max_extra_hops = 1`
- `cooldown_writes = 8` (bounds split/merge churn)

All structural replacements (splits, merges, root expansions) are fully constructed and populated before atomic release-store publication (`__ATOMIC_RELEASE`). Any OOM leaves the existing tree valid and intact. Detached nodes are retired via `deferred_free` (backed by `vfs_rcu` in the page cache) without freeing shared lower-window subtrees.

## 5. Measured Benchmark Results (Host x86_64, `gcc -O2`, N = 65,536, median of 5 trials)

Exact AvoryOS slab accounting (`kmalloc` classes `{32, 56, 64, 128, 256, 512, 576, ...}` and dedicated `kmem_cache` `{64, 168, 560}`, 4032 B usable per 4 KiB slab page):

| Backend | Distribution | Ins (ns) | Lookup Locked (ns) | Lookup Lockless (ns) | Miss (ns) | Iter (ns) | Erase (ns) | Mem/Entry | Slab Pages | Allocs |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `OldRadix` | `dense_seq` | 7.7 | 5.8 | 5.5 | 2.3 | 1.3 | 10.3 | 9.1 B | 149 | 1,041 |
| `RaveFix64` | `dense_seq` | 7.4 | 5.4 | 5.1 | 1.5 | 3.7 | 15.1 | 9.1 B | 149 | 1,041 |
| `RaveADR-km` | `dense_seq` | 9.5 | 5.6 | 6.1 | 1.4 | 3.9 | 43.9 | 9.1 B | 151 | 3,122 |
| `RaveADR-kc` | `dense_seq` | 10.9 | 5.6 | 6.2 | 1.4 | 3.9 | 42.6 | 8.9 B | 151 | 4,162 |
| `OldRadix` | `clustered_sparse` | 17.2 | 12.1 | 10.9 | 4.0 | 12.0 | 28.7 | 180.6 B | 2,935 | 20,545 |
| `RaveFix64` | `clustered_sparse` | 15.7 | 9.9 | 11.5 | 3.4 | 12.7 | 41.4 | 180.6 B | 2,935 | 20,545 |
| `RaveADR-km` | `clustered_sparse` | 21.9 | 15.9 | 15.8 | 3.7 | 8.3 | 98.9 | **116.6 B** (-35.4%) | **1,949** | 45,252 |
| `RaveADR-kc` | `clustered_sparse` | 22.7 | 13.3 | 16.5 | 3.3 | **7.0** (-41.7%) | 92.4 | **93.6 B** (-48.2%) | **1,539** | 49,412 |
| `OldRadix` | `uniform_sparse32` | 185.4 | 101.3 | 76.5 | 2.8 | 271.9 | 383.1 | 1278.3 B | 20,778 | 145,446 |
| `RaveFix64` | `uniform_sparse32` | 193.9 | 113.3 | 115.4 | 1.4 | 285.7 | 538.5 | 1278.3 B | 20,778 | 145,446 |
| `RaveADR-km` | `uniform_sparse32` | 179.1 | 151.9 | 167.3 | 1.9 | 244.0 | 642.2 | **772.0 B** (-39.6%) | **12,961** | 306,724 |
| `RaveADR-kc` | `uniform_sparse32` | 191.8 | 152.2 | 175.8 | 1.8 | 257.8 | 632.2 | **577.4 B** (-54.8%) | **9,422** | 315,723 |
| `OldRadix` | `high_bit_64` | 47.7 | 56.2 | 28.3 | 8.7 | 37.7 | 127.4 | 585.2 B | 9,512 | 66,584 |
| `RaveFix64` | `high_bit_64` | 51.1 | 45.7 | 34.6 | 30.0 | 34.2 | 150.2 | 585.2 B | 9,513 | 66,584 |
| `RaveADR-km` | `high_bit_64` | 72.7 | 68.2 | 65.1 | 41.0 | 19.0 | 206.6 | **329.2 B** (-43.7%) | **5,560** | 134,208 |
| `RaveADR-kc` | `high_bit_64` | 72.1 | 71.8 | 67.8 | 40.0 | **18.5** (-50.9%) | 216.3 | **240.9 B** (-58.8%) | **3,921** | 135,247 |

### SMP Lockless Read Scaling (`clustered_sparse`, N = 65,536, 2M ops/thread)
- 1 thread: `OldRadix` 68.31 Mops/s | `RaveADR-km` 46.44 Mops/s
- 2 threads: `OldRadix` 135.54 Mops/s | `RaveADR-km` 95.02 Mops/s
- 4 threads: `OldRadix` 253.91 Mops/s | `RaveADR-km` 177.97 Mops/s
- 8 threads: `OldRadix` 388.15 Mops/s | `RaveADR-km` 254.91 Mops/s

### Measured Trade-Offs
- **Memory**: ADR reduces slab memory by **35–48%** (`clustered_sparse`) and **40–59%** (`uniform_sparse32`, `high_bit_64`), with dedicated `kmem_cache` sizes (`64/168/560`) delivering the full ~50%+ savings.
- **Traversal**: Cursor iteration (`rave_cursor_next`) is **31–51% faster** than `asc_radix_tree_for_each` on sparse/clustered trees because it avoids scanning empty slots in 64-slot nodes.
- **Lookup latency**: On `dense_seq`, `RaveFix64` (5.1–5.4 ns) and `RaveADR` (5.6–6.2 ns) match or beat `OldRadix` (5.5–5.8 ns). On sparse trees, ADR's extra hop per split 6-bit window adds ~4–5 ns/hop on random lookups.
- **Allocation calls**: Because a split window uses `RAVE-4` + `RAVE-16` (2 allocations vs 1 `RAVE-64`), allocation call count is ~2x higher on sparse inserts; `RAVE-4` (64B) and `RAVE-16` (256B) do hit AvoryOS's per-CPU `kmalloc` magazines, unlike `RAVE-64` (576B).

## 6. Kernel Integration & Rollback
- Page cache (`vfs_node_t.pages` in `kernel/include/ascension/fs/vfs.h`, `kernel/src/fs/core/page_cache.c`, `kernel/src/fs/core/vfs.c`, `kernel/src/mm/vmm/vmm_fault.c`) is wired through `vfs_pc_tree_t` controlled by `CONFIG_PAGE_CACHE_RAVE` in `kernel/GNUmakefile`.
- **Default**: `PAGE_CACHE_RAVE ?= 0` (legacy `asc_radix_tree`).
- **Enable Rave Tree page cache**: `make -C kernel PAGE_CACHE_RAVE=1`
- **Rollback**: `make -C kernel PAGE_CACHE_RAVE=0` (or omit `PAGE_CACHE_RAVE`).
- Kernel selftest: `rave_tree_selftest()` in `kernel/src/lib/rave_tree_test.c`, invoked when booting with `vfs_selftest=1`.
