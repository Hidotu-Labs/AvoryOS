# Sourced by the test account in a disposable QEMU image.
# tty1 stops mirroring output to serial once KWin enters graphics mode.
(
    exec >/dev/kmsg 2>&1
    now() { cut -d ' ' -f 1 /proc/uptime; }
    echo "WAYLAND_BOOT start $(now)"
    if [ "${1:-}" = firefox ] && ! /usr/bin/stream-batch-test; then
        echo "WAYLAND_BOOT failed: sendmmsg continued after a short stream write"
        exit 1
    fi

    read_scanout() {
        awk '/^virtio_frames_presented:/ { presented=$2 }
             /^flip_events:/ { flips=$2 }
             /^virtio_present_failures:/ { failed=$2 }
             /^atomic_vblank_elapsed:/ { elapsed=$2 }
             END { print presented+flips, failed+0, elapsed+0 }' /proc/drmstats
    }
    read -r presented_before failed_before elapsed_before < <(read_scanout)
    log="$XDG_RUNTIME_DIR/wayland-boot-plasma.log"
    /usr/lib/plasma-dbus-run-session-if-needed /usr/bin/startplasma-wayland >"$log" 2>&1 &
    plasma=$!
    trap 'kill "$plasma" 2>/dev/null || true' EXIT

    sample_frames() {
        phase=$1
        demo=weston-simple-shm
        [ "$phase" != drag ] || demo=weston-simple-egl
        frames="$XDG_RUNTIME_DIR/wayland-boot-$phase.log"
        timeout -k 2s 8s env WAYLAND_DEBUG=1 "$demo" >"$frames" 2>&1 &
        client=$!
        if [ "$phase" = drag ]; then
            sleep 1
            echo "WAYLAND_BOOT drag"
        fi
        wait "$client"
        # Only count callbacks requested by wl_surface.frame. Measure when
        # the client receives them, using the debug trace's clock.
        read -r callbacks slow worst < <(awk '
            /wl_surface#[0-9]+\.frame\(new id wl_callback#[0-9]+\)/ {
                id=$NF; sub(/^.*#/, "", id); sub(/[^0-9].*$/, "", id)
                frame[id]=1
            }
            /wl_callback#[0-9]+\.done\([0-9]+\)/ {
                id=$NF; sub(/^.*#/, "", id); sub(/[^0-9].*$/, "", id)
                if (!frame[id]) next
                delete frame[id]
                clock=$1; gsub(/[][]/, "", clock)
                fields=split(clock, time, ":")
                stamp=fields == 3 ? (time[1]*3600 + time[2]*60 + time[3])*1000 : clock+0
                if (count && stamp >= prev) {
                    gap=stamp-prev
                    if (gap > 50) slow++
                    if (gap > worst) worst=gap
                }
                prev=stamp; count++
            }
            END { printf "%d %d %.0f\n", count, slow, worst }' "$frames")
        if [ "$phase" = drag ]; then
            echo "WAYLAND_BOOT pointer motions $(grep -cE 'wl_pointer#[0-9]+\.motion\(' "$frames")"
            cat /proc/usb_mouse
            if grep -qE 'xdg_toplevel#[0-9]+\.move\(' "$frames"; then
                echo "WAYLAND_BOOT move-requested"
            else
                tail -12 "$frames"
                echo "WAYLAND_BOOT failed: client never requested a window move"
                return 1
            fi
        fi
        read -r presented failed elapsed < <(read_scanout)
        echo "WAYLAND_BOOT sample $phase $callbacks $slow $worst $((presented - presented_before)) $((failed - failed_before)) $((elapsed - elapsed_before))"
    }

    for (( attempt=0; attempt<60; attempt++ )); do
        kill -0 "$plasma" 2>/dev/null || break
        for path in "$XDG_RUNTIME_DIR"/wayland-*; do
            [ -S "$path" ] || continue
            export WAYLAND_DISPLAY="${path##*/}"
            if timeout 1s wayland-info >/dev/null 2>&1; then
                echo "WAYLAND_BOOT connected $(now)"
                sample_frames startup
                if [ "${1:-}" = drag ]; then
                    sleep 12
                    read -r idle_before _ _ < <(read_scanout)
                    echo "WAYLAND_BOOT idle-pointer"
                    sleep 4
                    read -r idle_after _ _ < <(read_scanout)
                    echo "WAYLAND_BOOT idle presentations $((idle_after - idle_before))"
                    cat /proc/usb_mouse
                    read -r presented_before failed_before elapsed_before < <(read_scanout)
                    sample_frames drag || exit 1
                    cat /proc/drmstalls
                fi
                if [ "${1:-}" = firefox ]; then
                    unit=plasma-plasmashell.service
                    shell_pid() { timeout 3s systemctl --user show -p MainPID --value "$unit"; }
                    ping_shell() {
                        timeout 3s busctl --user call org.kde.plasmashell /PlasmaShell \
                            org.freedesktop.DBus.Peer Ping
                    }
                    old=$(shell_pid)
                    if [ "${old:-0}" -le 1 ] || ! ping_shell; then
                        echo "WAYLAND_BOOT failed: Plasma Shell was unavailable before app launch"
                        exit 1
                    fi
                    kstart systemsettings >"$XDG_RUNTIME_DIR/systemsettings-test.log" 2>&1 &
                    sleep 3
                    kstart vlc >"$XDG_RUNTIME_DIR/vlc-test.log" 2>&1 &
                    sleep 2
                    firefox_log="$XDG_RUNTIME_DIR/firefox-test.log"
                    kstart firefox about:blank >"$firefox_log" 2>&1 &
                    for (( poll=0; poll<15; poll++ )); do
                        sleep 4
                        if [ "$(shell_pid)" != "$old" ] || ! ping_shell; then
                            timeout 4s systemctl --user status "$unit" --no-pager
                            timeout 4s systemctl --user show -p ActiveState -p SubState \
                                dbus-broker.service graphical-session.target
                            tail -20 "$firefox_log"
                            echo "WAYLAND_BOOT failed: Plasma Shell became unavailable after app launch"
                            exit 1
                        fi
                    done
                    if ! pgrep -u "$(id -u)" -x firefox >/dev/null; then
                        tail -20 "$firefox_log"
                        echo "WAYLAND_BOOT failed: Firefox did not launch"
                        exit 1
                    fi
                    tail -12 "$firefox_log"
                    echo "FIREFOX_PROBE shell responsive"
                fi
                if [ "${1:-}" = shell-recovery ]; then
                    unit=plasma-plasmashell.service
                    if [ "$(systemctl --user show -p Restart --value "$unit")" != on-failure ]; then
                        echo "WAYLAND_BOOT failed: expected KDE's stock on-failure policy"
                        exit 1
                    fi
                    old=$(systemctl --user show -p MainPID --value "$unit")
                    if [ "${old:-0}" -le 1 ] || ! timeout 4s systemctl --user --no-block restart "$unit"; then
                        echo "WAYLAND_BOOT failed: could not request a managed Plasma Shell restart"
                        exit 1
                    fi
                    for (( attempt=0; attempt<30; attempt++ )); do
                        new=$(timeout 2s systemctl --user show -p MainPID --value "$unit")
                        if [ "${new:-0}" -gt 1 ] && [ "$new" != "$old" ] &&
                           timeout 2s busctl --user call org.kde.plasmashell /PlasmaShell \
                               org.freedesktop.DBus.Peer Ping; then
                            break
                        fi
                        sleep 1
                    done
                    if (( attempt == 30 )); then
                        systemctl --user status "$unit" --no-pager
                        echo "WAYLAND_BOOT failed: Plasma Shell did not recover its D-Bus connection"
                        exit 1
                    fi
                    echo "PLASMA_RECOVERY shell $old -> $new; D-Bus responds"
                fi
                tail -25 "$log"
                echo "WAYLAND_BOOT done"
                exit 0
            fi
        done
        sleep 1
    done
    tail -40 "$log"
    echo "WAYLAND_BOOT failed"
)
