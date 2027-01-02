#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# check-legal-info.sh — verify a Buildroot legal-info output tree when present.
set -euo pipefail
cd "$(dirname "$0")/.."
target="${1:-ally}"
dir="output/${target}/legal-info"
if [ ! -d "$dir" ]; then
    echo "check-legal-info: $dir not generated (run 'make legal-info' for the target before release); docs/licensing.md describes the source offer"
    exit 0
fi
if [ ! -f "$dir/manifest.csv" ]; then
    echo "check-legal-info: missing $dir/manifest.csv" >&2
    exit 1
fi
if [ ! -d "$dir/licenses" ] || [ -z "$(ls -A "$dir/licenses" 2>/dev/null)" ]; then
    echo "check-legal-info: missing/empty $dir/licenses" >&2
    exit 1
fi
echo "check-legal-info: OK ($dir/manifest.csv + licenses)"
