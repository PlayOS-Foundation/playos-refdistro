#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# scan-artifacts.sh — fail if test/CI artifacts contain credentials.
#
# Usage: scripts/scan-artifacts.sh [DIR]
# DIR defaults to output/tests under the current directory.
#
# This is deliberately conservative: it rejects token files and PEM private
# keys, not arbitrary hashes (screenshots and reports legitimately contain
# build SHAs). Text-only grep (-I) skips PNGs.
set -euo pipefail

root="${1:-output/tests}"
fail=0

if [[ ! -e "$root" ]]; then
    echo "scan: nothing at $root"
    exit 0
fi

while IFS= read -r f; do
    echo "scan: token file present: $f" >&2
    fail=1
done < <(find "$root" -type f \( -name '*.token' -o -name 'devd.token' \) 2>/dev/null)

while IFS= read -r f; do
    if grep -IqE -- '-----BEGIN [A-Z ]*PRIVATE KEY-----|/run/playos/devd\.token' "$f" 2>/dev/null; then
        echo "scan: secret material in: $f" >&2
        fail=1
    fi
done < <(find "$root" -type f 2>/dev/null)

if [[ "$fail" -eq 0 ]]; then
    echo "scan: clean ($root)"
fi
exit "$fail"
