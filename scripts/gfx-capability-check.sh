#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# gfx-capability-check.sh — Sprint 55 graphics stack verification on the Ally
#
# Usage:
#   scripts/gfx-capability-check.sh [--build] [--root] [--sandbox]
#                                   [--output DIR] [--host IP] [--probe PATH]
#
# Modes:
#   --build    cross-compile tests/gfx_probe.c against output/<target> staging
#   --root     copy probe to the device and run it as root (diagnostic only)
#   --sandbox  install the probe as a temporary game and launch it through
#              init/shell (uid 1001 + Landlock + seccomp)
#
# If no mode is given, --build --root --sandbox runs in order.
# The probe prints machine-readable "GFX_PROBE:" lines; --root/--sandbox
# forward the probe output and exit non-zero if any floor fails.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
WORKSPACE="$(cd "$REPO_DIR/.." && pwd)"

OUT="$REPO_DIR/output/ally"
HOST="192.168.0.115"
PROBE="/tmp/playos-gfx-probe"
GAME_ID="com.playos.gfxtest"
DO_BUILD=0
DO_ROOT=0
DO_SANDBOX=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build) DO_BUILD=1; shift ;;
        --root) DO_ROOT=1; shift ;;
        --sandbox) DO_SANDBOX=1; shift ;;
        --output) OUT="${2:?--output needs a dir}"; shift 2 ;;
        --output=*) OUT="${1#*=}"; shift ;;
        --host) HOST="${2:?--host needs an address}"; shift 2 ;;
        --host=*) HOST="${1#*=}"; shift ;;
        --probe) PROBE="${2:?--probe needs a path}"; shift 2 ;;
        --probe=*) PROBE="${1#*=}"; shift ;;
        -h|--help) sed -n '2,17p' "${BASH_SOURCE[0]}"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

if [[ $DO_BUILD -eq 0 && $DO_ROOT -eq 0 && $DO_SANDBOX -eq 0 ]]; then
    DO_BUILD=1; DO_ROOT=1; DO_SANDBOX=1
fi

SSH=(ssh -o BatchMode=yes -o ConnectTimeout=5 -o StrictHostKeyChecking=accept-new "root@$HOST")
DEV_CLI="$WORKSPACE/playos-tools/tools/playos-dev/playos_dev.py"

build_probe() {
    local cc="$OUT/host/bin/x86_64-buildroot-linux-musl-gcc"
    local sysroot="$OUT/host/x86_64-buildroot-linux-musl/sysroot"
    local src="$REPO_DIR/tests/gfx_probe.c"

    [[ -x "$cc" ]] || { echo "error: cross compiler not found: $cc" >&2; exit 1; }
    [[ -f "$src" ]] || { echo "error: probe source not found: $src" >&2; exit 1; }
    [[ -d "$sysroot/usr/include" ]] || { echo "error: sysroot missing: $sysroot" >&2; exit 1; }

    echo "==> Building gfx_probe ($OUT)"
    "$cc" --sysroot="$sysroot" -O2 -std=c99 -Wall -Wextra \
        -I"$sysroot/usr/include" \
        -L"$sysroot/usr/lib" \
        -Wl,-rpath-link,"$sysroot/usr/lib" \
        "$src" -o "$PROBE" \
        -lEGL -lGLESv2 -lwayland-client -lvulkan -lm
    file "$PROBE" | sed 's/^/    /'
}

run_root() {
    echo "==> Running gfx_probe as root on $HOST"
    "${SSH[@]}" 'mkdir -p /data/tmp && cat > /data/tmp/gfx_probe && chmod 755 /data/tmp/gfx_probe' < "$PROBE"
    set +e
    "${SSH[@]}" 'XDG_RUNTIME_DIR=/run/playos WAYLAND_DISPLAY=playos-0 /data/tmp/gfx_probe'
    local rc=$?
    set -e
    "${SSH[@]}" 'rm -f /data/tmp/gfx_probe' || true
    echo "==> root probe exit=$rc"
    return "$rc"
}

run_sandbox() {
    local tmp
    local log

    echo "==> Installing temporary game $GAME_ID on $HOST"
    tmp="$(mktemp -d)"
    mkdir -p "$tmp/bin"
    cp "$PROBE" "$tmp/bin/game"
    chmod 755 "$tmp/bin/game"
    printf '{"id":"%s","name":"GFX Probe","version":"1.0.0","executable":"bin/game","api_version":1,"graphics":"gles3","architecture":"x86_64","controllers":true,"network":false,"description":"Sprint 55 graphics capability probe","icon":"icon.png"}\n' "$GAME_ID" > "$tmp/manifest.json"
    : > "$tmp/icon.png"

    "${SSH[@]}" "rm -rf /data/games/$GAME_ID /data/log/game-$GAME_ID-stderr.log && mkdir -p /data/games/$GAME_ID"
    tar -czf - -C "$tmp" . | "${SSH[@]}" "tar xzf - -C /data/games/$GAME_ID"
    rm -rf "$tmp"
    "${SSH[@]}" "chmod 755 /data/games/$GAME_ID /data/games/$GAME_ID/bin /data/games/$GAME_ID/bin/game && chmod -R a+rX /data/games/$GAME_ID"

    if [[ -f "$DEV_CLI" ]]; then
        python3 "$DEV_CLI" --host "$HOST" games launch "$GAME_ID" >/dev/null
    else
        echo "error: playos-dev CLI not found at $DEV_CLI" >&2
        return 1
    fi

    log="/data/log/game-$GAME_ID-stderr.log"
    for _ in $(seq 1 30); do
        if "${SSH[@]}" "[ -f $log ] && grep -q 'GFX_PROBE: \\(PASS\\|FAIL\\)' $log" 2>/dev/null; then
            break
        fi
        sleep 0.5
    done
    sleep 0.5
    echo "==> Sandboxed game log ($log)"
    set +e
    "${SSH[@]}" "tail -n 80 $log"
    local rc=$?
    local pass
    pass=$("${SSH[@]}" "grep -q 'GFX_PROBE: PASS' $log && echo yes || echo no")
    set -e

    "${SSH[@]}" "rm -rf /data/games/$GAME_ID /data/log/game-$GAME_ID-stderr.log /data/tmp/gfx_probe" || true
    if [[ "$pass" == "yes" ]]; then
        echo "==> sandbox probe PASS"
        return 0
    fi
    echo "==> sandbox probe FAIL (ssh rc=$rc)" >&2
    return 1
}

rc=0
[[ $DO_BUILD -eq 1 ]] && build_probe
[[ $DO_ROOT -eq 1 ]] && { run_root || rc=1; }
[[ $DO_SANDBOX -eq 1 ]] && { run_sandbox || rc=1; }
exit "$rc"
