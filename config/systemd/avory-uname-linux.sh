#!/bin/sh
# Adaptive uname for the systemd boot path (replaces the uname block in rcS).
# The kernel reports "Ascension" as its uname; programs that need "Linux" get
# recorded in /var/lib/avoryos/uname-linux so the policy survives reboots.
#   restore  - load the saved list into /proc/sys/kernel/uname_linux
#   save     - write the list if it changed since the last save
#   watch    - save every 2 s, so a power cut keeps the newest verdict
DB=/var/lib/avoryos/uname-linux
CTL=/proc/sys/kernel/uname_linux

save() {
    cur=$(cat "$CTL" 2>/dev/null) || return 0
    [ -n "$cur" ] || return 0
    [ "$cur" = "$(cat "$DB" 2>/dev/null)" ] && return 0
    printf '%s\n' "$cur" > "$DB.tmp" || return 0
    sync "$DB.tmp" 2>/dev/null || sync
    mv "$DB.tmp" "$DB" && { sync "${DB%/*}" 2>/dev/null || sync; }
    return 0
}

case "$1" in
restore)
    [ -w "$CTL" ] || exit 0
    mkdir -p "${DB%/*}"
    [ -f "$DB" ] && cat "$DB" > "$CTL"
    exit 0
    ;;
save)
    save
    exit 0
    ;;
watch)
    [ -w "$CTL" ] || exit 0
    while sleep 2; do save; done
    ;;
*)
    echo "usage: $0 restore|save|watch" >&2
    exit 2
    ;;
esac
