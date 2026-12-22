#!/bin/sh
# fetch-broadcom-wl.sh -- unpack the pinned Arch broadcom-wl-dkms package into
# build/broadcom-wl-dkms, where kernel/GNUmakefile looks for it
# (KPI_BROADCOM_WL_DIR). Kept outside kernel/linux/ because
# scripts/linux-import.sh replaces that tree wholesale.
#
# The download is pinned by version and sha256 (signature checked against the
# Arch keyring when the pin was taken). Exits 0 without building Wi-Fi support
# when offline, so a kernel build never fails on this step.

set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PKG="broadcom-wl-dkms-6.30.223.271-50-x86_64.pkg.tar.zst"
URL="https://archive.archlinux.org/packages/b/broadcom-wl-dkms/$PKG"
SHA256="e3f2532c3519c6267c93724046e27cf7ec70b4028db537bd22dc2813447b4ed9"
DEST="$ROOT/build/broadcom-wl-dkms"
STAMP="$DEST/.pkg"

if [ -f "$STAMP" ] && [ "$(cat "$STAMP")" = "$PKG" ] &&
   [ -f "$DEST/usr/src/broadcom-wl-6.30.223.271/src/wl/sys/wl_linux.c" ] &&
   [ -f "$DEST/usr/lib/broadcom-wl-dkms/wlc_hybrid.o_shipped" ]; then
    exit 0
fi

mkdir -p "$ROOT/build"
tmp="$(mktemp -d "$ROOT/build/.broadcom-wl.XXXXXXXX")"
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

if ! curl -fsSL --retry 2 -o "$tmp/$PKG" "$URL"; then
    echo "fetch-broadcom-wl: download failed; building without Broadcom wl" >&2
    exit 0
fi
if [ "$(sha256sum "$tmp/$PKG" | cut -d' ' -f1)" != "$SHA256" ]; then
    echo "fetch-broadcom-wl: sha256 mismatch for $PKG; refusing it" >&2
    exit 1
fi

mkdir "$tmp/root"
tar --zstd -xf "$tmp/$PKG" -C "$tmp/root" usr/src usr/lib/broadcom-wl-dkms
echo "$PKG" > "$tmp/root/.pkg"
rm -rf "$DEST"
mv "$tmp/root" "$DEST"
echo "fetch-broadcom-wl: unpacked $PKG into build/broadcom-wl-dkms"
