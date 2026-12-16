#!/usr/bin/env python3
"""Phase 9H final benchmark comparison driver.

Compares 5 configurations sequentially (never concurrently) in balanced/reversed
boot order using the preserved Phase 8 reference binaries and Phase 9 builds:
  - A9-eevdf (Corrected EEVDF)
  - B8-pulse-rb-opt (Phase 8 PULSE RB-tree)
  - B9-pulse-rb (Phase 9 PULSE RB-tree)
  - C8-pulse-bucket-opt (Phase 8 PULSE Bucket)
  - C9-pulse-bucket (Phase 9 PULSE Bucket)

Usage: python3 scripts/phase9_run.py [--boots 2] [--host-rounds 3]
Raw results: build/phase9/final/
"""
import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build" / "phase9" / "final"
KDIR = OUT / "kernels"

LABELS = [
    "A9-eevdf",
    "B8-pulse-rb-opt",
    "B9-pulse-rb",
    "C8-pulse-bucket-opt",
    "C9-pulse-bucket",
]


def run(cmd, env=None, timeout=1200):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    t0 = time.time()
    p = subprocess.run([str(c) for c in cmd], cwd=ROOT, env=env, timeout=timeout)
    print(f"  -> rc={p.returncode} in {time.time()-t0:.1f}s", flush=True)
    return p.returncode


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--boots", type=int, default=2)
    ap.add_argument("--host-rounds", type=int, default=3)
    ap.add_argument("--skip-host", action="store_true")
    ap.add_argument("--skip-guest", action="store_true")
    args = ap.parse_args()

    for lbl in LABELS:
        k = KDIR / lbl
        if not k.exists():
            raise FileNotFoundError(f"Missing kernel {k}")

    if not args.skip_host:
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
        for r in range(args.boots):
            order = LABELS if r % 2 == 0 else list(reversed(LABELS))
            for label in order:
                env = dict(os.environ, AVORY_TEST_KERNEL=str(KDIR / label))
                cmd = [
                    sys.executable,
                    str(ROOT / "scripts/tests/test_pulse7_bench_boot.py"),
                    "--label", label,
                    "--cpus", "4",
                    "--attempt", str(r),
                    "--keep", str(guest_dir),
                ]
                print(f"guest {label} attempt={r}", flush=True)
                rc = run(cmd, env=env, timeout=900)
                if rc != 0:
                    print(f"!!! guest {label} attempt={r} FAILED rc={rc}", flush=True)

    print("phase9 final run done ->", OUT)


if __name__ == "__main__":
    main()
