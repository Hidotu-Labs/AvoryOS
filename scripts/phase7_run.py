#!/usr/bin/env python3
"""Phase 7 driver: build all scheduler configs, run host microbenchmarks and
guest (QEMU/KVM) benchmark boots sequentially in rotated order, save raw
results under build/phase7/.

Usage:
  python3 scripts/phase7_run.py [--boots 2] [--cpus 4] [--skip-build]
                                [--skip-host] [--skip-guest] [--only label,...]

Configs:
  A eevdf                EEVDF corrected baseline, HRTICK=0
  B pulse-rb             PULSE RB-tree, Window=1, HRTICK=0
  C pulse-bucket         PULSE Bucket,  Window=1, HRTICK=0
  D pulse-rb-hrtick      PULSE RB-tree, Window=1, HRTICK=1
  E pulse-bucket-hrtick  PULSE Bucket,  Window=1, HRTICK=1
  F eevdf-hrtick         EEVDF, HRTICK=1 (timer-resolution control)
  G pulse-rb-win0        PULSE RB-tree, Window=0 (window ablation)
"""
import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build" / "phase7"

CONFIGS = {
    "A-eevdf": dict(SCHED_POLICY_BACKEND="eevdf", PULSE_RQ_BACKEND="rbtree", PULSE_WINDOW="1", SCHED_HRTICK="0"),
    "B-pulse-rb": dict(SCHED_POLICY_BACKEND="pulse", PULSE_RQ_BACKEND="rbtree", PULSE_WINDOW="1", SCHED_HRTICK="0"),
    "C-pulse-bucket": dict(SCHED_POLICY_BACKEND="pulse", PULSE_RQ_BACKEND="bucket", PULSE_WINDOW="1", SCHED_HRTICK="0"),
    "D-pulse-rb-hrtick": dict(SCHED_POLICY_BACKEND="pulse", PULSE_RQ_BACKEND="rbtree", PULSE_WINDOW="1", SCHED_HRTICK="1"),
    "E-pulse-bucket-hrtick": dict(SCHED_POLICY_BACKEND="pulse", PULSE_RQ_BACKEND="bucket", PULSE_WINDOW="1", SCHED_HRTICK="1"),
    "F-eevdf-hrtick": dict(SCHED_POLICY_BACKEND="eevdf", PULSE_RQ_BACKEND="rbtree", PULSE_WINDOW="1", SCHED_HRTICK="1"),
    "G-pulse-rb-win0": dict(SCHED_POLICY_BACKEND="pulse", PULSE_RQ_BACKEND="rbtree", PULSE_WINDOW="0", SCHED_HRTICK="0"),
}


def run(cmd, env=None, log=None, timeout=None):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    t0 = time.time()
    p = subprocess.run([str(c) for c in cmd], cwd=ROOT, env=env, timeout=timeout)
    print(f"  -> rc={p.returncode} in {time.time()-t0:.1f}s", flush=True)
    return p.returncode


def build_config(label, vars_):
    args = ["make", "-C", "kernel", "-j12"] + [f"{k}={v}" for k, v in vars_.items()]
    rc = run(args)
    if rc != 0:
        raise RuntimeError(f"build failed for {label}")
    src = ROOT / "kernel/bin-x86_64/kernel"
    dst_dir = OUT / "kernels"
    dst_dir.mkdir(parents=True, exist_ok=True)
    dst = dst_dir / label
    shutil.copy2(src, dst)
    # stripped size = what boot_probe ships in the ISO
    stripped = dst_dir / (label + ".stripped")
    shutil.copy2(src, stripped)
    subprocess.run(["strip", "--strip-all", str(stripped)], check=True)
    h = hashlib.sha256(stripped.read_bytes()).hexdigest()
    meta = {"label": label, "make_vars": vars_, "unstripped_bytes": src.stat().st_size,
            "stripped_bytes": stripped.stat().st_size, "stripped_sha256": h}
    (dst_dir / (label + ".json")).write_text(json.dumps(meta, indent=1))
    print(f"  {label}: stripped={meta['stripped_bytes']} sha256={h[:16]}...", flush=True)
    return dst


def host_rounds(rounds):
    host_dir = OUT / "host"
    host_dir.mkdir(parents=True, exist_ok=True)
    variants = ["pulse7_bench_rb", "pulse7_bench_rb_win0", "pulse7_bench_bucket", "pulse7_bench_bucket_win0"]
    # build host bench binaries first
    run(["make", "-C", "scripts/tests/pulse"] + variants)
    for r in range(rounds):
        order = variants[r % len(variants):] + variants[:r % len(variants)] if r else variants
        if r % 2 == 1:
            order = list(reversed(order))
        for v in order:
            out = host_dir / f"{v}-r{r}.jsonl"
            print(f"host bench {v} round {r} -> {out}", flush=True)
            with out.open("w") as fh:
                p = subprocess.run([str(ROOT / "scripts/tests/pulse" / v)], stdout=fh, timeout=600)
            print(f"  rc={p.returncode} lines={sum(1 for _ in out.open())}", flush=True)
            if p.returncode != 0:
                raise RuntimeError(f"host bench {v} failed")


def host_unit_tests():
    log = OUT / "host-unit-tests.log"
    with log.open("w") as fh:
        cmds = [
            ["make", "-C", "scripts/tests/pulse", "clean"],
            ["make", "-C", "scripts/tests/pulse", "test"],
        ]
        for c in cmds:
            fh.write("+ " + " ".join(c) + "\n"); fh.flush()
            p = subprocess.run(c, cwd=ROOT, stdout=fh, stderr=subprocess.STDOUT, timeout=600)
            fh.write(f"rc={p.returncode}\n"); fh.flush()
            if p.returncode != 0:
                raise RuntimeError(f"host unit tests failed: {c}; see {log}")
    print(f"host unit tests OK -> {log}", flush=True)


def guest_boots(labels, boots, cpus):
    guest_dir = OUT / "guest"
    guest_dir.mkdir(parents=True, exist_ok=True)
    seq = []
    for r in range(boots):
        order = list(labels) if r % 2 == 0 else list(reversed(labels))
        for label in order:
            seq.append((label, r))
    for label, attempt in seq:
        kernel = OUT / "kernels" / label
        if not kernel.exists():
            print(f"skip guest {label}: no kernel", flush=True)
            continue
        env = dict(os.environ, AVORY_TEST_KERNEL=str(kernel))
        cmd = [sys.executable, str(ROOT / "scripts/tests/test_pulse7_bench_boot.py"),
               "--label", label, "--cpus", str(cpus), "--attempt", str(attempt),
               "--keep", str(guest_dir)]
        print(f"guest boot {label} attempt={attempt} cpus={cpus}", flush=True)
        rc = run(cmd, env=env, timeout=900)
        if rc != 0:
            print(f"!!! guest boot {label} attempt={attempt} FAILED rc={rc} (continuing)", flush=True)
            (guest_dir / f"FAIL-{label}-{cpus}cpu-{attempt:03d}.txt").write_text(f"rc={rc}\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--boots", type=int, default=2, help="guest boots per config (rotated order)")
    ap.add_argument("--host-rounds", type=int, default=3)
    ap.add_argument("--cpus", type=int, default=4)
    ap.add_argument("--skip-build", action="store_true")
    ap.add_argument("--skip-host", action="store_true")
    ap.add_argument("--skip-guest", action="store_true")
    ap.add_argument("--only", default=None, help="comma-separated config labels")
    args = ap.parse_args()

    OUT.mkdir(parents=True, exist_ok=True)
    labels = [l for l in CONFIGS if not args.only or l in args.only.split(",")]
    env_meta = {
        "host_uname": platform.uname()._asdict(),
        "python": sys.version,
        "cpus_host": os.cpu_count(),
        "configs": {l: CONFIGS[l] for l in labels},
        "started": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "commands": {
            "build": "make -C kernel -j12 SCHED_POLICY_BACKEND=<eevdf|pulse> PULSE_RQ_BACKEND=<rbtree|bucket> PULSE_WINDOW=<0|1> SCHED_HRTICK=<0|1>",
            "host_bench": "scripts/tests/pulse/pulse7_bench_{rb,rb_win0,bucket,bucket_win0}",
            "guest": "AVORY_TEST_KERNEL=build/phase7/kernels/<label> python3 scripts/tests/test_pulse7_bench_boot.py --label <label> --cpus 4",
        },
    }
    # hardware identity
    try:
        cpuinfo = Path("/proc/cpuinfo").read_text(errors="replace")
        for line in cpuinfo.splitlines():
            if line.startswith("model name"):
                env_meta["cpu_model"] = line.split(":", 1)[1].strip()
                break
        qemu = subprocess.run(["qemu-system-x86_64", "--version"], capture_output=True, text=True)
        env_meta["qemu"] = qemu.stdout.splitlines()[0] if qemu.stdout else "unknown"
        km = subprocess.run(["uname", "-a"], capture_output=True, text=True)
        env_meta["host_kernel"] = km.stdout.strip()
    except Exception as e:
        env_meta["env_error"] = str(e)
    (OUT / "environment.json").write_text(json.dumps(env_meta, indent=1))
    print(json.dumps(env_meta, indent=1), flush=True)

    if not args.skip_build:
        for label in labels:
            build_config(label, CONFIGS[label])
    if not args.skip_host:
        host_unit_tests()
        host_rounds(args.host_rounds)
    if not args.skip_guest:
        guest_boots(labels, args.boots, args.cpus)
    print("phase7_run done. Raw results in", OUT)


if __name__ == "__main__":
    main()
