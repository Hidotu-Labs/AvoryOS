#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$root"
qemu=${QEMU_AARCH64:-qemu-system-aarch64}
firmware=edk2-ovmf
machine=virt-11.1,gic-version=3,virtualization=off
action=$1
display=none
if [[ "$action" == graphics ]]; then
    display=${AARCH64_DISPLAY:-gtk}
fi
common=(-cpu "${AARCH64_CPU:-max,lpa2=off}" -accel "tcg,thread=multi,tb-size=${AARCH64_TCG_TB_MIB:-128}" -smp "${AARCH64_CPUS:-1}" -m "${AARCH64_RAM_MIB:-1024}"
        -display "$display" -monitor none -nic none -global virtio-mmio.force-legacy=false
        -device virtio-blk-pci,drive=esp)

image=$2
out=$(dirname -- "$image")
mkdir -p "$out"
work=$(mktemp -d "$out/.boot.XXXXXX")
peer_pid=
cleanup() {
    if [[ -n "$peer_pid" ]]; then
        kill "$peer_pid" 2>/dev/null || true
        wait "$peer_pid" 2>/dev/null || true
    fi
    rm -rf -- "$work"
}
trap cleanup EXIT

run_guest() {
    cp "$firmware/ovmf-vars-aarch64.fd" "$work/vars.fd"
    # Keep serial output visible while collecting a private copy for the
    # success check. QEMU receives no interactive terminal input.
    timeout 40 "$qemu" -machine "$machine" \
        -drive "if=pflash,format=raw,unit=0,readonly=on,file=$firmware/ovmf-code-aarch64.fd" \
        -drive "if=pflash,format=raw,unit=1,file=$work/vars.fd" \
        -drive "if=none,format=raw,id=esp,snapshot=on,file=$image" "${common[@]}" \
        "$@" -serial stdio </dev/null |
        LC_ALL=C sed -u -E $'s/\x1b\[[0-?]*[ -/]*[@-~]//g; s/\r//g' |
        tee "$work/serial.log"
    if ! grep -Fxq 'AArch64 EL0 write: PASS' "$work/serial.log" ||
       ! grep -Fxq 'AArch64 clone/exec/wait TLS and SIMD: PASS' "$work/serial.log" ||
       ! grep -Fxq 'AArch64 signal and rt_sigreturn: PASS' "$work/serial.log" ||
       ! grep -Fxq 'AArch64 EL0 text protection: PASS' "$work/serial.log" ||
       ! grep -Fxq 'AArch64 EL0 exit: PASS' "$work/serial.log" ||
       ! grep -Fxq 'AvoryOS AArch64 boot: PASS' "$work/serial.log"; then
        echo 'AArch64 kernel did not report a successful boot' >&2
        exit 1
    fi
    if [[ ${AARCH64_CPUS:-1} == 4 ]]; then
        grep -Fxq 'AArch64 secondary CPUs online: PASS' "$work/serial.log"
        grep -Fxq 'AArch64 secondary CPU EEVFD scheduling: PASS' "$work/serial.log"
        grep -Fxq 'AArch64 automatic kernel thread placement: PASS' "$work/serial.log"
        grep -Fxq 'AArch64 EL0 on secondary CPU: PASS' "$work/serial.log"
        grep -Fxq 'AArch64 idle CPU work stealing: PASS' "$work/serial.log"
        grep -Fxq 'AArch64 simultaneous EL0 processes: PASS' "$work/serial.log"
        grep -Fxq 'AArch64 concurrent PMM and mappings: PASS' "$work/serial.log"
        grep -Fxq 'AArch64 cross-CPU SGI and TLB invalidation: PASS' "$work/serial.log"
    fi
}

case "$action" in
    image)
        "$qemu" -machine "$machine,dumpdtb=$work/virt.dtb" \
            -drive if=none,format=raw,id=esp,file=null-co:// "${common[@]}"
        truncate -s 64M "$work/boot.img"
        mkfs.fat -F 32 "$work/boot.img" >/dev/null
        mmd -i "$work/boot.img" ::/EFI ::/EFI/BOOT ::/boot
        mcopy -i "$work/boot.img" limine/BOOTAA64.EFI ::/EFI/BOOT/
        mcopy -i "$work/boot.img" "$3" ::/boot/kernel
        mcopy -i "$work/boot.img" "$4" ::/boot/init.elf
        mcopy -i "$work/boot.img" "$5" ::/boot/hello.elf
        mcopy -i "$work/boot.img" "$work/virt.dtb" ::/boot/virt.dtb
        mcopy -i "$work/boot.img" scripts/aarch64/limine.conf ::/limine.conf
        mv -- "$work/boot.img" "$image"
        printf 'AArch64 UEFI boot image: %s\n' "$image"
        ;;
    run)
        run_guest
        ;;
    net-user)
        cp --sparse=always "$image" "$work/net-user.img"
        image="$work/net-user.img"
        mcopy -o -i "$image" "$3" ::/boot/hello.elf
        sed '/dtb_path:/a\    cmdline: net-probe' scripts/aarch64/limine.conf > "$work/net.conf"
        mcopy -o -i "$image" "$work/net.conf" ::/limine.conf
        python3 scripts/aarch64/net-peer.py "$work/peer.sock" "$work/peer.ready" &
        peer_pid=$!
        for ((attempt = 0; attempt < 100; attempt++)); do
            [[ ! -e "$work/peer.ready" ]] || break
            sleep 0.02
        done
        if [[ ! -e "$work/peer.ready" ]]; then
            echo 'AArch64 network peer failed to start' >&2
            exit 1
        fi
        run_guest -netdev "stream,id=armnet,server=off,addr.type=unix,addr.path=$work/peer.sock" \
            -device virtio-net-device,netdev=armnet
        wait "$peer_pid"
        peer_pid=
        grep -Fxq 'AArch64 userspace DNS over UDP: PASS' "$work/serial.log"
        grep -Fxq 'AArch64 userspace TCP request and reply: PASS' "$work/serial.log"
        grep -Fxq 'AArch64 shared network device core: PASS' "$work/serial.log"
        grep -Fxq 'AArch64 TCP retransmission: PASS' "$work/serial.log"
        ;;
    net)
        cp --sparse=always "$image" "$work/net.img"
        image="$work/net.img"
        sed '/dtb_path:/a\    cmdline: net-probe' scripts/aarch64/limine.conf > "$work/net.conf"
        mcopy -o -i "$image" "$work/net.conf" ::/limine.conf
        run_guest -netdev user,id=armnet,restrict=on,ipv6=off \
            -device virtio-net-device,netdev=armnet
        grep -Fxq 'AArch64 virtio-net Ethernet and ARP: PASS' "$work/serial.log"
        ;;
    libc)
        cp --sparse=always "$image" "$work/libc.img"
        image="$work/libc.img"
        mcopy -o -i "$image" "$3" ::/boot/hello.elf
        run_guest
        grep -Fxq 'AArch64 musl libc startup and TLS: PASS' "$work/serial.log"
        ;;
    dynamic|shared)
        cp --sparse=always "$image" "$work/dynamic.img"
        image="$work/dynamic.img"
        mcopy -o -i "$image" "$3" ::/boot/hello.elf
        mcopy -i "$image" "$4" ::/boot/ld.elf
        cp scripts/aarch64/limine.conf "$work/dynamic.conf"
        printf '    module_path: boot():/boot/ld.elf\n' >> "$work/dynamic.conf"
        if [[ "$action" == shared ]]; then
            mcopy -i "$image" "$5" ::/boot/libavory-probe.so
            printf '    module_path: boot():/boot/libavory-probe.so\n' >> "$work/dynamic.conf"
        fi
        mcopy -o -i "$image" "$work/dynamic.conf" ::/limine.conf
        run_guest
        if [[ "$action" == shared ]]; then
            grep -Fxq 'AArch64 shared-library PLT call: PASS' "$work/serial.log"
        else
            grep -Fxq 'AArch64 dynamically relocated ELF: PASS' "$work/serial.log"
        fi
        ;;
    shell|graphics)
        extra=()
        serial=stdio
        if [[ "$action" == graphics && "$display" != none ]]; then
            serial=vc
        fi
        cp --sparse=always "$image" "$work/shell.img"
        if [[ "$action" == graphics && -n ${4:-} ]]; then
            if [[ ! -f "$4" ]]; then
                echo "AArch64 root image does not exist: $4" >&2
                exit 1
            fi
            sed "/module_path:/d; /dtb_path:/a\    cmdline: ${5:-root-disk}=/dev/vda" \
                scripts/aarch64/limine.conf > "$work/root.conf"
            mcopy -o -i "$work/shell.img" "$work/root.conf" ::/limine.conf
            snapshot=on
            if [[ ${AARCH64_ROOT_PERSIST:-0} == 1 ]]; then
                snapshot=off
            fi
            extra+=(-drive "if=none,format=raw,id=storage,snapshot=$snapshot,file=$4"
                    -device virtio-blk-device,drive=storage)
        else
            mcopy -o -i "$work/shell.img" "$3" ::/boot/init.elf
        fi
        cp "$firmware/ovmf-vars-aarch64.fd" "$work/vars.fd"
        "$qemu" -machine "$machine" \
            -drive "if=pflash,format=raw,unit=0,readonly=on,file=$firmware/ovmf-code-aarch64.fd" \
            -drive "if=pflash,format=raw,unit=1,file=$work/vars.fd" \
            -drive "if=none,format=raw,id=esp,snapshot=on,file=$work/shell.img" "${common[@]}" \
            "${extra[@]}" -serial "$serial"
        ;;
    root|libc-root)
        mkdir -p "$work/root/bin"
        cp "$3" "$work/root/init"
        cp "$4" "$work/root/bin/hello"
        if [[ "$action" == libc-root ]]; then
            if [[ ! -f "$5" ]]; then
                echo 'Set AARCH64_MUSL_LOADER to an AArch64 ld-musl-aarch64.so.1 file' >&2
                exit 1
            fi
            mkdir -p "$work/root/lib"
            cp "$5" "$work/root/lib/ld-musl-aarch64.so.1"
            if [[ -n ${6:-} ]]; then
                cp "$6" "$work/root/lib/"
            fi
        fi
        printf 'avory-initial\n' > "$work/root/p4-state"
        disk="$work/root.img"
        truncate -s 16M "$disk"
        mke2fs -q -F -t ext4 -b 4096 -O none,extent,filetype -d "$work/root" "$disk"

        # Create a boot image without rescue modules. This run must resolve
        # /init and /bin/hello from the named block device.
        cp --sparse=always "$image" "$work/root-boot.img"
        image="$work/root-boot.img"
        sed '/module_path:/d; /dtb_path:/a\    cmdline: root=/dev/vda' \
            scripts/aarch64/limine.conf > "$work/root.conf"
        mcopy -o -i "$image" "$work/root.conf" ::/limine.conf
        mdel -i "$image" ::/boot/init.elf ::/boot/hello.elf

        storage=(-drive "if=none,format=raw,id=storage,file=$disk,cache=writeback"
                 -device virtio-blk-device,drive=storage)
        run_guest "${storage[@]}"
        grep -Fxq 'AArch64 ext4 file write and flush: PASS' "$work/serial.log"
        run_guest "${storage[@]}"
        grep -Fxq 'AArch64 ext4 file reboot persistence: PASS' "$work/serial.log"
        if [[ "$action" == libc-root ]]; then
            grep -Fxq 'AArch64 dynamic musl from ext4: PASS' "$work/serial.log"
            if [[ -n ${6:-} ]]; then
                grep -Fxq 'AArch64 shared object loaded from ext4: PASS' "$work/serial.log"
            fi
        fi
        [[ $(debugfs -R 'cat /p4-state' "$disk" 2>/dev/null) == avory-written ]]
        e2fsck -fn "$disk"

        if (run_guest) > "$work/missing-root.log" 2>&1; then
            echo 'AArch64 boot unexpectedly passed without the requested root disk' >&2
            exit 1
        fi
        grep -Fx 'AArch64 root device unavailable: /dev/vda' "$work/missing-root.log"
        echo 'AArch64 missing root diagnostic: PASS'
        ;;
    storage)
        disk="$work/storage.img"
        truncate -s 8M "$disk"
        mke2fs -q -F -t ext4 "$disk"
        original_fs=$(sha256sum < "$disk")
        truncate -s $((8 * 1024 * 1024 + 512)) "$disk"
        printf 'AVORYOS P4 FRESH\0' |
            dd of="$disk" bs=512 seek=16384 conv=notrunc status=none

        storage=(-drive "if=none,format=raw,id=storage,file=$disk,cache=writeback"
                 -device virtio-blk-device,drive=storage)
        run_guest "${storage[@]}"
        grep -Fxq 'AArch64 block read/write/flush: PASS' "$work/serial.log"
        run_guest "${storage[@]}"
        grep -Fxq 'AArch64 block reboot persistence: PASS' "$work/serial.log"
        final_fs=$(head -c $((8 * 1024 * 1024)) "$disk" | sha256sum)
        if [[ "$original_fs" != "$final_fs" ]]; then
            echo 'The block probe modified filesystem data' >&2
            exit 1
        fi
        ;;
    *)
        echo "Unknown AArch64 boot action: $action" >&2
        exit 2
        ;;
esac
