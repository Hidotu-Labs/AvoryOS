# shellcheck shell=bash
# Packs the root file system into the ext4 disk image.
# Sourced by scripts/build-minimal.sh, which sets the paths used here.

build_disk() {
    if [ "${MINIMAL_SKIP_ROOTFS:-0}" != "1" ]; then
        build_rootfs
    fi

    [ -x "$POPULATE_SCRIPT" ] || die "Missing ${POPULATE_SCRIPT}"

    # Exclude docs, headers, package archives, non-English locales, and
    # host/build-only binutils/gettext tools from the packed image while
    # keeping ROOTFS_DIR intact for incremental rebuilds.
    local exclude_paths=(
        "usr/include"
        "usr/share/doc"
        "usr/share/man"
        "usr/share/info"
        "usr/share/gtk-doc"
        "usr/share/gir-1.0"
        "usr/share/i18n"
        "usr/lib/gconv/*"
        "!usr/lib/gconv/gconv-modules*"
        "!usr/lib/gconv/gconv-modules.d/*"
        "!usr/lib/gconv/IBM850.so"
        "!usr/lib/gconv/IBM437.so"
        "!usr/lib/gconv/ISO8859-1.so"
        "!usr/lib/gconv/UTF-16.so"
        "!usr/lib/gconv/CP1252.so"
        "!usr/lib/gconv/UNICODE.so"
        "usr/share/locale/*"
        "!usr/share/locale/en*"
        "!usr/share/locale/locale.alias"
        "var/cache/axon/*"
        "!var/cache/axon/pkg"
        "var/cache/axon/pkg/*"
        "var/cache/pacman/*"
        "!var/cache/pacman/pkg"
        "var/cache/pacman/pkg/*"
        "var/lib/pacman/sync/*"
        "var/lib/axon/sync/*"
        "usr/lib/gprofng"
        "usr/lib/libgprofng*"
        "usr/bin/addr2line"
        "usr/bin/ar"
        "usr/bin/as"
        "usr/bin/c++filt"
        "usr/bin/dwp"
        "usr/bin/elfedit"
        "usr/bin/gp-*"
        "usr/bin/gprof"
        "usr/bin/gprofng*"
        "usr/bin/ld"
        "usr/bin/ld.bfd"
        "usr/bin/ld.gold"
        "usr/bin/nm"
        "usr/bin/objcopy"
        "usr/bin/objdump"
        "usr/bin/ranlib"
        "usr/bin/readelf"
        "usr/bin/size"
        "usr/bin/strings"
        "usr/bin/strip"
        "usr/bin/xgettext"
        "usr/bin/msg*"
    )

    local root_mb entries part_mb
    root_mb=$(du -sm \
        --exclude='usr/include' \
        --exclude='usr/share/doc' \
        --exclude='usr/share/man' \
        --exclude='usr/share/info' \
        --exclude='usr/share/gtk-doc' \
        --exclude='usr/share/gir-1.0' \
        --exclude='usr/share/i18n' \
        --exclude='usr/lib/gconv' \
        --exclude='var/cache/axon/pkg/*' \
        --exclude='var/cache/pacman/pkg/*' \
        --exclude='var/lib/pacman/sync/*' \
        --exclude='var/lib/axon/sync/*' \
        --exclude='*.a' \
        "$ROOTFS_DIR" | cut -f1)
    entries=$(find "$ROOTFS_DIR" | wc -l)
    part_mb=$(( root_mb + root_mb / 4 + 32 ))
    log "Packed rootfs is ~${root_mb} MiB (${entries} total entries); building a ${part_mb} MiB ext4 partition..."

    # Same on-disk format the kernel is validated against (see GNUmakefile):
    # 1 KiB blocks, no 64bit/large_file/metadata_csum/flex_bg features.
    rm -f "$PART_IMG"
    dd if=/dev/zero of="$PART_IMG" bs=1M count="$part_mb" status=none
    mkfs.ext4 -q -F -b 1024 -I 128 -m 0 \
        -N $(( entries + entries / 4 + 1024 )) \
        -O extent,filetype,has_journal,dir_index,^64bit,^metadata_csum,^flex_bg,^huge_file,^large_file,^dir_nlink,^extra_isize,^metadata_csum_seed,^orphan_file \
        "$PART_IMG"
    EXCLUDE_IMAGE_PATHS="${exclude_paths[*]}" "$POPULATE_SCRIPT" "$PART_IMG" "$ROOTFS_DIR" "/"

    # MBR wrapper with partition 1 at the standard 1 MiB offset; the kernel's
    # ramdisk driver exposes the first partition as root.
    log "Assembling ${DISK_IMG} (MBR + ext4 partition)..."
    rm -f "$DISK_IMG"
    dd if=/dev/zero of="$DISK_IMG" bs=1M count=$(( part_mb + 1 )) status=none
    echo '2048,,L,*' | sfdisk "$DISK_IMG" >/dev/null 2>&1
    dd if="$PART_IMG" of="$DISK_IMG" bs=1M seek=1 conv=notrunc status=none
    rm -f "$PART_IMG"

    log "Minimal disk image ready: ${DISK_IMG}"
}
