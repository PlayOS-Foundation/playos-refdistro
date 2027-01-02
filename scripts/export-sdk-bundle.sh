#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# export-sdk-bundle.sh — build a self-contained, deterministic PlayOS SDK bundle
#
# Usage:
#   scripts/export-sdk-bundle.sh [options]
#
# Options:
#   --target NAME          Buildroot output under output/<NAME> (default: ally-production)
#   --out DIR              Output directory (default: <repo>/output/release)
#   --version V            Bundle version (required only when build-info says dev/empty;
#                          must match a concrete build-info PLAYOS_VERSION)
#   --tools-dir DIR        playos-tools checkout (default: sibling ../playos-tools,
#                          then PLAYOS_TOOLS_DIR)
#   --samples-dir DIR      playos-samples checkout (default: sibling ../playos-samples,
#                          then <repo>/src/playos-samples)
#   --refdistro-commit SHA Override the recorded playos-refdistro commit (default git HEAD)
#   --work-dir DIR         Staging workspace (default: mktemp -d; removed unless --keep-stage)
#   --skip-verify          Skip the extraction verification (debug only; not for releases)
#   --keep-stage           Keep the staging workspace
#
# Output: <out>/playos-sdk-<version>-linux-x86_64.tar.xz and .sha256.
# See playos-spec/src/sprints/Sprint-92.md and playos-tools/docs/quickstart.md.
set -euo pipefail
shopt -s nullglob

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
WORKSPACE="$(cd "$REPO_DIR/.." && pwd)"

TARGET="ally-production"
OUT_ARG=""
VERSION_OVERRIDE=""
TOOLS_DIR="${PLAYOS_TOOLS_DIR:-}"
SAMPLES_DIR="${PLAYOS_SAMPLES_DIR:-}"
REFDISTRO_COMMIT=""
WORK_DIR_ARG=""
KEEP_STAGE=0
SKIP_VERIFY=0

fail() { echo "ERROR: $*" >&2; exit 1; }
usage() { sed -n '2,25p' "$0" | sed 's/^# \{0,1\}//'; }

while [ "$#" -gt 0 ]; do
    case "$1" in
        --target) [ "$#" -ge 2 ] || fail "--target needs a value"; TARGET="$2"; shift 2 ;;
        --out) [ "$#" -ge 2 ] || fail "--out needs a value"; OUT_ARG="$2"; shift 2 ;;
        --version) [ "$#" -ge 2 ] || fail "--version needs a value"; VERSION_OVERRIDE="$2"; shift 2 ;;
        --tools-dir) [ "$#" -ge 2 ] || fail "--tools-dir needs a value"; TOOLS_DIR="$2"; shift 2 ;;
        --samples-dir) [ "$#" -ge 2 ] || fail "--samples-dir needs a value"; SAMPLES_DIR="$2"; shift 2 ;;
        --refdistro-commit) [ "$#" -ge 2 ] || fail "--refdistro-commit needs a value"; REFDISTRO_COMMIT="$2"; shift 2 ;;
        --work-dir) [ "$#" -ge 2 ] || fail "--work-dir needs a value"; WORK_DIR_ARG="$2"; shift 2 ;;
        --skip-verify) SKIP_VERIFY=1; shift ;;
        --keep-stage) KEEP_STAGE=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) fail "unknown argument: $1 (try --help)" ;;
    esac
done

for tool in tar xz sha256sum python3 git; do
    command -v "$tool" >/dev/null 2>&1 || fail "required tool not found on PATH: $tool"
done
tar --version 2>/dev/null | grep -q 'GNU tar' || fail "GNU tar is required (tar --sort/--mtime/--format)"

lock_value() {
    sed -n "s/^$1=\([^#[:space:]]*\).*/\1/p" "$REPO_DIR/versions.lock" | head -1
}

OUT_DIR="$REPO_DIR/output/$TARGET"
[ -d "$OUT_DIR" ] || fail "buildroot output not found: $OUT_DIR (build the target first)"
BUILD_INFO="$OUT_DIR/target/etc/playos/build-info"
[ -f "$BUILD_INFO" ] || fail "build-info missing: $BUILD_INFO (build the image with PLAYOS_RELEASE_VERSION set)"

bi_value() { sed -n "s/^$1=//p" "$BUILD_INFO" | head -1; }
BI_VERSION="$(bi_value PLAYOS_VERSION)"
CHANNEL="$(bi_value PLAYOS_CHANNEL)"
KERNEL_VERSION="$(bi_value PLAYOS_KERNEL)"

# Version identity: concrete version required; --version only fills dev/empty or must match.
if [ -n "$VERSION_OVERRIDE" ]; then
    [[ "$VERSION_OVERRIDE" =~ ^[0-9A-Za-z][0-9A-Za-z._+-]{0,63}$ ]] \
        || fail "invalid --version value: $VERSION_OVERRIDE"
fi
if [ -z "$BI_VERSION" ] || [ "$BI_VERSION" = "dev" ]; then
    [ -n "$VERSION_OVERRIDE" ] \
        || fail "build-info PLAYOS_VERSION is '$BI_VERSION'; pass --version V or build with PLAYOS_RELEASE_VERSION=<tag>"
    VERSION="$VERSION_OVERRIDE"
else
    [[ "$BI_VERSION" =~ ^[0-9A-Za-z][0-9A-Za-z._+-]{0,63}$ ]] \
        || fail "invalid build-info PLAYOS_VERSION: $BI_VERSION"
    if [ -n "$VERSION_OVERRIDE" ] && [ "$VERSION_OVERRIDE" != "$BI_VERSION" ]; then
        fail "--version $VERSION_OVERRIDE does not match build-info PLAYOS_VERSION $BI_VERSION"
    fi
    VERSION="$BI_VERSION"
fi
case "$CHANNEL" in
    dev|prod) ;;
    *) fail "invalid build-info PLAYOS_CHANNEL: '${CHANNEL:-}' (expected dev or prod)" ;;
esac
LOCK_KERNEL="$(lock_value LINUX_VERSION)"
[ -n "$KERNEL_VERSION" ] || fail "build-info PLAYOS_KERNEL is empty"
[ "$KERNEL_VERSION" = "$LOCK_KERNEL" ] \
    || fail "build-info kernel $KERNEL_VERSION does not match versions.lock LINUX_VERSION $LOCK_KERNEL"

# Mesa version from the Buildroot build tree (build-info has no Mesa field).
MESA_DIRS=("$OUT_DIR"/build/mesa3d-*)
[ "${#MESA_DIRS[@]}" -eq 1 ] \
    || fail "expected exactly one $OUT_DIR/build/mesa3d-* directory; found ${#MESA_DIRS[@]}"
MESA_VERSION="$(basename "${MESA_DIRS[0]}")"
MESA_VERSION="${MESA_VERSION#mesa3d-}"
[ -n "$MESA_VERSION" ] || fail "could not derive mesa_version"

# Pins / source commits.
declare -A COMMITS=(
    [buildroot]="$(lock_value BUILDROOT_COMMIT)"
    [spec]="$(lock_value PLAYOS_SPEC_COMMIT)"
    [platform_api]="$(lock_value PLAYOS_PLATFORM_API_COMMIT)"
    [runtime]="$(lock_value PLAYOS_RUNTIME_COMMIT)"
    [init]="$(lock_value PLAYOS_INIT_COMMIT)"
    [compositor]="$(lock_value PLAYOS_COMPOSITOR_COMMIT)"
    [shell]="$(lock_value PLAYOS_SHELL_COMMIT)"
    [samples]="$(lock_value PLAYOS_SAMPLES_COMMIT)"
    [reference_devices]="$(lock_value PLAYOS_REFERENCE_DEVICES_COMMIT)"
    [cloud]="$(lock_value PLAYOS_CLOUD_COMMIT)"
    [raylib]="$(lock_value RAYLIB_COMMIT)"
    [playos_tools]="$(lock_value PLAYOS_TOOLS_COMMIT)"
)
for key in buildroot spec platform_api runtime init compositor shell samples \
           reference_devices cloud raylib playos_tools; do
    value="${COMMITS[$key]:-}"
    [[ "$value" =~ ^[0-9a-f]{40}$ ]] \
        || fail "versions.lock pin for source_commits.$key is missing or not 40-hex: '$value'"
done
if [ -n "$REFDISTRO_COMMIT" ]; then
    REFDISTRO_COMMIT="$(printf '%s' "$REFDISTRO_COMMIT" | tr 'A-F' 'a-f')"
    [[ "$REFDISTRO_COMMIT" =~ ^[0-9a-f]{40}$ ]] \
        || fail "--refdistro-commit must be a 40-char SHA"
else
    REFDISTRO_COMMIT="$(git -C "$REPO_DIR" rev-parse HEAD 2>/dev/null || true)"
    [[ "$REFDISTRO_COMMIT" =~ ^[0-9a-f]{40}$ ]] \
        || fail "cannot determine playos-refdistro commit (pass --refdistro-commit)"
fi
COMMITS[refdistro]="$REFDISTRO_COMMIT"
COMMITS_JSON="$(python3 - "$(for k in "${!COMMITS[@]}"; do printf '%s=%s\n' "$k" "${COMMITS[$k]}"; done)" <<'PY'
import json, sys
pairs = [line.split("=", 1) for line in sys.argv[1].splitlines() if line]
print(json.dumps(dict(pairs), sort_keys=True, separators=(",", ":")))
PY
)"

# Tools / samples directories.
if [ -z "$TOOLS_DIR" ]; then
    if [ -d "$WORKSPACE/playos-tools" ]; then
        TOOLS_DIR="$WORKSPACE/playos-tools"
    elif [ -d "$REPO_DIR/.playos-tools" ]; then
        TOOLS_DIR="$REPO_DIR/.playos-tools"
    else
        fail "playos-tools checkout not found (pass --tools-dir or set PLAYOS_TOOLS_DIR)"
    fi
fi
TOOLS_DIR="$(cd "$TOOLS_DIR" && pwd)"
for f in sdk/bin/playos sdk/py/playos_cli/cli.py sdk/scripts/build-device.sh \
         sdk/pkgconfig/playos.pc \
         sdk/cmake/playos-toolchain.cmake sdk/meson/playos-cross.ini.in \
         sdk/frameworks-src/cglm/LICENSE sdk/perf/playos_perf.h \
         sdk/tests/cpp_headers.cpp \
         templates/gl-wsi/manifest.json templates/raylib-2d-starter/manifest.json \
         templates/raylib-recipe/manifest.json \
         docs/sdk.md docs/quickstart.md \
         docs/THIRD_PARTY_NOTICES.md; do
    [ -f "$TOOLS_DIR/$f" ] || fail "playos-tools file missing: $TOOLS_DIR/$f"
done
if [ -d "$TOOLS_DIR/.git" ]; then
    tools_head="$(git -C "$TOOLS_DIR" rev-parse HEAD 2>/dev/null || true)"
    if [ "$tools_head" != "${COMMITS[playos_tools]}" ]; then
        echo "WARN: playos-tools HEAD ($tools_head) differs from PLAYOS_TOOLS_COMMIT (${COMMITS[playos_tools]})" >&2
    fi
fi
if [ -z "$SAMPLES_DIR" ]; then
    if [ -d "$WORKSPACE/playos-samples" ]; then
        SAMPLES_DIR="$WORKSPACE/playos-samples"
    elif [ -d "$REPO_DIR/src/playos-samples" ]; then
        SAMPLES_DIR="$REPO_DIR/src/playos-samples"
    else
        fail "playos-samples checkout not found (pass --samples-dir or set PLAYOS_SAMPLES_DIR)"
    fi
fi
SAMPLES_DIR="$(cd "$SAMPLES_DIR" && pwd)"
for s in sdk-reference gl-wsi-demo vulkan-wsi-demo; do
    [ -d "$SAMPLES_DIR/$s" ] || fail "smoke sample missing: $SAMPLES_DIR/$s"
done

# License sources (required).
RAYLIB_LICENSE=""
for cand in \
    "$WORKSPACE/playos-shell/external/raylib/LICENSE" \
    "$REPO_DIR/src/playos-shell/external/raylib/LICENSE" \
    "$OUT_DIR"/build/playos-raylib-*/LICENSE \
    "$OUT_DIR"/build/playos-raylib-*/LICENSE.txt; do
    if [ -f "$cand" ]; then RAYLIB_LICENSE="$cand"; break; fi
done
[ -n "$RAYLIB_LICENSE" ] || fail "raylib LICENSE not found (need playos-shell source or build tree)"
CGLM_LICENSE="$TOOLS_DIR/sdk/frameworks-src/cglm/LICENSE"
[ -f "$CGLM_LICENSE" ] || fail "cglm LICENSE missing: $CGLM_LICENSE"
SDL3_LICENSE=""
for cand in "$OUT_DIR"/build/playos-sdl3-*/LICENSE.txt \
            "$OUT_DIR"/build/playos-sdl3-*/LICENSE*; do
    if [ -f "$cand" ]; then SDL3_LICENSE="$cand"; break; fi
done
[ -n "$SDL3_LICENSE" ] || fail "SDL3 LICENSE not found under $OUT_DIR/build/playos-sdl3-*"

OUTPUT_DIR="${OUT_ARG:-$REPO_DIR/output/release}"
if [ "${OUTPUT_DIR#/}" = "$OUTPUT_DIR" ]; then
    OUTPUT_DIR="$REPO_DIR/$OUTPUT_DIR"
fi
mkdir -p "$OUTPUT_DIR"

# Work/staging directories.
if [ -n "$WORK_DIR_ARG" ]; then
    WORK_ROOT="$WORK_DIR_ARG"
    mkdir -p "$WORK_ROOT"
else
    WORK_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/playos-sdk-bundle.XXXXXX")"
fi
cleanup() {
    if [ "$KEEP_STAGE" -eq 0 ] && [ -z "$WORK_DIR_ARG" ]; then
        rm -rf "$WORK_ROOT"
    fi
}
trap cleanup EXIT

TOP="playos-sdk-${VERSION}-linux-x86_64"
STAGE="$WORK_ROOT/$TOP"
ARCHIVE="$OUTPUT_DIR/$TOP.tar.xz"
rm -rf "$STAGE"
mkdir -p "$STAGE/sdk/pkgconfig" "$STAGE/templates" "$STAGE/docs" "$STAGE/samples"

echo "==> Staging committed SDK scaffolding from $TOOLS_DIR"
for d in bin py scripts cmake meson frameworks-src perf; do
    cp -a "$TOOLS_DIR/sdk/$d" "$STAGE/sdk/"
done
cp "$TOOLS_DIR/sdk/pkgconfig/playos.pc" "$STAGE/sdk/pkgconfig/playos.pc"
mkdir -p "$STAGE/sdk/tests"
cp "$TOOLS_DIR/sdk/tests/cpp_headers.cpp" "$STAGE/sdk/tests/cpp_headers.cpp"
find "$STAGE/sdk" -type d -name '__pycache__' -prune -exec rm -rf {} + 2>/dev/null || true
find "$STAGE/sdk" -type f \( -name '*.pyc' -o -name '*.pyo' \) -delete 2>/dev/null || true

mkdir -p "$STAGE/templates"
# Copy canonical templates without local profile build directories.
( cd "$TOOLS_DIR/templates" && tar --exclude='*/build-*' --exclude='*/build' \
    --exclude='*/__pycache__' -cf - . ) | ( cd "$STAGE/templates" && tar -xf - )
cp "$TOOLS_DIR"/docs/*.md "$STAGE/docs/"
cp "$TOOLS_DIR/LICENSE" "$STAGE/LICENSE"
cp "$TOOLS_DIR/NOTICE" "$STAGE/NOTICE"
mkdir -p "$STAGE/docs/licenses/PlayOS"
cp "$TOOLS_DIR/LICENSE" "$STAGE/docs/licenses/PlayOS/LICENSE"
cp "$TOOLS_DIR/NOTICE" "$STAGE/docs/licenses/PlayOS/NOTICE"
cp "$TOOLS_DIR/docs/THIRD_PARTY_NOTICES.md" "$STAGE/docs/licenses/PlayOS/THIRD_PARTY_NOTICES.md"
mkdir -p "$STAGE/docs/licenses/raylib" "$STAGE/docs/licenses/cglm" \
         "$STAGE/docs/licenses/SDL3"
cp "$RAYLIB_LICENSE" "$STAGE/docs/licenses/raylib/LICENSE"
cp "$CGLM_LICENSE" "$STAGE/docs/licenses/cglm/LICENSE"
cp "$SDL3_LICENSE" "$STAGE/docs/licenses/SDL3/LICENSE.txt"
# Best-effort closure license collection from Buildroot build trees.
for spec in "freetype:freetype-*" "libpng:libpng-*" "libwebp:libwebp-*" \
            "zstd:zstd-*" "opus:opus-*" "ogg:libogg-*" "zlib:zlib-*"; do
    comp="${spec%%:*}"; pat="${spec#*:}"
    matches=("$OUT_DIR"/build/$pat)
    if [ "${#matches[@]}" -gt 0 ]; then
        lic="$(find "${matches[0]}" -maxdepth 2 \
            \( -name 'LICENSE*' -o -name 'COPYING*' \) -type f 2>/dev/null \
            | sort | head -1 || true)"
        if [ -n "$lic" ]; then
            mkdir -p "$STAGE/docs/licenses/$comp"
            cp "$lic" "$STAGE/docs/licenses/$comp/$(basename "$lic")"
        fi
    fi
done
for s in sdk-reference gl-wsi-demo vulkan-wsi-demo; do
    cp -a "$SAMPLES_DIR/$s" "$STAGE/samples/$s"
done
find "$STAGE/samples" -type d \( -name '__pycache__' -o -name '.git' \) \
    -prune -exec rm -rf {} + 2>/dev/null || true
find "$STAGE/samples" -type f \( -name '*.pyc' -o -name '*.pyo' \) \
    -delete 2>/dev/null || true

echo "==> Exporting SDK payload from $OUT_DIR (this rebuilds the host desktop shim/raylib)"
if ! sh "$SCRIPT_DIR/export-sdk.sh" "$OUT_DIR" "$STAGE" \
        > "$WORK_ROOT/export-sdk.log" 2>&1; then
    tail -40 "$WORK_ROOT/export-sdk.log" >&2 || true
    fail "export-sdk.sh failed (log: $WORK_ROOT/export-sdk.log)"
fi
grep -E '^(==>|warning:)' "$WORK_ROOT/export-sdk.log" | tail -10 || true

echo "==> Sanitizing/relocating staged payload"
python3 - "$STAGE" "$OUT_DIR" "$WORKSPACE" "${HOME:-}" "$WORK_ROOT" "$STAGE" <<'PY'
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

stage = Path(sys.argv[1])
out_dir = Path(sys.argv[2]).resolve()
workspace = Path(sys.argv[3]).resolve()
home = Path(sys.argv[4]).resolve() if sys.argv[4] else None
extra_prefixes = [Path(a).resolve() for a in sys.argv[5:] if a]


def rm(path):
    try:
        if path.is_symlink() or path.is_file():
            path.unlink()
        elif path.is_dir():
            shutil.rmtree(path)
    except FileNotFoundError:
        pass


# 1. Drop build trees/caches.
for p in list(stage.rglob("*")):
    if p.is_symlink():
        continue
    if p.is_dir() and p.name in (".build", "__pycache__", ".git", "CMakeFiles",
                                 "CMakeFiles.dir"):
        shutil.rmtree(p, ignore_errors=True)
for p in list(stage.rglob("*.pyc")):
    try:
        p.unlink()
    except OSError:
        pass

# 2. Prune the toolchain sysroot to compiler-needed headers/libs/crt.
sysroot = stage / "sdk" / "toolchain" / "x86_64-buildroot-linux-musl" / "sysroot"
if sysroot.is_dir():
    for top in ("bin", "sbin", "usr/bin", "usr/sbin", "usr/libexec", "usr/share",
                "usr/lib64", "etc", "var", "run", "tmp", "root", "opt", "proc",
                "sys", "dev", "home", "boot", "media", "mnt", "srv"):
        rm(sysroot / top)
    for libdir_name in ("usr/lib", "lib"):
        libdir = sysroot / libdir_name
        if not libdir.is_dir():
            continue
        for ent in list(libdir.iterdir()):
            if ent.is_symlink():
                continue
            if ent.is_dir():
                shutil.rmtree(ent, ignore_errors=True)
            elif ent.name.endswith((".la", ".pc")):
                try:
                    ent.unlink()
                except OSError:
                    pass

# 3. Strip debug info from ELF objects and archives under the toolchain
#    (removes DWARF build paths and shrinks the bundle).
strip_bin = None
for cand in (
        out_dir / "host" / "bin" / "x86_64-buildroot-linux-musl-strip",
        out_dir / "host" / "bin" / "strip"):
    if cand.is_file():
        strip_bin = str(cand)
        break
if strip_bin is None:
    strip_bin = shutil.which("strip")

elfs = []
for p in (stage / "sdk" / "toolchain").rglob("*"):
    if p.is_symlink() or not p.is_file():
        continue
    try:
        with open(p, "rb") as f:
            magic = f.read(8)
    except OSError:
        continue
    if magic[:4] == b"\x7fELF":
        elfs.append(p)
# Static archives (.a) are deliberately not stripped: GNU strip rewrites archive
# member timestamps with the current time, breaking deterministic bundles. Archives
# are handled by the in-place same-length path scrub below instead.
strip_count = 0
if strip_bin:
    for i in range(0, len(elfs), 80):
        chunk = elfs[i:i + 80]
        res = subprocess.run([strip_bin, "--strip-debug"] + [str(x) for x in chunk],
                             stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL)
        if res.returncode == 0:
            strip_count += len(chunk)

# 4. Rewrite/neutralize host build paths (text and binaries).
prefixes = []
for candidate in (
        out_dir / "host" / "x86_64-buildroot-linux-musl",
        out_dir / "host",
        out_dir,
        workspace,
        home,
        *extra_prefixes):
    if candidate is None:
        continue
    s = str(candidate).rstrip("/")
    if s.startswith("/") and len(s) >= 4:
        prefixes.append(s)
prefixes = sorted(set(prefixes), key=len, reverse=True)
pref_bytes = [(p.encode(), p) for p in prefixes]
rewritten_files = 0
rewritten_binary = 0
for p in list(stage.rglob("*")):
    if p.is_symlink() or not p.is_file():
        continue
    try:
        data = p.read_bytes()
    except OSError:
        continue
    if not any(pb in data for pb, _ in pref_bytes):
        continue
    is_binary = data[:4] == b"\x7fELF" or data[:8] == b"!<arch>\n"
    if is_binary:
        rewritten_binary += 1
        for pb, text in pref_bytes:
            if pb in data:
                repl = b"/usr" + b"/" * max(0, len(pb) - 4)
                data = data.replace(pb, repl[:len(pb)])
    else:
        for pb, text in pref_bytes:
            if pb in data:
                data = data.replace(pb, b"/usr")
    try:
        mode = p.stat().st_mode
        p.write_bytes(data)
        os.chmod(p, mode)
        rewritten_files += 1
    except OSError:
        pass

# 5. Scan for remaining host paths, absolute symlinks, secret/cache artifacts.
leaks = []
# Require an actual PEM key body (not library parser header constants in ELF strings).
secret_pat = re.compile(
    rb"-----BEGIN [A-Z ]*PRIVATE KEY-----[\r\n]+[A-Za-z0-9+/=]{32,}")
# Only build-host prefixes/user HOME are forbidden; upstream headers legitimately
# contain example paths such as /home/bob or /proc/PID/root in comments.
checks = [(p.encode(), f"build prefix {p}") for p in prefixes]

for p in stage.rglob("*"):
    if p.is_symlink():
        target = os.readlink(str(p))
        if target.startswith("/"):
            leaks.append(f"{p.relative_to(stage)}: absolute symlink -> {target}")
        continue
    if not p.is_file():
        continue
    rel = p.relative_to(stage).as_posix()
    name = p.name
    if name in ("manifest-key.sec", "store.key.sec", "dev-key.sec", "id_rsa",
                "id_ed25519") or rel.endswith(".pyc"):
        leaks.append(f"{rel}: forbidden file")
        continue
    try:
        data = p.read_bytes()
    except OSError as exc:
        leaks.append(f"{rel}: unreadable ({exc})")
        continue
    if secret_pat.search(data):
        leaks.append(f"{rel}: private key material")
    for needle, label in checks:
        if needle and needle in data:
            leaks.append(f"{rel}: {label}")
            break

if leaks:
    print("sanitize FAILURES:", file=sys.stderr)
    for item in leaks[:40]:
        print(f"  - {item}", file=sys.stderr)
    if len(leaks) > 40:
        print(f"  ... and {len(leaks) - 40} more", file=sys.stderr)
    sys.exit(1)

# 6. Normalize permissions/modes for deterministic tar output.
for dirpath, dirnames, filenames in os.walk(stage):
    os.chmod(dirpath, 0o755)
    for name in filenames:
        p = Path(dirpath) / name
        if p.is_symlink():
            continue
        try:
            mode = p.stat().st_mode
            os.chmod(p, 0o755 if (mode & 0o111) else 0o644)
        except OSError:
            pass

print(f"sanitize: pruned sysroot; rewrote {rewritten_files} files "
      f"({rewritten_binary} binary); stripped {strip_count} ELF/archive files; "
      f"path/secret scan clean")
PY

echo "==> Writing sdk-manifest.json and checksums.sha256"
python3 - "$STAGE" "$VERSION" "$CHANNEL" "$KERNEL_VERSION" "$MESA_VERSION" \
         "$COMMITS_JSON" <<'PY'
import hashlib
import json
import os
import re
import sys
from pathlib import Path

stage = Path(sys.argv[1])
version, channel, kernel, mesa = sys.argv[2:6]
commits = json.loads(sys.argv[6])

def fail(msg):
    raise SystemExit(f"ERROR: {msg}")

def read_text(rel):
    p = stage / rel
    try:
        return p.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        fail(f"missing {rel}: {exc}")

hdr = read_text("sdk/include/playos/playos.h")
m = re.search(r"^\s*#define\s+PLAYOS_API_VERSION\s+(\d+)", hdr, re.M)
m2 = re.search(r"^\s*#define\s+PLAYOS_API_VERSION_MINOR\s+(\d+)", hdr, re.M)
if not m or not m2:
    fail("cannot parse PLAYOS_API_VERSION[_MINOR] from sdk/include/playos/playos.h")
api, api_minor = int(m.group(1)), int(m2.group(1))

def pc_version(rel):
    text = read_text(rel)
    mm = re.search(r"^Version:\s*(\S+)", text, re.M)
    if not mm:
        fail(f"cannot parse Version from {rel}")
    return mm.group(1)

libver = pc_version("sdk/pkgconfig/playos.pc")
raylib_ver = pc_version("sdk/frameworks/raylib/pkgconfig/raylib-playos.pc")
sdl3_ver = pc_version("sdk/frameworks/sdl3/pkgconfig/sdl3.pc")
cglm_ver = pc_version("sdk/frameworks/sdl3/pkgconfig/cglm.pc")
frameworks = [name for name in ("raylib", "sdl3")
              if (stage / "sdk" / "frameworks" / name).is_dir()]
if frameworks != ["raylib", "sdl3"]:
    fail(f"expected raylib+sdl3 frameworks in stage, got {frameworks}")
canonical_templates = ["gl-wsi", "raylib-game", "raylib-2d-starter",
                       "raylib-recipe", "cpp-game", "sdl3-game", "vulkan-wsi",
                       "rust-game", "zig-game"]
for t in canonical_templates:
    if not (stage / "templates" / t).is_dir():
        fail(f"canonical template missing from stage: {t}")
templates = canonical_templates

def canonical_json(obj):
    return json.dumps(obj, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False).encode("utf-8")

def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()

def regular_files():
    out = []
    for dirpath, dirnames, filenames in os.walk(stage, followlinks=False):
        dirnames.sort()
        for name in sorted(filenames):
            p = Path(dirpath) / name
            if p.is_symlink() or not p.is_file():
                continue
            rel = p.relative_to(stage).as_posix()
            if rel == "checksums.sha256":
                continue
            out.append((rel, p))
    out.sort(key=lambda item: item[0].encode("utf-8"))
    return out

manifest = {
    "schema_version": 1,
    "sdk_version": version,
    "image_version": version,
    "image_channel": channel,
    "playos_api_version": api,
    "playos_api_version_minor": api_minor,
    "libplayos_version": libver,
    "platform": "linux-x86_64",
    "architecture": "x86_64",
    "kernel_version": kernel,
    "mesa_version": mesa,
    "raylib_version": raylib_ver,
    "sdl3_version": sdl3_ver,
    "cglm_version": cglm_ver,
    "frameworks": frameworks,
    "templates": templates,
    "source_commits": commits,
    "inventory": {"file_count": 1, "total_bytes": 1,
                  "checksums_file": "checksums.sha256"},
}
manifest_path = stage / "sdk-manifest.json"
for _ in range(10):
    manifest_path.write_bytes(canonical_json(manifest))
    files = regular_files()
    count = len(files)
    total = sum(p.stat().st_size for _, p in files)
    if (manifest["inventory"]["file_count"] == count
            and manifest["inventory"]["total_bytes"] == total):
        break
    manifest["inventory"]["file_count"] = count
    manifest["inventory"]["total_bytes"] = total
else:
    fail("inventory did not converge")
manifest_path.write_bytes(canonical_json(manifest))
os.chmod(manifest_path, 0o644)

files = regular_files()
lines = [f"{sha256_file(p)}  {rel}" for rel, p in files]
checksums_path = stage / "checksums.sha256"
checksums_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
os.chmod(checksums_path, 0o644)

print(f"manifest: sdk {version} channel {channel} api {api}.{api_minor} "
      f"libplayos {libver} raylib {raylib_ver} sdl3 {sdl3_ver} cglm {cglm_ver} "
      f"mesa {mesa} kernel {kernel}")
print(f"inventory: {manifest['inventory']['file_count']} files, "
      f"{manifest['inventory']['total_bytes']} bytes; checksums {len(lines)} lines")
PY

echo "==> Writing deterministic archive"
TMP_ARCHIVE="$ARCHIVE.tmp.$$"
(
    cd "$WORK_ROOT"
    tar --format=gnu --sort=name --mtime='@0' --owner=0 --group=0 \
        --numeric-owner -cf - "$TOP"
) | xz -T1 -6 --check=crc64 > "$TMP_ARCHIVE"
mv "$TMP_ARCHIVE" "$ARCHIVE"
(
    cd "$OUTPUT_DIR"
    sha256sum "$(basename "$ARCHIVE")" > "$(basename "$ARCHIVE").sha256"
)
ARCHIVE_SHA="$(awk '{print $1}' "$OUTPUT_DIR/$(basename "$ARCHIVE").sha256")"

if [ "$SKIP_VERIFY" -eq 0 ]; then
    echo "==> Verifying extracted bundle in a clean environment"
    EXTRACT="$WORK_ROOT/verify-extract"
    VHOME="$WORK_ROOT/verify-home"
    VLOGS="$WORK_ROOT/verify-logs"
    rm -rf "$EXTRACT" "$VHOME" "$VLOGS"
    mkdir -p "$EXTRACT" "$VHOME" "$VLOGS"
    tar -C "$EXTRACT" -xf "$ARCHIVE"
    VB="$EXTRACT/$TOP"
    VSDK="$VB/sdk"
    [ -x "$VSDK/bin/playos" ] || fail "extracted playos CLI missing: $VSDK/bin/playos"

    run_verify() {
        local log="$VLOGS/$1"; shift
        if ! env -i PATH="$PATH" HOME="$VHOME" PLAYOS_SDK="$VSDK" PYTHONDONTWRITEBYTECODE=1 "$@" \
                > "$log" 2>&1; then
            echo "verify FAILED: $*" >&2
            tail -40 "$log" >&2 || true
            fail "bundle verification failed (logs: $VLOGS)"
        fi
    }

    run_verify doctor.json "$VSDK/bin/playos" doctor --verify-checksums --json
    python3 - "$VLOGS/doctor.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
if not d.get("ok"):
    raise SystemExit("doctor not ok: " + json.dumps(d))
print("  doctor: ok (manifest + checksums + host tools)")
PY
    run_verify info.json "$VSDK/bin/playos" sdk info --json
    python3 - "$VLOGS/info.json" "$VERSION" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
m = d.get("manifest") or {}
if not d.get("manifest_valid") or m.get("sdk_version") != sys.argv[2]:
    raise SystemExit("sdk info manifest mismatch: " + json.dumps(d))
if not str(d.get("manifest_path", "")).endswith("sdk-manifest.json"):
    raise SystemExit("sdk info manifest_path wrong: " + json.dumps(d))
print(f"  sdk info: manifest {m.get('sdk_version')} channel {m.get('image_channel')}")
PY
    run_verify templates.json "$VSDK/bin/playos" templates list --json
    PROJ="$WORK_ROOT/verify-project"
    rm -rf "$PROJ"
    run_verify new.json "$VSDK/bin/playos" new raylib-game "$PROJ" \
        --id com.example.verify --name "Verify" --json
    run_verify validate.json "$VSDK/bin/playos" validate "$PROJ" --json
    run_verify build-device.json "$VSDK/bin/playos" build "$PROJ" \
        --profile device --json
    run_verify build-desktop.json "$VSDK/bin/playos" build "$PROJ" \
        --profile desktop --json
    echo "  new/validate/build device+desktop: ok"
    run_verify validate-templates.log "$VSDK/scripts/validate-templates.sh"
    tail -1 "$VLOGS/validate-templates.log" | sed 's/^/  /'
    run_verify smoke.log "$VSDK/scripts/smoke.sh"
    tail -1 "$VLOGS/smoke.log" | sed 's/^/  /'
    echo "  validate-templates.sh + smoke.sh: ok"
else
    echo "WARN: --skip-verify set; extraction verification was NOT run" >&2
fi

echo "==> SDK bundle ready"
echo "    archive: $ARCHIVE"
echo "    sha256:  $ARCHIVE_SHA"
echo "    layout:  $TOP/{sdk,templates,docs,samples,sdk-manifest.json,checksums.sha256}"
if [ "$KEEP_STAGE" -eq 1 ] || [ -n "$WORK_DIR_ARG" ]; then
    echo "    work:    $WORK_ROOT"
fi
