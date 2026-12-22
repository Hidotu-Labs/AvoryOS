# Kernel audit: unused slop + overflows/panics

Generated 2026-12-19 from a 7-agent parallel audit. Scope: first-party
`kernel/src`, `kernel/rust`, `kernel/linuxkpi`, `kernel/cc-runtime`
(vendored upstream `kernel/linux` + `kernel/uacpi` excluded except as
caller corpus). Method: per-symbol caller grep (accounting for ops
tables, macros, syscall tables, linker/asm references, FFI exports),
`nm` on the shipped `kernel/bin-x86_64/kernel`, and data-flow tracing
from untrusted sources (syscall args, packets, disk structures,
device/firmware fields).

Build context that shapes several findings: `kernel/GNUmakefile:600`
wildcard-compiles every `.c` under `src/` (exceptions: `vdso.c`
built separately, `src/tests/linuxkpi/linux/*` built with Linux
headers), links `--gc-sections`; Rust is mandatory on x86_64 (the
`USE_RUST` toggle and C fallbacks were removed — see B.11); Rust is
`panic="abort"` with no release `overflow-checks`.

## Totals

- **~15.5k lines of test code linked into the production kernel**
  (runtime-gated only by `boot_selftest=1`), ≥90 KB exported symbols.
- **~6k lines proven dead** excluding tests-in-prod, excluding
  non-default-arch code, excluding selectable config alternatives.
- **1 Critical + 6 High** proven overflow/corruption bugs — **all
  fixed** (Critical ICMPSmash, GEM truncation, virtio-PCI cap/BAR
  bounds, `pci_map_mmio` wrap, MSI-X BIR, ext2 `s_inode_size`).
  All 11 Medium items (7–17) and the Low tail (18–26) also
  fixed, except the Rust release posture decision in (25, partially
  fixed — config choice remains).
- **0 reachable production panics in Rust**; C panic paths arrive
  mostly as memory corruption, not explicit `panic()` calls.

---

## A. Overflows / panics (worst first)

### Critical

1. **Remote stack smash in ICMPv4 fragment handling** — **FIXED**
   (reject `length > sizeof(reply)` before checksum/copy in
   `handle_icmp`; behavior-preserving since `ipv4_send_tos` already
   refused >MTU payloads) —
   `kernel/src/net/ipv4.c:401,409-410` `handle_icmp`:
   `memcpy(reply[1480], payload, length)` with no cap. Caller
   `handle_ipv4_fragment:594` passes reassembled lengths up to
   `IP_REASM_MAX_BYTES=65535`. Trigger: fragmented ICMP echo-request
   >1480 B with valid checksum → up to ~64 KB stack overwrite
   (stack-protector canary panic at minimum). Proven reachable.

### High

2. **DRM GEM u32 `pages` truncation → oversized memset** — **FIXED**
   (`pages` is now `size_t`; round-up wrap and `pages > UINT32_MAX`
   rejected; SG chunk arithmetic widened) —
   `kernel/src/drivers/gpu/drm/drm_gem.c:37-38,60-63`: user-controlled
   `size` (via `DRM_IOCTL_GEM_CREATE`, `drm.c:1730`, uncapped) is
   truncated to `uint32_t pages`, allocation follows the truncated
   count, then `memset(virt, 0, size)` runs for the full size.
   `size ≥ 2^44` → kernel heap corruption. Proven arithmetic.
3. **VirtIO-PCI capability walk: OOB index + unchecked BAR offsets** —
   **FIXED** (48-iteration bounded walk with config-space cap bound;
   `cap.bar >= 6` rejected before indexing; cfg regions validated
   `offset+length <= bar_size`; per-queue notify offset validated
   against the notify region in `virtio_pci_setup_queue`) —
   `kernel/src/drivers/virtio/virtio_pci.c:195` indexes
   `bar_virt[cap.bar]` (device byte, array of 6) with the bounds
   guard only on the map call; `:203-235` adds device `cap.offset`
   to the BAR base unchecked vs BAR size (MMIO into adjacent HHDM);
   `:137` walk has no iteration bound (cyclic `cap_next` hangs boot);
   `:407-409` `notify_off * notify_off_multiplier` unchecked before
   the write at `:470`.
4. **VirtIO shared-memory window + `pci_map_mmio` length wrap** —
   **FIXED** (shm window validated inside its BAR incl. phys-wrap;
   `pci_map_mmio` rejects phys+len wrap and >1 GiB, page-count loop) —
   `virtio_pci.c:166-167` never validates `shm_offset+shm_length`
   against the BAR; `drivers/pci/pci.c:624,630` computes
   `last=(phys+length-1)&~0xFFF` which wraps (contrast the guarded
   `acpi/uacpi_host.c:62`). Near-2^64 device length → arbitrary phys
   mapped as HHDM.
5. **MSI-X table phys: bad BIR becomes bare device offset** —
   **FIXED** (`bir >= 6`, zero BAR phys, wrapping BAR, and
   table-outside-BAR all rejected; BAR size probed if needed) —
   `drivers/pci/pci.c:702-704,713`: for `bir ≥ 6`, `pci_bar_phys`
   returns 0, so `table_phys` is the raw device offset, passes the
   null check if nonzero, and masked writes land at arbitrary low
   phys. No BAR-size check.
6. **Unvalidated on-disk `s_inode_size` → block-buffer overrun** —
   **FIXED** (both mounts reject non-pow2 / `<sizeof(inode)` /
   `>block_size`; read/write inode paths re-check and use u64 offset
   math) —
   `fs/ext2/ext2_mount.c:127-129`, `fs/ext4/ext4_mount.c:712-715`
   copy the u16 superblock field with no power-of-two / ≥128 /
   ≤block_size validation; `ext2_block.c:1083-1104,1127-1143` then
   does `memcpy(…, block_buf+offset, 128)` with
   `offset = (index*inode_size) % block_size` → up to 127 B overrun
   (write path corrupts adjacent memory), plus u32 wrap of
   `index*inode_size`. Default build; mount crafted image + read
   root inode. Proven.

### Medium

7. **`sys_mbind` no `addr+len` validation, per-page loop under
   `mm->lock`** — **FIXED** (range validated vs `USER_ADDR_MAX`;
   VMA-overlap iteration replaces per-page loop) —
   `syscalls/memory/sys_mm.c:2392,2414-2438`: `end`
   wraps, and huge non-wrapping `len` loops under lock. Local DoS.
   (Sibling `sys_madvise`/`sys_mincore` do validate.)
8. **AVM memslot GPA/HVA `+size` wrap** — **FIXED** (`gpa/hva+size`
   wrap rejected; MMIO guest access uses overflow-safe containment) —
   `avm/avm_dev.c:243-271`, `avm_mem.c:225-259`, `avm_mmio.c:166-177`: alignment checked,
   overflow/overlap arithmetic wraps → slot aliases low GPA.
   Privileged (`CAP_SYS_ADMIN`) only.
9. **AVM MMIO decoder reads past stack `code[16]`** —
   **FIXED** (`ea16`/`ea32_64` bounded by `code_len`, fail decode on overrun; all multi-byte reads checked).
   `avm_mmio.c:371-495`: prefix loop caps `p<14` but REX+opcode+
   ModRM push reads 1–8 B past the array; guest-controlled.
10. **`avm_smp_kick` unchecked CPU index / NULL deref** —
   **FIXED** (bounds + NULL guards in `avm_smp_kick`, `svm.c` run path/`fpu_guest_*`, `vmx.c` run path).
    `avm_smp.c:231-233` (same pattern `svm.c:850,1021,1073` run
    paths): `kick_expected[cpu]++`, `cpu_get_info(cpu)->apic_id`
    with no bounds/NULL check.
11. **LinuxKPI `strlcat` is `BUG_ON` instead of truncating** —
   **FIXED** (truncating `strlcat`; devres/percpu `BUG_ON`s replaced with non-panicking fallbacks).
    `linuxkpi/src/compat_stubs.c:104` (`ud2` panic) where an upstream
    caller fills connector names (`drm_dp_mst_topology`). Also
    `BUG_ON` devres double-add (`device.c:420,453`) and
    `BUG_ON(cpu >= MAX)` (`percpu.c:30,36`).
12. **DRM `CREATEPROPBLOB` raw `memcpy` from user pointer+length** —
    **FIXED** (ioctl now range-validates `arg` and `b->data`, stages via
    `copy_from_user` into a kernel buffer before `ascentdrm_blob_create`) —
    `drivers/gpu/drm/drm_prop.c:99-105` via `drm.c:2431-2436`: no
    `copy_from_user`/range validation (used elsewhere in the same
    file) → kernel fault / kernel-memory disclosure / 4 GiB alloc DoS.
13. **`heap_big_alloc` unchecked size additions** —
   **FIXED** (`size > SIZE_MAX - hdr - (PAGE_SIZE-1)` rejected).
    `mm/heap/heap_big.c:28-29`: `size + header` and page-rounding
    unchecked on the generic large-`kmalloc` path (checked siblings:
    `kcalloc`, `dma_alloc`). Near-`SIZE_MAX` wraps to a tiny alloc.
14. **USB HID descriptor walks read past buffer end** —
   **FIXED** (`desc_len` bounded by remaining bytes; parse clamped to actual transfer length).
    `drivers/usb/usb_kbd.c:847-901`, `usb_mouse.c:1132-1191`: checks
    `desc_len ≥ 9/7` but never `desc_len ≤ total_len-offset`
    (contrast `usb_audio.c:165`); short transfers also parsed.
15. **DTB parser: zero bounds checks** — `drivers/manager/dtb.c:24-49`:
   **FIXED** (header/totalsize validated, bounded token walk; ASan host test. Caveat: no caller-supplied blob length).
    `off_dt_struct/off_dt_strings`, unbounded token walk, firmware
    `data_len` in `p += …`, no `totalsize` check. aarch64 path only.
16. **FAT BPB geometry u32 wrap** — **FIXED** (u64 layout,
   device-capacity bound, FAT capacity >= last entry) —
   `fs/fat/fat.c:276-287` (+ `fat32.c:10` `cluster*4u`): crafted `num_fats*fat_size` wraps,
    `total_sectors` never checked vs device size → bogus mapping.
17. **LinuxKPI `seq_printf` breaks seq_file invariant** —
   **FIXED** (count clamped to `size-1` on truncation).
    `linuxkpi/src/file.c:479`: adds `vsnprintf` would-be length to
    `count`, can exceed `m->size`, no clamp.

### Medium-Low / Low (latent or probable)

18. **`sys_munmap` endpoint wrap** — **FIXED** (overflow-safe `length-1 > USER_ADDR_MAX-addr` check) — `sys_mm.c:982-995`:
    `is_user_pointer(addr+length-1)` wraps for huge lengths.
19. **IPv4 fragment bitmap 1-byte OOB** — **FIXED** (alloc/memset now
   use `IP_REASM_BITMAP_BYTES = (65535+7)/8 = 8192`) —
   `net/ipv4.c:523-572`:
    8191-byte bitmap, index `b>>3` reaches 8191 at offset ≥65528.
20. **IPv6 reply copy trusts Rust-parsed length in C** — **FIXED**
   (`payload_len`/`payload_length` checked `<= sizeof(reply)` before
   copy in both the Rust-ingress and C-fallback branches) —
    `net/ipv6.c:450-451`: `memcpy(reply[1460], …, payload_len)`
    unrevalidated (needs >1514 B frame; normally masked by MTU).
21. **TSC HPET recalibration mul overflow** — **FIXED** (`tsc_delta > UINT64_MAX/hz` rejected before multiply) — `cpu/tsc/tsc.c:172`:
    `(tsc_delta*hz)` u64 wraps with bogus firmware period → poisoned
    timer calibration.
22. **`memdup_user_nul`/`kstrndup` `len+1` wrap to `ZERO_SIZE_PTR`** — **FIXED** (`memdup_user_nul` and `kstrdup` reject `len==SIZE_MAX`; `kstrndup` verified already guarded by its `length==SIZE_MAX` check) —
    `linuxkpi/src/compat_stubs.c:25`, `slab.c:386` (latent: no
    default caller found).
23. **`vsnprintf` signed width parsing UB** — **FIXED** (width/prec/%*ph counts saturate at `INT_MAX`, `INT_MIN` negation saturates, `emit_padded` compares in `size_t`; UBSan host test) — `lib/string.c:902-1097`:
    unclamped `int width`, `%*` with `INT_MIN` negates (writes are
    bounded; impact is UB/truncation).
24. **Unbounded `1UL << order`** — **FIXED** (`alloc_pages` already capped by `MAX_PAGE_ORDER`; plain-order helper now guards `order>=63`, `dma_free_attrs` gets alloc-side overflow guard, i2c rejects count outside u16) — `linuxkpi/src/page.c:302`;
    unchecked rounding in `dma-mapping.c:140`; `(u16)count`
    truncation in `i2c.c:166`.
25. **Rust systemic posture** — **PARTIALLY FIXED** (latent arithmetic fixed: SCSI `needs_16` now checks count/LBA encoding limits with unit tests, GPT uses `checked_add(1)` with regression test; release `overflow-checks`/`panic=abort` posture and unchecked `le*` helpers + USB glue slice trust remain as documented residual risk — see below) — `kernel/rust/Cargo.toml:9-14`: release
    has no `overflow-checks` (wraps silently; dev/test differs) and
    the abort handler (`lib.rs:10-22`) is `cli;hlt` — any future
    panic = permanent hang. Latent arithmetic: SCSI `rw10`
    saturation (`usb/storage/scsi.rs:253-254`, unreachable via
    current caller), GPT `+1` (`storage/gpt.rs:301`, unreachable),
    unchecked `le16/32/64` helpers relying on caller validation
    (`fs/ext4.rs:36-43`, `sched/elf.rs:50-71`, `storage/gpt.rs:101-117`).
    USB block glue fabricates slices from C-supplied `count`
    (`usb/storage/glue.rs:452-477`) — contract-trusting `unsafe`.
26. **Misc low:** — **FIXED**: `sys_clone3`
    stack wrap (`sys_process_clone.c:1030`); mount-option size parse
    wrap (`sys_mount_api.c:183-241`, incl. mode/uid/gid accumulation);
    `(uint8_t)` GSI/APIC truncation (`cpu/irq/irq.c:110-111` —
    `ioapic_route_irq` widened to u32 with GSI/dest validation);
    `heap_get_info` unbounded `strcat` (`heap.c:146` — now
    size-bounded append through slab/big printers);
    `(uint32_t)` file-offset aliasing past 4 GiB (`vmm_fault.c:424`
    — cache/cluster paths skip or reject offsets >4 GiB instead of
    aliasing; full >4 GiB file-mmap support would need u64 page-cache
    offsets throughout); `1ULL<<cpu_id` unchecked
    (`tlb_shootdown.c:1035+` — `cpu_id >= MAX_CPUS` skipped in all
    mask/array loops); `hal_irq_restore` never `cli`s when saved
    IF=0 (`arch/x86_64/hal.c:47-50` — symmetric restore);
    HPET periodic divide-by-zero + PIT div-by-zero + HPET zero base
    (dead API, unreachable — now guarded); `CREATE_DUMB` fallback
    pitch/size wrap (`drm.c:1790` — bpp/dims/pitch validated in u64).
    Still open: aarch64 `height*pitch` uncapped
    (`arch/aarch64/boot.c:136-148`, aarch64 build only).

### Non-default-build-only (live with `USE_RUST=0`)

27. C fallback `ext4_get_extent_run` trusts on-disk `eh_entries`
    unbounded (`fs/ext4/ext4_extent.c:126-190`). — **REMOVED** with
    all C fallbacks (see B.11); Rust is now mandatory.
28. C GPT `gpt_validate_header` copies up to `header_size` (≤4 KiB)
    into a 92 B stack struct (`drivers/storage/gpt.c:317`). —
    **REMOVED** with all C fallbacks (see B.11).

Checked and clean: Rust production parsers (0 reachable panics, all
`unwrap/panic!` are in `#[cfg(test)]`; USB uses `.get()` throughout),
ISO9660/exFAT/FUSE parsing, NVMe/AHCI LBA bounds, `kcalloc`/
`dma_alloc`/`kmalloc_array` family, zram LZ4, `readv/writev` caps,
io_uring/seccomp/futex_waitv caps, `uaccess.asm`, panic-screen FB
validation.

---

## B. Unused slop (biggest first)

### Tests shipped in the production kernel (~15.5k lines)

1. `kernel/src/tests/**` — 54 objects compiled into the kernel
   (`GNUmakefile:600,611-614`); `--gc-sections` cannot reclaim them
   because callers reference the symbols unconditionally; execution
   is gated only at runtime by `boot_selftest=1` (`kernel.c:135`).
   ≥90 KB exported test symbols in the shipped binary. Includes
   **all 33 `src/tests/linuxkpi/linux/` files (11,264 lines)** linked
   via `LINUX_TEST_OBJ` whenever the Linux tree exists
   (`GNUmakefile:544-545,623`) and the 4 native `test_1a/1b/1c/
   phase0` files (1,443 lines). `test_fred` additionally runs
   whenever FRED is present, flag or not (`kinit/scheduler.c:52`).
   Correctly gated exceptions: `tests/lock/test_lockdiag.c`
   (`LOCKDIAG_SELFTEST`-ifdef'd) and `tests/nvme/nvme_selftest.c`
   (`NVME_SELFTEST`-ifdef'd, empty TU by default).

### Gate-dead / never-called files and subsystems

2. `kernel/linuxkpi/src/cfg80211.c` — **1,413 lines**, all 17 funcs
   zero callers in default build (only rtw88/rtw89/broadcom-wl,
   all default-off; wildcard at `GNUmakefile:496-497` ignores gates).
3. `kernel/src/net/linuxkpi_bridge.c` (+`.h`) — **847 lines**,
   zero includers/callers anywhere.
4. `kernel/linuxkpi/src/kpi_dmabuf_testdev.c` — **504 lines**:
   dev-aid `/dev/kpi_dmabuf` registered unconditionally in every
   production image (also a security item, see A-code-review).
5. `kernel/src/drivers/usb/usb_storage_probe.c` — 376 lines, dead
   unless cmdline contains `usb_storage_probe=1`.
6. `kernel/src/tests/linuxkpi/test_1c.c` — 431 lines, never wired
   (`test_1a/1b` only). Also `fs/fat/fat_selftest.c` (292 lines),
   `vfs_cache_phase{3,4,5}_stress_test` — test-only, no caller.
7. `kernel/src/drivers/manager/dtb.c` — 67 lines, dead on x86_64
   (aarch64 path only; see A.15).
8. `kernel/src/drivers/audio/pcspeaker.c` — whole file + header,
   0 callers (contains an unreachable divide-by-zero).
9. Subsystems with init but no consumers: SMBus transaction API
   (`drivers/i2c/smbus_piix4.c`, ~40 lines, 9 exports, 0 callers);
   rfkill (`drivers/rfkill/rfkill.c`, ~89 lines, zero registrants —
   header admits `/dev/rfkill` is always empty); LinuxKPI whole
   files `eventfd.c`, `folio.c`, `seq_buf_format.c`, `wait_bit.c`,
   `tasklet.c` (~279 lines, medium confidence — macro reachability
   caveat).
10. `kernel/src/lib/vane_tree.c` — 14-line host-test TU compiled
    into the kernel, sole export has 0 callers.
11. C fallbacks compiled out under default `USE_RUST=1` (~530 lines:
    fs/storage ~300 incl. the two HIGH-bug copies A.27–28;
    net/elf ~233). Dead in shipped config; live if `USE_RUST=0`.
    — **DONE**: Rust made mandatory (no `USE_RUST` toggle, per-object
    defines removed from `kernel/GNUmakefile`); all fallback branches
    deleted from tcp/ipv4/ipv6/mbr/gpt/ELF/ext4/USB (857 lines across
    10 files incl. second-order dead helpers `gpt_validate_header`,
    `gpt_read_entries`, CRC32 machinery, `handle_arp`, `handle_ra`,
    `g32`, plus 41 lines in `gpt.h`). Preprocessed equivalence vs the
    old `-DUSE_RUST_*=1` build verified byte-identical modulo those
    deletions; full kernel relinks clean.

### Dead functions (~77 driver exports + ~40 elsewhere)

12. Drivers (~1,160 lines verified): 11 dead HPET timer/watchdog
    exports (`hpet.c`, ~185 lines), legacy virtqueue API +
    `virtio_self_test` (~160), `uhci_self_test` + xhci/virtio-gpu
    phase stress tests, dead getters in `hda.c`/`sb16.c`, phantom
    ALSA card (`alsa_emu_register_vfs` advertises HDA card with no
    hardware), plus a long tail (`acpi_enter_s3`, `ioapic_unmask_irq`,
    `console_scroll_view`, `rtc_format_datetime`, `serial_get_char`, …).
13. mm/lib proven-dead (18 symbols, ~355 lines): `pmm_reclaim_region`
    (80), `vmm_clone_user_mappings` (46), `vma_merge_adjacent`,
    `kmem_cache_print_all`, `buddy_alloc_page_locked`, `numa_dump`,
    `atoui`, `page_copy_huge`, `heap_slab_alloc` stub-dup, …
14. sched/net proven-dead (21 symbols, ~328 lines):
    `sched_validate_runqueues`, `sched_print_tasks`, `epoll_get`,
    `socket_table_get`, netlink genl trio, `tcp_get_stats`, …
15. fs proven-dead: `ext2_unregister_mount` (also leaves stale mount
    on the active list), `vfs_mount` (superseded), `vfs_namespace_
    unshare`, `fat_variant_for_type`, `fat_mount_root`,
    `iso9660_mount` (superseded by `_ex` variants).
16. cpu/arch: `vmx_cpu_disable`, `pic_clear_mask`, `irq_test_trigger`,
    `tsc_set_mhz`, `hal_is_initialized`, `cpu_has_lkgs`, 3 dead
    page-ops variants retained by the single NASM `.text`
    (`page_ops.asm:192,240,330`), dead header `arch/x86_64/hal_arch.h`.
17. Rust (14 symbols, small): `rust_tcp_parse_options` (declared in
    C, never called), `rust_udp_parse_v6` wrapper,
    `scsi::start_stop/prevent_removal`, several `usb/kernel.rs`
    helpers, test-only `Endpoint::number`/`Device::command_sectors`,
    empty `QUIRKS` table (all quirk branches dead), vestigial
    `rust_usb_device_probe`, dead decl `usb_rust_dma_phys`.
    The `deny(clippy::unwrap_used, indexing_slicing, panic)` in
    `usb/mod.rs:5-10` is unenforced (no clippy in build; `-Awarnings`
    hides `dead_code`).
18. Headers/misc: 5 test-only stub headers under `src/include/linux/`
    (422 lines, incl. `bitmap.h`, `slab.h`); 8 headers duplicated
    divergently between `src/include/linux/` and
    `linuxkpi/include/linux/`; 2 dead `-D` renames
    (`GNUmakefile:520-521`: `trace_amdgpu_vm_bo_update` target
    appears nowhere, non-`_pasid` `amdgpu_vm_get_task_info` dead on
    the pinned import); duplicate `sys_membarrier` registration
    (`sys_process.c` stub overwritten by `sys_arch.c`); fake-success
    stubs in `linuxkpi/src/drm_compat.c` (regulators/chrdev/aperture
    return 0 without acting).

---

## C. Cleared — NOT slop (do not delete)

- `src/syscalls/vdso.c`: filtered from kernel objects because it is
  built as the userspace `vdso.so` and `incbin`'d
  (`GNUmakefile:611,713-715`, `vdso_blob.asm`).
- `src/arch/aarch64/**` (5,691 lines): dead only in the default
  x86_64 build; fully wired in its own `ARCH=aarch64` build.
- `kernel/cc-runtime/src/freestanding-lgrt.c` (18,467 lines):
  compiler-generated calls are grep-invisible; float/complex bulk is
  ifdef'd out and the rest is gc-stripped. Build-time slop only.
- `rb_replace_node`/`rb_first_postorder`/`rb_next_postorder`
  (`lib/rbtree.c`): declared ABI for imported amdgpu linking.
- Selectable alternatives, config-dead by design: `eevdf.c` vs
  `pulse.c` sched backends; `LOCKDIAG=0` stub tail in `lockdiag.c`;
  FRED vs IDT, PIC vs LAPIC EOI, multiboot BIOS32 vs EFI64 entries;
  intentional `-ENOSYS` stubs (`sys_landlock_unsupported`,
  `sys_userfaultfd`, FSPICK, `sys_open_by_handle_at`).
- `uacpi_kernel_*` exports (used by the uACPI library);
  `usb_rust_*` glue (used by Rust); `strncasecmp`/`strnchrnul`
  (called by compiled `kernel/linux/lib/bitmap-str.c`);
  `rave_tree_selftest` (production boot path, `vfs.c:3616`).

## Suggested fix order

1. ~~A.1 (ICMP fragment stack smash) — remote, proven.~~ **DONE**
2. ~~A.2, A.12 (user-triggerable DRM paths), A.6 (crafted disk image).~~
   **DONE**
3. ~~A.3–A.5 (device-controlled BAR/cap arithmetic; audit `pci_map_mmio`
   callers).~~ **DONE** — all Critical/High/Medium items in section A
   are fixed; only the Medium-Low/Low tail (items 18–26, minus fixed
   19/20) and the slop items below remain.
4. Gate all `src/tests/**` + `LINUX_TEST_OBJ` behind a build flag
   (not runtime), and gate-or-delete `kpi_dmabuf_testdev.c` (B.1, B.4).
5. Per-gate exclusion in the `linuxkpi/src` wildcard (B.2) and delete
   `linuxkpi_bridge.c` (B.3); then sweep B.12–B.17 dead exports.
6. Decide the Rust posture (B.17/A.25): enforce clippy in CI or drop
   the `deny`, surface `dead_code`, and decide explicitly on release
   `overflow-checks` (note: with `panic=abort`+`cli;hlt` handler,
   enabling it trades silent wraps for hangs).
