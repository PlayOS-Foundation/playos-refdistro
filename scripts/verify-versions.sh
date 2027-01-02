#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# verify-versions.sh — Fail if any required pin in versions.lock is empty or
# inconsistent with the defconfigs.
#
# Usage: bash scripts/verify-versions.sh [path/to/versions.lock]

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LOCK="${1:-$REPO_ROOT/versions.lock}"

if [[ ! -f "$LOCK" ]]; then
    echo "ERROR: versions.lock not found at $LOCK" >&2
    exit 1
fi

get_pin() {
    grep -E "^${1}=" "$LOCK" | head -1 | cut -d= -f2- | sed 's/[[:space:]]*#.*//' | xargs
}

# Pins that MUST be present for a reproducible build.
REQUIRED=(
    BUILDROOT_COMMIT
    LINUX_VERSION
    LINUX_SHA256
    PLAYOS_SPEC_COMMIT
    PLAYOS_PLATFORM_API_COMMIT
    PLAYOS_RUNTIME_COMMIT
    PLAYOS_INIT_COMMIT
    PLAYOS_COMPOSITOR_COMMIT
    PLAYOS_SHELL_COMMIT
    PLAYOS_SAMPLES_COMMIT
    PLAYOS_REFERENCE_DEVICES_COMMIT
    PLAYOS_TOOLS_COMMIT
    PLAYOS_MARKETPLACE_COMMIT
    RAYLIB_COMMIT
)

missing=()
for key in "${REQUIRED[@]}"; do
    value="$(get_pin "$key")"
    if [[ -z "$value" ]]; then
        missing+=("$key")
    fi
done

if [[ ${#missing[@]} -gt 0 ]]; then
    echo "ERROR: The following required pins are empty in $LOCK:" >&2
    for key in "${missing[@]}"; do
        echo "  - $key" >&2
    done
    echo "Fill them before building. See versions.lock for guidance." >&2
    exit 1
fi

# Cross-check the pinned kernel version against the defconfigs.
LINUX_VERSION="$(get_pin LINUX_VERSION)"
for defconfig in \
    "$REPO_ROOT/br2-external/configs/playos_ally_defconfig" \
    "$REPO_ROOT/br2-external/configs/playos_ally_production_defconfig" \
    "$REPO_ROOT/br2-external/configs/playos_qemu_x86_64_defconfig" \
    "$REPO_ROOT/br2-external/configs/playos_intel_pc_defconfig" \
    "$REPO_ROOT/br2-external/configs/playos_emulator_defconfig"; do
    if [[ ! -f "$defconfig" ]]; then
        continue
    fi
    cfg_ver="$(grep -E '^BR2_LINUX_KERNEL_CUSTOM_VERSION_VALUE=' "$defconfig" | head -1 | cut -d= -f2- | tr -d '"' | xargs)"
    if [[ -n "$cfg_ver" && "$cfg_ver" != "$LINUX_VERSION" ]]; then
        echo "ERROR: $defconfig pins kernel $cfg_ver but versions.lock LINUX_VERSION=$LINUX_VERSION" >&2
        exit 1
    fi
done

# Cross-check the reference-devices pin format (full lowercase SHA).
REF_DEV_COMMIT="$(get_pin PLAYOS_REFERENCE_DEVICES_COMMIT)"
if [[ ! "$REF_DEV_COMMIT" =~ ^[0-9a-f]{40}$ ]]; then
    echo "ERROR: PLAYOS_REFERENCE_DEVICES_COMMIT must be a full 40-char commit SHA (got: $REF_DEV_COMMIT)" >&2
    exit 1
fi

# Cross-check the tools pin format (full lowercase SHA).
TOOLS_COMMIT="$(get_pin PLAYOS_TOOLS_COMMIT)"
if [[ ! "$TOOLS_COMMIT" =~ ^[0-9a-f]{40}$ ]]; then
    echo "ERROR: PLAYOS_TOOLS_COMMIT must be a full 40-char commit SHA (got: $TOOLS_COMMIT)" >&2
    exit 1
fi

# Cross-check device profile selection per defconfig (Sprint 87). Every target
# must explicitly enable the package and select one known profile matching the
# intentional mapping; an accidental empty/default selection fails the build.
check_device_profile() {
    local defconfig="$1" expected="$2" name selected
    name="$(basename "$defconfig")"
    if [[ ! -f "$defconfig" ]]; then
        echo "ERROR: missing defconfig $name" >&2
        exit 1
    fi
    if ! grep -qE '^BR2_PACKAGE_PLAYOS_DEVICE_PROFILE=y$' "$defconfig"; then
        echo "ERROR: $name does not enable BR2_PACKAGE_PLAYOS_DEVICE_PROFILE=y" >&2
        exit 1
    fi
    selected="$(sed -n 's/^BR2_PLAYOS_DEVICE_PROFILE="\(.*\)"$/\1/p' "$defconfig" | head -1)"
    if [[ -z "$selected" ]]; then
        echo "ERROR: $name has no BR2_PLAYOS_DEVICE_PROFILE selection" >&2
        exit 1
    fi
    case "$selected" in
        rog-ally|generic-desktop|asus-ultrabook) ;;
        *)
            echo "ERROR: $name selects unknown device profile '$selected'" >&2
            exit 1
            ;;
    esac
    if [[ "$selected" != "$expected" ]]; then
        echo "ERROR: $name selects device profile '$selected', expected '$expected'" >&2
        exit 1
    fi
    if [[ -d "$REPO_ROOT/src/playos-reference-devices" && ! -f "$REPO_ROOT/src/playos-reference-devices/$selected/device-profile.toml" ]]; then
        echo "ERROR: $name selects profile '$selected' but src/playos-reference-devices/$selected/device-profile.toml is missing" >&2
        exit 1
    fi
}

check_device_profile "$REPO_ROOT/br2-external/configs/playos_ally_defconfig" "rog-ally"
check_device_profile "$REPO_ROOT/br2-external/configs/playos_ally_production_defconfig" "rog-ally"
check_device_profile "$REPO_ROOT/br2-external/configs/playos_qemu_x86_64_defconfig" "generic-desktop"
check_device_profile "$REPO_ROOT/br2-external/configs/playos_emulator_defconfig" "generic-desktop"
check_device_profile "$REPO_ROOT/br2-external/configs/playos_intel_pc_defconfig" "generic-desktop"

echo "OK: all required version pins are set and consistent."
