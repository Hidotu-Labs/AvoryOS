#!/usr/bin/env bash
# Provision the AvoryOS desktop rootfs with Axon, independent of the host distro.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build/arch"
ROOTFS_DIR="${BUILD_DIR}/rootfs"

source "${ROOT_DIR}/scripts/axon-common.sh"

require_command() {
    if ! command -v "$1" >/dev/null 2>&1; then
        echo "[!] Required host command not found: $1" >&2
        return 1
    fi
}

for tool in bash python3 make unshare mount chroot tar readelf sha256sum curl; do
    require_command "${tool}"
done

if [ "${AXON_BIN:-}" = "${AXON_SOURCE_DIR}/axon" ]; then
    unset AXON_BIN
fi
ensure_axon
mkdir -p "${BUILD_DIR}" "${ROOTFS_DIR}"

# Axon runs alpm hooks in a rootless chroot without /proc or a D-Bus system
# bus, and fails the transaction if any PostTransaction hook returns nonzero.
# Mask the hooks that cannot work there; systemd handles tmpfiles and catalog
# updates at boot, and GNUmakefile prebuilds /etc/udev/hwdb.bin on the host.
mkdir -p "${ROOTFS_DIR}/etc/pacman.d/hooks"
for _hook in \
    21-systemd-tmpfiles.hook \
    25-systemd-catalog.hook \
    25-systemd-hwdb.hook \
    90-packagekit-refresh.hook; do
    ln -sfn /dev/null "${ROOTFS_DIR}/etc/pacman.d/hooks/${_hook}"
done
unset _hook
# Remove the empty database left by a previous unmasked 25-systemd-hwdb hook.
rm -f "${ROOTFS_DIR}/usr/lib/udev/hwdb.bin"

# Use and build the latest managed Axon checkout from main. AvoryOS provisions
# the target root with Axon's supported --root/get interface.
if [ "${AXON_BIN}" != "${AXON_SOURCE_DIR}/axon" ]; then
    echo "[!] Rootfs setup requires the AvoryOS-managed Axon checkout at ${AXON_SOURCE_DIR}." >&2
    echo "    Clear AXON_BIN or point AXON_SOURCE_DIR at a checkout inside this repository." >&2
    exit 1
fi
make -C "${AXON_SOURCE_DIR}" axon

if [ "${1:-}" = "--nouveau-userspace" ]; then
    if [ "$#" -ne 1 ]; then
        echo "Usage: $0 [--nouveau-userspace]" >&2
        exit 2
    fi

    axon_rootfs_sync "${ROOTFS_DIR}"
    axon_rootfs_command "${ROOTFS_DIR}" get --needed --noconfirm --keep-cache \
        --assume-installed ntsync-autoload \
        mesa vulkan-nouveau vulkan-radeon vulkan-swrast \
        vulkan-mesa-implicit-layers vulkan-icd-loader vulkan-tools mesa-utils
    install -d "${ROOTFS_DIR}/usr/share/avory-xorg" "${ROOTFS_DIR}/usr/bin"
    install -m 0644 "${ROOT_DIR}/config/xorg/10-nouveau.conf" \
        "${ROOTFS_DIR}/usr/share/avory-xorg/10-modesetting-nouveau.conf"
    install -m 0755 "${ROOT_DIR}/config/xorg/avory-nouveau-xorg.sh" \
        "${ROOTFS_DIR}/usr/bin/avory-nouveau-xorg"
    install -m 0755 "${ROOT_DIR}/config/xorg/avory-xorg-profile.sh" \
        "${ROOTFS_DIR}/usr/bin/avory-xorg-profile"
    install -d "${ROOTFS_DIR}/etc/X11/xinit/xinitrc.d" "${ROOTFS_DIR}/etc/profile.d"
    install -m 0755 "${ROOT_DIR}/config/xorg/44-nouveau-env.sh" \
        "${ROOTFS_DIR}/etc/X11/xinit/xinitrc.d/44-nouveau-env.sh"
    install -m 0644 "${ROOT_DIR}/config/xorg/44-nouveau-env.sh" \
        "${ROOTFS_DIR}/etc/profile.d/avory-nouveau.sh"
    install -d "${ROOTFS_DIR}/etc/sddm.conf.d"
    install -m 0644 "${ROOT_DIR}/config/xorg/20-output.conf" \
        "${ROOTFS_DIR}/etc/sddm.conf.d/20-output.conf"
    install -m 0644 "${ROOT_DIR}/config/sddm/10-theme.conf" \
        "${ROOTFS_DIR}/etc/sddm.conf.d/10-theme.conf"
    exit 0
elif [ "$#" -ne 0 ]; then
    echo "Usage: $0 [--nouveau-userspace]" >&2
    exit 2
fi

check_glibc_244() {
    local glibc_lib="${ROOTFS_DIR}/usr/lib/libc.so.6"
    if [ ! -e "${glibc_lib}" ]; then
        echo "[!] Axon did not install ${glibc_lib} into the target root." >&2
        return 1
    fi
    python3 - "${glibc_lib}" <<'PY'
from pathlib import Path
import re
import sys

data = Path(sys.argv[1]).read_bytes()
match = re.search(rb"stable release version ([0-9]+(?:\.[0-9]+)*)", data)
if not match or match.group(1) != b"2.44":
    version = match.group(1).decode() if match else "unknown"
    print(f"[!] Expected glibc 2.44 in the target root, found {version}.", file=sys.stderr)
    raise SystemExit(1)
PY
}

# Bootstrap the empty target with the current Axon CLI, then install the
# compiler's libc dependency before linking AvoryOS's login program.
axon_rootfs_sync "${ROOTFS_DIR}"
axon_rootfs_bootstrap "${ROOTFS_DIR}"
check_glibc_244
axon_rootfs_command "${ROOTFS_DIR}" get --needed --noconfirm --keep-cache libxcrypt

GLIBC_CC="${ROOT_DIR}/toolchain/x86_64-linux-glibc/bin/x86_64-linux-gcc"
if [ ! -x "${GLIBC_CC}" ]; then
    echo "[*] Setting up the prebuilt GCC cross-compiler..."
    sh "${ROOT_DIR}/scripts/glibc-toolchain.sh"
fi

"${GLIBC_CC}" -O2 -Wall -Wextra -fno-stack-protector \
    --sysroot="${ROOTFS_DIR}" \
    -Wl,-T,"${ROOT_DIR}/config/userland-link.ld" \
    "${ROOT_DIR}/userland/avory-login.c" -lcrypt \
    -o "${ROOT_DIR}/userland/avory-login.elf"

axon_rootfs_install_list "${ROOTFS_DIR}" \
    "${ROOT_DIR}/scripts/rootfs-packages.txt" \
    --assume-installed ntsync-autoload
check_glibc_244

# Give desktop URL openers a default browser for application sign-in links.
install -D -m 0644 "${ROOT_DIR}/config/xdg/mimeapps.list" \
    "${ROOTFS_DIR}/usr/share/applications/mimeapps.list"

# The kernel starts the system through /sbin/init. Arch uses usrmerge, so
# /sbin points into /usr/bin; install BusyBox's init applet link in the rootfs
# before image population instead of patching the ext4 image afterward.
if [ ! -x "${ROOTFS_DIR}/usr/bin/busybox" ]; then
    echo "[!] BusyBox is missing from the target root; cannot install /sbin/init." >&2
    exit 1
fi
ln -sfn /usr/bin/busybox "${ROOTFS_DIR}/sbin/init"

# WirePlumber comes from Arch and can need a newer Lua ABI than Axon's native
# interpreter; supply its versioned runtime alongside the native one.
axon_rootfs_supply_arch_lua "${ROOTFS_DIR}" \
    "${ROOTFS_DIR}/usr/lib/wireplumber-0.5/libwireplumber-module-lua-scripting.so"

# Profiles are selected at boot from the negotiated DRM identity.
install -d "${ROOTFS_DIR}/usr/share/avory-xorg" "${ROOTFS_DIR}/usr/bin"
for profile in native virgl; do
    install -m 0644 "${ROOT_DIR}/config/xorg/10-${profile}.conf" \
        "${ROOTFS_DIR}/usr/share/avory-xorg/10-modesetting-${profile}.conf"
done
install -m 0755 "${ROOT_DIR}/config/xorg/avory-xorg-profile.sh" \
    "${ROOTFS_DIR}/usr/bin/avory-xorg-profile"

# Keep the AvoryOS VM-specific WirePlumber policy alongside the desktop
# profile's package and service setup.
WIREPLUMBER_CONF_DIR="${ROOTFS_DIR}/etc/wireplumber/wireplumber.conf.d"
install -d "${WIREPLUMBER_CONF_DIR}"
cat > "${WIREPLUMBER_CONF_DIR}/10-avoryos-vm.conf" <<'EOF'
wireplumber.profiles = {
  main = {
    hardware.video-capture = disabled
    hardware.bluetooth = disabled
    monitor.alsa-midi = disabled
    monitor.bluez-midi = disabled
    support.portal-permissionstore = disabled
    support.reserve-device = disabled
    support.logind = disabled
    monitor.bluez.seat-monitoring = disabled
  }
}
EOF
install -m 0644 "${ROOT_DIR}/config/wireplumber/20-avoryos-hda.conf" \
    "${WIREPLUMBER_CONF_DIR}/20-avoryos-hda.conf"

# Keep boot service startup in the versioned init script.
install -D -m 0755 "${ROOT_DIR}/config/init/rcS" "${ROOTFS_DIR}/etc/init.d/rcS"
install -D -m 0644 "${ROOT_DIR}/config/init/inittab" "${ROOTFS_DIR}/etc/inittab"
install -D -m 0755 "${ROOT_DIR}/config/init/udhcpc.script" "${ROOTFS_DIR}/usr/share/udhcpc/default.script"
for cmd in ping ping6 ifconfig route ip udhcpc nslookup traceroute; do
    if [ ! -e "${ROOTFS_DIR}/usr/bin/${cmd}" ] && [ ! -e "${ROOTFS_DIR}/usr/sbin/${cmd}" ]; then
        ln -sfn /usr/bin/busybox "${ROOTFS_DIR}/usr/bin/${cmd}"
    fi
done
# Programs known to need uname "Linux"; the uname unit restores it at boot and
# the kernel adds to it.
[ -f "${ROOTFS_DIR}/var/lib/avoryos/uname-linux" ] ||
    install -D -m 0644 "${ROOT_DIR}/config/init/uname-linux" "${ROOTFS_DIR}/var/lib/avoryos/uname-linux"
install -D -m 0755 "${ROOT_DIR}/config/systemd/avory-uname-linux.sh" \
    "${ROOTFS_DIR}/usr/libexec/avory-uname-linux"

# systemd is the default init (PID 1 via init=/usr/lib/systemd/systemd).
# BusyBox init remains as a rescue fallback only. Each daemon rcS used to start
# is a native unit (udevd, dbus, polkit by socket/bus activation; resolved,
# seatd, NetworkManager and networkd enabled below), plus AvoryOS units for the
# work rcS did itself. Audio uses the stock per-user PipeWire units that
# pam_systemd starts with each login.
SYSTEMD_ETC="${ROOTFS_DIR}/etc/systemd/system"
rm -f "${SYSTEMD_ETC}/avoryos-rcs.service" \
    "${SYSTEMD_ETC}/multi-user.target.wants/avoryos-rcs.service" \
    "${SYSTEMD_ETC}/avory-pipewire.service" \
    "${SYSTEMD_ETC}/avory-wireplumber.service" \
    "${SYSTEMD_ETC}/avory-pipewire-pulse.service" \
    "${SYSTEMD_ETC}/multi-user.target.wants/avory-pipewire.service"
for unit in avory-login.service avory-early-init.service \
    avory-resolv-conf.service avory-uname-linux.service avory-uname-linux-saver.service; do
    install -D -m 0644 "${ROOT_DIR}/config/systemd/${unit}" \
        "${SYSTEMD_ETC}/${unit}"
done
# Let a local login start while network services initialize. Remote home
# mounts and NSS keep their upstream ordering.
sessions_unit="${ROOTFS_DIR}/usr/lib/systemd/system/systemd-user-sessions.service"
if [ -f "$sessions_unit" ]; then
    sed '/^After=/s/ network\.target\([[:space:]]\|$\)/\1/' "$sessions_unit" \
        > "${SYSTEMD_ETC}/systemd-user-sessions.service"
fi
for unit in seatd.service systemd-hostnamed.service systemd-vconsole-setup.service; do
    install -D -m 0644 "${ROOT_DIR}/config/systemd/${unit}.d/avoryos.conf" \
        "${SYSTEMD_ETC}/${unit}.d/avoryos.conf"
done
mkdir -p "${SYSTEMD_ETC}/multi-user.target.wants" \
    "${SYSTEMD_ETC}/sysinit.target.wants"
for unit in avory-login.service avory-early-init.service; do
    ln -sfn "../${unit}" "${SYSTEMD_ETC}/multi-user.target.wants/${unit}"
done
ln -sfn /usr/lib/systemd/system/seatd.service \
    "${SYSTEMD_ETC}/multi-user.target.wants/seatd.service"
ln -sfn /usr/lib/systemd/system/systemd-resolved.service \
    "${SYSTEMD_ETC}/sysinit.target.wants/systemd-resolved.service"
for unit in avory-resolv-conf.service avory-uname-linux.service avory-uname-linux-saver.service; do
    ln -sfn "../${unit}" "${SYSTEMD_ETC}/sysinit.target.wants/${unit}"
done
install -D -m 0644 "${ROOT_DIR}/config/systemd/20-wired.network" \
    "${ROOTFS_DIR}/etc/systemd/network/20-wired.network"
if [ -f "${ROOTFS_DIR}/usr/lib/systemd/system/systemd-networkd.service" ]; then
    ln -sfn /usr/lib/systemd/system/systemd-networkd.service \
        "${SYSTEMD_ETC}/multi-user.target.wants/systemd-networkd.service"
fi
# rcS started NetworkManager as well (desktop applets and Wi-Fi need it).
if [ -f "${ROOTFS_DIR}/usr/lib/systemd/system/NetworkManager.service" ]; then
    ln -sfn /usr/lib/systemd/system/NetworkManager.service \
        "${SYSTEMD_ETC}/multi-user.target.wants/NetworkManager.service"
fi
# Start user PipeWire services eagerly on login instead of relying solely on
# socket activation during Plasma startup.
SYSTEMD_USER_ETC="${ROOTFS_DIR}/etc/systemd/user"
mkdir -p "${SYSTEMD_USER_ETC}/default.target.wants"
for unit in pipewire.service pipewire-pulse.service; do
    if [ -f "${ROOTFS_DIR}/usr/lib/systemd/user/${unit}" ]; then
        ln -sfn "/usr/lib/systemd/user/${unit}" \
            "${SYSTEMD_USER_ETC}/default.target.wants/${unit}"
    fi
done
# avory-login owns tty1; mask the stock getty so the two never race for it.
ln -sfn /dev/null "${ROOTFS_DIR}/etc/systemd/system/getty@tty1.service"
rm -f "${ROOTFS_DIR}/etc/systemd/system/getty.target.wants/getty@tty1.service"
rm -rf "${ROOTFS_DIR}/etc/systemd/system/getty@tty1.service.d"
# The kernel has no loadable modules (drivers are built in), so modprobe can
# only fail. Under systemd the early modprobe@{drm,configfs,fuse} instances
# race each other, and a lost one leaves its start job hanging with no limit,
# blocking sysinit.target. Mask the template and modules-load outright, and
# the fusectl/configfs mounts that Require= them (neither fs exists here).
for unit in modprobe@.service systemd-modules-load.service \
    sys-fs-fuse-connections.mount sys-kernel-config.mount; do
    ln -sfn /dev/null "${SYSTEMD_ETC}/${unit}"
done
install -D -m 0644 "${ROOT_DIR}/config/systemd/logind.conf.d/avoryos.conf" \
    "${ROOTFS_DIR}/etc/systemd/logind.conf.d/avoryos.conf"
install -D -m 0644 "${ROOT_DIR}/config/systemd/xdg-user-dirs-background.conf" \
    "${ROOTFS_DIR}/etc/systemd/user/xdg-user-dirs.service.d/avoryos.conf"
install -D -m 0644 "${ROOT_DIR}/config/sddm/10-theme.conf" \
    "${ROOTFS_DIR}/etc/sddm.conf.d/10-theme.conf"

# Weston needs an explicit production display rather than VKMS heuristics.
install -m 0755 "${ROOT_DIR}/config/weston/avory-weston-session.sh" "${ROOTFS_DIR}/usr/bin/avory-weston-session"
install -m 0644 "${ROOT_DIR}/config/weston/weston.desktop" "${ROOTFS_DIR}/usr/share/wayland-sessions/weston.desktop"

# Restore bubblewrap if an older incremental rootfs has the Glycin shim.
if [ -f "${ROOTFS_DIR}/usr/lib/avory-bwrap/bwrap" ]; then
    mv -f "${ROOTFS_DIR}/usr/lib/avory-bwrap/bwrap" "${ROOTFS_DIR}/usr/bin/bwrap"
    rmdir "${ROOTFS_DIR}/usr/lib/avory-bwrap" 2>/dev/null || true
fi

# Non-root bubblewrap cannot yet write a child's user namespace UID map on
# AvoryOS. Glycin needs its explicit fallback until those mappings work.
# This disables isolation for Glycin image loaders in login sessions.
ENVIRONMENT_FILE="${ROOTFS_DIR}/etc/environment"
mkdir -p "$(dirname "${ENVIRONMENT_FILE}")"
touch "${ENVIRONMENT_FILE}"
if ! grep -q '^GLYCIN_DISABLE_SANDBOX=' "${ENVIRONMENT_FILE}"; then
    printf '\nGLYCIN_DISABLE_SANDBOX=i-know-the-risks\n' >> "${ENVIRONMENT_FILE}"
fi
bash "${ROOT_DIR}/scripts/configure-pacman.sh" "${ROOTFS_DIR}"
