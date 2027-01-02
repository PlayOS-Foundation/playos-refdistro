#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# make-sdcard-image.sh — build a small FAT32 microSD image for QEMU (Sprint 140)
#
# Usage:
#   scripts/make-sdcard-image.sh <out.img> [label]
#
# Environment:
#   SDCARD_SIZE_MB  image size in MiB (default: 64)
#
# The image is a FAT32 filesystem with the given volume label and (when mtools
# is installed) one probe file, CARD.TXT. Feed it to qemu-boot-check.sh --sdcard.

set -euo pipefail

IMG="${1:?usage: $0 <out.img> [label]}"
LABEL="${2:-PLAYOSSD}"
SIZE_MB="${SDCARD_SIZE_MB:-64}"

command -v mkfs.vfat >/dev/null 2>&1 || {
    echo "mkfs.vfat not found (install dosfstools)" >&2
    exit 1
}

rm -f "$IMG"
truncate -s "${SIZE_MB}M" "$IMG"
mkfs.vfat -F 32 -n "$LABEL" "$IMG" >/dev/null

if command -v mcopy >/dev/null 2>&1; then
    PROBE="$(mktemp)"
    printf 'playos sdcard probe\n' > "$PROBE"
    mcopy -i "$IMG" "$PROBE" ::CARD.TXT
    rm -f "$PROBE"
fi

echo "sdcard image: $IMG (${SIZE_MB} MiB, FAT32, label $LABEL)"
