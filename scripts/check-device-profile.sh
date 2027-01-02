#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# check-device-profile.sh — assert built artifacts carry the expected device profile (Sprint 87).
#
# Usage:
#   scripts/check-device-profile.sh --profile-id ID \
#       [--target DIR] [--squashfs FILE] [--cpio FILE] [--source DEVICE_REPO_DIR]
#
# At least one of --target/--squashfs/--cpio is required. The expected JSON and
# hash are regenerated from the pinned playos-reference-devices profile; the
# artifact must match byte-for-byte (id, schema_version, canonical JSON and hash).

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROFILE_ID=""
TARGET_DIR=""
SQUASHFS=""
CPIO=""
SOURCE_DIR=""

usage() {
    sed -n '2,10p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --profile-id) PROFILE_ID="${2:?--profile-id needs a value}"; shift 2 ;;
        --target)     TARGET_DIR="${2:?--target needs a value}"; shift 2 ;;
        --squashfs)   SQUASHFS="${2:?--squashfs needs a value}"; shift 2 ;;
        --cpio)       CPIO="${2:?--cpio needs a value}"; shift 2 ;;
        --source)     SOURCE_DIR="${2:?--source needs a value}"; shift 2 ;;
        -h|--help)    usage; exit 0 ;;
        *) echo "error: unknown argument: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ -z "$PROFILE_ID" ]]; then
    echo "error: --profile-id is required" >&2
    exit 2
fi
if [[ -z "$TARGET_DIR" && -z "$SQUASHFS" && -z "$CPIO" ]]; then
    echo "error: give at least one of --target, --squashfs or --cpio" >&2
    exit 2
fi

if [[ -z "$SOURCE_DIR" ]]; then
    if [[ -d "$REPO_ROOT/src/playos-reference-devices" ]]; then
        SOURCE_DIR="$REPO_ROOT/src/playos-reference-devices"
    elif [[ -d "$REPO_ROOT/../playos-reference-devices" ]]; then
        SOURCE_DIR="$REPO_ROOT/../playos-reference-devices"
    else
        echo "error: playos-reference-devices source not found (run 'make setup')" >&2
        exit 2
    fi
fi

PROFILE_TOML="$SOURCE_DIR/$PROFILE_ID/device-profile.toml"
if [[ ! -f "$PROFILE_TOML" ]]; then
    echo "error: device profile '$PROFILE_ID' not found at $PROFILE_TOML" >&2
    exit 2
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

EXPECTED_JSON="$TMP/expected.json"
EXPECTED_SIDECAR="$TMP/expected.sha256"
python3 "$REPO_ROOT/scripts/export-device-profile.py" \
    --profile "$PROFILE_TOML" \
    --expect-id "$PROFILE_ID" \
    --output "$EXPECTED_JSON" \
    --sha256 "$EXPECTED_SIDECAR" > /dev/null

EXPECTED_HASH="$(cut -d' ' -f1 "$EXPECTED_SIDECAR")"

fail() {
    echo "ERROR: $*" >&2
    exit 1
}

verify_artifact() {
    local label="$1" json_file="$2" sidecar_file="$3"
    [[ -f "$json_file" ]] || fail "$label: usr/share/playos/device-profile.json missing"
    cmp -s "$EXPECTED_JSON" "$json_file" \
        || fail "$label: device-profile.json does not match exported profile '$PROFILE_ID'"
    local actual_hash expected_sidecar_hash
    actual_hash="$(sha256sum "$json_file" | cut -d' ' -f1)"
    [[ "$actual_hash" == "$EXPECTED_HASH" ]] \
        || fail "$label: sha256 mismatch (got $actual_hash, expected $EXPECTED_HASH)"
    if [[ -n "$sidecar_file" && -f "$sidecar_file" ]]; then
        expected_sidecar_hash="$(cut -d' ' -f1 "$sidecar_file")"
        [[ "$expected_sidecar_hash" == "$EXPECTED_HASH" ]] \
            || fail "$label: device-profile.sha256 mismatch (got $expected_sidecar_hash, expected $EXPECTED_HASH)"
    fi
    echo "OK: $label -> id=$PROFILE_ID sha256=$actual_hash"
}

if [[ -n "$TARGET_DIR" ]]; then
    verify_artifact "target $TARGET_DIR" \
        "$TARGET_DIR/usr/share/playos/device-profile.json" \
        "$TARGET_DIR/usr/share/playos/device-profile.sha256"
fi

if [[ -n "$SQUASHFS" ]]; then
    [[ -f "$SQUASHFS" ]] || fail "squashfs image not found: $SQUASHFS"
    command -v unsquashfs > /dev/null 2>&1 || fail "unsquashfs not found (install squashfs-tools)"
    if ! unsquashfs -cat "$SQUASHFS" usr/share/playos/device-profile.json > "$TMP/sq.json" 2> /dev/null; then
        fail "squashfs $SQUASHFS: usr/share/playos/device-profile.json missing"
    fi
    unsquashfs -cat "$SQUASHFS" usr/share/playos/device-profile.sha256 > "$TMP/sq.sha256" 2> /dev/null || true
    verify_artifact "squashfs $SQUASHFS" "$TMP/sq.json" "$TMP/sq.sha256"
fi

if [[ -n "$CPIO" ]]; then
    [[ -f "$CPIO" ]] || fail "cpio image not found: $CPIO"
    command -v cpio > /dev/null 2>&1 || fail "cpio not found"
    mkdir -p "$TMP/cpio"
    if [[ "$(od -An -tx1 -N2 "$CPIO" | tr -d ' \n')" == "1f8b" ]]; then
        gzip -dc "$CPIO" | (cd "$TMP/cpio" && cpio -id --quiet 2> /dev/null) || true
    else
        (cd "$TMP/cpio" && cpio -id --quiet 2> /dev/null) < "$CPIO" || true
    fi
    verify_artifact "cpio $CPIO" \
        "$TMP/cpio/usr/share/playos/device-profile.json" \
        "$TMP/cpio/usr/share/playos/device-profile.sha256"
fi

echo "OK: device profile '$PROFILE_ID' verified in all requested artifacts"
