#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# build-host-session.sh — build the host glibc PlayOS session runtime payload
# (Sprint 135): playos-compositor, playos-shell, playos-overlay, playos-session,
# host libplayos (evdev), host raylib (PLATFORM_PLAYOS ES3 + GL43), host LVGL and
# the matching pkg-config files, staged into $SDK/session/{bin,lib,pkgconfig,include}.
#
# Prerequisites: Linux host, the pinned host deps stack under /opt/playos-deps
# (scripts/build-host-deps.sh), host Mesa/EGL/GLES/Wayland/ALSA dev packages.
#
# Usage: scripts/build-host-session.sh
# Env:   PLAYOS_WORKSPACE (default: parent of this repo)
#        PLAYOS_SESSION_OUT (default: $PLAYOS_SDK/session or <workspace>/playos-tools/sdk/session)
#        PLAYOS_SESSION_BUILD (default: output/session-host)
#        PLAYOS_DEPS_PREFIX (default: /opt/playos-deps)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REFDISTRO="$(cd "$SCRIPT_DIR/.." && pwd)"
WORKSPACE="${PLAYOS_WORKSPACE:-$(cd "$REFDISTRO/.." && pwd)}"
DEPS="${PLAYOS_DEPS_PREFIX:-/opt/playos-deps}"
OUT="${PLAYOS_SESSION_OUT:-${PLAYOS_SDK:+$PLAYOS_SDK/session}}"
OUT="${OUT:-$WORKSPACE/playos-tools/sdk/session}"
BUILD="${PLAYOS_SESSION_BUILD:-$REFDISTRO/output/session-host}"
NPROC="$(nproc 2>/dev/null || echo 4)"

log() { printf '==> %s\n' "$*"; }
die() { printf 'build-host-session: %s\n' "$*" >&2; exit 1; }

[ -d "$DEPS/lib" ] || die "host deps not found at $DEPS (run scripts/build-host-deps.sh first)"
[ -d "$WORKSPACE/playos-compositor" ] || die "workspace not found at $WORKSPACE"
command -v cmake >/dev/null 2>&1 || die "cmake is required"
command -v pkg-config >/dev/null 2>&1 || die "pkg-config is required"

export PKG_CONFIG_PATH="$DEPS/lib/x86_64-linux-gnu/pkgconfig:$DEPS/share/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
export PATH="$DEPS/bin:$PATH"
BUILD_RPATH='$ORIGIN/../lib'
CMAKE_COMMON=(
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_INSTALL_RPATH="$BUILD_RPATH"
    -DCMAKE_BUILD_WITH_INSTALL_RPATH=ON
    -DCMAKE_EXE_LINKER_FLAGS="-Wl,--disable-new-dtags -Wl,-rpath-link,$DEPS/lib/x86_64-linux-gnu"
    -DCMAKE_SHARED_LINKER_FLAGS="-Wl,-rpath-link,$DEPS/lib/x86_64-linux-gnu"
    -DCMAKE_PREFIX_PATH="$DEPS;$OUT"
)

rm -rf "$OUT"
mkdir -p "$OUT/bin" "$OUT/lib" "$OUT/pkgconfig" "$OUT/include" "$BUILD"
log "staging into $OUT (build dir $BUILD)"

# ── 1. Host libplayos (evdev backend) ───────────────────────────────────────
log "building host libplayos (PLAYOS_BACKEND=evdev)"
cmake -S "$WORKSPACE/playos-platform-api" -B "$BUILD/platform-api" \
    "${CMAKE_COMMON[@]}" \
    -DPLAYOS_BACKEND=evdev \
    -DPLAYOS_BUILD_TESTS=OFF \
    -DCMAKE_INSTALL_PREFIX="$OUT" \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_INSTALL_INCLUDEDIR=include >/dev/null
cmake --build "$BUILD/platform-api" -j"$NPROC" --target playos >/dev/null
cmake --install "$BUILD/platform-api" >/dev/null

IPC_DIR="$WORKSPACE/playos-init/ipc"
[ -d "$IPC_DIR" ] || IPC_DIR="$WORKSPACE/playos-refdistro/src/playos-init/ipc"

# ── 2. Host runtime static libs (trusted control + shared store) ────────────
log "building host playos-runtime (libplayos-trusted, libplayos-store)"
cmake -S "$WORKSPACE/playos-runtime" -B "$BUILD/runtime" \
    -DCMAKE_BUILD_TYPE=Release \
    -DPLAYOS_IPC_DIR="$IPC_DIR" >/dev/null
cmake --build "$BUILD/runtime" -j"$NPROC" --target playos-trusted playos-store >/dev/null
cp -f "$BUILD/runtime/libplayos-trusted.a" "$OUT/lib/"
cp -f "$BUILD/runtime/libplayos-store.a" "$OUT/lib/"
mkdir -p "$OUT/include/playos-runtime"
cp -f "$WORKSPACE/playos-runtime/include/playos-runtime/"*.h "$OUT/include/playos-runtime/"

# ── 3. Host LVGL (overlay OSK) ──────────────────────────────────────────────
log "building host LVGL (playos-lvgl)"
cmake -S "$REFDISTRO/src/playos-lvgl" -B "$BUILD/lvgl" \
    "${CMAKE_COMMON[@]}" \
    -DCMAKE_C_FLAGS="-D_DEFAULT_SOURCE=1 -D_GNU_SOURCE=1 -Wno-unknown-warning-option" \
    -DPLAYOS_LVGL_SOURCE_DIR="$WORKSPACE/playos-shell/external/lvgl" \
    -DCMAKE_INSTALL_PREFIX="$OUT" >/dev/null
cmake --build "$BUILD/lvgl" -j"$NPROC" >/dev/null
cmake --install "$BUILD/lvgl" >/dev/null

# ── 4. Host raylib PLATFORM_PLAYOS (ES3 + GL43) ─────────────────────────────
for variant in es3 gl43; do
    log "building host raylib PLATFORM_PLAYOS ($variant)"
    cmake -S "$REFDISTRO/src/playos-raylib" -B "$BUILD/raylib-$variant" \
        -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_SHARED_LIBS=ON \
        -DCMAKE_INSTALL_RPATH='$ORIGIN' \
        -DCMAKE_BUILD_WITH_INSTALL_RPATH=ON \
        -DPLAYOS_RAYLIB_SOURCE_DIR="$WORKSPACE/playos-shell/external/raylib" \
        -DPLAYOS_RAYLIB_GL="$variant" \
        -DCMAKE_PREFIX_PATH="$DEPS;$OUT" >/dev/null
    cmake --build "$BUILD/raylib-$variant" -j"$NPROC" --target raylib >/dev/null
    found="$(find "$BUILD/raylib-$variant" -type f -name 'libraylib*.so.6*' | head -1)"
    [ -n "$found" ] || die "raylib ($variant) shared library not found under $BUILD/raylib-$variant"
    base="$(basename "$found")"
    stem="${base%%.so.*}"
    cp -a "$found" "$OUT/lib/$base"
    ln -sf "$base" "$OUT/lib/$stem.so.600"
    ln -sf "$stem.so.600" "$OUT/lib/$stem.so"
done
cp -f "$WORKSPACE/playos-shell/external/raylib/src/raylib.h" \
      "$WORKSPACE/playos-shell/external/raylib/src/raymath.h" \
      "$WORKSPACE/playos-shell/external/raylib/src/rlgl.h" \
      "$WORKSPACE/playos-shell/external/raylib/src/rcamera.h" \
      "$OUT/include/" 2>/dev/null || true

# ── 5. Host playos-overlay (raylib + LVGL OSK) ──────────────────────────────
log "building host playos-overlay"
cmake -S "$REFDISTRO/src/playos-overlay" -B "$BUILD/overlay" \
    "${CMAKE_COMMON[@]}" \
    -DCMAKE_INSTALL_PREFIX="$OUT" >/dev/null
cmake --build "$BUILD/overlay" -j"$NPROC" --target playos-overlay >/dev/null
cmake --install "$BUILD/overlay" >/dev/null

# ── 6. Host playos-compositor ───────────────────────────────────────────────
log "building host playos-compositor"
cmake -S "$WORKSPACE/playos-compositor" -B "$BUILD/compositor" \
    "${CMAKE_COMMON[@]}" \
    -DPLAYOS_LIB="$OUT/lib/libplayos.so" \
    -DPLAYOS_INCLUDE_DIR="$OUT/include" \
    -DCMAKE_INSTALL_PREFIX="$OUT" >/dev/null
cmake --build "$BUILD/compositor" -j"$NPROC" --target playos-compositor >/dev/null
# install only the daemon binary (the install tree also references test tools
# that this script does not build)
cp -f "$BUILD/compositor/playos-compositor" "$OUT/bin/playos-compositor"

# ── 7. Host playos-shell ────────────────────────────────────────────────────
log "building host playos-shell"
cmake -S "$WORKSPACE/playos-shell" -B "$BUILD/shell" "${CMAKE_COMMON[@]}" \
    -DBUILD_TESTS=OFF \
    -DPLAYOS_INCLUDE_DIR="$OUT/include" \
    -DPLAYOS_LIB="$OUT/lib/libplayos.so" \
    -DPLAYOS_TRUSTED_LIB="$OUT/lib/libplayos-trusted.a" \
    -DPLAYOS_STORE_LIB="$OUT/lib/libplayos-store.a" \
    -DCMAKE_INSTALL_PREFIX="$OUT" >/dev/null
cmake --build "$BUILD/shell" -j"$NPROC" --target playos-shell >/dev/null
cmake --install "$BUILD/shell" >/dev/null

# ── 8. Host playos-session (playos-init session target) ─────────────────────
log "building host playos-session"
cmake -S "$WORKSPACE/playos-init" -B "$BUILD/session" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_RPATH="$BUILD_RPATH" \
    -DCMAKE_BUILD_WITH_INSTALL_RPATH=ON \
    -DCMAKE_EXE_LINKER_FLAGS="-Wl,--disable-new-dtags -Wl,-rpath-link,$DEPS/lib/x86_64-linux-gnu" \
    -DBUILD_TESTS=OFF -DBUILD_SESSION=ON \
    -DPLAYOS_STORE_DIR="$WORKSPACE/playos-runtime/src" \
    -DPLAYOS_STORE_INCLUDE_DIR="$WORKSPACE/playos-runtime/include" >/dev/null
cmake --build "$BUILD/session" -j"$NPROC" --target playos-session >/dev/null
cp -f "$BUILD/session/playos-session" "$OUT/bin/"

# ── 9. Copy the /opt/playos-deps closure into $OUT/lib ──────────────────────
log "closing the /opt/playos-deps library dependency (ldd)"
copy_dep() {
    local lib="$1"
    local base
    base="$(basename "$lib")"
    [ -e "$OUT/lib/$base" ] && return 0
    cp -aL "$lib" "$OUT/lib/$base"
    return 1
}
for _round in 1 2 3 4 5 6; do
    added=0
    while IFS= read -r dep; do
        [ -n "$dep" ] || continue
        case "$dep" in
            "$DEPS"/*)
                if ! [ -e "$OUT/lib/$(basename "$dep")" ]; then
                    cp -aL "$dep" "$OUT/lib/$(basename "$dep")"
                    added=$((added + 1))
                fi
                ;;
        esac
    done < <(for f in "$OUT"/bin/* "$OUT"/lib/*.so*; do
                 [ -f "$f" ] || continue
                 LD_LIBRARY_PATH="$DEPS/lib/x86_64-linux-gnu:$OUT/lib" \
                     ldd "$f" 2>/dev/null | awk '{for (i = 1; i <= NF; i++) if ($i ~ "^/") print $i}'
             done | sort -u)
    [ "$added" -eq 0 ] && break
done
missing="$(for f in "$OUT"/bin/*; do
    { ldd "$f" 2>/dev/null | grep 'not found' || true; } | sed "s|^|$(basename "$f"): |"
done)"
if [ -n "$missing" ]; then
    echo "$missing" >&2
    die "session payload still has unresolved shared libraries"
fi

# ── 10. pkg-config files ────────────────────────────────────────────────────
cat > "$OUT/pkgconfig/playos.pc" <<'EOF'
prefix=${pcfiledir}/..
exec_prefix=${prefix}
libdir=${prefix}/lib
includedir=${prefix}/include

Name: playos
Description: PlayOS Platform API — session profile (host glibc, evdev)
Version: 0.12.0
Libs: -L${libdir} -lplayos -lcurl
Cflags: -I${includedir}
EOF
cat > "$OUT/pkgconfig/raylib-playos.pc" <<'EOF'
prefix=${pcfiledir}/..
exec_prefix=${prefix}
libdir=${prefix}/lib
includedir=${prefix}/include

Name: raylib-playos
Description: Raylib built with the PlayOS PLATFORM_PLAYOS backend (session host)
Version: 6.0.0
Libs: -L${libdir} -lraylib -lm
Cflags: -I${includedir}
EOF
cat > "$OUT/pkgconfig/raylib-playos-gl43.pc" <<'EOF'
prefix=${pcfiledir}/..
exec_prefix=${prefix}
libdir=${prefix}/lib
includedir=${prefix}/include

Name: raylib-playos-gl43
Description: Raylib with the PlayOS PLATFORM_PLAYOS backend, desktop OpenGL 4.3 (session host)
Version: 6.0.0
Libs: -L${libdir} -lraylib-gl43 -lm
Cflags: -I${includedir} -DGRAPHICS_API_OPENGL_43
EOF

PKG_CONFIG_LIBDIR="$OUT/pkgconfig" PKG_CONFIG_PATH= PKG_CONFIG_SYSROOT_DIR= \
    pkg-config --exists playos raylib-playos raylib-playos-gl43 \
    || die "session pkg-config files do not resolve"

for b in playos-compositor playos-shell playos-overlay playos-session; do
    [ -x "$OUT/bin/$b" ] || die "missing session binary: $OUT/bin/$b"
done

log "session payload ready: $OUT"
ls "$OUT/bin" | sed 's/^/    bin\//'
du -sh "$OUT" | sed 's/^/    size: /'
