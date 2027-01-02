#!/bin/sh
# SPDX-License-Identifier: MIT
# write-update-manifest.sh — describe a published update bundle (S23.2)
#
# Usage: write-update-manifest.sh <bundle> <version> <channel> <bundle-url> <out.json>
#
# Emits the exact bytes that get signed: fixed key order, no trailing
# whitespace, no pretty printing. The device verifies the manifest signature
# over these bytes, so a reformat must be a deliberate change.
set -eu

BUNDLE="${1:?usage: write-update-manifest.sh <bundle> <version> <channel> <url> <out>}"
VERSION="${2:?version required}"
CHANNEL="${3:?channel required}"
URL="${4:?bundle url required}"
OUT="${5:?output path required}"

[ -f "$BUNDLE" ] || { echo "error: bundle not found: $BUNDLE" >&2; exit 1; }
case "$CHANNEL" in
    dev|prod) ;;
    *) echo "error: channel must be dev or prod (got '$CHANNEL')" >&2; exit 1 ;;
esac
case "$URL" in
    https://*|http://*) ;;
    *) echo "error: bundle url must be http(s): $URL" >&2; exit 1 ;;
esac

SIZE=$(wc -c < "$BUNDLE" | tr -d ' ')
SHA=$(sha256sum "$BUNDLE" | awk '{print $1}')
# Strip a leading v so comparisons are plain MAJOR.MINOR.PATCH (umbrella §Contract).
NORM_VERSION=$(printf '%s' "$VERSION" | sed 's/^v//')

mkdir -p "$(dirname "$OUT")"
printf '{"manifest_version":1,"channel":"%s","version":"%s","bundle_url":"%s","bundle_size":%s,"bundle_sha256":"%s"}' \
    "$CHANNEL" "$NORM_VERSION" "$URL" "$SIZE" "$SHA" > "$OUT"

echo "==> manifest: $OUT"
echo "    version=$NORM_VERSION channel=$CHANNEL size=$SIZE"
