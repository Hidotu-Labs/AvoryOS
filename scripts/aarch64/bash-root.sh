#!/usr/bin/env bash
set -euo pipefail

output=$1
cache="$(dirname -- "$output")/console-packages"
mirror=https://dl-cdn.alpinelinux.org/alpine/v3.22
mkdir -p "$cache"
work=$(mktemp -d "$(dirname -- "$output")/.bash-root.XXXXXX")
trap 'rm -r -- "$work"' EXIT
mkdir -p "$work/root/bin" "$work/root/lib" "$work/root/root" "$work/root/etc"

extract() {
    local package=$1 checksum=$2 member=$3 destination=$4
    local archive="$cache/$package.apk"
    local repository=${5:-main}
    if ! printf '%s  %s\n' "$checksum" "$archive" | sha256sum --check --status; then
        curl --fail --silent --show-error --location "$mirror/$repository/aarch64/$package.apk" -o "$work/package.apk"
        printf '%s  %s\n' "$checksum" "$work/package.apk" | sha256sum --check --status
        mv "$work/package.apk" "$archive"
    fi
    tar --warning=no-unknown-keyword -xOzf "$archive" "$member" > "$work/root/$destination"
}

extract bash-5.2.37-r0 411e1fec2dccd603bc9f23586f7b8df2211613ece49b20c71c17412ab2667c44 bin/bash init
extract musl-1.2.5-r13 d616c430bcbe0bf452b7f6ea2669f2cad14e85644a7599f4f495115d021742ef lib/ld-musl-aarch64.so.1 lib/ld-musl-aarch64.so.1
extract readline-8.2.13-r1 334af29dbf6b5a71a87af4d6a58e2967a8f711a51d00093de0e1498daf83ceb2 usr/lib/libreadline.so.8.2 lib/libreadline.so.8
extract libncursesw-6.5_p20250503-r0 419b375e8a4345e7172b1f0f3a3c57db61374f5408cdb875d9e860bd4c243aca usr/lib/libncursesw.so.6.5 lib/libncursesw.so.6
extract busybox-1.37.0-r20 9d25af67564c92a4a4c603462efdbcd23019e90b8785f1ebcad640cbb1551c93 bin/busybox bin/ls
extract fastfetch-2.44.0-r0 77e2722aa87b00bad8201cfa298581cddb1aa3959a436f4ccec8144b2f3fa6eb usr/bin/fastfetch bin/fastfetch community
for applet in mv cat dd; do
    ln "$work/root/bin/ls" "$work/root/bin/$applet"
done
chmod 755 "$work/root/bin/ls" "$work/root/bin/fastfetch"
printf '%s\n' 'NAME=AvoryOS' 'ID=avoryos' 'VERSION_ID=3.1.0' 'PRETTY_NAME="AvoryOS 3.1.0 Release AArch64"' > "$work/root/etc/os-release"
printf '%s\n' 'root:x:0:0:root:/root:/bin/bash' > "$work/root/etc/passwd"
printf '%s\n' 'root:x:0:' > "$work/root/etc/group"
mkdir -p "$work/root/root/.config/fastfetch"
cat > "$work/root/root/.config/fastfetch/config.jsonc" <<'CONFIG'
{
  "modules": [
    "title", "separator", "os",
    {"type": "kernel", "format": "{version}"},
    "uptime", "shell", "terminal", "cpu", "memory", "swap",
    {"type": "disk", "folders": "/"},
    "locale", "break", "colors"
  ]
}
CONFIG
ln "$work/root/init" "$work/root/bin/bash"
chmod 755 "$work/root/init"
truncate -s 24M "$work/root.img"
mke2fs -q -F -t ext4 -b 4096 -O none,extent,filetype -d "$work/root" "$work/root.img"
mv "$work/root.img" "$output"
