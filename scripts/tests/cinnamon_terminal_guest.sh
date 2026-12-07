#!/bin/bash
set -u

report() {
    local uptime
    read -r uptime _ < /proc/uptime
    printf '<5>CINNAMON_TERMINAL %s %s\n' "$uptime" "$*" > /dev/kmsg
}

wait_for_desktop() {
    local wm
    for ((attempt=0; attempt<150; attempt++)); do
        wm=$(timeout 2 xprop -root _NET_SUPPORTING_WM_CHECK 2>/dev/null)
        if [[ $wm =~ (0x[0-9a-f]+)$ ]] &&
            timeout 2 xprop -id "${BASH_REMATCH[1]}" _NET_WM_NAME 2>/dev/null |
            grep -Eqi 'cinnamon|muffin'; then
            return 0
        fi
        if (( attempt % 25 == 0 )); then
            report "waiting for Cinnamon ($wm)"
        fi
        sleep 0.2
    done
    return 1
}

clients() {
    timeout 2 xprop -root _NET_CLIENT_LIST 2>/dev/null | grep -oE '0x[0-9a-f]+'
}

report_app_log() {
    local terminal=$1 line
    while IFS= read -r line; do
        report "$terminal output $line"
    done < <(grep -E 'member |error-name|destination |Failed|WARNING' "$logs/$terminal" |
        grep -vE "org.a11y|Accessible|GetRegisteredEvents|:1[.]" | head -60)
}

report_portal_status() {
    local line log pid task unit_status updater
    unit_status=$(timeout 6 systemctl --user show \
            xdg-desktop-portal.service xdg-document-portal.service \
            xdg-desktop-portal-gtk.service xdg-desktop-portal-xapp.service xdg-user-dirs.service \
            -p Id -p ActiveState -p SubState -p Result -p ExecMainPID 2>&1)
    while IFS= read -r line; do report "portal unit $line"; done <<<"$unit_status"
    updater=$(awk -F= '$1 == "Id" { unit = $2 }
        unit == "xdg-user-dirs.service" && $1 == "ExecMainPID" { print $2 }' <<<"$unit_status")
    if [[ $updater =~ ^[1-9][0-9]*$ && -r /proc/$updater/status ]]; then
        while IFS= read -r line; do report "updater $line"; done < <(
            timeout --kill-after=1 4 python3 - "$updater" <<'PY'
import glob
import os
import select
import sys

pid = int(sys.argv[1])
with open(f"/proc/{pid}/status") as status:
    fields = dict(line.rstrip().split(":", 1) for line in status if ":" in line)
print(f"state={fields.get('State', '').strip()} parent={fields.get('PPid', '').strip()}", flush=True)
parent = int(fields["PPid"])
for path in glob.glob(f"/proc/{parent}/fdinfo/*"):
    try:
        with open(path) as info:
            if any(line.split() == ["Pid:", str(pid)] for line in info):
                print(f"parent pidfd: {path}", flush=True)
    except OSError:
        continue
fd = os.pidfd_open(pid)
with select.epoll() as ep:
    ep.register(fd, select.EPOLLIN)
    print(f"independent pidfd epoll readiness: {ep.poll(0.2)}", flush=True)
PY
        )
    fi
    for pid in $(sed -n 's/^ExecMainPID=\([1-9][0-9]*\)$/\1/p' <<<"$unit_status"); do
        if [[ -r /proc/$pid/comm ]]; then
            report "portal process $pid $(cat "/proc/$pid/comm")"
            while IFS= read -r line; do report "portal process $pid $line"; done < <(
                grep -E '^(State|PPid|SigPnd|ShdPnd):' "/proc/$pid/status" 2>/dev/null)
            while IFS= read -r line; do report "portal process $pid leader $line"; done \
                2>/dev/null <"/proc/$pid/syscall"
        fi
        for task in /proc/"$pid"/task/*; do
            while IFS= read -r line; do report "portal process $pid task ${task##*/} $line"; done \
                2>/dev/null <"$task/syscall"
        done
    done
    while IFS= read -r line; do report "user jobs $line"; done < <(
        timeout 6 systemctl --user list-jobs --no-pager 2>&1)
    for log in /tmp/terminal-probe-xdg-*.log; do
        [[ -r $log ]] || continue
        while IFS= read -r line; do report "portal $line"; done < <(
            grep -E 'flags|WARNING|ERROR|DEBUG: .* (INIT|GETATTR|acquired)|member |destination |error-name' "$log" |
                grep -vE 'NameOwnerChanged|NameAcquired|destination.*:1[.]' | tail -35)
    done
    while IFS= read -r line; do report "portal $line"; done < <(
        timeout 6 journalctl --user --no-pager -o short-monotonic \
            -u xdg-desktop-portal -u xdg-document-portal -u xdg-desktop-portal-gtk \
            -u xdg-desktop-portal-xapp -n 20 2>&1)
}

click_pinned_terminal() {
    timeout 45 python3 - "${invoke_launcher:-}" <<'PY'
import json
import sys
import time
from gi.repository import Gio, GLib

bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
script = """
(() => {
    for (const definition of imports.ui.appletManager.definitions) {
        if (definition.real_uuid !== 'grouped-window-list@cinnamon.org')
            continue;
        for (const workspace of definition.applet?.workspaces || []) {
            const group = workspace.appGroups.find(
                item => item.groupState.appId === 'org.x.velocitty.desktop');
            if (group?.actor.mapped) {
                const [x, y] = group.actor.get_transformed_position();
                const [w, h] = group.actor.get_transformed_size();
                if (w > 0 && h > 0) {
                    global.terminalProbeLaunches = 0;
                    global.terminalProbeLauncher = group.actor;
                    global.terminalProbeLaunch = () => group.launchNewInstance();
                    const original = group.launchNewInstance;
                    group.launchNewInstance = function (...args) {
                        global.terminalProbeLaunches++;
                        return original.apply(this, args);
                    };
                    return [x + w / 2, y + h / 2];
                }
            }
        }
    }
    return null;
})()
"""
for attempt in range(60):
    try:
        ok, result = bus.call_sync('org.Cinnamon', '/org/Cinnamon', 'org.Cinnamon',
                                   'Eval', GLib.Variant('(s)', (script,)), None,
                                   Gio.DBusCallFlags.NONE, 2000, None).unpack()
    except GLib.Error:
        time.sleep(0.25)
        continue
    if not ok:
        raise RuntimeError(result)
    position = json.loads(result)
    if position:
        break
    time.sleep(0.25)
else:
    raise RuntimeError('Pinned Velocitty launcher was not visible')

x, y = map(round, position)
def report_taskbar(event):
    with open('/proc/uptime') as uptime, open('/dev/kmsg', 'w') as log:
        log.write(f"<5>CINNAMON_TERMINAL {uptime.read().split()[0]} taskbar {event}\n")

if sys.argv[1] == '--invoke-launcher':
    ok, _ = bus.call_sync('org.Cinnamon', '/org/Cinnamon', 'org.Cinnamon',
                           'Eval', GLib.Variant('(s)', ('global.terminalProbeLaunch()',)), None,
                           Gio.DBusCallFlags.NONE, 5000, None).unpack()
    if ok:
        report_taskbar("launcher invoked")
    sys.exit(0 if ok else 1)

report_taskbar(f"position {x} {y}")
hit_test = """
(() => {
    const [x, y] = global.get_pointer();
    const actor = global.stage.get_actor_at_pos(imports.gi.Clutter.PickMode.REACTIVE, x, y);
    return [x, y, !!actor && global.terminalProbeLauncher.contains(actor)];
})()
"""
for attempt in range(32):
    ok, result = bus.call_sync('org.Cinnamon', '/org/Cinnamon', 'org.Cinnamon',
                               'Eval', GLib.Variant('(s)', (hit_test,)), None,
                               Gio.DBusCallFlags.NONE, 2000, None).unpack()
    if ok and json.loads(result)[2]:
        report_taskbar("press")
        break
    time.sleep(0.25)
else:
    raise RuntimeError(f'Pointer did not reach launcher at {x},{y}: {result}')

for attempt in range(32):
    ok, count = bus.call_sync('org.Cinnamon', '/org/Cinnamon', 'org.Cinnamon', 'Eval',
                              GLib.Variant('(s)', ('global.terminalProbeLaunches',)), None,
                              Gio.DBusCallFlags.NONE, 2000, None).unpack()
    if ok and count == '1':
        report_taskbar("launcher invoked")
        break
    time.sleep(0.25)
else:
    raise RuntimeError(f'Click at {x},{y} did not invoke the pinned launcher')
PY
}

launch_terminal() {
    local terminal=$1 class=$2 before pid window line deadline uptime found=0
    before=$(clients)
    read -r uptime _ < /proc/uptime
    deadline=$(( ${uptime%.*} + 65 ))
    report "$terminal launch"
    if [[ $terminal == velocitty ]]; then
        click_pinned_terminal >"$logs/$terminal" 2>&1 &
        pid=
    else
        "$terminal" >"$logs/$terminal" 2>&1 &
        pid=$!
    fi
    for ((attempt=0; ; attempt++)); do
        for window in $(clients); do
            if ! grep -Fxq "$window" <<<"$before" &&
                timeout 2 xprop -id "$window" WM_CLASS 2>/dev/null | grep -qi "$class"; then
                report "$terminal window"
                found=1
                break 2
            fi
        done
        read -r uptime _ < /proc/uptime
        if (( ${uptime%.*} >= deadline )) ||
            { [[ -n $pid && -s $logs/$terminal ]] && ! kill -0 "$pid" 2>/dev/null; }; then
            break
        fi
        if (( attempt == 20 )); then
            if [[ $terminal == velocitty ]]; then
                pid=$(pgrep -u "$(id -u)" -x velocitty | head -1)
                report "taskbar terminal process ${pid:-absent}"
            fi
            report_app_log "$terminal"
            if [[ -n $pid ]]; then
                while IFS= read -r line; do
                    report "$terminal task $pid $line"
                done 2>/dev/null <"/proc/$pid/syscall"
            fi
            if [[ $terminal == velocitty ]]; then
                report_portal_status
            fi
        fi
        sleep 0.2
    done
    if (( ! found )); then
        report "$terminal no-window"
        if [[ $terminal == velocitty ]]; then
            while IFS= read -r line; do report "taskbar $line"; done <"$logs/$terminal"
        fi
    fi
    report_app_log "$terminal"
    if [[ $terminal == velocitty && -r /tmp/terminal-probe-velocitty.log ]]; then
        while IFS= read -r line; do report "taskbar trace $line"; done < <(
            grep -E 'invoked|WARNING|Failed|Error|member.*Get|member.*RequestName|portal.Desktop' \
                /tmp/terminal-probe-velocitty.log | tail -45)
    fi
}

probe() {
    local doc_device
    logs=$(mktemp -d)
    report 'session entered'
    if ! wait_for_desktop; then
        report 'failed Cinnamon did not become ready'
        return
    fi
    report 'Cinnamon ready'
    # Keep the panel layout stable until the pointer has clicked the launcher.
    launch_terminal velocitty velocitty
    launch_terminal xfce4-terminal xfce4-terminal
    report 'session bus round trip begin'
    if timeout 5 dbus-send --session --print-reply --dest=org.freedesktop.DBus \
        /org/freedesktop/DBus org.freedesktop.DBus.GetId >/dev/null 2>&1; then
        report 'session bus round trip ok'
    else
        report 'session bus round trip failed'
    fi
    report 'PTY round trip begin'
    timeout --kill-after=2 10 python3 -u - >"$logs/pty" 2>&1 <<'PY' &
import os
import select
import tty

print("opening pair")
master, slave = os.openpty()
print("setting raw mode")
tty.setraw(slave)
for writer, reader in ((master, slave), (slave, master)):
    print(f"transferring {writer} to {reader}")
    os.write(writer, b"x")
    if not select.select([reader], [], [], 2)[0] or os.read(reader, 1) != b"x":
        raise SystemExit(1)
print("round trip complete")
PY
    if wait "$!"; then
        report 'PTY round trip ok'
    else
        report 'PTY round trip failed'
        while IFS= read -r line; do report "PTY output $line"; done <"$logs/pty"
    fi
    doc_device=$(timeout 5 stat -c '%Hd:%Ld' "$XDG_RUNTIME_DIR/doc" 2>/dev/null)
    report "document device ${doc_device:-unavailable} at $XDG_RUNTIME_DIR/doc"
    if [[ -n $doc_device && $doc_device != 0:0 ]] &&
        awk -v device="$doc_device" -v path="$XDG_RUNTIME_DIR/doc" \
            '$3 == device && $5 == path {
                 for (i = 7; i < NF; i++)
                     if ($i == "-" && $(i + 1) ~ /^fuse([.]|$)/) found = 1
             }
             END { exit !found }' /proc/self/mountinfo &&
        timeout 5 dbus-send --session --print-reply \
            --dest=org.freedesktop.portal.Documents /org/freedesktop/portal/documents \
            org.freedesktop.portal.Documents.GetMountPoint >/dev/null 2>&1; then
        report 'document mount device ok'
    else
        report 'document mount device failed'
        while IFS= read -r line; do report "document mountinfo $line"; done < <(
            grep -E 'fuse|/doc ' /proc/self/mountinfo)
    fi
    report_portal_status
    report 'done'
}

invoke_launcher=${1:-}
probe &
exec cinnamon-session-cinnamon
