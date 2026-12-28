# shellcheck shell=bash
# Accounts, display, desktop session and init files of the release image.
# Sourced by scripts/build-minimal.sh, which sets the paths used here.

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
avoryos
EOF
    cat > "${ROOTFS_DIR}/etc/hosts" <<'EOF'
127.0.0.1 localhost avoryos
::1 localhost
EOF
    cat > "${ROOTFS_DIR}/etc/locale.conf" <<'EOF'
LANG=C.UTF-8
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
    "$BB" udhcpc -b -t 1 -T 1 -A 1 -i "$iface" \
        -s /usr/share/udhcpc/default.script \
        -p "/run/udhcpc.${iface}.pid" >/var/log/udhcpc.log 2>&1 &
done
EOF
    chmod 0755 "${ROOTFS_DIR}/usr/local/bin/avory-net-init"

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
    tail -c 65536 /proc/klog 2>/dev/null | grep -v 'execve failed' | grep -iE "VFCT|ACPI|VBIOS|BIOS ROM|OPTROM|amdgpu|drm|firmware|ring|fence|timeout|vblank|flip|irq|msi|stoney|smu|failed|ldconfig" | grep -v 'USER FAULT' | tail -n 35
fi
echo "=== user faults ==="
if [ -r /proc/klog ]; then
    # Each report is the "[ USER FAULT ]" line plus indented detail lines
    # (reason, RIP + VMA, vector, error code, last syscall).
    grep -A12 'USER FAULT' /proc/klog 2>/dev/null | grep -E 'USER FAULT|^  ' | tail -n 60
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
    # Process-launch benchmark (exec, ld.so, dlopen, Cinnamon-stack apps).
    "${ROOT_DIR}/toolchain/x86_64-linux-glibc/bin/x86_64-linux-gcc" -O2 -Wall -Wextra \
        -fno-stack-protector --sysroot="${ROOTFS_DIR}" \
        -Wl,-T,"${ROOT_DIR}/config/userland-link.ld" \
        "${ROOT_DIR}/userland/benchmarks/launch.c" \
        -o "${ROOTFS_DIR}/usr/local/bin/bench_launch"
    chmod 0755 "${ROOTFS_DIR}/usr/local/bin/bench_launch"

    # D-Bus and other services need a stable machine-id.
    rm -f "${ROOTFS_DIR}/etc/machine-id"
    printf '%s\n' "$MACHINE_ID" > "${ROOTFS_DIR}/etc/machine-id"
    ln -sfn /etc/machine-id "${ROOTFS_DIR}/var/lib/dbus/machine-id"

    cat > "${ROOTFS_DIR}/usr/local/bin/avory-installer-boot" <<'EOF'
#!/bin/sh
grep -qw avory_installer /proc/cmdline || exit 0

export HOME=/root TERM=linux
exec </dev/tty1 >/dev/tty1 2>&1
if ! /usr/bin/setsid -c -w /usr/bin/avory-installer; then
    printf '\nThe AvoryOS installer did not start or exited with an error.\n'
fi
printf '\nRun avory-installer to reopen the installer, or exit to start the live desktop.\n'
exec /usr/bin/setsid -c -w /bin/bash -i
EOF
    chmod 0755 "${ROOTFS_DIR}/usr/local/bin/avory-installer-boot"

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
::sysinit:/usr/local/bin/avory-installer-boot
::sysinit:/usr/local/bin/avory-net-init

# Session plumbing SDDM expects from systemd/logind: the system bus, writable
# sddm dirs (the image is packed root-owned) and per-user XDG runtime dirs.
::sysinit:/usr/bin/dbus-daemon --system --fork
::sysinit:/bin/mkdir -p /var/lib/sddm/.config /var/lib/sddm/.cache /var/lib/sddm/.local/share /var/log/sddm /run/sddm
::sysinit:/bin/chown -R sddm:sddm /var/lib/sddm /var/log/sddm /run/sddm
::sysinit:/bin/sh -c 'awk -F: "\$3 == 0 || (\$3 >= 1000 && \$3 < 60000) { print \$3 }" /etc/passwd | xargs -r -I{} install -d -m 0700 -o {} /run/user/{}'

# SDDM (Xorg) + Cinnamon on tty1 (the only tty the AvoryOS kernel exposes).
# BusyBox recovery desktop keeps a private session bus, since logind is absent.
tty1::respawn:/usr/local/bin/avory-sddm-busybox

# Shutdown & reboot
::shutdown:/bin/umount -a -r
::ctrlaltdel:/sbin/reboot
EOF
    ln -sf /usr/bin/busybox "${ROOTFS_DIR}/sbin/init"
    for _pwr_cmd in reboot poweroff halt; do
        rm -f "${ROOTFS_DIR}/sbin/${_pwr_cmd}"
        cat > "${ROOTFS_DIR}/sbin/${_pwr_cmd}" <<EOF
#!/bin/sh
if [ -d /run/systemd/system ]; then
    exec /usr/bin/systemctl ${_pwr_cmd} "\$@"
fi
exec /usr/bin/busybox ${_pwr_cmd} "\$@"
EOF
        chmod 0755 "${ROOTFS_DIR}/sbin/${_pwr_cmd}"
    done

    rm -f "${ROOTFS_DIR}/sbin/shutdown"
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
SessionLogFile=.local/share/sddm/xorg-session.log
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

    cat > "${ROOTFS_DIR}/usr/local/bin/avory-sddm-busybox" <<'EOF'
#!/bin/sh
mkdir -p /etc/sddm.conf.d
printf '[X11]\nSessionCommand=/usr/local/bin/avory-sddm-session\n' > /etc/sddm.conf.d/90-avory-busybox.conf
unset HOME
exec /usr/bin/sddm
EOF
    chmod 0755 "${ROOTFS_DIR}/usr/local/bin/avory-sddm-busybox"

    # The Xsession hooks publish DISPLAY and XAUTHORITY to D-Bus. Give them
    # a bus before they run, including on the BusyBox live boot.
    cat > "${ROOTFS_DIR}/usr/local/bin/avory-sddm-session" <<'EOF'
#!/bin/sh
session=/usr/share/sddm/scripts/Xsession
if [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ]; then
    runtime=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}
    if [ -S "$runtime/bus" ]; then
        export DBUS_SESSION_BUS_ADDRESS="unix:path=$runtime/bus"
    else
        exec /usr/bin/dbus-run-session -- "$session" "$@"
    fi
fi
exec "$session" "$@"
EOF
    chmod 0755 "${ROOTFS_DIR}/usr/local/bin/avory-sddm-session"

    # No logind: give login sessions an XDG_RUNTIME_DIR (inittab creates
    # /run/user/<uid> for root and every regular account at boot).
    cat > "${ROOTFS_DIR}/etc/profile.d/avory-xdg-runtime.sh" <<'EOF'
if [ -z "${XDG_RUNTIME_DIR:-}" ] && [ -d "/run/user/$(id -u)" ] && [ -O "/run/user/$(id -u)" ]; then
    export XDG_RUNTIME_DIR="/run/user/$(id -u)"
fi
export GLYCIN_DISABLE_SANDBOX=i-know-the-risks
EOF
    chmod 0644 "${ROOTFS_DIR}/etc/profile.d/avory-xdg-runtime.sh"

    # Runs as root on the greeter's X server before SDDM shows it: connect the
    # render GPU to output-only GPUs on the PRIME (VirtualDisplay) profile.
    cat > "${ROOTFS_DIR}/usr/local/bin/avory-sddm-display" <<'EOF'
#!/bin/sh
{
if command -v xrandr >/dev/null 2>&1; then
    xrandr --listproviders 2>&1 || true
    _prime_src="$(xrandr --listproviders 2>/dev/null | awk '/Source Output/ {print $4; exit}')"
    _prime_sinks="$(xrandr --listproviders 2>/dev/null | awk -v s="$_prime_src" '/Sink Output/ && $4 != s {print $4}')"
    if [ -n "$_prime_src" ] && [ -n "$_prime_sinks" ]; then
        for _prime_sink in $_prime_sinks; do
            xrandr --setprovideroutputsource "$_prime_sink" "$_prime_src" 2>&1 || true
        done
        _prime_out="$(xrandr --query 2>/dev/null | awk '$2 == "connected" && $1 !~ /^Virtual-/ && $1 ~ /^[A-Za-z0-9-]+-[0-9]+-[0-9]+$/ {print $1; exit}')"
        [ -n "$_prime_out" ] || _prime_out="$(xrandr --query 2>/dev/null | awk '$2 == "connected" && $1 !~ /^Virtual-/ {print $1; exit}')"
        [ -n "$_prime_out" ] || _prime_out="$(xrandr --query 2>/dev/null | awk '$2 == "connected" {print $1; exit}')"
        if [ -n "$_prime_out" ]; then
            _off_args=""
            for _virt_out in $(xrandr --query 2>/dev/null | awk '$2 == "connected" && $1 ~ /^Virtual-/ {print $1}'); do
                [ "$_virt_out" = "$_prime_out" ] || _off_args="$_off_args --output $_virt_out --off"
            done
            xrandr --output "$_prime_out" --auto --primary --set "PRIME Synchronization" 0 $_off_args 2>&1 ||
                xrandr --output "$_prime_out" --auto --primary $_off_args 2>&1 || true
        fi
    fi
    xrandr --query 2>&1 || true
fi
} >/var/log/avory-sddm-display.log 2>&1
if [ -f /etc/X11/xinit/Xresources ]; then
    xrdb -merge /etc/X11/xinit/Xresources 2>/dev/null || true
fi
if command -v xsetroot >/dev/null 2>&1; then
    xsetroot -cursor_name left_ptr 2>/dev/null || true
fi
exit 0
EOF
    chmod 0755 "${ROOTFS_DIR}/usr/local/bin/avory-sddm-display"

    # Older images launched SDDM through a wrapper script.
    rm -f "${ROOTFS_DIR}/usr/local/bin/avory-sddm" \
          "${ROOTFS_DIR}/usr/local/bin/avory-live-sddm" \
          "${ROOTFS_DIR}/usr/local/bin/avory-sddm-diagnostics" \
          "${ROOTFS_DIR}/usr/local/bin/avory-live-xorg" \
          "${ROOTFS_DIR}/usr/share/avory-xorg/firmware.conf" \
          "${ROOTFS_DIR}/etc/systemd/system/avory-sddm-diagnostics.service"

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

    # Xorg on AvoryOS: native OutputClass matching selects primary render GPU
    # and binds output-only display sinks via AutoAddGPU/AutoBindGPU. The
    # template is installed as-is; avory-xorg-gpu (SDDM ExecStartPre) writes
    # the live copy for the GPUs present at boot.
    install -d "${ROOTFS_DIR}/usr/share/avory-xorg"
    cat > "${ROOTFS_DIR}/usr/share/avory-xorg/10-modesetting.conf" <<'EOF'
Section "OutputClass"
    Identifier  "GenericDRM"
    Driver      "modesetting"
    Option      "AccelMethod" "none"
    Option      "PageFlip" "false"
    Option      "SWcursor" "false"
EndSection

Section "OutputClass"
    Identifier  "AMDPrimary"
    MatchDriver "amdgpu"
    Driver      "modesetting"
    Option      "PrimaryGPU" "true"
    Option      "AccelMethod" "glamor"
    Option      "PageFlip" "false"
    Option      "SWcursor" "false"
EndSection

Section "OutputClass"
    Identifier  "NouveauPrimary"
    MatchDriver "nouveau"
    Driver      "modesetting"
    Option      "PrimaryGPU" "true"
    Option      "AccelMethod" "glamor"
    Option      "PageFlip" "false"
    Option      "SWcursor" "false"
EndSection

Section "OutputClass"
    Identifier  "IntelPrimary"
    MatchDriver "i915"
    Driver      "modesetting"
    Option      "PrimaryGPU" "true"
    Option      "AccelMethod" "glamor"
    Option      "PageFlip" "false"
    Option      "SWcursor" "true"
EndSection

Section "OutputClass"
    Identifier  "VirtioGPU"
    MatchDriver "virtio-pci"
    Driver      "modesetting"
    Option      "AccelMethod" "glamor"
    Option      "PageFlip" "true"
    Option      "SWcursor" "true"
EndSection

Section "OutputClass"
    Identifier  "AscentDRM"
    MatchDriver "ascentdrm"
    Driver      "modesetting"
    Option      "AccelMethod" "none"
    Option      "SWcursor" "false"
EndSection

Section "ServerLayout"
    Identifier  "AvoryLayout"
    InputDevice "Keyboard0" "CoreKeyboard"
    InputDevice "Mouse0" "CorePointer"
    Option      "AutoAddDevices" "false"
    Option      "AutoAddGPU" "true"
    Option      "AutoBindGPU" "true"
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

    install -m 0644 "${ROOTFS_DIR}/usr/share/avory-xorg/10-modesetting.conf" \
        "${ROOTFS_DIR}/etc/X11/xorg.conf.d/10-modesetting.conf"
    # Hybrid laptops (Intel iGPU drives the panel + AMD/NVIDIA dGPU): only the
    # Intel GPU may be Xorg's primary screen. With PrimaryGPU on both, Xorg
    # takes whichever card enumerates first; a display-less dGPU (e.g. AMD
    # Hainan) then renders the desktop through reverse PRIME and Cinnamon's
    # panel never appears. The dGPU stays usable for render offload
    # (switcheroo-control / DRI_PRIME), as on other distros.
    cat > "${ROOTFS_DIR}/usr/local/bin/avory-xorg-gpu" <<'EOF'
#!/bin/sh
tmpl=/usr/share/avory-xorg/10-modesetting.conf
conf=/etc/X11/xorg.conf.d/10-modesetting.conf
[ -r "$tmpl" ] || exit 0
intel=0
for card in /sys/class/drm/card[0-9]*; do
    case "${card##*/}" in *-*) continue ;; esac
    [ "$(cat "$card/device/vendor" 2>/dev/null)" = "0x8086" ] && intel=1
done
tmp="$(mktemp)" || exit 0
if [ "$intel" = 1 ]; then
    awk '/Identifier/ { sec = $0 }
         /PrimaryGPU/ && sec ~ /"(AMDPrimary|NouveauPrimary)"/ { next }
         { print }' "$tmpl" > "$tmp"
else
    cat "$tmpl" > "$tmp"
fi
mkdir -p "${conf%/*}"
cmp -s "$tmp" "$conf" 2>/dev/null || cp -f "$tmp" "$conf"
rm -f "$tmp"
echo "avory-xorg-gpu: intel_primary=$intel"
exit 0
EOF
    chmod 0755 "${ROOTFS_DIR}/usr/local/bin/avory-xorg-gpu"

    # Write AvoryOS identity to Arch's usr/lib/os-release target.
    cat > "${ROOTFS_DIR}/usr/lib/os-release" <<'EOF'
NAME="AvoryOS"
ID=avoryos
ID_LIKE=arch
VERSION="3.1.5"
VERSION_ID=3.1.5
PRETTY_NAME="AvoryOS 3.1.5 (bash + Xorg + Cinnamon)"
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
