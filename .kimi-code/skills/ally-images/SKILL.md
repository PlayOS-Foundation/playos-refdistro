---
name: ally-images
description: Build PlayOS dev or production ROG Ally images and safely flash the live+installer USB image
type: prompt
whenToUse: When asked to build an Ally image, create a dev/prod USB, prepare a device for verification, or explain the flash command
arguments:
  - flavor
---

Build and flash PlayOS media for the **ASUS ROG Ally**. `$flavor` is `dev` or `prod`;
if it is empty, ask which one before building. Work from the refdistro repository:

```sh
cd /home/nikmes/playos/playos-refdistro
```

## Preconditions

- `make setup` has run at least once (Buildroot clone + host deps).
- ~25 GB free disk; the first build is **~40 min**, later builds reuse `output/`.
- `versions.lock` pins the component commits you intend to ship. Check the shell pin,
  especially when validating a recent shell change.
- **Flashing is destructive.** It needs a human-named USB device and explicit authorization
  for this session. Never guess the device and never pipe `YES` into the script.

## Dev image (SSH, debug tools, install payload)

Use this for on-device validation.

```sh
make ally-build                 # Buildroot rootfs → output/ally
make ally-dev-usb-image         # depends on ally-build; also builds the install kernel
```

Artifact:

```text
output/ally/images/playos-ally-dev-usb.img
```

For **shell-only** iteration, do not reburn: use the `rogallydeveloper` skill to SSH in and
bind-mount the new target shell/assets over the read-only rootfs. Burn for kernel/initramfs/
defconfig changes, dependency changes, or release validation.

## Production image (no SSH, no debug tools)

```sh
make ally-production-build      # → output/ally-production
make ally-prod-usb-image
```

Artifact:

```text
output/ally-production/images/playos-ally-prod-usb.img
```

The production image is asserted debug-free by `production-build.yml` when CI runs, but CI
image builds are manual-only; a local build is not a production release.

## Flash the USB

Identify the stick first:

```sh
lsblk -o NAME,SIZE,MODEL,TRAN
```

Then invoke the script with the image path:

```sh
sudo bash scripts/flash-usb.sh output/ally/images/playos-ally-dev-usb.img
# production:
sudo bash scripts/flash-usb.sh output/ally-production/images/playos-ally-prod-usb.img
```

The script lists removable USB devices, asks for a number, shows the device and its mounted
partitions, and requires typing `YES`. It unmounts partitions and writes with
`dd bs=4M conv=fsync`.

`make ally-dev-flash` / `make ally-prod-flash` only print the corresponding
`flash-usb.sh` command; they do not flash by themselves.

## Success signals

- Build: `output/<target>/images/playos-ally-*-usb.img` exists and the image script reports
  the GPT layout `ESP`, `playos-a`, `playos-data` with a non-zero squashfs payload.
- Flash: `dd` completes, the script prints **Flash complete**, and the device can be removed.
- Boot: hold **Volume Down** on the Ally to select the USB; the same image boots live and
  offers installation through **Settings → Install PlayOS**.

## Known failures

- **Change is not in the image** — Buildroot can reuse a stale local package; run
  `<pkg>-rebuild` for that output and verify the binary inside the image (G-006, G-015).
- **Prompt lists several disks** — stop. Re-run `lsblk`, pass the correct USB explicitly.
- **Boots the old installed system** — the live USB must carry `EFI/playos/live-usb`; do not
  boot a USB whose GPT labels collide with the installed disk (G-004).
- **Install succeeds but the device boots the old kernel** — the A/B payload is rootfs-only;
  re-flash from a current image.
- **`wipefs` on reinstall** — historically unreliable; the installer now releases mounts, but
  the symptom has not been re-tested (see `playos-memorymap/STATUS.md`).

## Evidence

Record: the image path, `sha256sum` of the `.img`, the pinned commits from `versions.lock`,
the USB device/`lsblk` line, and the first-boot shell timestamp. Flashing is **not**
verification — follow `playos-memorymap/RECIPES/05-verify-on-ally.md` and, for UI work, keep
the QEMU/device split explicit (QEMU cannot prove frame budget or touch feel).
