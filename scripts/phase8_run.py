#!/usr/bin/env python3
"""Phase 8 final validation driver.

Builds optimized PULSE kernels (RB/Bucket, +window-off RB ablation), then
runs, sequentially (never concurrent):
  1. host unit/differential tests + host microbench (3 interleaved rounds)
  2. Phase 7 guest suite on: corrected EEVDF (orig), original Phase 7
     PULSE RB, optimized Phase 8 PULSE RB, original Phase 7 PULSE Bucket,
     optimized Phase 8 PULSE Bucket, optimized RB window-off ablation
     (2 boots each, rotated order)
  3. Phase 8A yield-fairness gate on optimized RB/Bucket
  4. Phase 6 runtime gate on optimized RB/Bucket at 1/2/4/8 vCPUs

Original Phase 7 kernels are the saved binaries from build/phase7/kernels
(copied to build/phase8/orig-kernels at Phase 8 start) — they are NOT
rebuilt, so the comparison is against the exact Phase 7 reference.

Usage: python3 scripts/phase8_run.py [--boots 2] [--skip-build] [--skip-guest]
Raw results: build/phase8/final/
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build" / "phase8" / "final"
ORIG = ROOT / "build" / "phase8" / "orig-kernels"

# label -> (kernel path or None=build, make vars)
CONFIGS = {
    "A-eevdf": (ROOT / "build/phase8/kernels/A8-eevdf-timerfix", None),
    "B7-pulse-rb-orig": (ORIG / "B-pulse-rb", None),
    "B8-pulse-rb-opt": (None, dict(SCHED_POLICY_BACKEND="pulse", PULSE_RQ_BACKEND="rbtree", PULSE_WINDOW="1", SCHED_HRTICK="0")),
    "C7-pulse-bucket-orig": (ORIG / "C-pulse-bucket", None),
    "C8-pulse-bucket-opt": (None, dict(SCHED_POLICY_BACKEND="pulse", PULSE_RQ_BACKEND="bucket", PULSE_WINDOW="1", SCHED_HRTICK="0")),
    "G8-pulse-rb-win0": (None, dict(SCHED_POLICY_BACKEND="pulse", PULSE_RQ_BACKEND="rbtree", PULSE_WINDOW="0", SCHED_HRTICK="0")),
}


def run(cmd, env=None, timeout=1200):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    t0 = time.time()
    p = subprocess.run([str(c) for c in cmd], cwd=ROOT, env=env, timeout=timeout)
    print(f"  -> rc={p.returncode} in {time.time()-t0:.1f}s", flush=True)
    return p.returncode


def build_config(label, vars_):
    args = ["make", "-C", "kernel", "-j12"] + [f"{k}={v}" for k, v in vars_.items()]
    if run(args) != 0:
        raise RuntimeError(f"build failed {label}")
    src = ROOT / "kernel/bin-x86_64/kernel"
    dst_dir = OUT / "kernels"
    dst_dir.mkdir(parents=True, exist_ok=True)
    dst = dst_dir / label
    shutil.copy2(src, dst)
    stripped = dst_dir / (label + ".stripped")
    shutil.copy2(src, stripped)
    subprocess.run(["strip", "--strip-all", str(stripped)], check=True)
    meta = {"label": label, "make_vars": vars_, "stripped_bytes": stripped.stat().st_size,
            "stripped_sha256": hashlib.sha256(stripped.read_bytes()).hexdigest()}
    (dst_dir / (label + ".json")).write_text(json.dumps(meta, indent=1))
    return dst


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--boots", type=int, default=2)
    ap.add_argument("--host-rounds", type=int, default=3)
    ap.add_argument("--skip-build", action="store_true")
    ap.add_argument("--skip-guest", action="store_true")
    ap.add_argument("--skip-host", action="store_true")
    args = ap.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)

    # orig A kernel may only exist in phase7 kernels dir; copy if needed
    if not (ORIG / "A-eevdf").exists() and (ROOT / "build/phase7/kernels/A-eevdf").exists():
        ORIG.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / "build/phase7/kernels/A-eevdf", ORIG / "A-eevdf")

    kernels = {}
    for label, (path, vars_) in CONFIGS.items():
        if vars_ is None:
            kernels[label] = path
        elif args.skip_build:
            kernels[label] = OUT / "kernels" / label
        else:
            kernels[label] = build_config(label, vars_)

    if not args.skip_host:
        log = OUT / "host-unit-tests.log"
        with log.open("w") as fh:
            for c in (["make", "-C", "scripts/tests/pulse", "clean"],
                      ["make", "-C", "scripts/tests/pulse", "test"],
                      ["make", "-C", "scripts/tests/pulse", "pulse7_bench_rb", "pulse7_bench_rb_win0",
                       "pulse7_bench_bucket", "pulse7_bench_bucket_win0"]):
                fh.write("+ " + " ".join(c) + "\n"); fh.flush()
                p = subprocess.run(c, cwd=ROOT, stdout=fh, stderr=subprocess.STDOUT, timeout=900)
                fh.write(f"rc={p.returncode}\n"); fh.flush()
                if p.returncode != 0:
                    raise RuntimeError(f"host tests failed: {c}")
        host_dir = OUT / "host"
        host_dir.mkdir(parents=True, exist_ok=True)
        variants = ["pulse7_bench_rb", "pulse7_bench_rb_win0", "pulse7_bench_bucket", "pulse7_bench_bucket_win0"]
        for r in range(args.host_rounds):
            order = variants[r % 4:] + variants[:r % 4] if r else variants
            if r % 2 == 1:
                order = list(reversed(order))
            for v in order:
                out = host_dir / f"{v}-r{r}.jsonl"
                with out.open("w") as fh:
                    p = subprocess.run([str(ROOT / "scripts/tests/pulse" / v)], stdout=fh, timeout=600)
                print(f"host {v} r{r} rc={p.returncode}", flush=True)
                if p.returncode != 0:
                    raise RuntimeError(v)

    if not args.skip_guest:
        guest_dir = OUT / "guest"
        guest_dir.mkdir(parents=True, exist_ok=True)
        labels = list(CONFIGS)
        for r in range(args.boots):
            order = labels if r % 2 == 0 else list(reversed(labels))
            for label in order:
                env = dict(os.environ, AVORY_TEST_KERNEL=str(kernels[label]))
                cmd = [sys.executable, str(ROOT / "scripts/tests/test_pulse7_bench_boot.py"),
                       "--label", label, "--cpus", "4", "--attempt", str(r), "--keep", str(guest_dir)]
                print(f"guest {label} attempt={r}", flush=True)
                rc = run(cmd, env=env, timeout=900)
                if rc != 0:
                    print(f"!!! guest {label} attempt={r} FAILED rc={rc}", flush=True)
        # yield gate on optimized kernels
        for label in ("B8-pulse-rb-opt", "C8-pulse-bucket-opt"):
            env = dict(os.environ, AVORY_TEST_KERNEL=str(kernels[label]))
            cmd = [sys.executable, str(ROOT / "scripts/tests/test_pulse8_yield_boot.py"),
                   "--label", label, "--cpus", "4", "--keep", str(OUT / "yield-gate")]
            print(f"yield gate {label}", flush=True)
            run(cmd, env=env, timeout=600)
        # Phase 6 runtime gate at 1/2/4/8 vCPUs on optimized kernels
        gate_log = OUT / "phase6-gate-summary.txt"
        with gate_log.open("w") as fh:
            for label in ("B8-pulse-rb-opt", "C8-pulse-bucket-opt"):
                for cpus in (1, 2, 4, 8):
                    fh.write(f"=== GATE {label} {cpus}cpu\n"); fh.flush()
                    env = dict(os.environ, AVORY_TEST_KERNEL=str(kernels[label]))
                    p = subprocess.run([sys.executable, str(ROOT / "scripts/tests/test_pulse_runtime_boot.py"),
                                        "--cpus", str(cpus), "--repeat", "1"],
                                       cwd=ROOT, env=env, stdout=fh, stderr=subprocess.STDOUT, timeout=600)
                    fh.write(f"rc={p.returncode} {label} {cpus}cpu\n"); fh.flush()
    print("phase8 final run done ->", OUT)


if __name__ == "__main__":
    main()
