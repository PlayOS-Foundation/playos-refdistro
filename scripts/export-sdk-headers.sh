#!/bin/sh
# SPDX-License-Identifier: MIT
# export-sdk-headers.sh — package libplayos + optional raylib public headers
#
# Produces a headers-only SDK tarball mirroring the layered SDK layout (Sprint 57):
#   playos/include/playos/*.h                        core libplayos headers
#   playos/frameworks/raylib/include/{raylib,...}.h  optional raylib framework
#
# Usage:
#   scripts/export-sdk-headers.sh [version] [output.tar.gz]
set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
VERSION="${1:-0.3.0}"
OUT="${2:-$REPO_DIR/output/playos-$VERSION-sdk-headers.tar.gz}"

PLAYOS_INC="$REPO_DIR/src/playos-platform-api/include/playos"
RAYLIB_SRC="$REPO_DIR/src/playos-shell/external/raylib/src"

if [ ! -d "$PLAYOS_INC" ]; then
    echo "ERROR: libplayos headers not found at $PLAYOS_INC" >&2
    echo "Run 'make setup' first (clones pinned component repos into src/)." >&2
    exit 1
fi

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT

mkdir -p "$STAGE/playos/include/playos" "$STAGE/playos/frameworks/raylib/include"
cp "$PLAYOS_INC/"*.h "$STAGE/playos/include/playos/"

if [ -f "$RAYLIB_SRC/raylib.h" ]; then
    for h in raylib.h raymath.h rlgl.h; do
        [ -f "$RAYLIB_SRC/$h" ] && cp "$RAYLIB_SRC/$h" "$STAGE/playos/frameworks/raylib/include/"
    done
else
    rmdir "$STAGE/playos/frameworks/raylib/include" "$STAGE/playos/frameworks/raylib" "$STAGE/playos/frameworks"
fi

cat > "$STAGE/playos/README.md" <<EOF
# PlayOS SDK headers (v$VERSION)

Headers-only SDK for the frozen public API (PLAYOS_API_VERSION 1).

- include/playos/ — core libplayos public C headers
- frameworks/raylib/include/ — optional raylib 6.0 headers (PLATFORM_PLAYOS backend)

The full layered SDK (musl toolchain, libplayos libraries, system graphics/audio
headers + link inputs + pkg-config, wayland-protocols XML, build scripts) is
produced by playos-refdistro/scripts/export-sdk.sh.
EOF

mkdir -p "$(dirname "$OUT")"
tar -C "$STAGE" -czf "$OUT" playos
echo "==> SDK headers: $OUT"
