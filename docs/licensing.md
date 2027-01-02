# Licensing and source offer — playos-refdistro

PlayOS-authored code in this repository (br2-external packages/board scripts,
`src/playos-boot`, `playos-bt`, `playos-devd`, `playos-installer`,
`playos-net`, `playos-overlay`, `playos-recovery`, `playos-update-fetch`, etc.)
is MIT-licensed — see root `LICENSE`/`NOTICE`. Third-party components are listed
in `THIRD_PARTY_NOTICES.md` and keep their upstream licenses.

## Buildroot legal-info / source offer

The OS image combines many upstream packages (Linux kernel GPL-2.0, busybox
GPL-2.0, Mesa MIT, wlroots MIT, SDL3/raylib zlib, etc.). Their licences require
you to provide the corresponding source and license texts when distributing an
image. Buildroot can generate the manifest and collect licenses/sources:

```sh
cd playos-refdistro
make legal-info BOARD=<target>       # or: BUILDROOT_ARGS=legal-info make <target>-build
# outputs: output/<target>/legal-info/{manifest.csv,licenses/,sources/...}
```

Run `scripts/check-legal-info.sh [target]` to verify that a generated
`legal-info` tree contains `manifest.csv` and per-package license texts. When
publishing an image, link to the exact source commits from `versions.lock` and
the upstream source URLs in the legal-info manifest; keep the generated
`legal-info` archive with the release artifacts. Do not claim MIT over
third-party components or remove their license files from the image/toolchain.

## Firmware and dev keys

- Cirrus CS35L41 firmware blobs in
  `br2-external/board/common/rootfs-overlay/lib/firmware/cirrus/` are proprietary
  redistributable firmware from linux-firmware; include
  `LICENSE.cirrus` with any redistribution and do not relicense them.
- `keys/dev/` contains development-only signing keys; production signing uses a
  separate HSM/key ceremony and is not part of this repository.

## Source-offer URL

The public source is the PlayOS-Foundation GitHub organization; each image's
`versions.lock` pins the exact component commits and Buildroot/kernel package
versions. Record any additional source archive location with the release.
