#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# export-emulator-bundle.sh — package a built emulator payload for playos sdk fetch-emulator (S123).
#
# Usage:
#   scripts/export-emulator-bundle.sh [--version VERSION] [--output-root DIR] [--out FILE]
#
# Stages scripts/emulator-run.sh + <output-root>/images/{bzImage,rootfs.cpio} into a
# deterministic fetch-compatible archive:
#   playos-emulator-<version>-linux-x86_64.tar.xz  (+ .sha256)
# Fetch with:
#   playos sdk fetch-emulator <out.tar.xz> --sha256 <hex> --version <version>
#
# Release-workflow attachment is parked: the dev/release workflows build Ally images and
# do not build the emulator target (Sprint 123 Result).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

VERSION=""
OUTPUT_ROOT="$REPO_DIR/output/emulator"
OUT=""

fail() { echo "ERROR: $*" >&2; exit 1; }

while [ "$#" -gt 0 ]; do
    case "$1" in
        --version) [ "$#" -ge 2 ] || fail "--version needs a value"; VERSION="$2"; shift 2 ;;
        --output-root) [ "$#" -ge 2 ] || fail "--output-root needs a value"; OUTPUT_ROOT="$2"; shift 2 ;;
        --out) [ "$#" -ge 2 ] || fail "--out needs a value"; OUT="$2"; shift 2 ;;
        -h|--help) sed -n '2,16p' "$0"; exit 0 ;;
        *) fail "unknown argument: $1 (try --help)" ;;
    esac
done

for tool in tar xz sha256sum; do
    command -v "$tool" >/dev/null 2>&1 || fail "required tool not found: $tool"
done

if [ -z "$VERSION" ]; then
    BUILD_INFO="$OUTPUT_ROOT/target/etc/playos/build-info"
    if [ -f "$BUILD_INFO" ]; then
        VERSION="$(sed -n 's/^PLAYOS_VERSION=//p' "$BUILD_INFO" | head -1)"
    fi
fi
if [ -z "$VERSION" ] || [ "$VERSION" = "dev" ]; then
    fail "version required: pass --version or build with PLAYOS_RELEASE_VERSION"
fi
case "$VERSION" in
    *[!A-Za-z0-9._+-]*|'' ) fail "invalid version: $VERSION" ;;
esac

BZIMAGE="$OUTPUT_ROOT/images/bzImage"
INITRAMFS="$OUTPUT_ROOT/images/rootfs.cpio"
RUNNER="$REPO_DIR/scripts/emulator-run.sh"
[ -f "$RUNNER" ] || fail "emulator runner missing: $RUNNER"
[ -f "$BZIMAGE" ] || fail "emulator kernel missing: $BZIMAGE (run 'make emulator-build')"
[ -f "$INITRAMFS" ] || fail "emulator initramfs missing: $INITRAMFS (run 'make emulator-build')"

TOP="playos-emulator-${VERSION}-linux-x86_64"
if [ -z "$OUT" ]; then
    OUT="$REPO_DIR/output/release/$TOP.tar.xz"
fi
mkdir -p "$(dirname "$OUT")"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/playos-emulator-bundle.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
STAGE="$WORK/$TOP"
mkdir -p "$STAGE/scripts" "$STAGE/output/emulator/images"
cp "$RUNNER" "$STAGE/scripts/emulator-run.sh"
chmod 0755 "$STAGE/scripts/emulator-run.sh"
cp "$BZIMAGE" "$STAGE/output/emulator/images/bzImage"
cp "$INITRAMFS" "$STAGE/output/emulator/images/rootfs.cpio"

TMP_OUT="$OUT.tmp.$$"
(
    cd "$WORK"
    tar --format=gnu --sort=name --mtime='@0' --owner=0 --group=0 \
        --numeric-owner -cf - "$TOP"
) | xz -T1 -6 --check=crc64 > "$TMP_OUT"
mv "$TMP_OUT" "$OUT"
(
    cd "$(dirname "$OUT")"
    sha256sum "$(basename "$OUT")" > "$(basename "$OUT").sha256"
)
SHA="$(awk '{print $1}' "$OUT.sha256")"
echo "emulator bundle: $OUT"
echo "version:         $VERSION"
echo "sha256:          $SHA"
