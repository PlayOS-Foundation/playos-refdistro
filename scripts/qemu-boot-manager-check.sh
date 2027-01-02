#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# qemu-boot-manager-check.sh — exercise playos-boot without a PlayOS image.
#
# Builds the manager and three tiny EFI payloads (good/bad/panic), writes them
# to a FAT ESP image, and boots OVMF:
#   1. immediate fallback: slot B returns an error -> manager loads A
#   2. panic fallback: slot B resets three times -> manager loads A
#
# Success is asserted from files the payloads leave on the ESP:
#   playos/booted-a exists, boot-slot == a, boot-failed == b.
#
# Usage: bash scripts/qemu-boot-manager-check.sh
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT="$ROOT/output/ally"
STAGING="$OUT/staging"
CROSS="$OUT/host/bin/x86_64-buildroot-linux-musl-"
MANAGER="${MANAGER:-$OUT/target/usr/lib/playos/bootx64.efi}"

OVMF_CODE="${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}"
OVMF_VARS="${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}"

[[ -f "$MANAGER" ]] || { echo "missing $MANAGER (make playos-boot)" >&2; exit 1; }
[[ -f "$OVMF_CODE" ]] || { echo "missing OVMF at $OVMF_CODE" >&2; exit 1; }

WORK=$(mktemp -d)
trap '[[ ${KEEP:-0} == 1 ]] || rm -rf "$WORK"' EXIT
echo "work dir: $WORK"

efi_build() {
    local name=$1 src=$2
    "$CROSS"gcc -O2 -fno-stack-protector -fpic -fshort-wchar -mno-red-zone \
        -DGNU_EFI_USE_MS_ABI \
        -I"$STAGING/usr/include/efi" \
        -I"$STAGING/usr/include/efi/x86_64" \
        -I"$STAGING/usr/include/efi/protocol" \
        -c "$src" -o "$WORK/$name.o"
    "$CROSS"ld -nostdlib -znocombreloc -shared -Bsymbolic \
        -T "$STAGING/usr/lib/elf_x86_64_efi.lds" \
        "$STAGING/usr/lib/crt0-efi-x86_64.o" "$WORK/$name.o" \
        -L"$STAGING/usr/lib" -lefi -lgnuefi -o "$WORK/$name.so"
    "$CROSS"objcopy -j .text -j .sdata -j .data -j .dynamic -j .dynsym \
        -j .rel -j .rela -j .reloc -j .rodata -j .data.rel.ro --output-target=efi-app-x86_64 \
        "$WORK/$name.so" "$WORK/$name.efi"
}

efi_build good  "$ROOT/src/playos-boot/tests/fake-good.c"
efi_build bad   "$ROOT/src/playos-boot/tests/fake-bad.c"
efi_build panic "$ROOT/src/playos-boot/tests/fake-panic.c"

run_case() {
    local name=$1 slot=$2 bad=$3
    local esp="$WORK/$name.img"
    local vars="$WORK/$name.vars"
    local mnt="$WORK/$name.mnt"
    local loop

    dd if=/dev/zero of="$esp" bs=1M count=64 status=none
    printf 'label: gpt\nstart=2048, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B\n' | sfdisk "$esp" >/dev/null
    loop=$(sudo losetup -fP --show "$esp")
    sudo mkfs.vfat -F 32 "${loop}p1" >/dev/null
    sudo mkdir -p "$mnt"
    sudo mount "${loop}p1" "$mnt"
    sudo mkdir -p "$mnt/EFI/BOOT" "$mnt/EFI/playos" "$mnt/playos"
    sudo cp "$MANAGER" "$mnt/EFI/BOOT/BOOTX64.EFI"
    sudo cp "$WORK/good.efi" "$mnt/EFI/playos/boot-a.efi"
    sudo cp "$WORK/$bad.efi" "$mnt/EFI/playos/boot-b.efi"
    printf '%s\n' "$slot" | sudo tee "$mnt/playos/boot-slot" >/dev/null
    printf '0\n' | sudo tee "$mnt/playos/boot-attempts" >/dev/null
    # OVMF's BDS does not pick the ESP automatically in this minimal setup;
    # run the manager from the internal shell's startup script instead.
    printf '@echo -off\nfs0:\nEFI\\BOOT\\BOOTX64.EFI\n' | sudo tee "$mnt/startup.nsh" >/dev/null
    sync
    sudo umount "$mnt"
    sudo losetup -d "$loop"

    cp "$OVMF_VARS" "$vars" 2>/dev/null || dd if=/dev/zero of="$vars" bs=1M count=4 status=none

    echo "==> case $name (slot $slot, payload $bad)"
    (
        for _ in 1 2 3 4 5 6; do
            sleep 9
            printf 'fs0:\r'
            sleep 1
            printf 'EFI\\BOOT\\BOOTX64.EFI\r'
        done
    ) | timeout 60 qemu-system-x86_64 \
        -m 256M -machine q35,accel=kvm:tcg -cpu max -smp 2 \
        -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
        -drive if=pflash,format=raw,file="$vars" \
        -drive if=none,id=esp,format=raw,file="$esp",cache=writethrough \
        -device virtio-blk-pci,drive=esp \
        -nic none \
        -debugcon file:"$WORK/$name.efi-debug.log" \
        -display none -serial stdio \
        >"$WORK/$name.log" 2>&1 || true

    loop=$(sudo losetup -fP --show "$esp")
    sudo mount "${loop}p1" "$mnt"
    local got_slot got_a got_failed
    got_slot=$(cat "$mnt/playos/boot-slot" 2>/dev/null | tr -d '\r\n' || true)
    got_a=$(cat "$mnt/playos/booted-a" 2>/dev/null | tr -d '\r\n' || true)
    got_failed=$(cat "$mnt/playos/boot-failed" 2>/dev/null | tr -d '\r\n' || true)
    sudo umount "$mnt"
    sudo losetup -d "$loop"

    if [[ "$got_a" != "a" ]]; then
        echo "FAIL $name: good payload did not run (booted-a='$got_a')" >&2
        tail -30 "$WORK/$name.log" >&2
        return 1
    fi
    if [[ "$got_slot" != "a" || "$got_failed" != "b" ]]; then
        echo "FAIL $name: selector='$got_slot' failed='$got_failed'" >&2
        return 1
    fi
    echo "PASS $name: fell back to slot A, boot-failed=b"
}

run_case immediate b bad
[[ ${ONLY_ONE:-0} == 1 ]] || run_case panic b panic

echo "All boot-manager QEMU cases passed."
