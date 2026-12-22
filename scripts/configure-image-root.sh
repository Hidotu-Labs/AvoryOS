#!/usr/bin/env bash
# Apply AvoryOS's image-specific shell and release defaults after rootfs copy.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [ "$#" -ne 2 ]; then
    echo "Usage: $0 IMAGE ROOTFS" >&2
    exit 2
fi

IMAGE="$1"
ROOTFS_DIR="$2"
case "${IMAGE}" in /*) ;; *) IMAGE="${ROOT_DIR}/${IMAGE}" ;; esac
case "${ROOTFS_DIR}" in /*) ;; *) ROOTFS_DIR="${ROOT_DIR}/${ROOTFS_DIR}" ;; esac

CONFIG_DIR="$(mktemp -d "${TMPDIR:-/tmp}/avory-image-config.XXXXXX")"
trap 'rm -rf "${CONFIG_DIR}"' EXIT

cat > "${CONFIG_DIR}/bashrc" <<'EOF'
# Keep the prompt entirely printable while showing the active user, hostname,
# and working directory.  Bash expands these prompt escapes for each command.
PS1='\u@\h:\w\$ '
PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
# Preserve the home directory supplied by SDDM or the login account. Root's
# passwd entry already selects /; forcing it here breaks every desktop user.
export HOME="${HOME:-/}"
TERM=xterm-256color
if [ -n "$DISPLAY" ]; then unset TERM_PROGRAM TERM_PROGRAM_VERSION; else export TERM_PROGRAM=vt; fi
export TERM
SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt
SSL_CERT_DIR=/etc/ssl/certs
CURL_CA_BUNDLE=/etc/ssl/certs/ca-certificates.crt
export SSL_CERT_FILE SSL_CERT_DIR CURL_CA_BUNDLE
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp/runtime-$(id -u)}"
mkdir -p "$XDG_RUNTIME_DIR" 2>/dev/null && chmod 0700 "$XDG_RUNTIME_DIR" 2>/dev/null
# Root HOME is "/" on AvoryOS: join XDG defaults as ${HOME%/}/... so sessions
# never export //.cache-style paths (WebKitGTK rejects those).
_avory_home="${HOME:-/}"; _avory_home="${_avory_home%/}"
export XDG_CONFIG_HOME="${XDG_CONFIG_HOME:-${_avory_home}/.config}"
export XDG_CACHE_HOME="${XDG_CACHE_HOME:-${_avory_home}/.cache}"
export XDG_DATA_HOME="${XDG_DATA_HOME:-${_avory_home}/.local/share}"
export XDG_STATE_HOME="${XDG_STATE_HOME:-${_avory_home}/.local/state}"
unset _avory_home
EOF

cat > "${CONFIG_DIR}/hosts" <<'EOF'
127.0.0.1 localhost
127.0.1.1 AvoryOS
EOF
# Resolve local names before trying the packaged systemd NSS services or DNS.
# In particular, sudo resolves the hostname before showing its password prompt.
if [ -f "${ROOTFS_DIR}/etc/nsswitch.conf" ]; then
    awk '$1 == "hosts:" {
        printf "hosts: files"
        for (i = 2; i <= NF; i++) if ($i != "files") printf " %s", $i
        print ""
        next
    } { print }' "${ROOTFS_DIR}/etc/nsswitch.conf" > "${CONFIG_DIR}/nsswitch.conf"
fi
cat > "${CONFIG_DIR}/resolv.conf" <<'EOF'
nameserver 10.0.2.3
EOF
cat > "${CONFIG_DIR}/os-release" <<'EOF'
NAME="AvoryOS"
ID=avoryos
VERSION="3.1.0 Release"
VERSION_ID=3.1.0
PRETTY_NAME="AvoryOS 3.1.0 Release x86_64"
HOME_URL="https://github.com/Hidotu-Labs/AvoryOS"
EOF
cat > "${CONFIG_DIR}/fastfetch.jsonc" <<'EOF'
{
  "logo": {"source": "/fastfetch/logo.txt", "type": "auto"},
  "modules": [
    "title", "separator", "os", "kernel", "uptime", "packages",
    {"type": "shell", "format": "bash"},
    "de", "wm", "terminal", "cursor", "cpu", "gpu", "memory", "swap", "disk",
    {"type": "localip", "key": "Local IP", "showIpv6": false},
    "locale", "break", "colors"
  ]
}
EOF

if [ -f "${ROOT_DIR}/config/kwinoutputconfig.json" ]; then
    cp -f "${ROOT_DIR}/config/kwinoutputconfig.json" "${CONFIG_DIR}/kwinoutputconfig.json"
fi

AVORY_UID="$(awk -F: '$1 == "avory" { print $3; exit }' "${ROOTFS_DIR}/etc/passwd")"
AVORY_GID="$(awk -F: '$1 == "avory" { print $4; exit }' "${ROOTFS_DIR}/etc/passwd")"
if [[ ! "${AVORY_UID}" =~ ^[0-9]+$ || ! "${AVORY_GID}" =~ ^[0-9]+$ ]] ||
   [ ! -d "${ROOTFS_DIR}/home/avory" ]; then
    echo "The target root must have an Avory user with a home directory." >&2
    exit 1
fi

# Ensure default KWin output layout disables the headless Virtual-1 output
# while keeping HDMI-A-1 active across all accounts.
# Fastfetch prefers each account's XDG config over the shared /.config file,
# so seed the existing accounts and /etc/skel with the same config.
# The image builder reserves /bin as a real directory for AvoryOS launchers,
# so restore the essential usrmerge links needed by scripts and login shells.

# Package post-install hooks do not run during rootless extraction, so the
# GSettings schema cache is never built. Without gschemas.compiled GLib sees no
# schemas at all and any program that needs one dies with a fatal g_error()
# (at-spi-bus-launcher: "Cannot get the default GSettingsSchemaSource",
# xdg-desktop-portal-gtk: "No GSettings schemas are installed"); both then abort
# and respawn forever, and Qt's synchronous accessibility D-Bus call at startup
# waits on them. Compile the cache from the rootfs and write it into the image.
GSCHEMAS_COMPILED=""
if [ -d "${ROOTFS_DIR}/usr/share/glib-2.0/schemas" ]; then
    if command -v glib-compile-schemas >/dev/null 2>&1; then
        mkdir -p "${CONFIG_DIR}/schemas"
        if glib-compile-schemas --targetdir="${CONFIG_DIR}/schemas" \
               "${ROOTFS_DIR}/usr/share/glib-2.0/schemas"; then
            GSCHEMAS_COMPILED="${CONFIG_DIR}/schemas/gschemas.compiled"
        else
            echo "Warning: glib-compile-schemas failed; GSettings will be unavailable" >&2
        fi
    else
        echo "Warning: glib-compile-schemas not found on the host; GSettings will be unavailable" >&2
    fi
fi
GIOMODULE_CACHE=""
if [ -d "${ROOTFS_DIR}/usr/lib/gio/modules" ]; then
    if command -v gio-querymodules >/dev/null 2>&1; then
        if LD_LIBRARY_PATH="${ROOTFS_DIR}/usr/lib:${ROOTFS_DIR}/usr/lib/gvfs${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}" \
           gio-querymodules "${ROOTFS_DIR}/usr/lib/gio/modules" &&
           [ -s "${ROOTFS_DIR}/usr/lib/gio/modules/giomodule.cache" ]; then
            GIOMODULE_CACHE="${ROOTFS_DIR}/usr/lib/gio/modules/giomodule.cache"
        else
            echo "Warning: gio-querymodules failed; GSettings module lookup will be slower" >&2
        fi
    else
        echo "Warning: gio-querymodules not found on the host; GSettings module lookup will be slower" >&2
    fi
fi
# Rootless extraction also skips the glibc ldconfig hook, leaving a stale
# /etc/ld.so.cache that names only a few dozen libraries. ld.so then walks the
# whole search path for every other DT_NEEDED entry, costing thousands of
# failed openat() calls per Xorg/SDDM/Plasma start. Rebuild it from the rootfs
# (-X: cache only, never touch the package-owned soname links).
LDSO_CACHE=""
if [ -f "${ROOTFS_DIR}/etc/ld.so.conf" ]; then
    if command -v ldconfig >/dev/null 2>&1 &&
       ldconfig -X -r "${ROOTFS_DIR}" && [ -s "${ROOTFS_DIR}/etc/ld.so.cache" ]; then
        LDSO_CACHE="${ROOTFS_DIR}/etc/ld.so.cache"
    else
        echo "Warning: could not rebuild /etc/ld.so.cache; library loading will be slow" >&2
    fi
fi

# Enable en_US.UTF-8 in /etc/locale.gen and pre-build /usr/lib/locale/locale-archive
# rootlessly so tools like Steam's pressure-vessel/pv-adverb don't fail locale-gen.
LOCALE_GEN_FILE=""
if [ -f "${ROOTFS_DIR}/etc/locale.gen" ]; then
    sed 's/^#\s*en_US\.UTF-8 UTF-8/en_US.UTF-8 UTF-8/' \
        "${ROOTFS_DIR}/etc/locale.gen" > "${CONFIG_DIR}/locale.gen"
    LOCALE_GEN_FILE="${CONFIG_DIR}/locale.gen"
fi
cat > "${CONFIG_DIR}/locale.conf" <<'EOF'
LANG=en_US.UTF-8
EOF
LOCALE_ARCHIVE=""
if [ -d "${ROOTFS_DIR}/usr/share/i18n" ] && command -v localedef >/dev/null 2>&1; then
    mkdir -p "${CONFIG_DIR}/locale_root/usr/lib/locale"
    if I18NPATH="${ROOTFS_DIR}/usr/share/i18n" \
       localedef --prefix="${CONFIG_DIR}/locale_root" -c -i en_US -f UTF-8 en_US.UTF-8 \
       >/dev/null 2>&1 &&
       [ -s "${CONFIG_DIR}/locale_root/usr/lib/locale/locale-archive" ]; then
        LOCALE_ARCHIVE="${CONFIG_DIR}/locale_root/usr/lib/locale/locale-archive"
    else
        echo "Warning: localedef failed; en_US.UTF-8 locale-archive not prebuilt" >&2
    fi
fi
{
    cat <<EOF
rm bin/sh
symlink bin/sh /usr/bin/bash
rm bin/bash
symlink bin/bash /usr/bin/bash
rm bin/env
symlink bin/env /usr/bin/env
rm bin/rm
symlink bin/rm /usr/bin/rm
mkdir etc
rm etc/mtab
symlink etc/mtab /proc/mounts
rm etc/resolv.conf
write ${CONFIG_DIR}/resolv.conf etc/resolv.conf
rm etc/hosts
write ${CONFIG_DIR}/hosts etc/hosts
mkdir etc/ssl
mkdir etc/ssl/certs
rm etc/os-release
write ${CONFIG_DIR}/os-release etc/os-release
rm usr/lib/os-release
write ${CONFIG_DIR}/os-release usr/lib/os-release
rm .bashrc
write ${CONFIG_DIR}/bashrc .bashrc
rm etc/profile
write ${CONFIG_DIR}/bashrc etc/profile
rm etc/bash.bashrc
write ${CONFIG_DIR}/bashrc etc/bash.bashrc
mkdir .config
rm .config/kwinoutputconfig.json
write ${CONFIG_DIR}/kwinoutputconfig.json .config/kwinoutputconfig.json
mkdir root
mkdir root/.config
rm root/.config/kwinoutputconfig.json
write ${CONFIG_DIR}/kwinoutputconfig.json root/.config/kwinoutputconfig.json
mkdir home
mkdir home/avory
mkdir home/avory/.config
rm home/avory/.config/kwinoutputconfig.json
write ${CONFIG_DIR}/kwinoutputconfig.json home/avory/.config/kwinoutputconfig.json
mkdir etc/skel
mkdir etc/skel/.config
rm etc/skel/.config/kwinoutputconfig.json
write ${CONFIG_DIR}/kwinoutputconfig.json etc/skel/.config/kwinoutputconfig.json
mkdir .config/fastfetch
mkdir fastfetch
rm .config/fastfetch/config.jsonc
write ${CONFIG_DIR}/fastfetch.jsonc .config/fastfetch/config.jsonc
mkdir root/.config/fastfetch
rm root/.config/fastfetch/config.jsonc
write ${CONFIG_DIR}/fastfetch.jsonc root/.config/fastfetch/config.jsonc
mkdir home/avory/.config/fastfetch
rm home/avory/.config/fastfetch/config.jsonc
write ${CONFIG_DIR}/fastfetch.jsonc home/avory/.config/fastfetch/config.jsonc
set_inode_field home/avory/.config/fastfetch uid 1000
set_inode_field home/avory/.config/fastfetch gid 1000
set_inode_field home/avory/.config/fastfetch mode 040755
set_inode_field home/avory/.config/fastfetch/config.jsonc uid 1000
set_inode_field home/avory/.config/fastfetch/config.jsonc gid 1000
set_inode_field home/avory/.config/fastfetch/config.jsonc mode 0100644
mkdir etc/skel/.config
mkdir etc/skel/.config/fastfetch
rm etc/skel/.config/fastfetch/config.jsonc
write ${CONFIG_DIR}/fastfetch.jsonc etc/skel/.config/fastfetch/config.jsonc
rm fastfetch/config.jsonc
write ${CONFIG_DIR}/fastfetch.jsonc fastfetch/config.jsonc
rm fastfetch/logo.txt
write ${ROOT_DIR}/assets/ascii-art.txt fastfetch/logo.txt
EOF
    if [ -f "${CONFIG_DIR}/nsswitch.conf" ]; then
        printf 'rm etc/nsswitch.conf\nwrite %s etc/nsswitch.conf\n' "${CONFIG_DIR}/nsswitch.conf"
    fi
    if [ -n "${LOCALE_GEN_FILE}" ]; then
        printf 'rm etc/locale.gen\nwrite %s etc/locale.gen\n' "${LOCALE_GEN_FILE}"
        printf 'set_inode_field etc/locale.gen mode 0100644\n'
    fi
    printf 'rm etc/locale.conf\nwrite %s etc/locale.conf\n' "${CONFIG_DIR}/locale.conf"
    printf 'set_inode_field etc/locale.conf mode 0100644\n'
    if [ -n "${LOCALE_ARCHIVE}" ]; then
        printf 'mkdir usr/lib/locale\nrm usr/lib/locale/locale-archive\nwrite %s usr/lib/locale/locale-archive\n' "${LOCALE_ARCHIVE}"
        printf 'set_inode_field usr/lib/locale/locale-archive mode 0100644\n'
    fi
    # Rootless package extraction cannot retain root ownership and may drop
    # setuid. Restore sudo's installed metadata inside the image, where it
    # does not grant privileges to the host build account.
    if [ -f "${ROOTFS_DIR}/usr/bin/sudo" ]; then
        printf '%s\n' \
            'set_inode_field usr/bin/sudo uid 0' \
            'set_inode_field usr/bin/sudo gid 0' \
            'set_inode_field usr/bin/sudo mode 0104755' \
            'set_inode_field etc/sudoers uid 0' \
            'set_inode_field etc/sudoers gid 0' \
            'set_inode_field etc/sudoers mode 0100440'
    fi
    if [ -n "${GSCHEMAS_COMPILED}" ] && [ -f "${GSCHEMAS_COMPILED}" ]; then
        printf '%s\n' \
            'rm usr/share/glib-2.0/schemas/gschemas.compiled' \
            "write ${GSCHEMAS_COMPILED} usr/share/glib-2.0/schemas/gschemas.compiled"
    fi
    if [ -n "${GIOMODULE_CACHE}" ] && [ -f "${GIOMODULE_CACHE}" ]; then
        printf '%s\n' \
            'rm usr/lib/gio/modules/giomodule.cache' \
            "write ${GIOMODULE_CACHE} usr/lib/gio/modules/giomodule.cache" \
            'set_inode_field usr/lib/gio/modules/giomodule.cache uid 0' \
            'set_inode_field usr/lib/gio/modules/giomodule.cache gid 0' \
            'set_inode_field usr/lib/gio/modules/giomodule.cache mode 0100644'
    fi
    if [ -n "${LDSO_CACHE}" ]; then
        printf '%s\n' 'rm etc/ld.so.cache' "write ${LDSO_CACHE} etc/ld.so.cache"
    fi
    # fusermount3 mounts FUSE filesystems for ordinary users (xdg-document-
    # portal, gvfsd-fuse, AppImages) and relies on being setuid root: without
    # it mount(2) fails the CAP_SYS_ADMIN check and the caller sees EPERM.
    # Similarly, su, unix_chkpwd, and other PAM/auth/mount helpers require
    # setuid root to read /etc/shadow and call setuid(0).
    for helper in \
        usr/bin/fusermount3 usr/bin/fusermount \
        usr/bin/su usr/bin/unix_chkpwd usr/bin/passwd \
        usr/bin/chsh usr/bin/chfn usr/bin/newgrp usr/bin/gpasswd \
        usr/bin/mount usr/bin/umount usr/bin/pkexec \
        usr/lib/polkit-1/polkit-agent-helper-1; do
        if [ -f "${ROOTFS_DIR}/${helper}" ] && [ ! -L "${ROOTFS_DIR}/${helper}" ]; then
            printf '%s\n' \
                "set_inode_field ${helper} uid 0" \
                "set_inode_field ${helper} gid 0" \
                "set_inode_field ${helper} mode 0104755"
        fi
    done
    while IFS= read -r -d '' entry; do
        image_path="${entry#"${ROOTFS_DIR}/"}"
        printf 'set_inode_field "%s" uid %s\n' "${image_path}" "${AVORY_UID}"
        printf 'set_inode_field "%s" gid %s\n' "${image_path}" "${AVORY_GID}"
    done < <(find "${ROOTFS_DIR}/home/avory" -print0)
} | debugfs -w "${IMAGE}" >/dev/null 2>&1 || true

for home_path in home/avory home/avory/.config home/avory/.config/kwinrc; do
    details="$(debugfs -R "stat /${home_path}" "${IMAGE}" 2>&1 || true)"
    if ! grep -Eq "User:[[:space:]]+${AVORY_UID}[[:space:]]+Group:[[:space:]]+${AVORY_GID}([[:space:]]|$)" <<<"${details}"; then
        echo "Could not assign /${home_path} to Avory (${AVORY_UID}:${AVORY_GID}):" >&2
        printf '%s\n' "${details}" >&2
        exit 1
    fi
done

if [ -n "${GSCHEMAS_COMPILED}" ]; then
    if ! debugfs -R "stat /usr/share/glib-2.0/schemas/gschemas.compiled" "${IMAGE}" >/dev/null 2>&1; then
        echo "Could not install /usr/share/glib-2.0/schemas/gschemas.compiled into the image" >&2
        exit 1
    fi
fi

if [ -n "${GIOMODULE_CACHE}" ]; then
    if ! debugfs -R "stat /usr/lib/gio/modules/giomodule.cache" "${IMAGE}" >/dev/null 2>&1; then
        echo "Could not install /usr/lib/gio/modules/giomodule.cache into the image" >&2
        exit 1
    fi
fi

if [ -n "${LDSO_CACHE}" ]; then
    want="$(stat -c %s "${LDSO_CACHE}")"
    if ! debugfs -R "stat /etc/ld.so.cache" "${IMAGE}" 2>/dev/null | grep -Eq "Size:[[:space:]]+${want}([[:space:]]|$)"; then
        echo "Could not install /etc/ld.so.cache (${want} bytes) into the image" >&2
        exit 1
    fi
fi

for helper in \
    usr/bin/fusermount3 usr/bin/fusermount \
    usr/bin/su usr/bin/unix_chkpwd usr/bin/passwd \
    usr/bin/chsh usr/bin/chfn usr/bin/newgrp usr/bin/gpasswd \
    usr/bin/mount usr/bin/umount usr/bin/pkexec \
    usr/lib/polkit-1/polkit-agent-helper-1; do
    if [ -f "${ROOTFS_DIR}/${helper}" ] && [ ! -L "${ROOTFS_DIR}/${helper}" ]; then
        details="$(debugfs -R "stat /${helper}" "${IMAGE}" 2>&1 || true)"
        if ! grep -Eq "User:[[:space:]]+0[[:space:]]+Group:[[:space:]]+0([[:space:]]|$)" <<<"${details}" ||
           ! grep -Eq "Mode:[[:space:]]+04755([[:space:]]|$)" <<<"${details}"; then
            echo "Could not restore /${helper} root ownership and mode 04755:" >&2
            printf '%s\n' "${details}" >&2
            exit 1
        fi
    fi
done

if [ -f "${ROOTFS_DIR}/usr/bin/sudo" ]; then
    for entry in 'usr/bin/sudo 04755' 'etc/sudoers 0440'; do
        read -r image_path expected_mode <<<"${entry}"
        details="$(debugfs -R "stat /${image_path}" "${IMAGE}" 2>&1 || true)"
        if ! grep -Eq "User:[[:space:]]+0[[:space:]]+Group:[[:space:]]+0([[:space:]]|$)" <<<"${details}" ||
           ! grep -Eq "Mode:[[:space:]]+${expected_mode}([[:space:]]|$)" <<<"${details}"; then
            echo "Could not restore /${image_path} root ownership and mode ${expected_mode}:" >&2
            printf '%s\n' "${details}" >&2
            exit 1
        fi
    done
fi
