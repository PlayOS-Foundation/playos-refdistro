#!/bin/sh
# SPDX-License-Identifier: MIT
# sign-update-manifest.sh — detached Ed25519 over a release manifest (S23.2)
#
# Usage: sign-update-manifest.sh <manifest.json> [out.sig]
#
# Writes the raw 64-byte signature over the manifest's exact bytes. Same key and
# same shape as the v3 bundle signature (S23.1); game manifests keep their own.
set -eu

MANIFEST="${1:?usage: sign-update-manifest.sh <manifest.json> [out.sig]}"
OUT="${2:-$MANIFEST.sig}"
KEY_DIR="$(cd "$(dirname "$0")/../keys/dev" && pwd)"
SEED_FILE="${PLAYOS_UPDATE_KEY_FILE:-$KEY_DIR/update-key.sec}"

[ -f "$MANIFEST" ] || { echo "error: manifest not found: $MANIFEST" >&2; exit 1; }
[ -f "$SEED_FILE" ] || { echo "error: update key not found: $SEED_FILE" >&2; exit 1; }

python3 - "$MANIFEST" "$SEED_FILE" "$OUT" <<'PYEOF'
import sys
from pathlib import Path

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

manifest_path, seed_path, out_path = sys.argv[1:4]
seed = bytes.fromhex(Path(seed_path).read_text().strip())
assert len(seed) == 32, "update dev seed must be 32 bytes"
sig = Ed25519PrivateKey.from_private_bytes(seed).sign(Path(manifest_path).read_bytes())
assert len(sig) == 64
Path(out_path).write_bytes(sig)
print(f"signed: {manifest_path} -> {out_path}")
PYEOF
