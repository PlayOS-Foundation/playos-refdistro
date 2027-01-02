#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# sdk-bundle-smoke.sh — exported-SDK smoke for a standalone PlayOS SDK bundle (Sprint 122).
#
# Usage:
#   scripts/sdk-bundle-smoke.sh <playos-sdk-*.tar.xz | bundle-dir> [work-dir] [--key SEC]
#
# Verifies the bundle the way a game developer's CI would: doctor --verify-checksums,
# sdk info, playos check on a template, smoke.sh, playos test --report on sdk-reference,
# and a clean pkg package/verify round-trip. Writes JSON artifacts under <work>/out and
# prints the SDK version. No device, display or network is required.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_DIR=$(cd "$SCRIPT_DIR/.." && pwd)
INPUT=""
WORK=""
KEY="$REPO_DIR/keys/dev/manifest-key.sec"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --key)
            [ "$#" -ge 2 ] || { echo "error: --key needs a value" >&2; exit 2; }
            KEY="$2"; shift 2 ;;
        -h|--help)
            sed -n '2,12p' "$0"; exit 0 ;;
        -*)
            echo "error: unknown option: $1" >&2; exit 2 ;;
        *)
            if [ -z "$INPUT" ]; then
                INPUT="$1"
            elif [ -z "$WORK" ]; then
                WORK="$1"
            else
                echo "error: unexpected argument: $1" >&2; exit 2
            fi
            shift ;;
    esac
done

[ -n "$INPUT" ] || { echo "usage: $0 <playos-sdk-*.tar.xz | bundle-dir> [work-dir] [--key SEC]" >&2; exit 2; }
if [ ! -e "$INPUT" ]; then
    echo "error: SDK bundle not found: $INPUT" >&2
    exit 1
fi
if [ ! -f "$KEY" ]; then
    echo "error: dev signing key not found: $KEY" >&2
    exit 1
fi
KEY=$(cd "$(dirname "$KEY")" && pwd)/$(basename "$KEY")

WORK=${WORK:-$(mktemp -d)}
mkdir -p "$WORK/out"
WORK=$(cd "$WORK" && pwd)
OUT="$WORK/out"

case "$INPUT" in
    *.tar.xz)
        mkdir -p "$WORK/extract"
        tar -xf "$INPUT" -C "$WORK/extract"
        BUNDLE="$WORK/extract/$(basename "${INPUT%.tar.xz}")"
        ;;
    *)
        if [ -d "$INPUT" ]; then
            BUNDLE=$(cd "$INPUT" && pwd)
        else
            echo "error: expected a .tar.xz archive or a bundle directory: $INPUT" >&2
            exit 1
        fi
        ;;
esac

[ -f "$BUNDLE/sdk-manifest.json" ] || { echo "error: bundle lacks sdk-manifest.json: $BUNDLE" >&2; exit 1; }
[ -f "$BUNDLE/checksums.sha256" ] || { echo "error: bundle lacks checksums.sha256: $BUNDLE" >&2; exit 1; }
[ -x "$BUNDLE/sdk/bin/playos" ] || { echo "error: bundle lacks sdk/bin/playos: $BUNDLE" >&2; exit 1; }

export PLAYOS_SDK="$BUNDLE/sdk"
export PATH="$PLAYOS_SDK/bin:$PATH"
playos --version

echo "sdk-bundle-smoke: doctor --verify-checksums"
playos doctor --verify-checksums --json > "$OUT/doctor.json"
playos sdk info --json > "$OUT/sdk-info.json"

echo "sdk-bundle-smoke: playos check template"
playos check "$BUNDLE/templates/raylib-2d-starter" --json > "$OUT/check-template.json"

echo "sdk-bundle-smoke: smoke.sh"
"$PLAYOS_SDK/scripts/smoke.sh" "$BUNDLE/samples/sdk-reference" "$WORK/smoke-build" > "$OUT/smoke.log" 2>&1 \
    || { cat "$OUT/smoke.log" >&2; exit 1; }
tail -5 "$OUT/smoke.log"

echo "sdk-bundle-smoke: playos test sdk-reference"
SAMPLE="$WORK/sdk-reference"
rm -rf "$SAMPLE"
cp -a "$BUNDLE/samples/sdk-reference" "$SAMPLE"
rm -rf "$SAMPLE/build-device" "$SAMPLE/build-desktop" "$SAMPLE/build-emulator" "$SAMPLE/dist" "$SAMPLE/bin/game"
playos test "$SAMPLE" --report "$OUT/sdk-reference-report.json" --json > "$OUT/test.json"

echo "sdk-bundle-smoke: clean package/verify round-trip"
STAGE="$WORK/stage"
rm -rf "$STAGE"
mkdir -p "$STAGE"
tar -C "$SAMPLE" --exclude=.git --exclude='build-*' --exclude=dist --exclude='*.gpk' -cf - . \
    | tar -xf - -C "$STAGE"
EXEC_REL=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["executable"])' "$STAGE/manifest.json")
mkdir -p "$STAGE/$(dirname "$EXEC_REL")"
if [ -f "$SAMPLE/build-device/$EXEC_REL" ]; then
    cp "$SAMPLE/build-device/$EXEC_REL" "$STAGE/$EXEC_REL"
elif [ -f "$SAMPLE/build-device/bin/game" ]; then
    cp "$SAMPLE/build-device/bin/game" "$STAGE/$EXEC_REL"
else
    echo "error: device binary missing after playos test: $SAMPLE/build-device" >&2
    exit 1
fi
playos pkg package "$STAGE" "$OUT/sdk-reference.gpk" --key "$KEY" --json > "$OUT/package.json"
playos pkg verify "$OUT/sdk-reference.gpk" --json > "$OUT/verify.json"

SDK_VERSION=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("sdk_version", ""))' "$BUNDLE/sdk-manifest.json")
echo "sdk-bundle-smoke: ok sdk_version=$SDK_VERSION reports=$OUT"
