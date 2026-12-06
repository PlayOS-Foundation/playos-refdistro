#!/usr/bin/env bash
# create-update-bundle.sh — Build a dev-signed PlayOS update bundle (.playosb)
#
# Usage:
#   scripts/create-update-bundle.sh <rootfs.squashfs> <version> <output.playosb>
#   scripts/create-update-bundle.sh <rootfs.squashfs> <version> <output.playosb> [boot.efi]
#
# Without [boot.efi] the bundle is v1 (rootfs only). With it the bundle is v2:
# one rootfs payload followed by one installed-path boot payload, each with its
# own size/SHA, and one HMAC over the whole prefix.
#
# Bundle layout (all multi-byte integers little-endian):
#   [4B magic "PBS1"][4B header_len][header_len bytes JSON header]
#   [payload(s) in header order][4B sig_len][sig_len bytes lowercase hex HMAC]
#
# The HMAC-SHA256 covers every byte from offset 0 up to (but excluding) the
# trailing 4-byte sig_len field. Development key only — NOT for production.
#
# v2 deliberately omits the v1 top-level payload_size/payload_sha256 keys so a
# pre-Sprint-46 init rejects it instead of applying only the rootfs.

set -euo pipefail

HMAC_KEY="playos-dev-update-key-not-for-production"
MAGIC="PBS1"

# Emit a 32-bit unsigned integer as 4 little-endian bytes on stdout.
le32() {
    local value=$1
    printf "\\$(printf '%03o' $(( value        & 0xff )))\\$(printf '%03o' $(( (value >> 8)  & 0xff )))\\$(printf '%03o' $(( (value >> 16) & 0xff )))\\$(printf '%03o' $(( (value >> 24) & 0xff )))"
}

usage() {
    echo "Usage: $0 <rootfs.squashfs> <version> <output.playosb> [boot.efi]" >&2
}

SQUASHFS="${1:-}"
VERSION="${2:-}"
OUTPUT="${3:-}"
BOOT="${4:-}"

if [[ -z "$SQUASHFS" ]]; then
    echo "ERROR: Missing <rootfs.squashfs> argument." >&2
    usage
    exit 1
fi
if [[ -z "$VERSION" ]]; then
    echo "ERROR: version must be non-empty." >&2
    usage
    exit 1
fi
if [[ -z "$OUTPUT" ]]; then
    echo "ERROR: Missing <output.playosb> argument." >&2
    usage
    exit 1
fi
if [[ ! -f "$SQUASHFS" ]]; then
    echo "ERROR: rootfs.squashfs not found: $SQUASHFS" >&2
    exit 1
fi

ROOTFS_SIZE=$(stat -c%s "$SQUASHFS")
ROOTFS_SHA256=$(sha256sum "$SQUASHFS" | awk '{print $1}')

if [[ -n "$BOOT" ]]; then
    if [[ ! -f "$BOOT" ]]; then
        echo "ERROR: boot payload not found: $BOOT" >&2
        exit 1
    fi
    if ! grep -aq 'playos.installed=1' "$BOOT"; then
        echo "ERROR: boot payload is not the installed-path kernel" >&2
        echo "       (no playos.installed=1 command line found in $BOOT)" >&2
        exit 1
    fi
    BOOT_SIZE=$(stat -c%s "$BOOT")
    BOOT_SHA256=$(sha256sum "$BOOT" | awk '{print $1}')

    HEADER=$(printf '{"format":"playosb-2","version":"%s","payloads":[{"kind":"rootfs","size":%s,"sha256":"%s"},{"kind":"boot","size":%s,"sha256":"%s"}],"sig_alg":"hmac-sha256-dev"}' \
        "$VERSION" "$ROOTFS_SIZE" "$ROOTFS_SHA256" "$BOOT_SIZE" "$BOOT_SHA256")
else
    HEADER=$(printf '{"format":"playosb-1","version":"%s","payload_size":%s,"payload_sha256":"%s","sig_alg":"hmac-sha256-dev"}' \
        "$VERSION" "$ROOTFS_SIZE" "$ROOTFS_SHA256")
fi
HEADER_LEN=$(printf '%s' "$HEADER" | wc -c | awk '{print $1}')

# Write atomically: build in the destination directory, then mv into place
# only after every byte (including the signature) has been written.
OUTPUT_DIR=$(dirname "$OUTPUT")
mkdir -p "$OUTPUT_DIR"

TMP_OUT=$(mktemp "$OUTPUT_DIR/.create-update-bundle.XXXXXX")
cleanup() {
    rm -f "$TMP_OUT"
}
trap cleanup EXIT

# magic + header_len + header + payload(s)
printf '%s' "$MAGIC" > "$TMP_OUT"
le32 "$HEADER_LEN" >> "$TMP_OUT"
printf '%s' "$HEADER" >> "$TMP_OUT"
dd if="$SQUASHFS" of="$TMP_OUT" oflag=append conv=notrunc bs=1M status=none
if [[ -n "$BOOT" ]]; then
    dd if="$BOOT" of="$TMP_OUT" oflag=append conv=notrunc bs=1M status=none
fi

# Sign everything written so far.
SIG_HEX=$(openssl dgst -sha256 -hmac "$HMAC_KEY" "$TMP_OUT" | awk '{print $NF}')
SIG_LEN=$(printf '%s' "$SIG_HEX" | wc -c | awk '{print $1}')

# sig_len + sig
le32 "$SIG_LEN" >> "$TMP_OUT"
printf '%s' "$SIG_HEX" >> "$TMP_OUT"

mv "$TMP_OUT" "$OUTPUT"
trap - EXIT

echo "==> Update bundle created: $OUTPUT"
if [[ -n "$BOOT" ]]; then
    echo "==> v2 rootfs=$ROOTFS_SIZE boot=$BOOT_SIZE header_len=$HEADER_LEN sig_len=$SIG_LEN"
else
    echo "==> v1 rootfs=$ROOTFS_SIZE header_len=$HEADER_LEN sig_len=$SIG_LEN"
fi
