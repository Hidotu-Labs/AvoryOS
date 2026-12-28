#!/usr/bin/env python3
"""Keep one random kernel build tag per distinct kernel source state."""

from __future__ import annotations

import hashlib
import secrets
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
STATE = ROOT / "build" / "kernel-build-tag"
INPUT_DIRS = (ROOT / "kernel" / "src", ROOT / "kernel" / "linuxkpi", ROOT / "kernel" / "linux")
INPUT_FILES = (ROOT / "kernel" / "GNUmakefile", ROOT / "kernel" / "linux-objects.mk",
               *sorted((ROOT / "kernel" / "linker-scripts").glob("*")))


def source_fingerprint(input_dirs: tuple[Path, ...]) -> str:
    digest = hashlib.sha256()
    files = set(INPUT_FILES)
    for directory in input_dirs:
        if directory.exists():
            files.update(path for path in directory.rglob("*") if path.is_file())
    for path in sorted(files):
        if not path.is_file():
            continue
        digest.update(path.relative_to(ROOT).as_posix().encode())
        digest.update(b"\0")
        with path.open("rb") as source:
            for chunk in iter(lambda: source.read(1024 * 1024), b""):
                digest.update(chunk)
        digest.update(b"\0")
    return digest.hexdigest()


def main() -> None:
    aarch64 = sys.argv[1:] == ["--aarch64"]
    state = STATE.with_name("kernel-build-tag-aarch64") if aarch64 else STATE
    fingerprint = source_fingerprint(INPUT_DIRS[:1] if aarch64 else INPUT_DIRS)
    previous = state.read_text().split() if state.exists() else []
    if len(previous) == 2 and previous[0] == fingerprint:
        tag = previous[1]
    else:
        tag = "".join(secrets.choice("ABCDEFGHJKLMNPQRSTUVWXYZ23456789") for _ in range(5))
        state.parent.mkdir(parents=True, exist_ok=True)
        temporary = state.with_suffix(".tmp")
        temporary.write_text(f"{fingerprint} {tag}\n")
        temporary.replace(state)
    print(tag)


if __name__ == "__main__":
    main()
