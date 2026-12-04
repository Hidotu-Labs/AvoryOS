#!/usr/bin/env bash
# Build the minimal AvoryOS root filesystem and disk image with Axon packages:
# Bash/Coreutils, Xorg, SDDM + Cinnamon, and D-Bus.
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

mkdir -p "$BUILD_DIR" "$ROOTFS_DIR"

install_packages() {
    ensure_axon
    log "Provisioning minimal rootfs with Axon..."
    make -C "${AXON_SOURCE_DIR}" axon
    axon_rootfs_sync "${ROOTFS_DIR}"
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

install_avory_tools() {
    local glibc_cc="${ROOT_DIR}/toolchain/x86_64-linux-glibc/bin/x86_64-linux-gcc"
    local link_ld="${ROOT_DIR}/config/userland-link.ld"
    if [ ! -x "$glibc_cc" ]; then
        log "Setting up the prebuilt GCC cross-compiler..."
        bash "${ROOT_DIR}/scripts/glibc-toolchain.sh"
    fi

    log "Building target Axon package manager for AvoryOS Minimal..."
    mkdir -p "${ROOTFS_DIR}/usr/bin" "${ROOTFS_DIR}/etc/axon" "${ROOTFS_DIR}/var/cache/axon/pkg"
    rm -f "${ROOTFS_DIR}/usr/bin/axon"
    "$glibc_cc" -std=c11 -O2 -D_GNU_SOURCE -fno-stack-protector \
        --sysroot="${ROOTFS_DIR}" -Wl,-T,"${link_ld}" \
        -I"${AXON_SOURCE_DIR}/include" -I"${AXON_SOURCE_DIR}/src" \
        "${AXON_SOURCE_DIR}/src/main.c" "${AXON_SOURCE_DIR}/src/config.c" \
        "${AXON_SOURCE_DIR}"/src/cli/*.c "${AXON_SOURCE_DIR}"/src/package/*.c \
        "${AXON_SOURCE_DIR}"/src/repository/*.c "${AXON_SOURCE_DIR}"/src/database/*.c \
        "${AXON_SOURCE_DIR}"/src/resolver/*.c "${AXON_SOURCE_DIR}"/src/transaction/*.c \
        "${AXON_SOURCE_DIR}"/src/security/*.c "${AXON_SOURCE_DIR}"/src/runtime/*.c \
        -larchive -lcurl -o "${ROOTFS_DIR}/usr/bin/axon"
    chmod 0755 "${ROOTFS_DIR}/usr/bin/axon"
    if [ -f "${AXON_SOURCE_DIR}/axon.conf" ]; then
        install -m 0644 "${AXON_SOURCE_DIR}/axon.conf" "${ROOTFS_DIR}/etc/axon/axon.conf"
    fi
    _ktag="$(awk '{print $2; exit}' "${ROOT_DIR}/build/kernel-build-tag" 2>/dev/null || true)"
    _kver="${BUILD_VERSION:-3.0.0}"; _kver="${_kver//-/.}.0.${_ktag:-0}-1"
    _kdate="$(date +%s)"
    mkdir -p "${ROOTFS_DIR}/var/lib/pacman/local"
    [ -f "${ROOTFS_DIR}/var/lib/pacman/local/ALPM_DB_VERSION" ] || printf '9\n' > "${ROOTFS_DIR}/var/lib/pacman/local/ALPM_DB_VERSION"
    rm -rf "${ROOTFS_DIR}/var/lib/pacman/local/ascension-kernel-"*
    mkdir -p "${ROOTFS_DIR}/var/lib/pacman/local/ascension-kernel-${_kver}"
    printf '%%NAME%%\nascension-kernel\n\n%%VERSION%%\n%s\n\n%%DESC%%\nAvoryOS Ascension kernel image\n\n%%ARCH%%\nx86_64\n\n%%INSTALLDATE%%\n%s\n\n%%REASON%%\n0\n\n' "$_kver" "$_kdate" > "${ROOTFS_DIR}/var/lib/pacman/local/ascension-kernel-${_kver}/desc"
    printf '%%FILES%%\n' > "${ROOTFS_DIR}/var/lib/pacman/local/ascension-kernel-${_kver}/files"

    log "Building AvoryOS TTY installer for AvoryOS Minimal..."
    rm -f "${ROOTFS_DIR}/usr/bin/avory-installer" "${ROOTFS_DIR}/usr/bin/install-avoryos"
    "$glibc_cc" -O2 -Wall -Wextra -fno-stack-protector \
        --sysroot="${ROOTFS_DIR}" -Wl,-T,"${link_ld}" \
        -I"${ROOT_DIR}/userland/installer" \
        "${ROOT_DIR}/userland/installer/main.c" \
        "${ROOT_DIR}/userland/installer/tui.c" \
        "${ROOT_DIR}/userland/installer/disks.c" \
        "${ROOT_DIR}/userland/installer/install.c" \
        "${ROOT_DIR}/userland/installer/packages.c" \
        -o "${ROOTFS_DIR}/usr/bin/avory-installer"
    chmod 0755 "${ROOTFS_DIR}/usr/bin/avory-installer"
    ln -sfn avory-installer "${ROOTFS_DIR}/usr/bin/install-avoryos"

    log "Building DRM device discovery tool for AvoryOS Minimal..."
    rm -f "${ROOTFS_DIR}/usr/bin/drm-identify"
    "$glibc_cc" -O2 -Wall -Wextra -fno-stack-protector \
        --sysroot="${ROOTFS_DIR}" -Wl,-T,"${link_ld}" \
        -I"${ROOT_DIR}/kernel/linux/include/uapi/drm" \
        "${ROOT_DIR}/userland/drm_identify.c" \
        -o "${ROOTFS_DIR}/usr/bin/drm-identify"
    chmod 0755 "${ROOTFS_DIR}/usr/bin/drm-identify"
    install -m 0755 "${ROOT_DIR}/initrd/drm-pick.sh" "${ROOTFS_DIR}/usr/bin/drm-pick.sh"

    mkdir -p "${ROOTFS_DIR}/usr/share/avory-xorg" \
             "${ROOTFS_DIR}/etc/X11/xinit/xinitrc.d" \
             "${ROOTFS_DIR}/etc/profile.d"
    install -m 0755 "${ROOT_DIR}/config/xorg/avory-nouveau-xorg.sh" \
        "${ROOTFS_DIR}/usr/bin/avory-nouveau-xorg"
    install -m 0644 "${ROOT_DIR}/config/xorg/10-nouveau.conf" \
        "${ROOTFS_DIR}/usr/share/avory-xorg/10-modesetting-nouveau.conf"
    install -m 0755 "${ROOT_DIR}/config/xorg/44-nouveau-env.sh" \
        "${ROOTFS_DIR}/etc/X11/xinit/xinitrc.d/44-nouveau-env.sh"
    install -m 0644 "${ROOT_DIR}/config/xorg/44-nouveau-env.sh" \
        "${ROOTFS_DIR}/etc/profile.d/avory-nouveau.sh"

    if [ -f "${ROOT_DIR}/assets/boo.png" ] && [ -d "${ROOTFS_DIR}/usr/share/limine" ]; then
        install -m 0644 "${ROOT_DIR}/assets/boo.png" "${ROOTFS_DIR}/usr/share/limine/boo.png"
    fi
}

target_run() {
    unshare -rm chroot "$ROOTFS_DIR" "$@"
}

configure_rootfs() {
    log "Writing AvoryOS Minimal configuration..."

    mkdir -p \
        "${ROOTFS_DIR}/etc/X11/xorg.conf.d" \
        "${ROOTFS_DIR}/proc" \
        "${ROOTFS_DIR}/sys" \
        "${ROOTFS_DIR}/tmp" \
        "${ROOTFS_DIR}/run/dbus" \
        "${ROOTFS_DIR}/run/user/0" \
        "${ROOTFS_DIR}/usr/local/bin" \
        "${ROOTFS_DIR}/var/lib/dbus" \
        "${ROOTFS_DIR}/var/log"

    # D-Bus system service accounts (Arch's system bus uses "dbus", legacy uses "messagebus").
    if ! grep -q '^dbus:' "${ROOTFS_DIR}/etc/group"; then
        echo 'dbus:x:81:' >> "${ROOTFS_DIR}/etc/group"
    fi
    if ! grep -q '^dbus:' "${ROOTFS_DIR}/etc/passwd"; then
        echo 'dbus:!:81:81:System Message Bus:/:/usr/bin/nologin' \
            >> "${ROOTFS_DIR}/etc/passwd"
    fi
    if ! grep -q '^messagebus:' "${ROOTFS_DIR}/etc/group"; then
        echo 'messagebus:x:86:' >> "${ROOTFS_DIR}/etc/group"
    fi
    if ! grep -q '^messagebus:' "${ROOTFS_DIR}/etc/passwd"; then
        echo 'messagebus:!:86:86:D-Bus Message Bus User:/var/run/dbus:/bin/false' \
            >> "${ROOTFS_DIR}/etc/passwd"
    fi
    if [ -f "${ROOTFS_DIR}/usr/lib/dbus-daemon-launch-helper" ]; then
        chmod 4755 "${ROOTFS_DIR}/usr/lib/dbus-daemon-launch-helper"
    fi

    # Polkit service account (required by populate-ext2-dir.py when polkit is installed).
    if [ -d "${ROOTFS_DIR}/etc/polkit-1/rules.d" ] && [ -r "${ROOTFS_DIR}/usr/lib/sysusers.d/polkit.conf" ]; then
        _pk_gid=$(awk '$1 == "g" && $2 == "polkitd" { print $3; exit }' "${ROOTFS_DIR}/usr/lib/sysusers.d/polkit.conf")
        _pk_spec=$(awk '$1 == "u!" && $2 == "polkitd" { print $3; exit }' "${ROOTFS_DIR}/usr/lib/sysusers.d/polkit.conf")
        _pk_uid=${_pk_spec%%:*}
        if [ -n "$_pk_gid" ] && [ -n "$_pk_uid" ]; then
            if ! grep -q '^polkitd:' "${ROOTFS_DIR}/etc/group"; then
                printf 'polkitd:x:%s:\n' "$_pk_gid" >> "${ROOTFS_DIR}/etc/group"
            fi
            if ! grep -q '^polkitd:' "${ROOTFS_DIR}/etc/passwd"; then
                printf 'polkitd:!:%s:%s:User for polkitd:/:/usr/bin/nologin\n' \
                    "$_pk_uid" "$_pk_gid" >> "${ROOTFS_DIR}/etc/passwd"
            fi
        fi
    fi

    # Root logs in with bash; the console is a bash session either way.
    awk -F: 'BEGIN { OFS = ":" } $1 == "root" { $7 = "/bin/bash" } { print }' \
        "${ROOTFS_DIR}/etc/passwd" > "${ROOTFS_DIR}/etc/passwd.new"
    mv -f "${ROOTFS_DIR}/etc/passwd.new" "${ROOTFS_DIR}/etc/passwd"

    # Arch's filesystem package ships root locked (root:* in shadow), so SDDM
    # could never log root in. Give it the same password as the full image:
    # "root". Other shadow records (sddm, polkitd, ...) are left as they are.
    _salt=$(od -An -N8 -tx1 /dev/urandom | tr -d ' \n')
    _root_hash=$(printf 'root\n' | openssl passwd -6 -salt "$_salt" -stdin)
    case "$_root_hash" in '$6$'*) ;; *) die "Could not create the root password hash." ;; esac
    _day=$(( $(date +%s) / 86400 ))
    (umask 077
     { printf 'root:%s:%s::::::\n' "$_root_hash" "$_day"
       grep -v '^root:' "${ROOTFS_DIR}/etc/shadow" 2>/dev/null || true
     } > "${ROOTFS_DIR}/etc/shadow.new")
    mv -f "${ROOTFS_DIR}/etc/shadow.new" "${ROOTFS_DIR}/etc/shadow"
    chmod 0600 "${ROOTFS_DIR}/etc/shadow"
    unset _salt _root_hash _day

    cat > "${ROOTFS_DIR}/etc/hostname" <<'EOF'
avoryos-minimal
EOF
    cat > "${ROOTFS_DIR}/etc/hosts" <<'EOF'
127.0.0.1 localhost avoryos-minimal
::1 localhost
EOF

    # QEMU user networking (slirp) resolver; overwritten by udhcpc on real LANs.
    rm -f "${ROOTFS_DIR}/etc/resolv.conf"
    cat > "${ROOTFS_DIR}/etc/resolv.conf" <<'EOF'
nameserver 10.0.2.3
EOF

    # BusyBox networking applets (ping, ifconfig, route, udhcpc, etc.) and
    # the udhcpc lease script that applies IP, default route, and resolv.conf.
    install -D -m 0755 "${ROOT_DIR}/config/init/udhcpc.script" \
        "${ROOTFS_DIR}/usr/share/udhcpc/default.script"
    for cmd in ping ping6 ifconfig route ip udhcpc nslookup traceroute; do
        if [ ! -e "${ROOTFS_DIR}/usr/bin/${cmd}" ] && [ ! -e "${ROOTFS_DIR}/usr/sbin/${cmd}" ]; then
            ln -sfn /usr/bin/busybox "${ROOTFS_DIR}/usr/bin/${cmd}"
        fi
    done

    # Stage Realtek NIC and AMDGPU firmware blobs when available locally so
    # hardware drivers can initialize without falling back to software.
    if [ -d "${ROOT_DIR}/build/linux-firmware/rtl_nic" ]; then
        mkdir -p "${ROOTFS_DIR}/lib/firmware/rtl_nic"
        for fw in "${ROOT_DIR}"/build/linux-firmware/rtl_nic/rtl810*.fw \
                  "${ROOT_DIR}"/build/linux-firmware/rtl_nic/rtl8168*.fw; do
            [ -f "$fw" ] && install -m 0644 "$fw" "${ROOTFS_DIR}/lib/firmware/rtl_nic/"
        done
    fi
    if [ -d "${ROOT_DIR}/build/linux-firmware/amdgpu" ]; then
        mkdir -p "${ROOTFS_DIR}/lib/firmware/amdgpu"
        cp -f "${ROOT_DIR}"/build/linux-firmware/amdgpu/*.bin "${ROOTFS_DIR}/lib/firmware/amdgpu/"
        chmod 0644 "${ROOTFS_DIR}"/lib/firmware/amdgpu/*.bin
    elif [ -d "${ROOT_DIR}/build/firmware/lib/firmware/amdgpu" ]; then
        mkdir -p "${ROOTFS_DIR}/lib/firmware/amdgpu"
        cp -f "${ROOT_DIR}"/build/firmware/lib/firmware/amdgpu/*.bin "${ROOTFS_DIR}/lib/firmware/amdgpu/"
        chmod 0644 "${ROOTFS_DIR}"/lib/firmware/amdgpu/*.bin
    fi
    rm -rf "${ROOTFS_DIR}/lib/firmware/nvidia"

    cat > "${ROOTFS_DIR}/usr/local/bin/avory-net-init" <<'EOF'
#!/bin/sh
# Bring up loopback and start BusyBox udhcpc on wired interfaces unless disabled.
BB=/usr/bin/busybox
[ -x "$BB" ] || BB=busybox

"$BB" ifconfig lo 127.0.0.1 up 2>/dev/null || true
[ -f /etc/avory-no-dhcp ] && exit 0

ifaces=""
for dev in /sys/class/net/eth* /sys/class/net/en*; do
    [ -e "$dev" ] && ifaces="$ifaces $(basename "$dev")"
done
if [ -z "$ifaces" ]; then
    ifaces="eth0"
fi

for iface in $ifaces; do
    "$BB" ifconfig "$iface" up 2>/dev/null || continue
    "$BB" udhcpc -b -t 3 -T 1 -A 2 -i "$iface" \
        -s /usr/share/udhcpc/default.script \
        -p "/run/udhcpc.${iface}.pid" >/var/log/udhcpc.log 2>&1 || true
done
EOF
    chmod 0755 "${ROOTFS_DIR}/usr/local/bin/avory-net-init"

    cat > "${ROOTFS_DIR}/usr/local/bin/avory-xorg-init" <<'EOF'
#!/bin/sh
# Select the active DRM display card for Xorg (preferring amdgpu or nouveau
# with glamor over the kernel's software ascentdrm card0 fallback).
CONF="/etc/X11/xorg.conf.d/10-modesetting.conf"
IDENTIFY="/bin/drm-identify"
PICK="/bin/drm-pick.sh"

[ -x "$IDENTIFY" ] || exit 0
inv="$("$IDENTIFY" 2>/dev/null || true)"
[ -n "$inv" ] || exit 0

# If Nouveau has a render node and NVK ICD is installed, try the PRIME
# selector first (Nouveau renders, VirtIO/ascentdrm presents); if Nouveau
# itself owns the connected display, fall through to single-GPU glamor.
if [ -x /usr/bin/avory-nouveau-xorg ] &&
   [ -r /usr/share/vulkan/icd.d/nouveau_icd.json ] &&
   [ -r /usr/share/avory-xorg/10-modesetting-nouveau.conf ] &&
   ! printf '%s\n' "$inv" | awk '$2=="amdgpu" && $4==1 {found=1} END {exit !found}' &&
   printf '%s\n' "$inv" | awk '$2=="nouveau" && $5!="-" {found=1} END {exit !found}'; then
    if /usr/bin/avory-nouveau-xorg "$IDENTIFY" /usr/share/avory-xorg/10-modesetting-nouveau.conf > "${CONF}.tmp" 2>/dev/null; then
        mv -f "${CONF}.tmp" "$CONF"
        exit 0
    fi
    rm -f "${CONF}.tmp"
fi

# If amdgpu has a render node (e.g. iGPU) while the connected display is on
# ascentdrm/virtio_gpu (e.g. Nouveau had no firmware so EFI fb owns the screen),
# use AMDGPU PRIME instead of falling back to llvmpipe.
amd_render_card="$(printf '%s\n' "$inv" | awk '$2=="amdgpu" && $5!="-" {print $1; exit}')"
amd_connected="$(printf '%s\n' "$inv" | awk '$2=="amdgpu" && $4==1 {print $1; exit}')"
nouveau_connected="$(printf '%s\n' "$inv" | awk '$2=="nouveau" && $4==1 && $5!="-" {print $1; exit}')"
virt_disp_card="$(printf '%s\n' "$inv" | awk '($2=="ascentdrm" || $2=="virtio_gpu") && $4==1 {print $1; exit}')"
if [ -n "$amd_render_card" ] && [ -z "$amd_connected" ] && [ -z "$nouveau_connected" ] &&
   [ -n "$virt_disp_card" ] &&
   [ ! -f /etc/avory-no-glamor ] && ! grep -qw 'avory_no_glamor=1' /proc/cmdline 2>/dev/null; then
    mkdir -p /etc/X11/xorg.conf.d
    cat > "${CONF}.tmp" <<XEOF
Section "OutputClass"
    Identifier  "AMDPrimary"
    MatchDriver "amdgpu"
    Driver      "modesetting"
    Option      "PrimaryGPU" "true"
EndSection

Section "ServerLayout"
    Identifier  "AvoryLayout"
    Screen      0 "Screen0" 0 0
    InputDevice "Keyboard0" "CoreKeyboard"
    InputDevice "Mouse0" "CorePointer"
    Option      "AutoAddDevices" "false"
    Option      "AutoAddGPU" "true"
    Option      "AutoBindGPU" "true"
EndSection

Section "Device"
    Identifier  "RenderGPU"
    Driver      "modesetting"
    Option      "kmsdev" "${amd_render_card}"
    Option      "AccelMethod" "glamor"
    Option      "PageFlip" "false"
    Option      "SWcursor" "false"
EndSection

Section "Device"
    Identifier  "VirtualDisplay"
    Driver      "modesetting"
    Option      "kmsdev" "${virt_disp_card}"
    Option      "AccelMethod" "none"
    Option      "SWcursor" "false"
EndSection

Section "Screen"
    Identifier  "Screen0"
    Device      "RenderGPU"
    GPUDevice   "VirtualDisplay"
    DefaultDepth 24
EndSection

Section "InputDevice"
    Identifier  "Keyboard0"
    Driver      "evdev"
    Option      "Device" "/dev/input/event0"
    Option      "CoreKeyboard" "true"
EndSection

Section "InputDevice"
    Identifier  "Mouse0"
    Driver      "evdev"
    Option      "Device" "/dev/input/event1"
    Option      "CorePointer" "true"
EndSection
XEOF
    mv -f "${CONF}.tmp" "$CONF"
    exit 0
fi

card=""
if [ -x "$PICK" ]; then
    card="$("$PICK" --display 2>/dev/null || true)"
fi
if [ -z "$card" ]; then
    card="$(printf '%s\n' "$inv" | awk '$2=="amdgpu" && $4==1 {print $1; exit}')"
fi
if [ -z "$card" ]; then
    card="$(printf '%s\n' "$inv" | awk '$2=="nouveau" && $4==1 {print $1; exit}')"
fi
if [ -z "$card" ]; then
    card="$(printf '%s\n' "$inv" | awk '$4==1 {print $1; exit}')"
fi
[ -n "$card" ] || card="/dev/dri/card0"

driver="$(printf '%s\n' "$inv" | awk -v c="$card" '$1==c {print $2; exit}')"
render="$(printf '%s\n' "$inv" | awk -v c="$card" '$1==c {print $5; exit}')"
dev_id="$(cat "/sys/class/drm/${card##*/}/device/device" 2>/dev/null | tr 'A-Z' 'a-z')"

legacy_vi=0
case "$dev_id" in
    0x98e4|0x9870|0x9874|0x9875|0x9876|0x9877)
        if ! grep -qw 'avory_force_glamor=1' /proc/cmdline 2>/dev/null; then
            legacy_vi=1
        fi
        ;;
esac

accel="none"
swcursor="true"
pageflip=""
primary_id="AMDPrimary"
primary_drv="amdgpu"
if [ "$driver" = "nouveau" ]; then
    primary_id="NouveauPrimary"
    primary_drv="nouveau"
fi
if [ "$driver" = "amdgpu" ] && [ "$legacy_vi" -eq 1 ]; then
    pageflip='    Option      "PageFlip" "true"'
elif { [ "$driver" = "amdgpu" ] || [ "$driver" = "nouveau" ]; } &&
   [ -n "$render" ] && [ "$render" != "-" ] &&
   [ ! -f /etc/avory-no-glamor ] && ! grep -qw 'avory_no_glamor=1' /proc/cmdline 2>/dev/null; then
    accel="glamor"
    swcursor="false"
    pageflip='    Option      "PageFlip" "false"'
elif [ "$driver" = "virtio_gpu" ] && [ -n "$render" ] && [ "$render" != "-" ]; then
    accel="glamor"
fi

mkdir -p /etc/X11/xorg.conf.d
cat > "${CONF}.tmp" <<XEOF
Section "OutputClass"
    Identifier  "${primary_id}"
    MatchDriver "${primary_drv}"
    Driver      "modesetting"
    Option      "PrimaryGPU" "true"
EndSection

Section "ServerLayout"
    Identifier  "AvoryLayout"
    Screen      0 "Screen0" 0 0
    InputDevice "Keyboard0" "CoreKeyboard"
    InputDevice "Mouse0" "CorePointer"
    Option      "AutoAddDevices" "false"
    Option      "AutoAddGPU" "false"
    Option      "AutoBindGPU" "false"
EndSection

Section "Device"
    Identifier  "Card0"
    Driver      "modesetting"
    Option      "kmsdev" "${card}"
    Option      "AccelMethod" "${accel}"
    Option      "SWcursor" "${swcursor}"
${pageflip}
EndSection

Section "Screen"
    Identifier  "Screen0"
    Device      "Card0"
EndSection

Section "InputDevice"
    Identifier  "Keyboard0"
    Driver      "evdev"
    Option      "Device" "/dev/input/event0"
    Option      "CoreKeyboard" "true"
EndSection

Section "InputDevice"
    Identifier  "Mouse0"
    Driver      "evdev"
    Option      "Device" "/dev/input/event1"
    Option      "CorePointer" "true"
EndSection
XEOF
mv -f "${CONF}.tmp" "$CONF"
EOF
    chmod 0755 "${ROOTFS_DIR}/usr/local/bin/avory-xorg-init"

    cat > "${ROOTFS_DIR}/usr/local/bin/gpu-diag" <<'EOF'
#!/bin/sh
{
echo "=== DRM devices ==="
ls -la /dev/dri 2>&1 || true
for device in /sys/class/drm/card*/device; do
    [ -r "$device/vendor" ] && [ -r "$device/device" ] || continue
    vendor=$(cat "$device/vendor")
    id=$(cat "$device/device")
    driver=$(readlink "$device/driver" 2>/dev/null || true)
    printf '%s vendor=%s device=%s driver=%s\n' \
        "${device%/device}" "$vendor" "$id" "${driver##*/}"
done
echo "=== klog ==="
if [ -r /proc/klog ]; then
    tail -c 65536 /proc/klog 2>/dev/null | grep -v 'execve failed' | grep -iE "VFCT|ACPI|VBIOS|amdgpu|drm|firmware|ring|fence|timeout|vblank|flip|irq|msi|stoney|smu|failed|SIGSEGV|ldconfig" | tail -n 35
fi
echo "=== interrupts ==="
if [ -r /proc/interrupts ]; then
    head -n 30 /proc/interrupts 2>/dev/null || true
fi
echo "=== Xorg.0.log ==="
if [ -r /var/log/Xorg.0.log ]; then
    grep -E "\(EE\)|\(WW\)|glamor|amdgpu|DRI" /var/log/Xorg.0.log 2>/dev/null | tail -n 30
fi
if [ -r /var/log/Xorg.0.log.glamor ]; then
    echo "=== Xorg.0.log.glamor (EE) ==="
    grep -E "\(EE\)|glamor|amdgpu|DRI" /var/log/Xorg.0.log.glamor 2>/dev/null | tail -n 20
    echo "=== Xorg.0.log.glamor (tail) ==="
    tail -n 15 /var/log/Xorg.0.log.glamor 2>/dev/null || true
fi
echo "=== cpu / ps ==="
head -n 5 /proc/stat 2>/dev/null || true
if command -v ps >/dev/null 2>&1; then
    ps -eo pid,ppid,stat,pcpu,comm --sort=-pcpu 2>/dev/null | head -n 15 || ps aux 2>/dev/null | head -n 15 || ps 2>/dev/null | head -n 15
fi
echo "=== glxinfo -B ==="
if [ "${1:-}" = "--gl" ]; then
    if command -v glxinfo >/dev/null 2>&1 && [ -n "${DISPLAY:-}" ]; then
        if command -v timeout >/dev/null 2>&1; then
            LIBGL_DEBUG=verbose timeout 3 glxinfo -B 2>&1 | head -n 30
        else
            LIBGL_DEBUG=verbose glxinfo -B 2>&1 | head -n 30
        fi
    else
        echo "(glxinfo unavailable or DISPLAY unset)"
    fi
else
    echo "(skipped to avoid touching amdgpu GLX; run 'gpu-diag --gl' to test)"
fi
} 2>&1 | tee /var/log/gpu-diag.log
EOF
    chmod 0755 "${ROOTFS_DIR}/usr/local/bin/gpu-diag"
    install -m 0755 "${ROOT_DIR}/scripts/tests/capture-glx-stall.sh" \
        "${ROOTFS_DIR}/usr/local/bin/glxstall"

    # D-Bus and other services need a stable machine-id.
    rm -f "${ROOTFS_DIR}/etc/machine-id"
    printf '%s\n' "$MACHINE_ID" > "${ROOTFS_DIR}/etc/machine-id"
    ln -sfn /etc/machine-id "${ROOTFS_DIR}/var/lib/dbus/machine-id"

    # BusyBox init uses a small inittab instead of a separate service manager.
    # The AvoryOS kernel only exposes /dev/tty1, so X runs there; a dead
    # session is respawned instead of dropping to a missing console. The
    # rescue boot entry uses init=/bin/bash.
    cat > "${ROOTFS_DIR}/etc/inittab" <<'EOF'
# /etc/inittab for AvoryOS Minimal

::sysinit:/bin/mount -t proc proc /proc
::sysinit:/bin/mount -t sysfs sysfs /sys
::sysinit:/bin/mkdir -p /dev/pts /dev/shm
::sysinit:/bin/mount -t devpts devpts /dev/pts
::sysinit:/bin/mount -t tmpfs -o rw,nosuid,nodev,mode=1777 tmpfs /dev/shm
::sysinit:/bin/mount -t tmpfs -o rw,nosuid,nodev,mode=1777 tmpfs /tmp
::sysinit:/bin/mount -t tmpfs -o rw,nosuid,nodev,mode=0755 tmpfs /run
::sysinit:/bin/mkdir -p /run/dbus /run/user/0 /tmp/.X11-unix
::sysinit:/usr/local/bin/avory-net-init
::sysinit:/usr/local/bin/avory-xorg-init

# Installer boot entry: run the installer on tty1 before the desktop starts.
::sysinit:/bin/sh -c 'grep -qw avory_installer /proc/cmdline && HOME=/root setsid -c -w /usr/sbin/avory-installer <>/dev/tty1 >&0 2>&1; true'

# Session plumbing SDDM expects from systemd/logind: the system bus, writable
# sddm dirs (the image is packed root-owned) and per-user XDG runtime dirs.
::sysinit:/usr/bin/dbus-daemon --system --fork
::sysinit:/bin/mkdir -p /var/lib/sddm/.config /var/lib/sddm/.cache /var/lib/sddm/.local/share /var/log/sddm /run/sddm
::sysinit:/bin/chown -R sddm:sddm /var/lib/sddm /var/log/sddm /run/sddm
::sysinit:/bin/sh -c 'awk -F: "\$3 == 0 || (\$3 >= 1000 && \$3 < 60000) { print \$3 }" /etc/passwd | xargs -r -I{} install -d -m 0700 -o {} /run/user/{}'

# SDDM (Xorg) + Cinnamon on tty1 (the only tty the AvoryOS kernel exposes).
# Unset BusyBox init's HOME=/ so sddm-helper resolves each user's home.
tty1::respawn:/usr/bin/env -u HOME /usr/bin/sddm

# Shutdown & reboot
::shutdown:/bin/umount -a -r
::ctrlaltdel:/sbin/reboot
EOF
    ln -sf /usr/bin/busybox "${ROOTFS_DIR}/sbin/init"
    ln -sf /usr/bin/busybox "${ROOTFS_DIR}/sbin/reboot"
    ln -sf /usr/bin/busybox "${ROOTFS_DIR}/sbin/poweroff"
    ln -sf /usr/bin/busybox "${ROOTFS_DIR}/sbin/halt"

    cat > "${ROOTFS_DIR}/sbin/shutdown" <<'EOF'
#!/bin/sh
mode="poweroff"
for arg in "$@"; do
    case "$arg" in
        -r|--reboot) mode="reboot" ;;
        -h|-P|--poweroff) mode="poweroff" ;;
        -H|--halt) mode="halt" ;;
    esac
done
exec "/sbin/${mode}"
EOF
    chmod 0755 "${ROOTFS_DIR}/sbin/shutdown"

    # Display manager: SDDM starts Xorg on tty1 and logs into Cinnamon.
    # inittab runs sddm directly; busybox init respawns it if it exits.
    rm -f "${ROOTFS_DIR}/usr/local/bin/startx-icewm" \
          "${ROOTFS_DIR}/usr/local/bin/startx-xfce4"
    rm -rf "${ROOTFS_DIR}/etc/xdg/xfce4" "${ROOTFS_DIR}/root/.config/xfce4"

    # SDDM greeter account. Arch creates it via sysusers.d, which nothing runs
    # here, so add it directly (keep the package's static IDs when it has any).
    _sddm_id=$(awk '$1 ~ /^u/ && $2 == "sddm" { split($3, a, ":"); print a[1]; exit }' \
        "${ROOTFS_DIR}/usr/lib/sysusers.d/sddm.conf" 2>/dev/null)
    case "${_sddm_id}" in ''|*[!0-9]*) _sddm_id=642 ;; esac
    if ! grep -q '^sddm:' "${ROOTFS_DIR}/etc/group"; then
        printf 'sddm:x:%s:\n' "${_sddm_id}" >> "${ROOTFS_DIR}/etc/group"
    fi
    if ! grep -q '^sddm:' "${ROOTFS_DIR}/etc/passwd"; then
        printf 'sddm:x:%s:%s:SDDM Greeter Account:/var/lib/sddm:/usr/bin/nologin\n' \
            "${_sddm_id}" "${_sddm_id}" >> "${ROOTFS_DIR}/etc/passwd"
    fi
    if [ -f "${ROOTFS_DIR}/etc/shadow" ] && ! grep -q '^sddm:' "${ROOTFS_DIR}/etc/shadow"; then
        echo 'sddm:!*:::::::' >> "${ROOTFS_DIR}/etc/shadow"
    fi
    unset _sddm_id
    mkdir -p "${ROOTFS_DIR}/var/lib/sddm" "${ROOTFS_DIR}/etc/sddm.conf.d"

    # Root is the only login on the live image. SDDM hides UIDs below 1000 by
    # default; show root (and any installer-created users) but not the
    # nologin service accounts. Preselect root + Cinnamon in the greeter.
    cat > "${ROOTFS_DIR}/etc/sddm.conf.d/10-avory-minimal.conf" <<'EOF'
[General]
DisplayServer=x11
Numlock=none

[Theme]
Current=avory

[Users]
MinimumUid=0
MaximumUid=60513
HideShells=/usr/bin/nologin,/sbin/nologin,/usr/sbin/nologin,/bin/false,/usr/bin/false
RememberLastUser=true
RememberLastSession=true

[X11]
MinimumVT=1
SessionDir=/usr/share/xsessions
DisplayCommand=/usr/local/bin/avory-sddm-display
SessionLogFile=/tmp/xorg-session.log
EOF
    cat > "${ROOTFS_DIR}/var/lib/sddm/state.conf" <<'EOF'
[Last]
Session=/usr/share/xsessions/cinnamon.desktop
User=root
EOF
    # AvoryOS greeter theme (config/sddm/themes/avory): Qt6 QtQuick +
    # SddmComponents only. Background and power icons come from the bundled
    # elarun theme (CC-BY-SA, shipped by the sddm package).
    _avory_theme="${ROOTFS_DIR}/usr/share/sddm/themes/avory"
    _elarun="${ROOTFS_DIR}/usr/share/sddm/themes/elarun"
    rm -rf "$_avory_theme"
    install -d "${_avory_theme}/images"
    install -m 0644 "${ROOT_DIR}"/config/sddm/themes/avory/* "$_avory_theme/"
    for _img in background.png system_reboot.png system_shutdown.png; do
        [ -f "${_elarun}/images/${_img}" ] &&
            install -m 0644 "${_elarun}/images/${_img}" "${_avory_theme}/images/"
    done
    [ -f "${_elarun}/angle-down.png" ] &&
        install -m 0644 "${_elarun}/angle-down.png" "${_avory_theme}/"
    unset _avory_theme _elarun _img
    # SDDM launches the Qt5 sddm-greeter unless the theme declares
    # QtVersion=6, and Minimal has no Qt5. The bundled themes only import
    # QtQuick 2.0 + SddmComponents 2.0, both available for Qt6, so mark them.
    for _meta in "${ROOTFS_DIR}"/usr/share/sddm/themes/*/metadata.desktop; do
        [ -f "$_meta" ] || continue
        grep -q '^QtVersion=' "$_meta" ||
            sed -i '/^\[SddmGreeterTheme\]/a QtVersion=6' "$_meta"
    done
    unset _meta
    # Minimal is X11-only; don't offer Cinnamon's experimental Wayland session.
    rm -f "${ROOTFS_DIR}/usr/share/wayland-sessions/cinnamon-wayland.desktop"

    # Arch's sddm Xsession falls back to dbus-launch, which is built without
    # X11 support; give the session a bus with dbus-run-session instead.
    _sddm_xsession="${ROOTFS_DIR}/usr/share/sddm/scripts/Xsession"
    if [ -f "$_sddm_xsession" ] && ! grep -q "dbus-run-session" "$_sddm_xsession"; then
        sed -i 's|^[[:space:]]*exec \$@$|    if [ -z "$DBUS_SESSION_BUS_ADDRESS" ] \&\& command -v dbus-run-session >/dev/null 2>\&1; then\n        exec dbus-run-session -- $@\n    fi\n    exec $@|' "$_sddm_xsession"
    fi
    unset _sddm_xsession

    # No logind: give login sessions an XDG_RUNTIME_DIR (inittab creates
    # /run/user/<uid> for root and every regular account at boot).
    cat > "${ROOTFS_DIR}/etc/profile.d/avory-xdg-runtime.sh" <<'EOF'
if [ -z "${XDG_RUNTIME_DIR:-}" ] && [ -d "/run/user/$(id -u)" ] && [ -O "/run/user/$(id -u)" ]; then
    export XDG_RUNTIME_DIR="/run/user/$(id -u)"
fi
EOF
    chmod 0644 "${ROOTFS_DIR}/etc/profile.d/avory-xdg-runtime.sh"

    # Runs as root on the greeter's X server before SDDM shows it: connect the
    # render GPU to output-only GPUs on the PRIME (VirtualDisplay) profile.
    cat > "${ROOTFS_DIR}/usr/local/bin/avory-sddm-display" <<'EOF'
#!/bin/sh
if [ -r /etc/X11/xorg.conf.d/10-modesetting.conf ] &&
   grep -q 'Identifier[[:space:]]*"VirtualDisplay"' /etc/X11/xorg.conf.d/10-modesetting.conf &&
   command -v xrandr >/dev/null 2>&1; then
    _prime_src="$(xrandr --listproviders 2>/dev/null | awk '/Source Output/ {print $4; exit}')"
    _prime_sinks="$(xrandr --listproviders 2>/dev/null | awk -v s="$_prime_src" '/Sink Output/ && $4 != s {print $4}')"
    if [ -n "$_prime_src" ] && [ -n "$_prime_sinks" ]; then
        for _prime_sink in $_prime_sinks; do
            xrandr --setprovideroutputsource "$_prime_sink" "$_prime_src" 2>/dev/null || true
        done
        _prime_out="$(xrandr --query 2>/dev/null | awk '$2 == "connected" && $1 ~ /^[A-Za-z0-9-]+-[0-9]+-[0-9]+$/ {print $1; exit}')"
        [ -n "$_prime_out" ] || _prime_out="$(xrandr --query 2>/dev/null | awk '$2 == "connected" {print $1; exit}')"
        if [ -n "$_prime_out" ]; then
            xrandr --output "$_prime_out" --auto --primary --set "PRIME Synchronization" 0 2>/dev/null ||
                xrandr --output "$_prime_out" --auto --primary 2>/dev/null || true
        fi
    fi
fi
if [ -f /etc/X11/xinit/Xresources ]; then
    xrdb -merge /etc/X11/xinit/Xresources 2>/dev/null || true
fi
exit 0
EOF
    chmod 0755 "${ROOTFS_DIR}/usr/local/bin/avory-sddm-display"

    # Older images launched SDDM through a wrapper script.
    rm -f "${ROOTFS_DIR}/usr/local/bin/avory-sddm"

    # startx fallback from the rescue shell: Cinnamon without SDDM.
    cat > "${ROOTFS_DIR}/root/.xinitrc" <<'EOF'
#!/bin/sh
# AvoryOS Minimal X11 session (startx fallback): Cinnamon.
# Join the XDG defaults through "${HOME%/}" so a HOME of "/" never exports
# //.cache-style paths (WebKitGTK rejects those sandbox roots).
_avory_home="${HOME:-/}"
_avory_home="${_avory_home%/}"
export XDG_CONFIG_HOME="${XDG_CONFIG_HOME:-${_avory_home}/.config}"
export XDG_CACHE_HOME="${XDG_CACHE_HOME:-${_avory_home}/.cache}"
export XDG_DATA_HOME="${XDG_DATA_HOME:-${_avory_home}/.local/share}"
export XDG_STATE_HOME="${XDG_STATE_HOME:-${_avory_home}/.local/state}"
unset _avory_home
export GLYCIN_DISABLE_SANDBOX=i-know-the-risks
if [ -r /etc/X11/xinit/xinitrc.d/44-nouveau-env.sh ]; then
    . /etc/X11/xinit/xinitrc.d/44-nouveau-env.sh
fi
/usr/local/bin/avory-sddm-display
_cinnamon_log="/tmp/cinnamon-session-$(id -u).log"
if [ -n "${DBUS_SESSION_BUS_ADDRESS:-}" ] && command -v dbus-update-activation-environment >/dev/null 2>&1; then
    dbus-update-activation-environment --all 2>/dev/null || true
fi
if [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ] && command -v dbus-run-session >/dev/null 2>&1; then
    exec dbus-run-session -- cinnamon-session-cinnamon >>"$_cinnamon_log" 2>&1
fi
exec cinnamon-session-cinnamon >>"$_cinnamon_log" 2>&1
EOF
    chmod 0755 "${ROOTFS_DIR}/root/.xinitrc"

    if [ -f "${ROOTFS_DIR}/etc/X11/xinit/xserverrc" ]; then
        chmod 0755 "${ROOTFS_DIR}/etc/X11/xinit/xserverrc"
    fi

    rm -f "${ROOTFS_DIR}/usr/local/bin/icewm-dynamic-menu"
    rm -rf "${ROOTFS_DIR}/root/.icewm"

    # Xorg on AvoryOS: the kernel's native DRM is card0, input comes from the
    # kernel evdev nodes.  Same configuration the regular rootfs uses.
    cat > "${ROOTFS_DIR}/etc/X11/xorg.conf.d/10-modesetting.conf" <<'EOF'
Section "ServerLayout"
    Identifier  "AvoryLayout"
    Screen      0 "Screen0" 0 0
    InputDevice "Keyboard0" "CoreKeyboard"
    InputDevice "Mouse0" "CorePointer"
    Option      "AutoAddDevices" "false"
EndSection

Section "Device"
    Identifier  "Card0"
    Driver      "modesetting"
    Option      "SWcursor" "true"
EndSection

Section "Screen"
    Identifier  "Screen0"
    Device      "Card0"
EndSection

Section "InputDevice"
    Identifier  "Keyboard0"
    Driver      "evdev"
    Option      "Device" "/dev/input/event0"
    Option      "CoreKeyboard" "true"
EndSection

Section "InputDevice"
    Identifier  "Mouse0"
    Driver      "evdev"
    Option      "Device" "/dev/input/event1"
    Option      "CorePointer" "true"
EndSection
EOF

    # Write AvoryOS identity to Arch's usr/lib/os-release target.
    cat > "${ROOTFS_DIR}/usr/lib/os-release" <<'EOF'
NAME="AvoryOS Minimal"
ID=avoryos
ID_LIKE=arch
VERSION="1.0 (Minimal)"
VERSION_ID=1.0-minimal
PRETTY_NAME="AvoryOS Minimal (bash + Xorg + Cinnamon)"
HOME_URL="https://github.com/Hidotu-Labs/AvoryOS"
EOF
    rm -f "${ROOTFS_DIR}/etc/os-release"
    ln -sfn ../usr/lib/os-release "${ROOTFS_DIR}/etc/os-release"

    # Non-root/unprivileged bubblewrap cannot yet set up user-namespace UID maps
    # on AvoryOS; without this fallback, Glycin image loaders hang inside bwrap
    # and block GTK3 apps (including Nemo).
    touch "${ROOTFS_DIR}/etc/environment"
    if ! grep -q '^GLYCIN_DISABLE_SANDBOX=' "${ROOTFS_DIR}/etc/environment"; then
        printf '\nGLYCIN_DISABLE_SANDBOX=i-know-the-risks\n' >> "${ROOTFS_DIR}/etc/environment"
    fi
    mkdir -p "${ROOTFS_DIR}/etc/profile.d"
    cat > "${ROOTFS_DIR}/etc/profile.d/avory-glycin.sh" <<'EOF'
export GLYCIN_DISABLE_SANDBOX=i-know-the-risks
EOF
    chmod 0644 "${ROOTFS_DIR}/etc/profile.d/avory-glycin.sh"

    configure_systemd
}

# Installed Minimal boots systemd (init=/usr/lib/systemd/systemd); the BusyBox
# inittab stays for the live image and the "Rcs" fallback entry. Mirrors the
# full image's systemd setup in setup-rootfs.sh, minus the Plasma/uname parts.
configure_systemd() {
    local etc="${ROOTFS_DIR}/etc/systemd/system"
    [ -x "${ROOTFS_DIR}/usr/lib/systemd/systemd" ] || return 0
    mkdir -p "${etc}/multi-user.target.wants"

    install -D -m 0644 "${ROOT_DIR}/config/systemd/avory-minimal-init.service" \
        "${etc}/avory-minimal-init.service"
    ln -sfn ../avory-minimal-init.service \
        "${etc}/multi-user.target.wants/avory-minimal-init.service"

    # SDDM on tty1 as the display manager; boot to the graphical target.
    if [ -f "${ROOTFS_DIR}/usr/lib/systemd/system/sddm.service" ]; then
        ln -sfn /usr/lib/systemd/system/sddm.service "${etc}/display-manager.service"
        ln -sfn /usr/lib/systemd/system/graphical.target "${etc}/default.target"
    fi
    # SDDM owns VT1 (MinimumVT=1) and the kernel maps every tty onto one
    # console, so no getty may race it there.
    ln -sfn /dev/null "${etc}/getty@tty1.service"
    rm -f "${etc}/getty.target.wants/getty@tty1.service"

    # No loadable modules and no fusectl/configfs: these units can only fail,
    # and a hung modprobe@ instance blocks sysinit.target (see setup-rootfs.sh).
    for unit in modprobe@.service systemd-modules-load.service \
        sys-fs-fuse-connections.mount sys-kernel-config.mount; do
        ln -sfn /dev/null "${etc}/${unit}"
    done
    for unit in systemd-hostnamed.service systemd-vconsole-setup.service; do
        install -D -m 0644 "${ROOT_DIR}/config/systemd/${unit}.d/avoryos.conf" \
            "${etc}/${unit}.d/avoryos.conf"
    done
    install -D -m 0644 "${ROOT_DIR}/config/systemd/logind.conf.d/avoryos.conf" \
        "${ROOTFS_DIR}/etc/systemd/logind.conf.d/avoryos.conf"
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

case "${1:-rootfs}" in
    rootfs)
        build_rootfs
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
