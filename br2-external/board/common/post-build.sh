#!/bin/sh
# SPDX-License-Identifier: MIT
# PlayOS common post-build: write /etc/playos/build-info for every target.
#
# Buildroot post-build script — called with $1 = TARGET_DIR.
#
# This used to be emitted by the playos-devd package hook, which only exists in
# dev images — so production images shipped no build-info at all. One writer,
# every image (Sprint 23.2).
set -eu

TARGET_DIR="${1:?usage: post-build.sh TARGET_DIR}"
BR2_CONFIG="${BR2_CONFIG:?BR2_CONFIG not set — run this from Buildroot}"

REPO="$(cd "$(dirname "$0")/../../.." && pwd)"
LOCK="$REPO/versions.lock"

# The channel lives in .config rather than an exported make variable, so a bare
# `make -C buildroot playos_ally_production_defconfig` build is labelled right.
CHANNEL=$(sed -n 's/^BR2_TARGET_PLAYOS_CHANNEL="\(.*\)"$/\1/p' "$BR2_CONFIG")
[ -n "$CHANNEL" ] || CHANNEL=dev

# The pipeline sets this to the tag; local builds stay "dev" for display only.
# The slot's own version lives in boot.json, not here.
VERSION="${PLAYOS_RELEASE_VERSION:-dev}"
# Normalise to match the signed artifacts (the bundle header and the manifest
# both strip a leading v), so troubleshooting compares like with like.
VERSION="${VERSION#v}"

lock_value() {
    sed -n "s/^$1=\([^#[:space:]]*\).*/\1/p" "$LOCK"
}

# The running system mounts the ESP at /EFI after the pivot. The mount point
# must exist in the read-only rootfs; a clean CI build had no EFI directory,
# so the post-pivot mount failed and updates could not read boot.json (S23.4,
# 2026-12-14 device finding).
mkdir -p "$TARGET_DIR/EFI"

# Sprint 99: BlueZ and dbus ship SysV init scripts that would start a system
# bus or a second bluetoothd. PlayOS init owns both on a private socket
# (ADR-0025); the scripts must never exist in the image.
rm -f "$TARGET_DIR/etc/init.d/S30dbus-daemon" \
      "$TARGET_DIR/etc/init.d/S40bluetoothd"

mkdir -p "$TARGET_DIR/etc/playos"
{
    printf 'PLAYOS_VERSION=%s\n' "$VERSION"
    printf 'PLAYOS_CHANNEL=%s\n' "$CHANNEL"
    printf 'PLAYOS_SPEC_COMMIT=%s\n' "$(lock_value PLAYOS_SPEC_COMMIT)"
    printf 'PLAYOS_SHELL_COMMIT=%s\n' "$(lock_value PLAYOS_SHELL_COMMIT)"
    printf 'PLAYOS_KERNEL=%s\n' "$(lock_value LINUX_VERSION)"
    printf 'PLAYOS_BUILD_DATE=%s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)"
} > "$TARGET_DIR/etc/playos/build-info"

echo "post-build: build-info version=$VERSION channel=$CHANNEL"
