# shellcheck shell=bash
# AvoryOS programs and configuration tools of the release image.
# Sourced by scripts/build-minimal.sh, which sets the paths used here.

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
    _kver="${BUILD_VERSION:-3.1.5}"; _kver="${_kver//-/.}.0.${_ktag:-0}-1"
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
        "${ROOT_DIR}"/userland/installer/*.c \
        -o "${ROOTFS_DIR}/usr/bin/avory-installer"
    chmod 0755 "${ROOTFS_DIR}/usr/bin/avory-installer"
    ln -sfn avory-installer "${ROOTFS_DIR}/usr/bin/install-avoryos"

    log "Building the LinuxKPI DRM smoke test for AvoryOS Minimal..."
    "$glibc_cc" -O2 -Wall -Wextra -fno-stack-protector \
        --sysroot="${ROOTFS_DIR}" -Wl,-T,"${link_ld}" \
        "${ROOT_DIR}/userland/test_kpi_drm.c" \
        -o "${ROOTFS_DIR}/usr/bin/test_kpi_drm"
    chmod 0755 "${ROOTFS_DIR}/usr/bin/test_kpi_drm"

    rm -f "${ROOTFS_DIR}/usr/bin/drm-identify" \
          "${ROOTFS_DIR}/usr/bin/drm-pick.sh" \
          "${ROOTFS_DIR}/usr/local/bin/avory-xorg-init"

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

    cat <<'WLDIAG' > "${ROOTFS_DIR}/usr/bin/wl-diag"
#!/bin/sh
echo "=== /proc/cmdline ==="
cat /proc/cmdline
echo "=== PCI devices ==="
for d in /sys/bus/pci/devices/*; do
    [ -e "$d" ] || continue
    drv=""
    [ -L "$d/driver" ] && drv=" driver=$(basename "$(readlink "$d/driver")")"
    echo "$d: $(cat "$d/vendor" 2>/dev/null):$(cat "$d/device" 2>/dev/null) class=$(cat "$d/class" 2>/dev/null)$drv"
done
echo "=== /sys/class/net ==="
ls -la /sys/class/net 2>/dev/null || true
WLDIAG
    chmod 0755 "${ROOTFS_DIR}/usr/bin/wl-diag"

    cat <<'WLJOIN' > "${ROOTFS_DIR}/usr/bin/wl-join"
#!/bin/sh
if [ $# -lt 2 ]; then
    echo "Usage: wl-join <SSID> <PSK>"
    exit 1
fi
IFACE="${WL_IFACE:-wlan0}"
ifconfig "$IFACE" up || ip link set "$IFACE" up
wpa_passphrase "$1" "$2" > /tmp/wpa.conf
wpa_supplicant -B -Dnl80211 -i "$IFACE" -c /tmp/wpa.conf
sleep 3
wpa_cli -i "$IFACE" status || true
udhcpc -i "$IFACE" -n -q -t 5 || true
ifconfig "$IFACE"
WLJOIN
    chmod 0755 "${ROOTFS_DIR}/usr/bin/wl-join"

    cat <<'WLSCAN' > "${ROOTFS_DIR}/usr/bin/wl-scan"
#!/bin/sh
IFACE="${WL_IFACE:-wlan0}"
ifconfig "$IFACE" up || ip link set "$IFACE" up
mkdir -p /run/wpa_supplicant
cat <<'EOF' > /tmp/wpa_scan.conf
ctrl_interface=/run/wpa_supplicant
EOF
if ! wpa_cli -i "$IFACE" ping >/dev/null 2>&1; then
    wpa_supplicant -B -Dnl80211 -i "$IFACE" -c /tmp/wpa_scan.conf
    sleep 1
fi
wpa_cli -i "$IFACE" scan
sleep 3
wpa_cli -i "$IFACE" scan_results
WLSCAN
    chmod 0755 "${ROOTFS_DIR}/usr/bin/wl-scan"

    cat <<'NETDIAG' > "${ROOTFS_DIR}/usr/bin/net-diag"
#!/bin/sh
echo "=== nmcli dev ==="
nmcli dev 2>&1 || true
echo "=== nmcli radio ==="
nmcli radio 2>&1 || true
echo "=== dmesg (nl80211/wl/wlan0) ==="
dmesg 2>&1 | grep -iE "nl80211|wl|wlan0|cfg80211" | tail -n 20 || true
echo "=== NetworkManager ==="
journalctl -u NetworkManager --no-pager -n 15 2>&1 || true
NETDIAG
    chmod 0755 "${ROOTFS_DIR}/usr/bin/net-diag"
    for suid_bin in \
        "${ROOTFS_DIR}/usr/bin/sudo" \
        "${ROOTFS_DIR}/usr/bin/su" \
        "${ROOTFS_DIR}/usr/bin/unix_chkpwd" \
        "${ROOTFS_DIR}/usr/sbin/unix_chkpwd" \
        "${ROOTFS_DIR}/usr/bin/fusermount3" \
        "${ROOTFS_DIR}/usr/bin/fusermount" \
        "${ROOTFS_DIR}/usr/bin/passwd" \
        "${ROOTFS_DIR}/usr/bin/chsh" \
        "${ROOTFS_DIR}/usr/bin/chfn" \
        "${ROOTFS_DIR}/usr/bin/newgrp" \
        "${ROOTFS_DIR}/usr/bin/gpasswd" \
        "${ROOTFS_DIR}/usr/bin/mount" \
        "${ROOTFS_DIR}/usr/bin/umount" \
        "${ROOTFS_DIR}/usr/bin/pkexec" \
        "${ROOTFS_DIR}/usr/lib/polkit-1/polkit-agent-helper-1"; do
        if [ -e "$suid_bin" ] && [ ! -L "$suid_bin" ]; then
            chmod 4755 "$suid_bin"
        fi
    done
    install -d -m 0750 "${ROOTFS_DIR}/etc/sudoers.d"
    rm -f "${ROOTFS_DIR}/etc/sudoers.d/10-wheel"
    printf '%%wheel ALL=(ALL:ALL) ALL\n' > "${ROOTFS_DIR}/etc/sudoers.d/10-wheel"
    chmod 0440 "${ROOTFS_DIR}/etc/sudoers.d/10-wheel"
    install -d -m 0755 "${ROOTFS_DIR}/etc/systemd"
    : > "${ROOTFS_DIR}/etc/systemd/do-not-udevadm-trigger-on-update"
    install -d -m 0755 "${ROOTFS_DIR}/etc/pacman.d/hooks"
    ln -sfn /dev/null "${ROOTFS_DIR}/etc/pacman.d/hooks/30-systemd-daemon-reload-user.hook"

    # Use the utility and boot payloads from the same Limine build as the ISO.
    install -d "${ROOTFS_DIR}/usr/local/bin" "${ROOTFS_DIR}/usr/share/limine"
    # The rootfs libc.a carries SFrame sections from a newer binutils than
    # the toolchain's ld 2.41 understands (one "no .sframe will be created"
    # error per object). Link with the host ld when there is one.
    local _ld_dir=""
    if command -v ld >/dev/null 2>&1; then
        _ld_dir="$(mktemp -d)"
        ln -s "$(command -v ld)" "${_ld_dir}/ld"
    fi
    "$glibc_cc" ${_ld_dir:+-B"${_ld_dir}/"} --sysroot="${ROOTFS_DIR}" -O2 -static -no-pie \
        "${ROOT_DIR}/limine/limine.c" -o "${ROOTFS_DIR}/usr/local/bin/avory-limine"
    # CPU usage benchmark, static so the same file also runs on Linux.
    "${ROOT_DIR}/toolchain/x86_64-linux-glibc/bin/x86_64-linux-gcc" ${_ld_dir:+-B"${_ld_dir}/"} -O2 -Wall -Wextra \
        -fno-stack-protector --sysroot="${ROOTFS_DIR}" -static -pthread \
        -Wl,-T,"${ROOT_DIR}/config/userland-link.ld" \
        "${ROOT_DIR}/userland/benchmarks/cpuusage.c" \
        -o "${ROOTFS_DIR}/usr/local/bin/bench_cpuusage"
    chmod 0755 "${ROOTFS_DIR}/usr/local/bin/bench_cpuusage"
    [ -n "$_ld_dir" ] && rm -rf "$_ld_dir"
    install -m 0644 "${ROOT_DIR}/limine/BOOTX64.EFI" \
        "${ROOT_DIR}/limine/limine-bios.sys" "${ROOTFS_DIR}/usr/share/limine/"

    if [ -f "${ROOT_DIR}/assets/boo.png" ] && [ -d "${ROOTFS_DIR}/usr/share/limine" ]; then
        install -m 0644 "${ROOT_DIR}/assets/boo.png" "${ROOTFS_DIR}/usr/share/limine/boo.png"
    fi
}
