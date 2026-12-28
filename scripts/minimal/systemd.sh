# shellcheck shell=bash
# systemd units and drop-ins of the release image.
# Sourced by scripts/build-minimal.sh, which sets the paths used here.

# The live and installed desktops boot systemd. BusyBox handles installation
# and the installed "Rcs" fallback.
configure_systemd() {
    local etc="${ROOTFS_DIR}/etc/systemd/system"
    [ -x "${ROOTFS_DIR}/usr/lib/systemd/systemd" ] || return 0
    mkdir -p "${etc}/multi-user.target.wants"

    # Arch's 10-arch generator only sets a fixed PATH. Set it directly so
    # early systemd startup does not need to execute the shell generator.
    install -d "${etc}.conf.d" "${etc}-environment-generators"
    cat > "${etc}.conf.d/10-avory-path.conf" <<'EOF'
[Manager]
DefaultEnvironment=PATH=/usr/local/sbin:/usr/local/bin:/usr/bin LANG=C.UTF-8
DefaultTimeoutStopSec=5s
EOF
    install -d -m 0755 "${ROOTFS_DIR}/etc/systemd/user.conf.d"
    cat > "${ROOTFS_DIR}/etc/systemd/user.conf.d/avoryos.conf" <<'EOF'
[Manager]
DefaultEnvironment=PATH=/usr/local/sbin:/usr/local/bin:/usr/bin LANG=C.UTF-8
DefaultTimeoutStopSec=5s
EOF
    ln -sfn /dev/null "${etc}-environment-generators/10-arch"

    install -D -m 0644 "${ROOT_DIR}/config/systemd/avory-minimal-init.service" \
        "${etc}/avory-minimal-init.service"
    ln -sfn ../avory-minimal-init.service \
        "${etc}/multi-user.target.wants/avory-minimal-init.service"
    # BusyBox's one-shot NTP client can step CLOCK_REALTIME without clock_adjtime.
    install -m 0644 "${ROOT_DIR}/config/systemd/avory-clock-sync."{service,timer} "${etc}/"
    install -d "${etc}/timers.target.wants"
    ln -sfn ../avory-clock-sync.timer \
        "${etc}/timers.target.wants/avory-clock-sync.timer"
    if [ -e "${ROOTFS_DIR}/usr/lib/systemd/system/NetworkManager.service" ]; then
        ln -sfn /usr/lib/systemd/system/NetworkManager.service \
            "${etc}/multi-user.target.wants/NetworkManager.service"
        mkdir -p "${etc}/NetworkManager.service.d"
        printf '[Service]\nTimeoutStartSec=20\n' > "${etc}/NetworkManager.service.d/timeout.conf"
    fi
    if [ -e "${ROOTFS_DIR}/usr/lib/systemd/system/wpa_supplicant.service" ]; then
        ln -sfn /usr/lib/systemd/system/wpa_supplicant.service \
            "${etc}/multi-user.target.wants/wpa_supplicant.service"
    fi
    # Hybrid graphics the way GNOME/KDE distros do it: the display GPU renders
    # by default; switcheroo-control lists the GPUs (udev + boot_vga) so
    # Cinnamon offers "Run with dedicated GPU" in the menu and launches
    # PrefersNonDefaultGPU=true apps on the other GPU (DRI_PRIME=pci-...).
    if [ -e "${ROOTFS_DIR}/usr/lib/systemd/system/switcheroo-control.service" ]; then
        install -d "${etc}/graphical.target.wants"
        ln -sfn /usr/lib/systemd/system/switcheroo-control.service \
            "${etc}/graphical.target.wants/switcheroo-control.service"
        # The unit is ordered before display-manager.service: a stuck start
        # must not hold SDDM back for the default 90 s.
        install -d "${etc}/switcheroo-control.service.d"
        printf '[Service]\nTimeoutStartSec=5\n' \
            > "${etc}/switcheroo-control.service.d/timeout.conf"
    fi

    # SDDM uses the vendor unit, PAM, logind and the vendor tmpfiles rules.
    install -D -m 0644 "${ROOT_DIR}/config/systemd/sddm.service.d/avoryos.conf" \
        "${etc}/sddm.service.d/avoryos.conf"
    cat > "${ROOTFS_DIR}/usr/local/bin/avory-sddm-diag" <<'EOF'
#!/bin/sh
{
    echo "=== SDDM exit: result=${SERVICE_RESULT:-unknown} status=${EXIT_STATUS:-unknown} ==="
    echo "--- /dev/dri ---"
    ls -la /dev/dri 2>&1 || true
    echo "--- /sys/class/drm ---"
    ls -la /sys/class/drm 2>&1 || true
    if [ -r /var/log/Xorg.0.log ]; then
        echo "--- /var/log/Xorg.0.log ---"
        grep -E '\(EE\)|\(WW\)|modesetting|i915|PrimaryGPU|no screens' /var/log/Xorg.0.log 2>/dev/null | tail -n 25 || true
    else
        echo "--- /var/log/Xorg.0.log missing ---"
    fi
} >/dev/tty1 2>&1 || true
exit 0
EOF
    chmod 0755 "${ROOTFS_DIR}/usr/local/bin/avory-sddm-diag"
    if [ ! -x "${ROOTFS_DIR}/usr/bin/plymouth" ]; then
        for unit in emergency.service rescue.service; do
            install -d "${etc}/${unit}.d"
            printf '[Service]\nExecStartPre=\n' > "${etc}/${unit}.d/avoryos.conf"
        done
    fi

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
    install -D -m 0644 "${ROOT_DIR}/config/systemd/xdg-user-dirs-background.conf" \
        "${ROOTFS_DIR}/etc/systemd/user/xdg-user-dirs.service.d/avoryos.conf"
}
