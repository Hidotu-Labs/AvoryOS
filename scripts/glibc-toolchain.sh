#!/bin/sh
# Download the prebuilt x86_64 GCC cross-compiler used to build AvoryOS
# userland. The libc sysroot comes from the Axon rootfs, not this toolchain.

set -eu

TOOLCHAIN_VERSION="2024.02-1"
TOOLCHAIN_TARBALL="x86-64--glibc--stable-${TOOLCHAIN_VERSION}.tar.bz2"
TOOLCHAIN_URL="https://toolchains.bootlin.com/downloads/releases/toolchains/x86-64/tarballs/${TOOLCHAIN_TARBALL}"

ROOT_DIR=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
OUTPUT_DIR="$ROOT_DIR/toolchain/x86_64-linux-glibc"
BUILD_DIR="$ROOT_DIR/build/glibc-toolchain"
TARBALL_PATH="$BUILD_DIR/$TOOLCHAIN_TARBALL"
PARTIAL_PATH="$TARBALL_PATH.part"
TARGET_CC="$OUTPUT_DIR/bin/x86_64-buildroot-linux-gnu-gcc"

mkdir -p "$BUILD_DIR" "$ROOT_DIR/toolchain"

download_toolchain() {
    echo "--- Downloading prebuilt GCC cross-compiler from Bootlin ---"
    echo "    $TOOLCHAIN_URL"
    attempt=0
    while [ "$attempt" -lt 2 ]; do
        attempt=$((attempt + 1))
        echo "--- Download attempt $attempt/2 ---"
        if curl -fL \
            --connect-timeout 8 \
            --speed-time 30 --speed-limit 1024 \
            --retry 1 --retry-all-errors --retry-delay 2 \
            -C - -o "$PARTIAL_PATH" "$TOOLCHAIN_URL"; then
            mv -f "$PARTIAL_PATH" "$TARBALL_PATH"
            return 0
        fi
        echo "[!] Download attempt $attempt failed." >&2
        sleep 2
    done
    echo "[!] Failed to download $TOOLCHAIN_TARBALL from $TOOLCHAIN_URL" >&2
    echo "    Partial file kept at $PARTIAL_PATH for resume on next run." >&2
    return 1
}

setup_host_toolchain() {
    echo "[!] Bootlin download is unavailable; falling back to the host x86_64 GCC toolchain." >&2
    mkdir -p "$OUTPUT_DIR/bin"
    for tool in gcc g++ cpp ar as ld nm objcopy objdump ranlib strip; do
        case "$tool" in
            gcc) host_tool="/usr/bin/x86_64-linux-gnu-gcc" ;;
            g++) host_tool="/usr/bin/x86_64-linux-gnu-g++" ;;
            *) host_tool="/usr/bin/$tool" ;;
        esac
        if [ ! -x "$host_tool" ]; then
            echo "[!] Host tool not found: $host_tool" >&2
            return 1
        fi
        wrapper="$OUTPUT_DIR/bin/x86_64-buildroot-linux-gnu-$tool"
        printf '#!/bin/sh\nexec %s "$@"\n' "$host_tool" > "$wrapper"
        chmod +x "$wrapper"
    done
}

if [ ! -x "$TARGET_CC" ]; then
    if [ ! -f "$TARBALL_PATH" ]; then
        if ! download_toolchain; then
            if [ "${AVORY_TOOLCHAIN_ALLOW_HOST_FALLBACK:-1}" = "1" ] && [ "$(uname -m)" = "x86_64" ]; then
                setup_host_toolchain
            else
                exit 1
            fi
        fi
    fi

    if [ -f "$TARBALL_PATH" ]; then
        echo "--- Extracting prebuilt GCC cross-compiler ---"
        mkdir -p "$OUTPUT_DIR"
        tar -xjf "$TARBALL_PATH" -C "$OUTPUT_DIR" --strip-components=1
    fi
else
    echo "Prebuilt GCC cross-compiler already exists at $OUTPUT_DIR."
fi

if [ ! -x "$TARGET_CC" ]; then
    echo "[!] Cross-compiler was not installed at $TARGET_CC." >&2
    exit 1
fi

# The compiler's bundled fixincludes were generated for its old sysroot.
# Always use the Axon rootfs pthread header with the target glibc 2.44 ABI.
rm -f "$OUTPUT_DIR"/lib/gcc/*/*/include-fixed/pthread.h

# Preserve the compiler aliases used by existing build scripts.
for tool in gcc g++ cpp ar as ld nm objcopy objdump ranlib strip; do
    if [ -f "$OUTPUT_DIR/bin/x86_64-buildroot-linux-gnu-$tool" ]; then
        ln -sfn "x86_64-buildroot-linux-gnu-$tool" "$OUTPUT_DIR/bin/x86_64-linux-$tool"
        ln -sfn "x86_64-buildroot-linux-gnu-$tool" "$OUTPUT_DIR/bin/x86_64-linux-gnu-$tool"
    fi
done

echo "GCC cross-compiler ready. Build userland with the Axon rootfs as --sysroot."
