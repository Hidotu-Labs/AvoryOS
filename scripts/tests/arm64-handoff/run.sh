#!/usr/bin/env bash
set -euo pipefail

fixture=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$(cd -- "$fixture/../../.." && pwd)
qemu=${QEMU_AARCH64:-qemu-system-aarch64}
firmware="$root/edk2-ovmf"
mkdir -p "$root/build/arm64-p0"
out=$(mktemp -d "$root/build/arm64-p0/handoff.XXXXXX")
echo "Handoff logs and images: $out"

report_error() {
    local status=$1
    printf 'Handoff probe failed at line %s (exit %s). Logs: %s\n' "$2" "$status" "$out" >&2
}
trap 'report_error "$?" "$LINENO"' ERR

esp="$out/esp"
mkdir -p "$esp/EFI/BOOT"
cp "$root/limine/BOOTAA64.EFI" "$esp/EFI/BOOT/"
clang --target=aarch64-none-elf -mgeneral-regs-only -mno-outline-atomics \
    -ffreestanding -fno-stack-protector -O2 -I "$root/kernel/limine-protocol/include" \
    -c "$fixture/handoff.c" -o "$out/handoff.o"
ld.lld -m aarch64elf -z max-page-size=4096 -T "$fixture/handoff.lds" \
    "$out/handoff.o" -o "$esp/handoff.elf"

machine=virt-11.1,gic-version=3,virtualization=off
for cpus in 1 4; do
    common=(-cpu cortex-a57 -accel tcg -smp "$cpus" -m 1024
            -display none -monitor none -nic none)
    "$qemu" -machine "$machine,dumpdtb=$esp/virt.dtb" "${common[@]}" \
        -drive if=none,format=raw,id=esp,file=null-co:// \
        -device virtio-blk-pci,drive=esp > "$out/dumpdtb-$cpus.log" 2>&1
    cp "$esp/virt.dtb" "$out/virt-$cpus.dtb"
    cat > "$esp/limine.conf" <<'CONFIG'
timeout: 0
/AvoryOS P0 handoff
    protocol: limine
    path: boot():/handoff.elf
    dtb_path: boot():/virt.dtb
CONFIG
    vars="$out/vars-$cpus.fd"
    cp "$firmware/ovmf-vars-aarch64.fd" "$vars"
    log="$out/arm-handoff-$cpus.log"
    echo "Testing AArch64 Limine handoff with $cpus vCPU(s)..."
    timeout 40 "$qemu" -machine "$machine" "${common[@]}" \
        -serial "file:$out/firmware-$cpus.log" \
        -semihosting-config enable=on,target=native \
        -drive "if=pflash,format=raw,unit=0,readonly=on,file=$firmware/ovmf-code-aarch64.fd" \
        -drive "if=pflash,format=raw,unit=1,file=$vars" \
        -drive "if=none,format=raw,id=esp,file=fat:rw:$esp" \
        -device virtio-blk-pci,drive=esp </dev/null > "$log" 2>&1

    rg -q '^EL=0x0000000000000001$' "$log"
    rg -q '^BASE_SUPPORTED=0x0000000000000001$' "$log"
    rg -q '^BASE_LOADED=0x0000000000000006$' "$log"
    rg -q '^MEMMAP_COUNT=0x0*[1-9a-f][0-9a-f]*$' "$log"
    rg -q '^HHDM=0x0*[1-9a-f][0-9a-f]*$' "$log"
    rg -q '^IMAGE_VA=0xffffffff80000000$' "$log"
    rg -q '^PAGING=0x0000000000000000$' "$log"
    rg -q '^DTB_MAGIC=0x00000000d00dfeed$' "$log"
    rg -q "$(printf '^CPU_COUNT=0x%016x$' "$cpus")" "$log"
    rg -q "$(printf '^AP_ACKS=0x%016x$' "$((cpus - 1))")" "$log"
    echo "AArch64 Limine handoff passed with $cpus vCPU(s)"
done
