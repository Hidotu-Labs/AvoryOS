#!/usr/bin/env bash
# Build the minimal AvoryOS root filesystem and disk image with Axon packages:
# Bash/Coreutils, Xorg, SDDM + Cinnamon, and D-Bus on x86-64-v2 or newer CPUs.
#
# The regular setup-rootfs target builds the full desktop rootfs. This script
# keeps an independent minimal rootfs under build/minimal/.
#
# Usage:
#   scripts/build-minimal.sh rootfs   # build/refresh build/minimal/rootfs
#   scripts/build-minimal.sh disk     # rootfs + build/minimal/disk.img
#   scripts/build-minimal.sh clean    # remove build/minimal
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build/minimal"
ROOTFS_DIR="${BUILD_DIR}/rootfs"
PART_IMG="${BUILD_DIR}/part.img"
DISK_IMG="${BUILD_DIR}/disk.img"
STAMP="${ROOTFS_DIR}/.avoryos-minimal"
POPULATE_SCRIPT="${ROOT_DIR}/scripts/populate-ext2-dir.sh"

source "${ROOT_DIR}/scripts/axon-common.sh"

MACHINE_ID="b08040a9e7114fea9634b7f94da7e722"

log() { echo "[*] $*" >&2; }
die() { echo "[!] $*" >&2; exit 1; }

for part in tools configure systemd disk; do
    source "${ROOT_DIR}/scripts/minimal/${part}.sh"
done

mkdir -p "$BUILD_DIR" "$ROOTFS_DIR"

refresh_legacy_isa_rootfs() {
    local sync_dir="${ROOTFS_DIR}/var/lib/axon/sync"
    local packages backup

    # Axon skips installed packages even when the repository republishes a
    # build under the same version. Compare the installed archive size with
    # the synced manifest for the packages rebuilt for older CPUs.
    packages="$(python3 - "${ROOTFS_DIR}" "${sync_dir}/ascension.txt" <<'PY'
from pathlib import Path
import sys

root, manifest = map(Path, sys.argv[1:])
compatible_rebuilds = {"coreutils", "lua", "sqlite", "zstd"}
for line in manifest.read_text().splitlines():
    fields = line.split("|")
    if len(fields) < 5 or fields[0] not in compatible_rebuilds:
        continue
    name, _, size, url = fields[:4]
    for desc in (root / "var/lib/pacman/local").glob(f"{name}-*/desc"):
        values = dict(section.split("\n", 1) for section in
                      desc.read_text().strip().split("\n\n") if "\n" in section)
        if (values.get("%NAME%") == name and values.get("%URL%") == url
                and values.get("%SIZE%") != size):
            print(name)
            break
PY
)"
    [ -n "$packages" ] || return 0

    # Reprovision the generated root as a unit so old package files and
    # metadata cannot survive a same-version replacement. Keep the old tree.
    backup="$(mktemp -d "${BUILD_DIR}/rootfs-before-v2.XXXXXX")"
    mv "${ROOTFS_DIR}" "${backup}/rootfs"
    install -d "${sync_dir}"
    cp -a "${backup}/rootfs/var/lib/axon/sync/." "${sync_dir}/"
    log "Rebuilding for x86-64-v2 after package rebuilds (${packages//$'\n'/, }). Previous rootfs: ${backup}/rootfs"
}

install_packages() {
    ensure_axon
    log "Provisioning minimal rootfs with Axon..."
    make -C "${AXON_SOURCE_DIR}" axon
    axon_rootfs_sync "${ROOTFS_DIR}"
    refresh_legacy_isa_rootfs
    axon_rootfs_bootstrap "${ROOTFS_DIR}"
    # Cinnamon pulls in systemd. Minimal boots BusyBox init, so tmpfiles and
    # the journal catalog are never used, and both hooks fail in the build
    # chroot (no /proc mounted). Mask them like pacman would.
    mkdir -p "${ROOTFS_DIR}/etc/pacman.d/hooks"
    for _hook in 21-systemd-tmpfiles.hook 25-systemd-catalog.hook; do
        ln -sfn /dev/null "${ROOTFS_DIR}/etc/pacman.d/hooks/${_hook}"
    done
    unset _hook
    axon_rootfs_install_list "${ROOTFS_DIR}" \
        "${ROOT_DIR}/scripts/minimal-rootfs-packages.txt"
    # libinput (muffin -> Cinnamon) links Arch's Lua 5.5 runtime, which the
    # ascension "lua" package does not ship.
    axon_rootfs_supply_arch_lua "${ROOTFS_DIR}" "${ROOTFS_DIR}/usr/lib/libinput.so.10"
    bash "${ROOT_DIR}/scripts/configure-pacman.sh" "${ROOTFS_DIR}"
}

target_run() {
    unshare -rm chroot "$ROOTFS_DIR" "$@"
}

build_caches() {
    if [ -d "${ROOTFS_DIR}/usr/share/fonts" ]; then
        # ext4 128-byte inodes and populate-ext2-dir.py store whole-second
        # mtimes; zero nanoseconds before fc-cache so cached dir timestamps
        # match inside the packed image.
        python3 -c '
import os, sys
root = sys.argv[1]
for dirpath, _, _ in os.walk(root, topdown=False):
    st = os.stat(dirpath)
    os.utime(dirpath, (int(st.st_atime), int(st.st_mtime)))
' "${ROOTFS_DIR}/usr/share/fonts"
    fi
    if [ -x "${ROOTFS_DIR}/usr/bin/fc-cache" ]; then
        log "Building fontconfig caches..."
        target_run /usr/bin/fc-cache -f 2>/dev/null || true
    fi
    if [ -x "${ROOTFS_DIR}/usr/bin/gdk-pixbuf-query-loaders" ]; then
        target_run /usr/bin/gdk-pixbuf-query-loaders --update-cache 2>/dev/null || true
    fi
    if [ -d "${ROOTFS_DIR}/usr/share/glib-2.0/schemas" ]; then
        log "Compiling GLib schemas..."
        if [ -x "${ROOTFS_DIR}/usr/bin/glib-compile-schemas" ] &&
           target_run /usr/bin/glib-compile-schemas /usr/share/glib-2.0/schemas 2>/dev/null; then
            :
        elif command -v glib-compile-schemas >/dev/null 2>&1; then
            glib-compile-schemas "${ROOTFS_DIR}/usr/share/glib-2.0/schemas" 2>/dev/null || true
        fi
    fi
    if [ -d "${ROOTFS_DIR}/usr/lib/gio/modules" ]; then
        if [ -x "${ROOTFS_DIR}/usr/bin/gio-querymodules" ] &&
           target_run /usr/bin/gio-querymodules /usr/lib/gio/modules 2>/dev/null; then
            :
        elif command -v gio-querymodules >/dev/null 2>&1; then
            gio-querymodules "${ROOTFS_DIR}/usr/lib/gio/modules" 2>/dev/null || true
        fi
    fi
    if [ -d "${ROOTFS_DIR}/usr/share/applications" ]; then
        if [ -x "${ROOTFS_DIR}/usr/bin/update-desktop-database" ] &&
           target_run /usr/bin/update-desktop-database /usr/share/applications 2>/dev/null; then
            :
        elif command -v update-desktop-database >/dev/null 2>&1; then
            update-desktop-database "${ROOTFS_DIR}/usr/share/applications" 2>/dev/null || true
        fi
    fi
}

build_rootfs() {
    # Wipe only a legacy Alpine rootfs. A rootfs without the stamp but with a
    # package DB is a build that failed part-way (e.g. on a hook): resume it
    # instead of downloading and installing every package again; axon's
    # --needed skips what is already installed.
    if [ -f "${ROOTFS_DIR}/etc/alpine-release" ]; then
        chmod -R u+w "$ROOTFS_DIR" 2>/dev/null || true
        rm -rf "$ROOTFS_DIR"
        mkdir -p "$ROOTFS_DIR"
    else
        log "Rootfs already built (${STAMP}); checking packages and refreshing configuration."
    fi
    if [ "${MINIMAL_SKIP_PACKAGES:-0}" != "1" ]; then
        install_packages
    fi
    install_avory_tools
    configure_rootfs
    build_caches
    touch "$STAMP"
    log "Minimal rootfs ready: ${ROOTFS_DIR}"
}

case "${1:-rootfs}" in
    rootfs)
        build_rootfs
        ;;
    packages)
        if [ -f "${ROOTFS_DIR}/etc/alpine-release" ]; then
            chmod -R u+w "$ROOTFS_DIR" 2>/dev/null || true
            rm -rf "$ROOTFS_DIR"
            mkdir -p "$ROOTFS_DIR"
        fi
        install_packages
        build_caches
        touch "$STAMP"
        log "Minimal packages ready: ${ROOTFS_DIR}"
        ;;
    tools)
        install_avory_tools
        configure_rootfs
        touch "${ROOTFS_DIR}/.avoryos-minimal-tools"
        log "Minimal tools & config updated: ${ROOTFS_DIR}"
        ;;
    disk)
        build_disk
        ;;
    clean)
        log "Removing ${BUILD_DIR}..."
        # Packages such as ca-certificates ship read-only dirs (cadir is 0555).
        chmod -R u+w "$BUILD_DIR" 2>/dev/null || true
        rm -rf "$BUILD_DIR"
        ;;
    *)
        echo "Usage: $0 [rootfs|disk|clean]" >&2
        exit 1
        ;;
esac
