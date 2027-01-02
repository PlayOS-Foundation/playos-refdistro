#!/bin/sh
# SPDX-License-Identifier: MIT
# gen-update-key.sh — generate the development update-signing keypair (S23.1)
#
# Writes, in the same shape as the game-manifest dev key:
#   keys/dev/update-key.sec   32-byte seed as 64 hex chars (mode 0600)
#   keys/dev/update-key.pub   raw 32-byte public key
#
# Then regenerate the key embedded in playos-init with embed-update-key.sh.
# Refuses to overwrite an existing key: rotating it silently would strand every
# bundle signed with the old one.
set -eu

KEY_DIR="$(cd "$(dirname "$0")/../keys/dev" && pwd)"
SEC="$KEY_DIR/update-key.sec"
PUB="$KEY_DIR/update-key.pub"

if [ -e "$SEC" ] || [ -e "$PUB" ]; then
    echo "error: update key already exists ($SEC)" >&2
    echo "       remove both files deliberately if you mean to rotate it" >&2
    exit 1
fi

if ! command -v python3 >/dev/null 2>&1; then
    echo "error: python3 required (with the cryptography package)" >&2
    exit 1
fi

python3 - "$SEC" "$PUB" <<'PYEOF'
import os
import sys
from pathlib import Path

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

sec_path, pub_path = sys.argv[1:3]
if Path(sec_path).exists() or Path(pub_path).exists():
    sys.exit("refusing to overwrite an existing key")

key = Ed25519PrivateKey.generate()
seed = key.private_bytes(
    encoding=serialization.Encoding.Raw,
    format=serialization.PrivateFormat.Raw,
    encryption_algorithm=serialization.NoEncryption(),
)
pub = key.public_key().public_bytes(
    encoding=serialization.Encoding.Raw,
    format=serialization.PublicFormat.Raw,
)
assert len(seed) == 32 and len(pub) == 32

Path(sec_path).write_text(seed.hex() + "\n")
os.chmod(sec_path, 0o600)
Path(pub_path).write_bytes(pub)
os.chmod(pub_path, 0o644)
print(f"update key generated: {sec_path}")
PYEOF
