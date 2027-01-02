# Third-party notices — playos-refdistro

`playos-refdistro` PlayOS-authored source/scripts are MIT-licensed (see
`LICENSE` and `NOTICE`). Third-party code, firmware, assets and upstream
packages retain their own licenses:

## In-tree third-party files

- `src/playos-devd/third_party/cjson/` — cJSON, MIT (`LICENSE` alongside);
  Copyright (c) 2009-2017 Dave Gamble and cJSON contributors.
- `src/playos-recovery/third_party/stb_image_write.h`, `stb_truetype.h` — stb
  single-header libraries, public domain / MIT (see headers).
- `src/playos-raylib/external/raylib` — pointer/symlink to PlayOS's raylib
  checkout (zlib/libpng; see `playos-shell/external/raylib/LICENSE`).
- `br2-external/board/common/rootfs-overlay/lib/firmware/cirrus/*` — Cirrus
  CS35L41 firmware blobs sourced from linux-firmware (20261124). Proprietary,
  redistributable under the Cirrus Logic software license; see
  `br2-external/board/common/rootfs-overlay/lib/firmware/cirrus/LICENSE.cirrus`
  and `docs/firmware.md`. These files are **not** MIT-licensed.
- `br2-external/board/patches/*` — patch files against upstream components
  (Linux/efivar/linux-headers) retain their upstream terms.

## Buildroot/OS image components

Upstream Buildroot, Linux kernel, Mesa, Wayland, SDL3, raylib, wlroots, ALSA,
BlueZ, busybox, musl and the rest of the rootfs/toolchain are external packages
with their own licenses (GPL/LGPL/MIT/BSD/etc.), pinned in `versions.lock` and
Buildroot package definitions. Run `make legal-info` for the generated license
manifest/source references; see `docs/licensing.md` for the source-offer
process. Those components are not covered by PlayOS's MIT license.

## Development keys

`keys/dev/*` are **development-only** signing keys for local/dev images and
tests — never use them for production releases; production keys use an
HSM/key ceremony (see `keys/dev/README.md`).
