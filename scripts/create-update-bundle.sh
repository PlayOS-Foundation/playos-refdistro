#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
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

# v3 signing key (S23.1). The public half is embedded in playos-init by
# scripts/embed-update-key.sh; keep the two in step.
KEY_DIR="$(cd "$(dirname "$0")/../keys/dev" && pwd)"
UPDATE_KEY_FILE="${PLAYOS_UPDATE_KEY_FILE:-$KEY_DIR/update-key.sec}"

# Emit a 32-bit unsigned integer as 4 little-endian bytes on stdout.
le32() {
    local value=$1
    printf "\\$(printf '%03o' $(( value        & 0xff )))\\$(printf '%03o' $(( (value >> 8)  & 0xff )))\\$(printf '%03o' $(( (value >> 16) & 0xff )))\\$(printf '%03o' $(( (value >> 24) & 0xff )))"
}

# --selftest: build a tiny v3 bundle and verify it with the C reader, so the
# writer and the verifier cannot drift apart without anyone noticing.
if [[ "${1:-}" == "--selftest" ]]; then
    TMP_DIR=$(mktemp -d)
    trap 'rm -rf "$TMP_DIR"' EXIT
    printf 'selftest-rootfs' > "$TMP_DIR/rootfs.bin"
    { printf 'selftest-boot '; printf 'playos.installed=1'; } > "$TMP_DIR/boot.bin"
    "$0" "$TMP_DIR/rootfs.bin" 0.0.0 "$TMP_DIR/out.playosb" "$TMP_DIR/boot.bin"

    VERIFY="$KEY_DIR/../../../playos-init/build/test_update_v3"
    if [[ -x "$VERIFY" ]]; then
        PK_HEX=$(od -An -v -tx1 "$KEY_DIR/update-key.pub" | tr -d ' \n')
        "$VERIFY" --verify-with-pk "$PK_HEX" "$TMP_DIR/out.playosb"
    else
        echo "note: playos-init/build/test_update_v3 not built; skipped the C check" >&2
    fi
    exit $?
fi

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
# The header carries the normalised version (no leading v), matching the
# manifest and what 23.3 compares; the tag stays a tag in filenames.
VERSION="${VERSION#v}"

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
    if [[ ! -f "$UPDATE_KEY_FILE" ]]; then
        echo "ERROR: update signing key not found: $UPDATE_KEY_FILE" >&2
        echo "       run scripts/gen-update-key.sh once" >&2
        exit 1
    fi
    if ! grep -aq 'playos.installed=1' "$BOOT"; then
        echo "ERROR: boot payload is not the installed-path kernel" >&2
        echo "       (no playos.installed=1 command line found in $BOOT)" >&2
        exit 1
    fi
    BOOT_SIZE=$(stat -c%s "$BOOT")
    BOOT_SHA256=$(sha256sum "$BOOT" | awk '{print $1}')

    # v3 (S23.1): the header is signed with Ed25519 and commits to both payload
    # SHA-256s, so the verifier never has to hold 140 MB in memory.
    HEADER=$(printf '{"format":"playosb-3","version":"%s","payloads":[{"kind":"rootfs","size":%s,"sha256":"%s"},{"kind":"boot","size":%s,"sha256":"%s"}],"sig_alg":"ed25519"}' \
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
TMP_HDR=$(mktemp "$OUTPUT_DIR/.create-update-header.XXXXXX")
cleanup() {
    rm -f "$TMP_OUT" "$TMP_HDR"
}
trap cleanup EXIT

# magic + header_len + header + payload(s)
printf '%s' "$MAGIC" > "$TMP_OUT"
le32 "$HEADER_LEN" >> "$TMP_OUT"
printf '%s' "$HEADER" > "$TMP_HDR"
printf '%s' "$HEADER" >> "$TMP_OUT"
dd if="$SQUASHFS" of="$TMP_OUT" oflag=append conv=notrunc bs=1M status=none
if [[ -n "$BOOT" ]]; then
    dd if="$BOOT" of="$TMP_OUT" oflag=append conv=notrunc bs=1M status=none
fi

if [[ -n "$BOOT" ]]; then
    # v3: 64 raw bytes of Ed25519 over the header bytes only.
    SIG_FILE=$(mktemp "$OUTPUT_DIR/.playosb-sig.XXXXXX")
    trap 'rm -f "$TMP_OUT" "$TMP_HDR" "$SIG_FILE"' EXIT
    python3 - "$UPDATE_KEY_FILE" "$TMP_HDR" "$SIG_FILE" <<'PYEOF'
import sys
from pathlib import Path

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

key_path, msg_path, out_path = sys.argv[1:4]
seed = bytes.fromhex(Path(key_path).read_text().strip())
assert len(seed) == 32, "update dev seed must be 32 bytes"
sk = Ed25519PrivateKey.from_private_bytes(seed)
Path(out_path).write_bytes(sk.sign(Path(msg_path).read_bytes()))
PYEOF
    SIG_LEN=$(wc -c < "$SIG_FILE" | tr -d ' ')
    if [[ "$SIG_LEN" != "64" ]]; then
        echo "ERROR: signer produced $SIG_LEN bytes, expected 64" >&2
        exit 1
    fi
    le32 "$SIG_LEN" >> "$TMP_OUT"
    cat "$SIG_FILE" >> "$TMP_OUT"
    rm -f "$SIG_FILE"
else
    # v1: legacy hex HMAC over everything written so far.
    SIG_HEX=$(openssl dgst -sha256 -hmac "$HMAC_KEY" "$TMP_OUT" | awk '{print $NF}')
    SIG_LEN=$(printf '%s' "$SIG_HEX" | wc -c | awk '{print $1}')
    le32 "$SIG_LEN" >> "$TMP_OUT"
    printf '%s' "$SIG_HEX" >> "$TMP_OUT"
fi

mv "$TMP_OUT" "$OUTPUT"
trap - EXIT

echo "==> Update bundle created: $OUTPUT"
if [[ -n "$BOOT" ]]; then
    echo "==> v3 rootfs=$ROOTFS_SIZE boot=$BOOT_SIZE header_len=$HEADER_LEN sig=ed25519"
else
    echo "==> v1 rootfs=$ROOTFS_SIZE header_len=$HEADER_LEN sig_len=$SIG_LEN"
fi
