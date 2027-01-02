#!/bin/sh
# SPDX-License-Identifier: MIT
# export-sdk.sh — populate the playos-tools SDK tree from a Buildroot output.
#
# Usage:
#   scripts/export-sdk.sh [buildroot-output] [playos-tools-root]
#
# Produces the layered SDK (Sprint 57):
#   core        musl toolchain, libplayos, system graphics/audio headers+link inputs+
#               pkg-config, wayland-protocols XML, CMake/scripts scaffolding
#   framework   optional raylib 6.0 under sdk/frameworks/raylib (device + desktop)
#               and optional SDL3 3.4.20 closure under sdk/frameworks/sdl3
#   desktop     host libplayos shim under sdk/desktop/install
set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
WORKSPACE="$(cd "$SCRIPT_DIR/../.." && pwd)"
OUT="${1:-$WORKSPACE/playos-refdistro/output/ally}"
TOOLS="${2:-$WORKSPACE/playos-tools}"

SDK="$TOOLS/sdk"
PREFIX=x86_64-buildroot-linux-musl
TOOLCHAIN_SRC="$OUT/host"
SYSROOT="$TOOLCHAIN_SRC/$PREFIX/sysroot"
TARGET_LIB="$OUT/target/usr/lib"
SYS_INC="$SYSROOT/usr/include"
SYS_LIB="$SYSROOT/usr/lib"
SYS_PCDIR="$SYSROOT/usr/lib/pkgconfig"
SYS_SHARE_PCDIR="$SYSROOT/usr/share/pkgconfig"

fail() { echo "ERROR: $*" >&2; exit 1; }

if [ ! -d "$SYS_INC/playos" ]; then
    fail "musl sysroot headers not found at $SYS_INC/playos"
fi
PERF_HEADER="$TOOLS/sdk/perf/playos_perf.h"
[ -f "$PERF_HEADER" ] || fail "SDK perf helper missing at $PERF_HEADER"
command -v pkg-config >/dev/null 2>&1 || fail "pkg-config is required on the host"

echo "==> Exporting SDK from $OUT"
# PlayOS license/notices travel with the exported SDK (Sprint 154).
if [ -f "$TOOLS/LICENSE" ]; then
    mkdir -p "$SDK/licenses/PlayOS"
    cp "$TOOLS/LICENSE" "$SDK/licenses/PlayOS/LICENSE"
    if [ -f "$TOOLS/NOTICE" ]; then cp "$TOOLS/NOTICE" "$SDK/licenses/PlayOS/NOTICE"; fi
    if [ -f "$TOOLS/THIRD_PARTY_NOTICES.md" ]; then
        cp "$TOOLS/THIRD_PARTY_NOTICES.md" "$SDK/licenses/PlayOS/THIRD_PARTY_NOTICES.md"
    elif [ -f "$TOOLS/docs/THIRD_PARTY_NOTICES.md" ]; then
        cp "$TOOLS/docs/THIRD_PARTY_NOTICES.md" "$SDK/licenses/PlayOS/THIRD_PARTY_NOTICES.md"
    fi
fi
# Fresh each run: Buildroot's sysroot files are read-only, so a plain re-copy onto
# them fails with "Permission denied" rather than replacing them. Re-running the
# export has to work - it is how the SDK is refreshed. Only generated directories
# and generated pkg-config files are removed; committed scaffolding (cmake/,
# scripts/, docs/, pkgconfig/playos.pc) is preserved.
rm -rf "$SDK/toolchain" "$SDK/lib" "$SDK/include" "$SDK/desktop" \
       "$SDK/frameworks" "$SDK/share" "$SDK/session"
for pc in egl glesv2 gl vulkan wayland-client wayland-egl alsa wayland-protocols; do
    rm -f "$SDK/pkgconfig/$pc.pc"
done

mkdir -p "$SDK/include/playos" "$SDK/lib" "$SDK/toolchain/bin" \
         "$SDK/toolchain/$PREFIX" "$SDK/pkgconfig" "$SDK/share"

# ── Core headers ──────────────────────────────────────────────────────────────
cp "$SYS_INC/playos/"*.h "$SDK/include/playos/"
cp "$PERF_HEADER" "$SDK/include/playos_perf.h"

for dir in EGL GLES2 GLES3 KHR GL alsa vulkan; do
    [ -d "$SYS_INC/$dir" ] || fail "required graphics header dir missing: $SYS_INC/$dir"
    cp -a "$SYS_INC/$dir" "$SDK/include/"
done

for pattern in 'wayland-client*.h' 'wayland-egl*.h' 'wayland-util.h' 'wayland-version.h'; do
    matches=$(ls "$SYS_INC"/$pattern 2>/dev/null || true)
    [ -n "$matches" ] || fail "required Wayland header missing: $SYS_INC/$pattern"
    cp -a "$SYS_INC"/$pattern "$SDK/include/"
done

# ── Core link inputs ──────────────────────────────────────────────────────────
copy_lib() {
    name="$1"
    required="$2"
    if ls "$SYS_LIB/$name"* >/dev/null 2>&1; then
        cp -a "$SYS_LIB/$name"* "$SDK/lib/"
    elif ls "$TARGET_LIB/$name"* >/dev/null 2>&1; then
        cp -a "$TARGET_LIB/$name"* "$SDK/lib/"
    elif [ "$required" = "required" ]; then
        fail "required library not found: $name"
    else
        echo "WARN: optional library not found: $name" >&2
    fi
}

copy_lib libplayos.so required
copy_lib libplayos.a optional
copy_lib libEGL.so required
copy_lib libGLESv2.so required
copy_lib libGL.so required
copy_lib libvulkan.so required
copy_lib libwayland-client.so required
copy_lib libwayland-egl.so required
copy_lib libasound.so required
# Link-time NEEDED closure of the libraries above (no runtime vendor/ICD modules).
copy_lib libGLdispatch.so optional
copy_lib libGLX.so optional
copy_lib libOpenGL.so optional
copy_lib libGLESv1_CM.so optional
copy_lib libwayland-cursor.so optional
copy_lib libffi.so optional
copy_lib libdrm.so optional

for so in libplayos.so libEGL.so libGLESv2.so libGL.so libvulkan.so \
          libwayland-client.so libwayland-egl.so libasound.so; do
    [ -e "$SDK/lib/$so" ] || fail "core link input missing after copy: $SDK/lib/$so"
done

# ── Wayland protocol definitions (xdg-shell etc.) ─────────────────────────────
[ -d "$SYSROOT/usr/share/wayland-protocols" ] \
    || fail "wayland-protocols XML missing: $SYSROOT/usr/share/wayland-protocols"
cp -a "$SYSROOT/usr/share/wayland-protocols" "$SDK/share/"
[ -f "$SDK/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml" ] \
    || fail "xdg-shell.xml missing from exported wayland-protocols"

# ── Core pkg-config files ─────────────────────────────────────────────────────
# Generated from the sysroot pcs, normalized to SDK-relative paths:
#   * prefix=${pcfiledir}/.. resolves to sdk/ (pkgconfig/ is one level down)
#   * Requires.private is stripped (libdrm/libffi are not exported pcs; no static promise)
#   * ${pc_sysrootdir} is stripped so pkgdatadir points into sdk/share
gen_pc() {
    name="$1"
    src="$2"
    [ -f "$src" ] || fail "required pkg-config source missing: $src"
    dst="$SDK/pkgconfig/$name.pc"
    sed \
        -e 's|^prefix=/usr$|prefix=${pcfiledir}/..|' \
        -e 's|^exec_prefix=/usr$|exec_prefix=${prefix}|' \
        -e '/^Requires\.private:/d' \
        -e 's|\${pc_sysrootdir}||g' \
        "$src" > "$dst"
    grep -q '^prefix=${pcfiledir}/\.\.$' "$dst" || fail "$name.pc did not get an SDK-relative prefix"
    if grep -qE '(^|[^A-Za-z0-9_])/usr(/|$)' "$dst" || grep -Fq "$OUT" "$dst"; then
        fail "$name.pc still contains an absolute host/build path"
    fi
    PKG_CONFIG_LIBDIR="$SDK/pkgconfig" PKG_CONFIG_PATH= PKG_CONFIG_SYSROOT_DIR= \
        pkg-config --exists "$name" || fail "pkg-config cannot resolve generated $name.pc"
}

gen_pc egl "$SYS_PCDIR/egl.pc"
gen_pc glesv2 "$SYS_PCDIR/glesv2.pc"
gen_pc gl "$SYS_PCDIR/gl.pc"
gen_pc vulkan "$SYS_PCDIR/vulkan.pc"
gen_pc wayland-client "$SYS_PCDIR/wayland-client.pc"
gen_pc wayland-egl "$SYS_PCDIR/wayland-egl.pc"
gen_pc alsa "$SYS_PCDIR/alsa.pc"
gen_pc wayland-protocols "$SYS_SHARE_PCDIR/wayland-protocols.pc"

pkgdatadir=$(PKG_CONFIG_LIBDIR="$SDK/pkgconfig" PKG_CONFIG_PATH= PKG_CONFIG_SYSROOT_DIR= \
    pkg-config --variable=pkgdatadir wayland-protocols)
case "$pkgdatadir" in
    */share/wayland-protocols) ;;
    *) fail "wayland-protocols pkgdatadir does not point into the SDK: $pkgdatadir" ;;
esac
# wayland-scanner.pc embeds a Buildroot host path; the host scanner is a prerequisite.
rm -f "$SDK/pkgconfig/wayland-scanner.pc"

# ── SDL3 framework (S105) ─────────────────────────────────────────────────────
# Optional framework mirroring the raylib layout: SDL3 plus the PlayOS runtime
# dependency closure exported as shared libraries, headers and SDK-relative
# pkg-config files. The pcs are normalized like Core's gen_pc, plus literal
# /usr paths (freetype2, libunibreak) and the stray leading libunibreak line.
FRAMEWORK_SDL="$SDK/frameworks/sdl3"

gen_fw_pc() {
    name="$1"
    src="$2"
    dst="$FRAMEWORK_SDL/pkgconfig/$name.pc"
    [ -f "$src" ] || fail "required SDL3 framework pkg-config source missing: $src"
    sed \
        -e '/^libunibreak:$/d' \
        -e 's|^prefix=/usr$|prefix=${pcfiledir}/..|' \
        -e 's|^exec_prefix=/usr$|exec_prefix=${prefix}|' \
        -e 's|=/usr/|=${prefix}/|g' \
        -e 's|-L/usr/lib|-L${libdir}|g' \
        -e 's|-I/usr/include|-I${includedir}|g' \
        -e '/^Requires\.private:/d' \
        -e 's|\${pc_sysrootdir}||g' \
        "$src" > "$dst"
    grep -q '^prefix=${pcfiledir}/\.\.$' "$dst" \
        || fail "$name.pc did not get a framework-relative prefix"
    if grep -qE '(^|[^A-Za-z0-9_])/usr(/|$)' "$dst" \
       || grep -Fq "$OUT" "$dst" \
       || grep -qE '(^|[[:space:]])=?-[LI]/' "$dst"; then
        fail "$name.pc still contains an absolute host/build path"
    fi
    PKG_CONFIG_LIBDIR="$SDK/pkgconfig" \
        PKG_CONFIG_PATH="$FRAMEWORK_SDL/pkgconfig" \
        PKG_CONFIG_SYSROOT_DIR= \
        pkg-config --exists "$name" \
        || fail "pkg-config cannot resolve generated framework $name.pc"
}

if [ -d "$SYS_INC/SDL3" ] && [ -f "$SYS_PCDIR/sdl3.pc" ]; then
    mkdir -p "$FRAMEWORK_SDL/include" "$FRAMEWORK_SDL/lib" \
             "$FRAMEWORK_SDL/pkgconfig" "$FRAMEWORK_SDL/licenses/cglm"
    cp -a "$SYS_INC/SDL3" "$FRAMEWORK_SDL/include/"
    cp -a "$SYS_INC/freetype2" "$FRAMEWORK_SDL/include/"
    cp -a "$SYS_INC/libpng16" "$FRAMEWORK_SDL/include/"
    for h in png.h pngconf.h pnglibconf.h; do
        [ -e "$SYS_INC/$h" ] || fail "required SDL3 closure header missing: $SYS_INC/$h"
        cp -a "$SYS_INC/$h" "$FRAMEWORK_SDL/include/"
    done
    cp -a "$SYS_INC/webp" "$FRAMEWORK_SDL/include/"
    cp -a "$SYS_INC/opus" "$FRAMEWORK_SDL/include/"
    cp -a "$SYS_INC/ogg" "$FRAMEWORK_SDL/include/"
    for h in zlib.h zconf.h zstd.h zstd_errors.h linebreak.h graphemebreak.h \
             wordbreak.h unibreakbase.h unibreakdef.h; do
        [ -f "$SYS_INC/$h" ] || fail "required SDL3 closure header missing: $SYS_INC/$h"
        cp -a "$SYS_INC/$h" "$FRAMEWORK_SDL/include/"
    done
    CGLM_SRC="$TOOLS/sdk/frameworks-src/cglm"
    [ -d "$CGLM_SRC/include/cglm" ] \
        || fail "committed cglm headers missing: $CGLM_SRC/include/cglm"
    [ -f "$CGLM_SRC/LICENSE" ] || fail "committed cglm LICENSE missing: $CGLM_SRC/LICENSE"
    cp -a "$CGLM_SRC/include/cglm" "$FRAMEWORK_SDL/include/"
    cp "$CGLM_SRC/LICENSE" "$FRAMEWORK_SDL/licenses/cglm/LICENSE"

    for lib in libSDL3.so libfreetype.so libpng16.so libwebp.so libsharpyuv.so \
               libzstd.so libopus.so libopusfile.so libogg.so libunibreak.so \
               libz.so; do
        ls "$SYS_LIB/$lib"* >/dev/null 2>&1 \
            || fail "required SDL3 framework library missing: $SYS_LIB/$lib*"
        cp -a "$SYS_LIB/$lib"* "$FRAMEWORK_SDL/lib/"
    done
    [ -e "$FRAMEWORK_SDL/lib/libSDL3.so.0" ] \
        || fail "libSDL3.so.0 missing from SDL3 framework after copy"

    for pc in sdl3 freetype2 libpng16 libpng libwebp libsharpyuv libzstd \
              opus opusfile ogg libunibreak zlib; do
        gen_fw_pc "$pc" "$SYS_PCDIR/$pc.pc"
    done

    cat > "$FRAMEWORK_SDL/pkgconfig/cglm.pc" <<'EOF'
prefix=${pcfiledir}/..
exec_prefix=${prefix}
libdir=${prefix}/lib
includedir=${prefix}/include

Name: cglm
Description: Highly optimized graphics math library for C (header-only)
Version: 0.9.7
Cflags: -I${includedir}
EOF
    PKG_CONFIG_LIBDIR="$SDK/pkgconfig" \
        PKG_CONFIG_PATH="$FRAMEWORK_SDL/pkgconfig" \
        PKG_CONFIG_SYSROOT_DIR= \
        pkg-config --exists cglm \
        || fail "pkg-config cannot resolve generated framework cglm.pc"

    if ls "$FRAMEWORK_SDL/lib/libSDL3.a" "$FRAMEWORK_SDL/lib"/*.la >/dev/null 2>&1; then
        fail "static archives/libtool files must not be exported into the SDL3 framework"
    fi
    echo "==> SDL3 framework: $(ls "$FRAMEWORK_SDL/lib"/*.so.* 2>/dev/null | wc -l | tr -d ' ') shared libs, $(ls "$FRAMEWORK_SDL/pkgconfig" | wc -l | tr -d ' ') pkg-config files"
else
    fail "SDL3 framework source missing from sysroot (need $SYS_INC/SDL3 and $SYS_PCDIR/sdl3.pc)"
fi

# ── Device raylib framework (optional) ────────────────────────────────────────
FRAMEWORK="$SDK/frameworks/raylib"
if [ -f "$SYS_INC/raylib.h" ]; then
    mkdir -p "$FRAMEWORK/include" "$FRAMEWORK/lib" "$FRAMEWORK/pkgconfig"
    cp "$SYS_INC/raylib.h" "$FRAMEWORK/include/"
    for h in raymath.h rlgl.h; do
        [ -f "$SYS_INC/$h" ] && cp "$SYS_INC/$h" "$FRAMEWORK/include/"
    done
    for pattern in 'libraylib.so*' 'libraylib.a' 'libraylib-gl43.so*'; do
        if ls "$SYS_LIB"/$pattern >/dev/null 2>&1; then
            cp -a "$SYS_LIB"/$pattern "$FRAMEWORK/lib/"
        elif ls "$TARGET_LIB"/$pattern >/dev/null 2>&1; then
            cp -a "$TARGET_LIB"/$pattern "$FRAMEWORK/lib/"
        fi
    done
    [ -e "$FRAMEWORK/lib/libraylib.so" ] || echo "WARN: libraylib.so not found" >&2
    [ -e "$FRAMEWORK/lib/libraylib-gl43.so" ] || echo "WARN: libraylib-gl43.so not found" >&2
    cat > "$FRAMEWORK/pkgconfig/raylib-playos.pc" <<'EOF'
prefix=${pcfiledir}/..
exec_prefix=${prefix}
libdir=${prefix}/lib
includedir=${prefix}/include

Name: raylib-playos
Description: Raylib built with the PlayOS PLATFORM_PLAYOS backend
Version: 6.0.0
Libs: -L${libdir} -lraylib -lm
Cflags: -I${includedir}
EOF
    cat > "$FRAMEWORK/pkgconfig/raylib-playos-gl43.pc" <<'EOF'
prefix=${pcfiledir}/..
exec_prefix=${prefix}
libdir=${prefix}/lib
includedir=${prefix}/include

Name: raylib-playos-gl43
Description: Raylib with the PlayOS PLATFORM_PLAYOS backend, desktop OpenGL 4.3 core
Version: 6.0.0
Libs: -L${libdir} -lraylib-gl43 -lm
Cflags: -I${includedir} -DGRAPHICS_API_OPENGL_43
EOF
else
    echo "WARN: raylib.h not found in sysroot - raylib framework omitted" >&2
fi

# ── Toolchain ─────────────────────────────────────────────────────────────────
# The bin/<prefix>-* entries are *symlinks* to bin/toolchain-wrapper, so copying
# only them produced an SDK whose compiler could not run at all - "No such file or
# directory", not even a wrong-path error. The real compiler lives in libexec/gcc
# (cc1, cc1plus, collect2) and lib/gcc (specs and support files); the wrapper finds
# them relative to its own location, which is what makes the tree relocatable, so
# the whole set has to move together.
cp -a "$TOOLCHAIN_SRC/$PREFIX/." "$SDK/toolchain/$PREFIX/"

if [ -f "$TOOLCHAIN_SRC/bin/toolchain-wrapper" ]; then
    cp -a "$TOOLCHAIN_SRC/bin/toolchain-wrapper" "$SDK/toolchain/bin/"
else
    echo "warning: no toolchain-wrapper in $TOOLCHAIN_SRC/bin" >&2
fi

for part in libexec/gcc lib/gcc; do
    if [ -d "$TOOLCHAIN_SRC/$part" ]; then
        mkdir -p "$SDK/toolchain/$(dirname "$part")"
        cp -a "$TOOLCHAIN_SRC/$part" "$SDK/toolchain/$(dirname "$part")/"
    else
        echo "warning: $TOOLCHAIN_SRC/$part missing" >&2
    fi
done

# The bin/<prefix>-* symlinks go last, once their target exists.
if ls "$TOOLCHAIN_SRC/bin/$PREFIX"-* >/dev/null 2>&1; then
    cp -a "$TOOLCHAIN_SRC/bin/$PREFIX"-* "$SDK/toolchain/bin/"
fi

# GNU ar searches <prefix>/lib/bfd-plugins for LTO plugins. Buildroot's host ar
# installs an empty bfd-plugins directory while the GCC plugin lives under
# libexec/gcc, so it archives LTO objects without a symbol table ("plugin needed
# to handle lto object") and links fail. Link the plugin relative to the SDK
# root so the tree stays relocatable.
LTO_PLUGIN_REL=$(cd "$SDK/toolchain" && ls libexec/gcc/"$PREFIX"/*/liblto_plugin.so 2>/dev/null | head -1)
[ -n "$LTO_PLUGIN_REL" ] || fail "GCC LTO plugin (liblto_plugin.so) missing from SDK toolchain"
mkdir -p "$SDK/toolchain/lib/bfd-plugins"
ln -sfn "../../$LTO_PLUGIN_REL" "$SDK/toolchain/lib/bfd-plugins/liblto_plugin.so"
[ -e "$SDK/toolchain/lib/bfd-plugins/liblto_plugin.so" ] \
    || fail "SDK LTO plugin link is broken: $SDK/toolchain/lib/bfd-plugins/liblto_plugin.so"

# Verify the exported ar actually loads the plugin and the compiler links an
# LTO archive (the plugin path is relative to argv[0], so this also catches a
# relocation mistake in the SDK layout).
LTO_TMP=$(mktemp -d)
printf 'int playos_lto_probe(void) { return 0; }\n' > "$LTO_TMP/probe.c"
printf 'int playos_lto_probe(void); int main(void) { return playos_lto_probe(); }\n' > "$LTO_TMP/main.c"
"$SDK/toolchain/bin/$PREFIX-gcc" -flto -c "$LTO_TMP/probe.c" -o "$LTO_TMP/probe.o" \
    || { rm -rf "$LTO_TMP"; fail "SDK LTO probe compile failed"; }
"$SDK/toolchain/bin/$PREFIX-ar" rcs "$LTO_TMP/libprobe.a" "$LTO_TMP/probe.o" 2>"$LTO_TMP/ar.err" \
    || { rm -rf "$LTO_TMP"; fail "SDK ar failed to archive an LTO object"; }
if grep -q "plugin needed" "$LTO_TMP/ar.err"; then
    LTO_ERR=$(cat "$LTO_TMP/ar.err")
    rm -rf "$LTO_TMP"
    fail "SDK ar did not load the LTO plugin: $LTO_ERR"
fi
"$SDK/toolchain/bin/$PREFIX-gcc" -flto "$LTO_TMP/main.c" "$LTO_TMP/libprobe.a" -o "$LTO_TMP/probe" \
    || { rm -rf "$LTO_TMP"; fail "SDK gcc failed to link an LTO archive"; }
rm -rf "$LTO_TMP"
echo "==> Toolchain LTO: ar plugin + gcc link ok"

# ── playos_sdl bridge (S106) ─────────────────────────────────────────────────
# Static optional framework glue built after the toolchain + SDL3 framework
# exist: libplayos input -> SDL virtual gamepad, lifecycle/SIGTERM, hints and
# per-profile storage env. Source is committed under frameworks-src/.
BRIDGE_SRC="$TOOLS/sdk/frameworks-src/playos-sdl"
if [ -d "$BRIDGE_SRC/src" ] && [ -d "$FRAMEWORK_SDL" ]; then
    BRIDGE_CC="$SDK/toolchain/bin/$PREFIX-gcc"
    BRIDGE_AR="$SDK/toolchain/bin/$PREFIX-ar"
    [ -x "$BRIDGE_CC" ] || fail "SDK toolchain compiler missing: $BRIDGE_CC"
    [ -x "$BRIDGE_AR" ] || fail "SDK toolchain ar missing: $BRIDGE_AR"
    mkdir -p "$FRAMEWORK_SDL/include/playos_sdl"
    cp "$BRIDGE_SRC/include/playos_sdl/playos_sdl.h" \
       "$FRAMEWORK_SDL/include/playos_sdl/playos_sdl.h"

    BRIDGE_OBJ="$SDK/frameworks/.playos_sdl.o"
    BRIDGE_LOGIC_OBJ="$SDK/frameworks/.playos_sdl_logic.o"
    rm -f "$BRIDGE_OBJ" "$BRIDGE_LOGIC_OBJ" "$FRAMEWORK_SDL/lib/libplayos_sdl.a"
    "$BRIDGE_CC" -fPIC -std=c99 -Wall -Wextra -Werror \
        -I"$SDK/include" -I"$FRAMEWORK_SDL/include" -I"$BRIDGE_SRC/src" \
        -c "$BRIDGE_SRC/src/playos_sdl.c" -o "$BRIDGE_OBJ"
    "$BRIDGE_CC" -fPIC -std=c99 -Wall -Wextra -Werror \
        -I"$BRIDGE_SRC/src" \
        -c "$BRIDGE_SRC/src/playos_sdl_logic.c" -o "$BRIDGE_LOGIC_OBJ"
    "$BRIDGE_AR" rcsD "$FRAMEWORK_SDL/lib/libplayos_sdl.a" \
        "$BRIDGE_OBJ" "$BRIDGE_LOGIC_OBJ"
    rm -f "$BRIDGE_OBJ" "$BRIDGE_LOGIC_OBJ"

    cat > "$FRAMEWORK_SDL/pkgconfig/playos-sdl.pc" <<'EOF'
prefix=${pcfiledir}/..
exec_prefix=${prefix}
libdir=${prefix}/lib
includedir=${prefix}/include

Name: playos-sdl
Description: PlayOS SDL3 bridge (virtual gamepad, lifecycle, hints/storage)
Version: 0.1.0
Requires: sdl3 playos
Libs: -L${libdir} -lplayos_sdl
Cflags: -I${includedir}
EOF
    if grep -qE '(^|[^A-Za-z0-9_])/usr(/|$)' "$FRAMEWORK_SDL/pkgconfig/playos-sdl.pc" \
       || grep -Fq "$OUT" "$FRAMEWORK_SDL/pkgconfig/playos-sdl.pc"; then
        fail "playos-sdl.pc still contains an absolute host/build path"
    fi
    PKG_CONFIG_LIBDIR="$SDK/pkgconfig" \
        PKG_CONFIG_PATH="$FRAMEWORK_SDL/pkgconfig" \
        PKG_CONFIG_SYSROOT_DIR= \
        pkg-config --exists playos-sdl \
        || fail "pkg-config cannot resolve generated playos-sdl.pc"
    PLAYOS_SDL_LIBS=$(PKG_CONFIG_LIBDIR="$SDK/pkgconfig" \
        PKG_CONFIG_PATH="$FRAMEWORK_SDL/pkgconfig" \
        PKG_CONFIG_SYSROOT_DIR= \
        pkg-config --libs playos-sdl)
    case "$PLAYOS_SDL_LIBS" in
        *"-lplayos_sdl"*"-lSDL3"*"-lplayos"*) ;;
        *) fail "playos-sdl.pc link order is not -lplayos_sdl -lSDL3 -lplayos: $PLAYOS_SDL_LIBS" ;;
    esac
    echo "==> playos_sdl bridge: $(ls -l "$FRAMEWORK_SDL/lib/libplayos_sdl.a" | awk '{print $5}') bytes static archive"
else
    fail "playos_sdl bridge source missing ($BRIDGE_SRC) or SDL3 framework not exported"
fi

# ── Desktop profile (host) ────────────────────────────────────────────────────
# Built here rather than left to the developer:
#   * libplayos with PLAYOS_BACKEND=stub, the host shim (desktop/install).
#   * raylib, from the same source the device uses, but with its default desktop
#     backend - one source of truth, and no system raylib required. It lives in the
#     raylib framework under frameworks/raylib/desktop.
# Decision and rationale: playos-spec/src/sdk-desktop-shim.md.
DESKTOP="$SDK/desktop"
BUILD_D="$DESKTOP/.build"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
# Workspace checkouts use sibling repos; CI/refdistro clones live under src/
# (make setup). Support both so SDK bundle builds work without a workspace.
if [ -d "$WORKSPACE/playos-shell/external/raylib" ]; then
    RAYLIB_SRC="$WORKSPACE/playos-shell/external/raylib"
else
    RAYLIB_SRC="$REPO_DIR/src/playos-shell/external/raylib"
fi
if [ -d "$WORKSPACE/playos-platform-api" ]; then
    API_SRC="$WORKSPACE/playos-platform-api"
else
    API_SRC="$REPO_DIR/src/playos-platform-api"
fi

mkdir -p "$DESKTOP/install/lib" "$DESKTOP/install/include"

if [ -d "$RAYLIB_SRC" ]; then
    RAYLIB_DESKTOP="$FRAMEWORK/desktop"
    mkdir -p "$RAYLIB_DESKTOP/lib" "$RAYLIB_DESKTOP/include"
    cmake -S "$RAYLIB_SRC" -B "$BUILD_D/raylib" \
        -DCMAKE_BUILD_TYPE=Release -DBUILD_EXAMPLES=OFF -DBUILD_SHARED_LIBS=ON \
        -DGLFW_BUILD_WAYLAND=ON -DGLFW_BUILD_X11=ON \
        > /dev/null
    cmake --build "$BUILD_D/raylib" -j"$(nproc 2>/dev/null || echo 4)" > /dev/null
    cp -a "$BUILD_D/raylib/raylib/libraylib.so"* "$RAYLIB_DESKTOP/lib/"
    cp "$RAYLIB_SRC/src/raylib.h" "$RAYLIB_DESKTOP/include/"
    for h in raymath.h rlgl.h; do
        [ -f "$RAYLIB_SRC/src/$h" ] && cp "$RAYLIB_SRC/src/$h" "$RAYLIB_DESKTOP/include/"
    done

    # GLFW drops its Wayland backend silently when a dependency is missing (on
    # Debian/Ubuntu that is usually libdecor-0-dev), which leaves the developer with
    # an X11-only desktop profile and no explanation. Check the built library rather
    # than the configure output, and say exactly what is wrong and how to fix it.
    WL_SYMS=$(nm -D "$RAYLIB_DESKTOP/lib/libraylib.so.6.0.0" 2>/dev/null | grep -c " wl_" || true)
    if [ "${WL_SYMS:-0}" -eq 0 ]; then
        echo "WARN: the desktop raylib has NO Wayland backend (X11 only)." >&2
        echo "WARN: GLFW needs libdecor-0, xkbcommon, wayland-protocols and" >&2
        echo "WARN: wayland-client to build it. On Debian/Ubuntu:" >&2
        echo "WARN:   apt install libdecor-0-dev libxkbcommon-dev wayland-protocols" >&2
        echo "WARN: A Wayland-only desktop cannot run the desktop profile until then." >&2
    else
        echo "==> Desktop raylib: Wayland + X11 backends ($WL_SYMS Wayland symbols)"
    fi
else
    echo "warning: no raylib source at $RAYLIB_SRC - desktop raylib framework incomplete" >&2
fi

if [ -d "$API_SRC" ]; then
    cmake -S "$API_SRC" -B "$BUILD_D/api" -DPLAYOS_BACKEND=stub \
        -DCMAKE_BUILD_TYPE=Release > /dev/null
    cmake --build "$BUILD_D/api" -j"$(nproc 2>/dev/null || echo 4)" > /dev/null
    cp -a "$BUILD_D/api/libplayos.so"* "$DESKTOP/install/lib/"
    cp -a "$API_SRC/include/playos" "$DESKTOP/install/include/"
else
    echo "warning: no platform-api source at $API_SRC - desktop profile incomplete" >&2
fi

# Host desktop pkg-config for libplayos (S129): the core sdk/pkgconfig/playos.pc
# uses SDK-relative lib/include paths; the same relative layout works under
# desktop/install/pkgconfig so CMake/Meson desktop builds can resolve `playos`.
mkdir -p "$DESKTOP/install/pkgconfig"
if [ -f "$SDK/pkgconfig/playos.pc" ]; then
    cp "$SDK/pkgconfig/playos.pc" "$DESKTOP/install/pkgconfig/playos.pc"
else
    fail "core pkgconfig/playos.pc missing; cannot export desktop playos.pc"
fi

# ── Host SDL3 desktop framework (S129) ────────────────────────────────────────
# Build SDL3 3.4.20 for the host from the pinned Buildroot source archive and
# build the host playos_sdl bridge. Layout mirrors raylib/desktop:
#   frameworks/sdl3/desktop/{include,lib,pkgconfig}
# The template/desktop build uses SDK-relative pkg-config with no host /usr paths.
SDL3_DESKTOP="$FRAMEWORK_SDL/desktop"
SDL3_DEV_VER="$(sed -n 's/^Version:[[:space:]]*//p' "$FRAMEWORK_SDL/pkgconfig/sdl3.pc" | head -1)"
[ -n "$SDL3_DEV_VER" ] || fail "cannot read SDL3 version from $FRAMEWORK_SDL/pkgconfig/sdl3.pc"
SDL3_HOST_TAR=""
for cand in \
    "$REPO_DIR/buildroot/dl/playos-sdl3/SDL3-${SDL3_DEV_VER}.tar.gz" \
    "$WORKSPACE/playos-refdistro/buildroot/dl/playos-sdl3/SDL3-${SDL3_DEV_VER}.tar.gz" \
    "$OUT/../dl/playos-sdl3/SDL3-${SDL3_DEV_VER}.tar.gz"; do
    if [ -f "$cand" ]; then SDL3_HOST_TAR="$cand"; break; fi
done
[ -n "$SDL3_HOST_TAR" ] \
    || fail "host SDL3 source archive missing: buildroot/dl/playos-sdl3/SDL3-${SDL3_DEV_VER}.tar.gz"
mkdir -p "$BUILD_D/sdl3-src" "$SDL3_DESKTOP/include" "$SDL3_DESKTOP/lib" \
         "$SDL3_DESKTOP/pkgconfig"
tar -xzf "$SDL3_HOST_TAR" -C "$BUILD_D/sdl3-src" \
    || fail "cannot extract host SDL3 source: $SDL3_HOST_TAR"
SDL3_SRC="$BUILD_D/sdl3-src/SDL3-${SDL3_DEV_VER}"
[ -f "$SDL3_SRC/CMakeLists.txt" ] || fail "host SDL3 source tree missing CMakeLists.txt"
SDL3_LOG="$BUILD_D/sdl3-host.log"
if ! cmake -S "$SDL3_SRC" -B "$BUILD_D/sdl3-host" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$SDL3_DESKTOP" \
        -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST_LIBRARY=OFF \
        -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF -DSDL_INSTALL_DOCS=OFF \
        -DSDL_RPATH=OFF -DSDL_DBUS=OFF -DSDL_IBUS=OFF -DSDL_VIVANTE=OFF \
        -DSDL_X11_XSCRNSAVER=OFF -DSDL_X11_XTEST=OFF \
        -DSDL_JACK=OFF -DSDL_SNDIO=OFF -DSDL_OSS=OFF \
        > "$SDL3_LOG" 2>&1 \
   || ! cmake --build "$BUILD_D/sdl3-host" \
        -j"$(nproc 2>/dev/null || echo 4)" >> "$SDL3_LOG" 2>&1 \
   || ! cmake --install "$BUILD_D/sdl3-host" >> "$SDL3_LOG" 2>&1; then
    tail -30 "$SDL3_LOG" >&2 || true
    fail "host SDL3 desktop framework build failed (log: $SDL3_LOG)"
fi
[ -f "$SDL3_DESKTOP/include/SDL3/SDL.h" ] \
    || fail "host SDL3 install missing include/SDL3/SDL.h"
[ -e "$SDL3_DESKTOP/lib/libSDL3.so.0" ] \
    || fail "host SDL3 install missing lib/libSDL3.so.0"
rm -rf "$SDL3_DESKTOP/lib/cmake" "$SDL3_DESKTOP/share" "$SDL3_DESKTOP/bin"
cat > "$SDL3_DESKTOP/pkgconfig/sdl3.pc" <<EOF
prefix=\${pcfiledir}/..
exec_prefix=\${prefix}
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: sdl3
Description: Simple DirectMedia Layer 3 (PlayOS host desktop framework)
Version: ${SDL3_DEV_VER}
Libs: -L\${libdir} -lSDL3
Libs.private: -pthread -lm
Cflags: -I\${includedir}
EOF
mkdir -p "$SDL3_DESKTOP/include/playos_sdl"
cp "$BRIDGE_SRC/include/playos_sdl/playos_sdl.h" \
   "$SDL3_DESKTOP/include/playos_sdl/playos_sdl.h"
HOST_CC="${CC:-cc}"
HOST_AR="${AR:-ar}"
command -v "$HOST_CC" >/dev/null 2>&1 || fail "host compiler missing: $HOST_CC"
command -v "$HOST_AR" >/dev/null 2>&1 || fail "host ar missing: $HOST_AR"
rm -f "$BUILD_D/playos_sdl_host.o" "$BUILD_D/playos_sdl_logic_host.o" \
      "$SDL3_DESKTOP/lib/libplayos_sdl.a"
"$HOST_CC" -fPIC -std=c99 -Wall -Wextra -Werror \
    -I"$DESKTOP/install/include" -I"$SDL3_DESKTOP/include" -I"$BRIDGE_SRC/src" \
    -c "$BRIDGE_SRC/src/playos_sdl.c" -o "$BUILD_D/playos_sdl_host.o" \
    || fail "host playos_sdl bridge compile failed"
"$HOST_CC" -fPIC -std=c99 -Wall -Wextra -Werror \
    -I"$BRIDGE_SRC/src" \
    -c "$BRIDGE_SRC/src/playos_sdl_logic.c" -o "$BUILD_D/playos_sdl_logic_host.o" \
    || fail "host playos_sdl logic compile failed"
"$HOST_AR" rcsD "$SDL3_DESKTOP/lib/libplayos_sdl.a" \
    "$BUILD_D/playos_sdl_host.o" "$BUILD_D/playos_sdl_logic_host.o" \
    || fail "host playos_sdl archive failed"
cat > "$SDL3_DESKTOP/pkgconfig/playos-sdl.pc" <<'EOF'
prefix=${pcfiledir}/..
exec_prefix=${prefix}
libdir=${prefix}/lib
includedir=${prefix}/include

Name: playos-sdl
Description: PlayOS SDL3 bridge (host desktop build)
Version: 0.1.0
Requires: sdl3 playos
Libs: -L${libdir} -lplayos_sdl
Cflags: -I${includedir}
EOF
PKG_CONFIG_LIBDIR="$SDL3_DESKTOP/pkgconfig:$DESKTOP/install/pkgconfig" \
PKG_CONFIG_PATH= PKG_CONFIG_SYSROOT_DIR= \
    pkg-config --exists sdl3 playos-sdl playos \
    || fail "pkg-config cannot resolve host desktop sdl3/playos-sdl/playos"
DESKTOP_SDL_LIBS=$(PKG_CONFIG_LIBDIR="$SDL3_DESKTOP/pkgconfig:$DESKTOP/install/pkgconfig" \
    PKG_CONFIG_PATH= PKG_CONFIG_SYSROOT_DIR= pkg-config --libs playos-sdl)
case "$DESKTOP_SDL_LIBS" in
    *"-lplayos_sdl"*"-lSDL3"*"-lplayos"*) ;;
    *) fail "desktop playos-sdl.pc link order is not -lplayos_sdl -lSDL3 -lplayos: $DESKTOP_SDL_LIBS" ;;
esac
echo "==> Desktop SDL3: host framework + playos_sdl bridge $(ls -l "$SDL3_DESKTOP/lib/libplayos_sdl.a" | awk '{print $5}') bytes"

# Drop the host desktop build tree: the exported artifacts live under
# desktop/install and frameworks/{raylib,sdl3}/desktop; .build contains host paths.
rm -rf "$BUILD_D"

echo "==> Core: $(ls "$SDK/include/playos" | wc -l | tr -d ' ') libplayos headers, $([ -f "$SDK/include/playos_perf.h" ] && echo 1 || echo 0) perf helper, $(ls "$SDK/lib" | wc -l | tr -d ' ') link inputs, $(ls "$SDK/pkgconfig" | wc -l | tr -d ' ') pkg-config files"
FW_LIST=""
if [ -d "$FRAMEWORK" ]; then FW_LIST="raylib"; fi
if [ -d "$FRAMEWORK_SDL" ]; then FW_LIST="${FW_LIST:+$FW_LIST, }sdl3"; fi
echo "==> Frameworks: ${FW_LIST:-none}"
echo "==> Desktop profile: $(ls "$DESKTOP/install/lib" 2>/dev/null | wc -l | tr -d ' ') libplayos file(s)"

# ── Host session payload (Sprint 135; opt-in) ──────────────────────────
# The desktop-hosted `playos session` runtime (host compositor/shell/overlay/
# session + host libplayos/raylib/LVGL). Built when the pinned host deps exist
# (scripts/build-host-deps.sh) AND workspace siblings are present, or when
# PLAYOS_EXPORT_SESSION=1 explicitly requests it; a release/dev CI runner without
# /opt/playos-deps or without the full workspace still produces a valid bundle.
SESSION_DEPS="${PLAYOS_DEPS_PREFIX:-/opt/playos-deps}"
SESSION_WORKSPACE="${PLAYOS_WORKSPACE:-$WORKSPACE}"
session_workspace_ready() {
    for d in playos-compositor playos-shell playos-init playos-runtime playos-platform-api; do
        [ -d "$SESSION_WORKSPACE/$d" ] || return 1
    done
    return 0
}
if [ "${PLAYOS_EXPORT_SESSION:-0}" = "1" ] || [ -d "$SESSION_DEPS/lib" ]; then
    if ! session_workspace_ready; then
        if [ "${PLAYOS_EXPORT_SESSION:-0}" = "1" ]; then
            fail "host session payload requested (PLAYOS_EXPORT_SESSION=1) but workspace siblings not found at $SESSION_WORKSPACE"
        fi
        echo "==> Host session payload skipped (workspace siblings not present at $SESSION_WORKSPACE; standalone bundle export or checkout the full workspace to include sdk/session)"
    else
        if [ ! -x "$SCRIPT_DIR/build-host-session.sh" ]; then
            fail "build-host-session.sh missing; cannot build the session payload"
        fi
        echo "==> Building host session payload (sdk/session)"
        PLAYOS_WORKSPACE="$SESSION_WORKSPACE" \
        PLAYOS_SDK="$SDK" PLAYOS_DEPS_PREFIX="$SESSION_DEPS" \
            "$SCRIPT_DIR/build-host-session.sh" >/dev/null \
            || fail "host session payload build failed (run scripts/build-host-session.sh to see why)"
        echo "==> Session payload: $(ls "$SDK/session/bin" 2>/dev/null | wc -l | tr -d ' ') binaries, $(du -sh "$SDK/session" | awk '{print $1}')"
    fi
else
    echo "==> Host session payload skipped (no $SESSION_DEPS; run scripts/build-host-deps.sh or set PLAYOS_EXPORT_SESSION=1)"
fi

echo "==> SDK ready at $SDK"
ls "$SDK/include/playos" | wc -l | xargs echo "    headers:"
ls "$SDK/lib" | sed 's/^/    /'
du -sh "$SDK/toolchain" 2>/dev/null | sed 's/^/    toolchain: /'
