#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Validate a PlayOS device-profile.toml and export canonical runtime JSON (Sprint 87).

The exporter mirrors playos-spec/schemas/device-profile-v1.json using only the Python
standard library: the Buildroot host Python has no jsonschema package, and the build must
work from a fresh playos-refdistro checkout where playos-spec is not present.

Usage:
  python3 scripts/export-device-profile.py --profile PATH --output PATH
      [--expect-id ID] [--sha256 PATH]

Exit codes: 0 success, 1 validation/export error, 2 usage or missing tomllib.
"""
import argparse
import hashlib
import json
import re
import sys
from pathlib import Path

try:
    import tomllib
except ModuleNotFoundError:  # pragma: no cover - Python < 3.11
    print("error: Python 3.11+ (tomllib) is required", file=sys.stderr)
    sys.exit(2)

SCHEMA_VERSION = 1

DEVICE_KEYS = ("id", "name", "targetType")
TARGET_TYPES = ("runtime-device", "desktop-vm", "sdk-emulator")

INPUT_KEYS = (
    "built_in_controls",
    "home_button",
    "quick_settings_button",
    "volume_up",
    "volume_down",
    "keyboard",
    "mouse",
    "touchpad",
    "touchscreen",
    "dpad_up",
    "dpad_down",
    "dpad_left",
    "dpad_right",
    "button_a",
    "button_b",
    "button_x",
    "button_y",
    "left_stick_x",
    "left_stick_y",
    "right_stick_x",
    "right_stick_y",
    "left_trigger",
    "right_trigger",
    "start",
    "select",
)

DISPLAY_KEYS = ("default_width", "default_height", "refresh_rate")
DISPLAY_BOUNDS = {
    "default_width": (320, 7680),
    "default_height": (240, 4320),
    "refresh_rate": (24, 240),
}

CAPABILITY_KEYS = (
    "input.basic",
    "input.touch",
    "input.keyboard",
    "input.touchpad",
    "input.mouse",
    "display.info",
    "display.brightness",
    "display.panel_overdrive",
    "power.battery",
    "power.firmware_profile",
    "power.suspend_s0i3",
    "power.battery_limit",
    "power.tdp",
    "wireless.bluetooth",
    "system.overlay",
    "input.haptics",
    "input.hotplug",
    "input.gyro",
)
REQUIRED_CAPABILITIES = ("input.basic", "display.info")

ID_RE = re.compile(r"^[a-z0-9][a-z0-9-]{1,31}$")
ALIAS_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_.:-]{0,63}$")

ROOT_KEYS = ("schema_version", "device", "input", "display", "capabilities")


def _is_int(value):
    return type(value) is int


def _is_bool(value):
    return type(value) is bool


def _is_str(value):
    return type(value) is str


def _check_keys(section, path, allowed, errors):
    for key in sorted(set(section) - set(allowed)):
        errors.append(f"{path}.{key}: unknown key")


def validate(data):
    """Return a list of human-readable validation errors (empty when valid)."""
    errors = []
    if not isinstance(data, dict):
        return ["<root>: must be a table/object"]

    _check_keys(data, "", ROOT_KEYS, errors)
    for key in ROOT_KEYS:
        if key not in data:
            errors.append(f"{key}: required field is missing")

    if "schema_version" in data:
        version = data["schema_version"]
        if not _is_int(version) or version != SCHEMA_VERSION:
            errors.append(
                f"schema_version: unsupported value {version!r} (expected {SCHEMA_VERSION})"
            )

    device = data.get("device")
    if "device" in data:
        if not isinstance(device, dict):
            errors.append("device: must be a table/object")
        else:
            _check_keys(device, "device", DEVICE_KEYS, errors)
            for key in DEVICE_KEYS:
                if key not in device:
                    errors.append(f"device.{key}: required field is missing")
            if "id" in device:
                if not _is_str(device["id"]) or not ID_RE.match(device["id"]):
                    errors.append(
                        "device.id: must match ^[a-z0-9][a-z0-9-]{1,31}$"
                    )
            if "name" in device:
                name = device["name"]
                if not _is_str(name) or not (1 <= len(name) <= 64):
                    errors.append("device.name: must be a string of 1-64 characters")
            if "targetType" in device and device["targetType"] not in TARGET_TYPES:
                errors.append(
                    "device.targetType: must be one of " + ", ".join(TARGET_TYPES)
                )

    if "input" in data:
        inp = data["input"]
        if not isinstance(inp, dict):
            errors.append("input: must be a table/object")
        else:
            _check_keys(inp, "input", INPUT_KEYS, errors)
            for key, value in inp.items():
                if key not in INPUT_KEYS:
                    continue
                if not _is_str(value) or not ALIAS_RE.match(value):
                    errors.append(
                        f"input.{key}: must match ^[A-Za-z0-9][A-Za-z0-9_.:-]{{0,63}}$"
                    )

    if "display" in data:
        disp = data["display"]
        if not isinstance(disp, dict):
            errors.append("display: must be a table/object")
        else:
            _check_keys(disp, "display", DISPLAY_KEYS, errors)
            for key in DISPLAY_KEYS:
                if key not in disp:
                    errors.append(f"display.{key}: required field is missing")
                    continue
                value = disp[key]
                low, high = DISPLAY_BOUNDS[key]
                if not _is_int(value) or not (low <= value <= high):
                    errors.append(
                        f"display.{key}: must be an integer between {low} and {high}"
                    )

    if "capabilities" in data:
        caps = data["capabilities"]
        if not isinstance(caps, dict):
            errors.append("capabilities: must be a table/object")
        else:
            _check_keys(caps, "capabilities", CAPABILITY_KEYS, errors)
            for key in REQUIRED_CAPABILITIES:
                if key not in caps:
                    errors.append(f"capabilities.{key}: required field is missing")
            for key, value in caps.items():
                if key in CAPABILITY_KEYS and not _is_bool(value):
                    errors.append(f"capabilities.{key}: must be a boolean")

    return errors


def normalize(data):
    """Build the canonical JSON document: fixed key order, capability defaults filled."""
    doc = {}
    doc["schema_version"] = data["schema_version"]
    doc["device"] = {key: data["device"][key] for key in DEVICE_KEYS}
    doc["input"] = {
        key: data["input"][key] for key in INPUT_KEYS if key in data.get("input", {})
    }
    doc["display"] = {key: data["display"][key] for key in DISPLAY_KEYS}
    caps = data.get("capabilities", {})
    doc["capabilities"] = {
        key: bool(caps.get(key, False)) for key in CAPABILITY_KEYS
    }
    return doc


def serialize(doc):
    return (json.dumps(doc, indent=2, ensure_ascii=False) + "\n").encode("utf-8")


def load_profile(path):
    with open(path, "rb") as fh:
        return tomllib.load(fh)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--profile", required=True, help="path to device-profile.toml")
    ap.add_argument("--output", required=True, help="path for normalized JSON")
    ap.add_argument("--expect-id", help="fail unless device.id equals this id")
    ap.add_argument(
        "--sha256",
        help="write a sha256sum-compatible sidecar (<hash>  <output basename>)",
    )
    args = ap.parse_args(argv)

    profile_path = Path(args.profile)
    if not profile_path.is_file():
        print(f"error: profile not found: {profile_path}", file=sys.stderr)
        return 1

    try:
        data = load_profile(profile_path)
    except tomllib.TOMLDecodeError as exc:
        print(f"error: {profile_path}: TOML parse error: {exc}", file=sys.stderr)
        return 1
    except OSError as exc:
        print(f"error: {profile_path}: {exc}", file=sys.stderr)
        return 1

    errors = validate(data)
    if errors:
        for err in errors:
            print(f"{profile_path}: {err}", file=sys.stderr)
        print(
            f"error: {profile_path}: {len(errors)} validation error(s)",
            file=sys.stderr,
        )
        return 1

    profile_id = data["device"]["id"]
    if args.expect_id is not None and profile_id != args.expect_id:
        print(
            f"error: {profile_path}: device.id is {profile_id!r}, "
            f"expected {args.expect_id!r}",
            file=sys.stderr,
        )
        return 1

    payload = serialize(normalize(data))
    digest = hashlib.sha256(payload).hexdigest()

    output_path = Path(args.output)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_bytes(payload)

    if args.sha256:
        sidecar = Path(args.sha256)
        sidecar.parent.mkdir(parents=True, exist_ok=True)
        sidecar.write_text(f"{digest}  {output_path.name}\n", encoding="utf-8")

    print(
        f"exported profile={profile_id} schema_version={SCHEMA_VERSION} "
        f"sha256={digest} -> {output_path}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
