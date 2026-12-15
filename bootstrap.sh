#!/bin/sh

set -e

# Repository URLs
CC_RUNTIME_URL="https://github.com/osdev0/cc-runtime.git"
LIMINE_PROTOCOL_URL="https://github.com/limine-bootloader/limine-protocol.git"
FREESTND_C_HDRS_URL="https://github.com/osdev0/freestnd-c-hdrs-0bsd.git"
# uACPI is the kernel's ACPI implementation. kernel/src/acpi/uacpi_host.c
# implements its kernel API, which changes between upstream versions, so it is
# pinned: bump UACPI_COMMIT deliberately and rebuild.
UACPI_URL="https://github.com/uACPI/uACPI.git"
UACPI_COMMIT="f685f42d5ca6619514b99dac85e9b21cae868d09"

# Function to setup a dependency
setup_dep() {
    local dir=$1
    local url=$2

    echo "--- Setting up $dir ---"

    if [ ! -d "$dir" ] || [ -z "$(ls -A "$dir" 2>/dev/null)" ]; then
        echo "Cloning $url into $dir..."
        rm -rf "$dir"
        git clone "$url" "$dir" --depth=1
    else
        echo "$dir already exists and is not empty. Skipping clone."
    fi
}

# Like setup_dep, but keeps the checkout at an exact commit: clones it when
# missing and moves an existing checkout when the pin changes.
setup_pinned_dep() {
    local dir=$1
    local url=$2
    local commit=$3

    echo "--- Setting up $dir @ $(echo "$commit" | cut -c1-12) ---"

    if [ -d "$dir/.git" ] && [ "$(git -C "$dir" rev-parse HEAD 2>/dev/null)" = "$commit" ]; then
        echo "$dir is at the pinned commit."
        return
    fi
    if [ -d "$dir/.git" ]; then
        if [ -n "$(git -C "$dir" status --porcelain)" ]; then
            echo "error: $dir has local changes and is not at $commit; commit or discard them first." >&2
            exit 1
        fi
    else
        # Missing, or a plain copy without git metadata: start over.
        rm -rf "$dir"
        mkdir -p "$dir"
        git -C "$dir" init -q
        git -C "$dir" remote add origin "$url"
    fi
    echo "Fetching $commit from $url..."
    git -C "$dir" fetch -q --depth=1 origin "$commit"
    git -C "$dir" -c advice.detachedHead=false checkout -q FETCH_HEAD
}

mkdir -p kernel

setup_dep "kernel/cc-runtime" "$CC_RUNTIME_URL"
setup_dep "kernel/limine-protocol" "$LIMINE_PROTOCOL_URL"
setup_dep "kernel/freestnd-c-hdrs" "$FREESTND_C_HDRS_URL"
setup_pinned_dep "kernel/uacpi" "$UACPI_URL" "$UACPI_COMMIT"
echo "--- Setting up prebuilt GCC cross-compiler ---"
chmod +x scripts/glibc-toolchain.sh
./scripts/glibc-toolchain.sh

if [ "${AVORY_BOOTSTRAP_SKIP_ROOTFS:-0}" != "1" ]; then
    echo "--- Setting up Axon root filesystem ---"
    bash scripts/setup-rootfs.sh
    mkdir -p build/arch
    touch build/arch/.built
fi

echo "All dependencies have been set up."
