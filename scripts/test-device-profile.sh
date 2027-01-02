#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# test-device-profile.sh — host tests for the Sprint 87 device-profile lane.
#
# Exercises the stdlib exporter/validator against the reference profiles and
# fixtures, checks deterministic export and hash sidecars, checks the exporter's
# strict v1 rules against the spec JSON schema (when playos-spec is present),
# and runs the pin/defconfig mapping check (verify-versions.sh).
#
# Environment overrides:
#   PLAYOS_REFERENCE_DEVICES_DIR  profile source directory
#   PLAYOS_DEVICE_PROFILE_SCHEMA  path to device-profile-v1.json
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EXPORTER="$REPO_ROOT/scripts/export-device-profile.py"

SOURCE="${PLAYOS_REFERENCE_DEVICES_DIR:-$REPO_ROOT/src/playos-reference-devices}"
if [[ ! -d "$SOURCE" && -d "$REPO_ROOT/../playos-reference-devices" ]]; then
    SOURCE="$REPO_ROOT/../playos-reference-devices"
fi
if [[ ! -d "$SOURCE" ]]; then
    echo "error: device profile source not found; run 'make setup' or set PLAYOS_REFERENCE_DEVICES_DIR" >&2
    exit 2
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

echo "== pins and defconfig mapping"
bash "$REPO_ROOT/scripts/verify-versions.sh" "$REPO_ROOT/versions.lock"

SCHEMA="${PLAYOS_DEVICE_PROFILE_SCHEMA:-}"
if [[ -z "$SCHEMA" ]]; then
    for candidate in \
        "$REPO_ROOT/../playos-spec/schemas/device-profile-v1.json" \
        "$REPO_ROOT/playos-spec/schemas/device-profile-v1.json"; do
        if [[ -f "$candidate" ]]; then
            SCHEMA="$candidate"
            break
        fi
    done
fi

if [[ -n "$SCHEMA" ]]; then
    echo "== exporter rules match $SCHEMA"
    python3 - "$SCHEMA" "$EXPORTER" <<'PY'
import importlib.util
import json
import sys

sys.dont_write_bytecode = True
schema = json.load(open(sys.argv[1], encoding="utf-8"))
spec = importlib.util.spec_from_file_location("exporter", sys.argv[2])
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

props = schema["properties"]
checks = [
    ("root keys", tuple(props.keys()), mod.ROOT_KEYS),
    ("device keys", tuple(props["device"]["properties"].keys()), mod.DEVICE_KEYS),
    ("target types", tuple(props["device"]["properties"]["targetType"]["enum"]), mod.TARGET_TYPES),
    ("input keys", tuple(props["input"]["properties"].keys()), mod.INPUT_KEYS),
    ("display keys", tuple(props["display"]["properties"].keys()), mod.DISPLAY_KEYS),
    ("capability keys", tuple(props["capabilities"]["properties"].keys()), mod.CAPABILITY_KEYS),
    ("required capabilities", tuple(props["capabilities"]["required"]), mod.REQUIRED_CAPABILITIES),
    ("device id pattern", props["device"]["properties"]["id"]["pattern"], mod.ID_RE.pattern),
    ("alias pattern", schema["definitions"]["alias"]["pattern"], mod.ALIAS_RE.pattern),
]
for label, expected, actual in checks:
    if expected != actual:
        print(f"FAIL: {label} drift: schema={expected!r} exporter={actual!r}", file=sys.stderr)
        sys.exit(1)
for key in mod.DISPLAY_KEYS:
    p = props["display"]["properties"][key]
    if mod.DISPLAY_BOUNDS[key] != (p["minimum"], p["maximum"]):
        print(f"FAIL: display bounds drift for {key}", file=sys.stderr)
        sys.exit(1)
if mod.SCHEMA_VERSION != props["schema_version"]["const"]:
    print("FAIL: schema_version drift", file=sys.stderr)
    sys.exit(1)
print("OK: exporter constants match the v1 schema")
PY
else
    echo "skip: schema cross-check (device-profile-v1.json not present)"
fi

echo "== reference profiles export deterministically"
found_ally=0
found_generic=0
for toml in "$SOURCE"/*/device-profile.toml; do
    [[ -f "$toml" ]] || continue
    id="$(python3 - "$toml" <<'PY'
import sys, tomllib
with open(sys.argv[1], "rb") as fh:
    print(tomllib.load(fh)["device"]["id"])
PY
)"
    case "$id" in rog-ally) found_ally=1 ;; generic-desktop) found_generic=1 ;; esac
    out="$TMP/$id.json"
    sidecar="$TMP/$id.sha256"
    python3 "$EXPORTER" --profile "$toml" --expect-id "$id" \
        --output "$out" --sha256 "$sidecar" > /dev/null
    python3 "$EXPORTER" --profile "$toml" --expect-id "$id" \
        --output "$TMP/$id.again.json" > /dev/null
    cmp -s "$out" "$TMP/$id.again.json" || fail "non-deterministic export for $id"
    (cd "$TMP" && sha256sum -c --quiet "$id.sha256") || fail "sidecar hash mismatch for $id"
    python3 - "$out" "$id" <<'PY'
import json, sys
doc = json.load(open(sys.argv[1], encoding="utf-8"))
assert doc["schema_version"] == 1, doc["schema_version"]
assert doc["device"]["id"] == sys.argv[2], doc["device"]["id"]
assert list(doc.keys()) == ["schema_version", "device", "input", "display", "capabilities"], list(doc.keys())
PY
    echo "ok   exported $id ($(sha256sum "$out" | cut -d' ' -f1))"
done
[[ "$found_ally" == 1 ]] || fail "rog-ally profile not found in $SOURCE"
[[ "$found_generic" == 1 ]] || fail "generic-desktop profile not found in $SOURCE"

echo "== valid fixtures export"
for f in "$SOURCE"/fixtures/valid/*.toml; do
    [[ -f "$f" ]] || continue
    python3 "$EXPORTER" --profile "$f" --output "$TMP/fixture.json" > /dev/null \
        || fail "valid fixture rejected: $f"
    echo "ok   accepted $(basename "$f")"
done

echo "== invalid fixtures are rejected"
bad_count=0
for f in "$SOURCE"/fixtures/invalid/*.toml; do
    [[ -f "$f" ]] || continue
    if python3 "$EXPORTER" --profile "$f" --output "$TMP/bad.json" > /dev/null 2>&1; then
        fail "invalid fixture accepted: $f"
    fi
    bad_count=$((bad_count + 1))
done
[[ "$bad_count" -gt 0 ]] || fail "no invalid fixtures found in $SOURCE/fixtures/invalid"
echo "ok   rejected $bad_count invalid fixture(s)"

echo "== missing / unknown / mismatched profiles fail"
if python3 "$EXPORTER" --profile "$SOURCE/no-such-device/device-profile.toml" \
    --output "$TMP/x.json" > /dev/null 2>&1; then
    fail "missing profile was accepted"
fi
if python3 "$EXPORTER" --profile "$SOURCE/rog-ally/device-profile.toml" \
    --expect-id generic-desktop --output "$TMP/x.json" > /dev/null 2>&1; then
    fail "mismatched expected id was accepted"
fi
echo "ok   missing profile and id mismatch rejected"

echo "OK: device-profile host tests passed"
