#!/bin/sh
# avory-xorg-profile — install the Xorg OutputClass configuration.
#
# Usage: avory-xorg-profile [sysfs-root] [dest] [alternates-dir]
# Defaults: /sys, /etc/X11/xorg.conf.d/10-modesetting.conf, /usr/share/avory-xorg
# AVORY_XORG_PROFILE=amdgpu|nouveau|virgl|native installs a specific alternate
# template when present; otherwise the universal OutputClass config is written.
# Prints "xorg-profile: <name>" and exits 0 always; never fail the boot.

set -u

DEST="${2:-/etc/X11/xorg.conf.d/10-modesetting.conf}"
ALT="${3:-/usr/share/avory-xorg}"
PROFILE="${AVORY_XORG_PROFILE:-auto}"

prepared="$(mktemp)" || exit 0
trap 'rm -f "$prepared"' EXIT HUP INT TERM

case "$PROFILE" in
    amdgpu|native|nouveau|virgl)
        SRC="$ALT/10-modesetting-$PROFILE.conf"
        if [ -f "$SRC" ]; then
            cp -f "$SRC" "$prepared"
        else
            echo "xorg-profile: $PROFILE requested but $SRC missing; keeping $DEST" >&2
            echo "xorg-profile: $PROFILE (unchanged)"
            exit 0
        fi
        ;;
    *)
        PROFILE="native-outputclass"
        cat > "$prepared" <<'EOF'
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
        ;;
esac

if [ -f "$DEST" ] && command -v cmp >/dev/null 2>&1 && cmp -s "$prepared" "$DEST" 2>/dev/null; then
    echo "xorg-profile: $PROFILE (already installed)"
    exit 0
fi
DESTDIR="${DEST%/*}"
[ -n "$DESTDIR" ] && mkdir -p "$DESTDIR" 2>/dev/null
if cp -f "$prepared" "$DEST" 2>/dev/null; then
    echo "xorg-profile: $PROFILE"
else
    echo "xorg-profile: $PROFILE requested but cannot write $DEST" >&2
    echo "xorg-profile: $PROFILE (not installed)"
fi
exit 0
