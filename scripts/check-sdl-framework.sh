#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# check-sdl-framework.sh — assert built images carry the PlayOS SDL3 framework (Sprint 104).
#
# Usage:
#   scripts/check-sdl-framework.sh [--target DIR] [--squashfs FILE] [--cpio FILE]
#       [--build-dir DIR] [--config-header FILE]
#
# At least one of --target/--squashfs/--cpio is required. The generated
# SDL_build_config.h is located from --config-header, --build-dir, or the
# playos-sdl3 build directory next to --target (output/<target>/build). It
# asserts the PlayOS SDL3 driver configuration, the required shared libraries
# in usr/lib, forbidden NEEDED entries and the virtual-joystick symbols.

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TARGET_DIR=""
SQUASHFS=""
CPIO=""
BUILD_DIR=""
CONFIG_HEADER=""

usage() {
    sed -n '2,12p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --target)        TARGET_DIR="${2:?--target needs a value}"; shift 2 ;;
        --squashfs)      SQUASHFS="${2:?--squashfs needs a value}"; shift 2 ;;
        --cpio)          CPIO="${2:?--cpio needs a value}"; shift 2 ;;
        --build-dir)     BUILD_DIR="${2:?--build-dir needs a value}"; shift 2 ;;
        --config-header) CONFIG_HEADER="${2:?--config-header needs a value}"; shift 2 ;;
        -h|--help)       usage; exit 0 ;;
        *) echo "error: unknown argument: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ -z "$TARGET_DIR" && -z "$SQUASHFS" && -z "$CPIO" ]]; then
    echo "error: give at least one of --target, --squashfs or --cpio" >&2
    exit 2
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

fail() {
    echo "ERROR: $*" >&2
    exit 1
}

# ── Locate the generated SDL_build_config.h ─────────────────────────────────
if [[ -z "$CONFIG_HEADER" ]]; then
    search_dirs=()
    if [[ -n "$BUILD_DIR" ]]; then
        search_dirs+=("$BUILD_DIR")
    fi
    if [[ -n "$TARGET_DIR" ]]; then
        target_abs="$(cd "$TARGET_DIR" 2>/dev/null && pwd)" || target_abs="$TARGET_DIR"
        out_dir="$(cd "$target_abs/.." 2>/dev/null && pwd)" || out_dir="$(dirname "$target_abs")"
        search_dirs+=("$out_dir/build")
    fi
    search_dirs+=("$REPO_ROOT"/output/*/build)
    for d in "${search_dirs[@]}"; do
        [[ -d "$d" ]] || continue
        matches=( "$d"/playos-sdl3-*/include-config-*/build_config/SDL_build_config.h )
        if [[ -f "${matches[0]:-}" ]]; then
            CONFIG_HEADER="${matches[0]}"
            break
        fi
    done
fi

if [[ -z "$CONFIG_HEADER" || ! -f "$CONFIG_HEADER" ]]; then
    fail "SDL_build_config.h not found (looked next to --target/--build-dir; pass --config-header)"
fi

echo "==> SDL config: $CONFIG_HEADER"

require_define() {
    local macro="$1"
    grep -Eq "^[[:space:]]*#define[[:space:]]+${macro}([[:space:]]|$)" "$CONFIG_HEADER" \
        || fail "SDL_build_config.h: expected #define ${macro}"
}

require_absent() {
    local macro="$1"
    if grep -Eq "^[[:space:]]*#define[[:space:]]+${macro}([[:space:]]|$)" "$CONFIG_HEADER"; then
        fail "SDL_build_config.h: unexpected #define ${macro}"
    fi
}

require_define SDL_VIDEO_DRIVER_WAYLAND
require_define SDL_VIDEO_OPENGL_EGL
require_define SDL_VIDEO_OPENGL
require_define SDL_VIDEO_OPENGL_ES2
require_define SDL_AUDIO_DRIVER_ALSA
require_define SDL_JOYSTICK_VIRTUAL

require_absent SDL_VIDEO_DRIVER_X11
require_absent SDL_VIDEO_DRIVER_KMSDRM
require_absent SDL_AUDIO_DRIVER_PULSEAUDIO
require_absent SDL_AUDIO_DRIVER_PIPEWIRE
require_absent SDL_AUDIO_DRIVER_JACK
require_absent SDL_AUDIO_DRIVER_SNDIO
require_absent SDL_AUDIO_DRIVER_OSS
require_absent SDL_JOYSTICK_HIDAPI
require_absent HAVE_LIBUDEV_H
require_absent SDL_UDEV_DYNAMIC

echo "OK: SDL3 driver configuration (Wayland + EGL GL/GLES + ALSA + virtual joystick; no X11/KMSDRM/Pulse/PipeWire/JACK/sndio/OSS/HIDAPI joystick/libudev)"

# ── Artifact inspection ─────────────────────────────────────────────────────
REQUIRED_LIBS=(
    "libSDL3.so.0:libSDL3.so.0*"
    "ALSA:libasound.so.2*"
    "xkbcommon:libxkbcommon.so.0*"
    "Wayland:libwayland-client.so.0*"
    "EGL:libEGL.so.1*"
    "GLES:libGLESv2.so.2*"
    "GLVND desktop GL:libGL.so.1*"
    "Mesa EGL vendor:libEGL_mesa.so.*"
    "Mesa GLX:libGLX_mesa.so.*"
    "FreeType:libfreetype.so.6*"
    "libpng:libpng16.so.16*"
    "zstd:libzstd.so.1*"
    "libwebp:libwebp.so.*"
    "libsharpyuv:libsharpyuv.so.0*"
    "opus:libopus.so.0*"
    "opusfile:libopusfile.so.0*"
    "libogg:libogg.so.0*"
    "libunibreak:libunibreak.so.*"
    "zlib:libz.so.1*"
)

verify_root() {
    local label="$1" root="$2"
    local libdir="$root/usr/lib"
    local spec name pattern
    for spec in "${REQUIRED_LIBS[@]}"; do
        name="${spec%%:*}"
        pattern="${spec#*:}"
        if ! compgen -G "$libdir/$pattern" > /dev/null; then
            fail "$label: missing $name (no $libdir/$pattern)"
        fi
    done

    if ! compgen -G "$root/usr/share/glvnd/egl_vendor.d/*.json" > /dev/null; then
        fail "$label: missing GLVND EGL vendor json (usr/share/glvnd/egl_vendor.d)"
    fi

    local sdl
    sdl="$(compgen -G "$libdir/libSDL3.so.0*" | head -n 1 || true)"
    [[ -n "$sdl" && -e "$sdl" ]] || fail "$label: libSDL3.so.0* not readable under $libdir"

    local needed
    needed="$(readelf -d "$sdl" 2>/dev/null | sed -n 's/.*(NEEDED).*Shared library: \[\(.*\)\]/\1/p')" \
        || fail "$label: readelf failed on $sdl"
    if printf '%s\n' "$needed" | grep -Eq '^(libX11|libxcb|libGLX|libdecor|libpulse|libpipewire|libudev|libjack|libsndio)'; then
        fail "$label: libSDL3.so.0 has forbidden NEEDED entries: $(printf '%s' "$needed" | tr '\n' ' ')"
    fi

    local syms
    syms="$(nm -D --defined-only "$sdl" 2>/dev/null | awk '{print $NF}' | sed 's/@.*//')" \
        || fail "$label: nm failed on $sdl"
    for sym in SDL_AttachVirtualJoystick SDL_SetJoystickVirtualAxis SDL_SetJoystickVirtualButton; do
        printf '%s\n' "$syms" | grep -qx "$sym" \
            || fail "$label: $sym missing from libSDL3.so.0 (virtual joystick not built)"
    done

    echo "OK: $label -> libSDL3.so.0 + dependency stack, no forbidden NEEDED, virtual-joystick symbols present"
}

if [[ -n "$TARGET_DIR" ]]; then
    [[ -d "$TARGET_DIR" ]] || fail "target directory not found: $TARGET_DIR"
    verify_root "target $TARGET_DIR" "$TARGET_DIR"
    out_dir="$(cd "$TARGET_DIR/.." 2>/dev/null && pwd || true)"
    [[ -n "$out_dir" ]] || out_dir="$(dirname "$TARGET_DIR")"
    [[ -f "$out_dir/host/x86_64-buildroot-linux-musl/sysroot/usr/include/GL/gl.h" ]] \
        || fail "target $TARGET_DIR: missing sysroot usr/include/GL/gl.h (desktop GL parity)"
fi

if [[ -n "$SQUASHFS" ]]; then
    [[ -f "$SQUASHFS" ]] || fail "squashfs image not found: $SQUASHFS"
    command -v unsquashfs > /dev/null 2>&1 || fail "unsquashfs not found (install squashfs-tools)"
    mkdir -p "$TMP/sq"
    if ! unsquashfs -d "$TMP/sq/root" -no-progress "$SQUASHFS" usr/lib usr/share/glvnd > /dev/null 2>&1; then
        fail "squashfs $SQUASHFS: could not extract usr/lib + usr/share/glvnd"
    fi
    verify_root "squashfs $SQUASHFS" "$TMP/sq/root"
fi

if [[ -n "$CPIO" ]]; then
    [[ -f "$CPIO" ]] || fail "cpio image not found: $CPIO"
    command -v cpio > /dev/null 2>&1 || fail "cpio not found"
    mkdir -p "$TMP/cpio/root"
    if [[ "$(od -An -tx1 -N2 "$CPIO" | tr -d ' \n')" == "1f8b" ]]; then
        gzip -dc "$CPIO" | (cd "$TMP/cpio/root" && cpio -id --quiet 2> /dev/null) || true
    else
        (cd "$TMP/cpio/root" && cpio -id --quiet 2> /dev/null) < "$CPIO" || true
    fi
    verify_root "cpio $CPIO" "$TMP/cpio/root"
fi

echo "OK: SDL3 framework verified in all requested artifacts"
