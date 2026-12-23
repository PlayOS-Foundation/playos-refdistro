---
name: playos-build-release
description: Build, validate, pin and release the PlayOS distribution — QEMU/emulator/Intel/ROG Ally images, Buildroot/kernel/pin bumps, tag-driven GitHub dev/prod releases
type: prompt
whenToUse: When asked to build or test PlayOS images, bump versions.lock/Buildroot/kernel, cut or debug a dev-v*/v* release, or follow the distribution build/release loop
---

Operational router for the PlayOS distribution build/test/release loop. Work from
`/home/nikmes/playos/playos-refdistro`; the workspace root is **not** a git repo. Detailed
procedures live in `../playos-memorymap/RECIPES/` (especially 01, 03, 04, 05, 06, 07, 12, 13,
19); specs stay in `../playos-spec`; device/game skills are `ally-images`,
`rogallydeveloper`, and `playos-raylib`.

**last-verified:** 2026-12-23 (S84: Buildroot `b13b064`, kernel 7.4, Mesa 26.3.2,
linux-firmware 20261124). Re-check commands when pins, the Makefile, scripts or workflows
change.

## 0. Preflight

- Disk/time: ~25–30 GB free. A first QEMU or Ally build is ~40 min; a cold full matrix is
  hours. Reuse `output/` and `dl/`; CI warms ccache/host caches.
- Host deps: `bash scripts/setup-ubuntu.sh`; run `make setup` once (clones/pins Buildroot and
  components, checks deps).
- Pins: `bash scripts/verify-versions.sh` (or `make verify-pins`) must pass.
  `versions.lock` is the reproducibility contract; edit it by hand (the
  `scripts/update-versions.sh` named in its header does **not** exist).
- KVM: the QEMU shell E2E needs `/dev/kvm`. Grant `sudo setfacl -m u:$USER:rw /dev/kvm` (or
  add the user to group `kvm` and relogin); under TCG it hits the 1200 s timeout.
- Device: discover the Ally, never hardcode its IP:
  `python3 ~/playos/playos-tools/tools/playos-dev/playos_dev.py discover` (or
  `targets --refresh`). Read `/etc/playos/build-info` and `/EFI/playos/boot.json` before
  assuming what runs. Dev images have SSH/devd; production images have neither.
- Safety: pushing tags/releases is outward-facing publishing; USB flashing is destructive and
  requires a human-named device plus explicit authorization for the session. Never pipe `YES`
  into `scripts/flash-usb.sh`. Do not commit `output/`, `build/`, `dl/`, `book/`, or run
  git at `/home/nikmes/playos`.

## 1. Pin and stack updates

- **Component pin:** push the component commit first, then set
  `PLAYOS_<NAME>_COMMIT=<40-char-sha>` in `versions.lock` with a short note; run
  `make verify-pins`. In this workspace `src/playos-*` are symlinks to the sibling repos, so
  local builds use working trees; the pin is for fresh clones and CI. Keep
  `PLAYOS_SPEC_COMMIT` aligned at sprint close-out.
- **Kernel (`LINUX_VERSION`):** edit `LINUX_VERSION`, `LINUX_SOURCE`, `LINUX_SHA256` in
  `versions.lock`; update all five `br2-external/configs/playos_*_defconfig` kernel version and
  set `BR2_KERNEL_HEADERS_AS_KERNEL=y` plus the matching
  `BR2_PACKAGE_HOST_LINUX_HEADERS_CUSTOM_<major>_<minor>=y` (7.4 → `..._7_4=y`); migrate
  `br2-external/board/{ally,qemu-x86_64,intel}/linux*.config`; update
  `br2-external/board/patches/linux/linux.hash` and
  `.../linux-headers/linux-headers.hash`; keep `board/patches/linux/0001-c23-bool-fix.patch`
  applied. Never create a version subdirectory under `board/patches/linux/` — it shadows the
  board patch. Check defconfig resolution, generated `.config`, hashes (`OK`) and the kernel
  banner inside the image.
- **Buildroot snapshot (`BUILDROOT_COMMIT`):** edit the pin (and `BUILDROOT_SOURCE` if
  upstream moved), then `make setup`. Old checkouts may still point at the retired
  `git.buildroot.net` remote; set `origin` to
  `https://github.com/buildroot/buildroot.git`, or remove `buildroot/` and re-run `make setup`.
  All packages/toolchain/headers follow this pin. On a Python/toolchain bump, remove stale
  `output/<target>/build/host-python-*` dirs and stale Python scripts under
  `output/<target>/host/bin`/`share/man` (or clean the output), and remove old versioned
  target libraries (e.g. `libgallium-26.1.6.so` beside `26.3.2`).
- Buildroot-selected toolchain shifts are intentional: S84 moved OpenSSL 3.6.3→3.5.10 (LTS)
  and binutils→2.46.1. Re-run update/TLS E2E; do not add manual overrides. binutils 2.46 made
  `objcopy --target` strict: EFI conversion uses `--output-target=efi-app-x86_64` (already in
  `playos-boot.mk` / `scripts/qemu-boot-manager-check.sh`).

## 2. Build matrix

`make <target>-build` reconfigures the defconfig, `-dirclean`s local PlayOS packages and
builds into `output/<target>/`.

| Target | Command | Key artifacts |
|---|---|---|
| QEMU dev | `make qemu-build` | `output/qemu/images/{bzImage,rootfs.cpio,data.img,efi-part,installed.img}` |
| Emulator | `make emulator-build` | `output/emulator/images/{bzImage,rootfs.cpio,rootfs.ext2,rootfs.tar}` |
| Intel PC | `make intel-build` | `output/intel/images/{bzImage,rootfs.cpio,rootfs.squashfs,rootfs.tar}` |
| Ally dev | `make ally-build` | `output/ally/images/{bzImage,bzImage.install,rootfs.squashfs,rootfs.cpio}` |
| Ally prod | `make ally-production-build` | `output/ally-production/images/…` (same set) |
| Ally dev USB | `make ally-dev-usb-image` | `output/ally/images/playos-ally-dev-usb.img` |
| Ally prod USB | `make ally-prod-usb-image` | `output/ally-production/images/playos-ally-prod-usb.img` |
| Intel dev USB | `make intel-dev-usb-image` | `output/intel/images/playos-intel-dev-usb.img` |
| Update bundle | `make update-bundle VERSION=<x.y.z>` | `output/images/playos-<x.y.z>.playosb` |

- `ally-build` / `ally-production-build` do **not** regenerate `bzImage.install`. Build the
  installed-path kernel explicitly with
  `FORCE=1 bash scripts/build-install-kernel.sh ally` (production:
  `... ally ally-production`); the USB targets invoke it. The script temporarily mutates the
  tracked Ally kernel config — check `git status` afterwards.
- USB targets require `scripts/flash-usb.sh <image>` to actually write media; `make
  ally-dev-flash` / `ally-prod-flash` / `intel-dev-flash` only print that command. See
  `ally-images` and `RECIPES/04-build-and-flash-ally.md`.
- Rebuild one stale package:
  `make -C buildroot BR2_EXTERNAL="$PWD/br2-external" O="$PWD/output/<target>" <pkg>-rebuild`;
  prove it inside `rootfs.squashfs` (recipe 07). Kernel firmware changes need
  `linux-firmware-rebuild`, not `-reinstall`.
- Installed-path kernel and update bundle: `bzImage.install` is the boot payload in the v3
  `.playosb`; the live `bzImage` is the USB/live kernel (`playos.live=1` vs
  `playos.installed=1`).

## 3. Validation matrix

Host/static:

```sh
bash scripts/verify-versions.sh
bash -n scripts/qemu-boot-check.sh scripts/qemu-pivot-check.sh \
  scripts/qemu-update-e2e.sh scripts/qemu-install-check.sh \
  scripts/qemu-recovery-check.sh scripts/qemu-boot-manager-check.sh \
  scripts/emulator-run.sh scripts/build-install-kernel.sh \
  scripts/gfx-capability-check.sh scripts/boot-timeline.sh \
  scripts/create-update-bundle.sh scripts/verify-versions.sh
for w in dev-release.yml release.yml qemu-build.yml intel-build.yml \
         production-build.yml device-test.yml device-bench.yml; do
  gh workflow view "$w" >/dev/null
done
```

Host unit tests per repo follow `RECIPES/01-run-host-tests.md`; spec checks are
`bash ../playos-spec/tools/check-sprints.sh` and `mdbook build`; memory-map checks are
`bash ../playos-memorymap/tools/check-map.sh`.

QEMU (KVM strongly recommended):

```sh
bash scripts/qemu-boot-check.sh              # dev image; expect playos-init PID 1 + 7.x banner
bash scripts/qemu-boot-check.sh --production # Ally production image
make qemu-pivot-check                        # A/B pivot + forced rollback
make qemu-update-e2e                         # 21 checks
make qemu-shell-update-e2e                   # 26 checks; KVM required
bash scripts/qemu-boot-manager-check.sh
bash scripts/qemu-update-check.sh --image output/ally/images/rootfs.squashfs
```

Emulator (payload from an Ally build or SDK build):

```sh
make emulator-build
make emulator-run ARGS='--game-dir output/ally/target/usr/share/playos/games/com.playos.sample-bunnymark --game-id com.playos.sample-bunnymark --timeout 300'
```

Expect `compositor rendered the game` / `emulator run PASSED`; TCG is accepted, no FPS
claim. Intel build is `make intel-build` only; hardware boot is not claimed.

ROG Ally (dev image, SSH/devd):

```sh
TARGET=$(python3 ~/playos/playos-tools/tools/playos-dev/playos_dev.py discover \
  | awk 'NR==1{print $2}' | cut -d: -f1)   # or pass the discovered host explicitly
bash scripts/gfx-capability-check.sh --build --root --sandbox --host "$TARGET"
ssh root@"$TARGET" 'uname -r; cat /proc/cmdline; cat /etc/playos/build-info; cat /EFI/playos/boot.json'
ssh root@"$TARGET" 'sh -s' < scripts/boot-timeline.sh
python3 ~/playos/playos-tools/tools/playos-dev/playos_dev.py --host "$TARGET" doctor
ls output/ally/target/usr/lib/libgallium-*.so   # Mesa version from artifact name
```

Also verify on device: DCN/AMDGPU, CS35L41 + ALC294, MT7921E Wi-Fi, xpad/HID, AMD-Vi IOMMU,
microcode, Landlock/seccomp with no warnings; raw GLES3/GL46/Vulkan WSI and raylib ES3/GL43
samples; `/proc/<game-pid>/status` shows `uid 1001`, `NoNewPrivs: 1`, `Seccomp: 2`. Templates
and sample builds are in `playos-raylib`; device loop in `rogallydeveloper`/RECIPES/05.
QEMU success never substitutes for hardware acceptance; record what is only QEMU-tested.

A/B update and tamper (only when authorized to update the device):

```sh
make update-bundle VERSION=<next>
python3 ~/playos/playos-tools/tools/playos-dev/playos_dev.py --host "$TARGET" \
  update output/images/playos-<next>.playosb --reboot
# read boot.json/slots; verify active slot, uname -r and build-info after boot
```

The update writes the **inactive** slot; keep a healthy rollback slot. Tamper test: make a
byte-flipped copy, send it through the same update path (no reboot), expect
`apply_failed: ApplyUpdate failed: … (invalid_bundle)` and an unchanged active slot; remove
the staged test bundle from `/data/updates` afterwards.

## 4. Tag and release flow

Image workflows are **manual-only** (a push does not build images):

```sh
gh workflow run qemu-build.yml --ref main
gh workflow run intel-build.yml --ref main
gh workflow run production-build.yml --ref main
gh run list --workflow qemu-build.yml
gh run watch
```

Full dry runs (build + verify artifacts, upload workflow artifacts, **publish nothing**):

```sh
gh workflow run dev-release.yml --ref main   # Ally dev + Intel + Ally prod + checksums
gh workflow run release.yml --ref main       # production release pipeline
```

Tags are the only automatic builds; **confirm the version and that `main` is pushed with the
user before tagging**, then:

```sh
git tag dev-v<X.Y.Z> && git push origin dev-v<X.Y.Z>   # dev: ally-dev + dev-channel
git tag v<X.Y.Z>     && git push origin v<X.Y.Z>       # production: release.yml
```

`dev-v*` runs `dev-release.yml`: Ally dev + `dev-channel`, publishing fixed-name assets
(`playos-update.json`, `.sig`, `playos-dev-rog-ally-update.playosb`) to the `dev-latest`
prerelease; Intel/prod/dry-run aggregate jobs are skipped on tags. Device dev channel URL is
`releases/download/dev-latest/playos-update.json`. `v*` runs `release.yml`: production image,
signed `.playosb`, SDK tarball, checksums and GitHub Release. Verify with `gh release view
dev-latest` / `gh release view v<X.Y.Z>` and `scripts/playos-update-verify`. Device bench/test
workflows are `device-test.yml` and `device-bench.yml` (`workflow_dispatch` only).

## 5. Gotchas that cost hours

- **Embedded initramfs:** every PlayOS kernel embeds `rootfs.cpio`
  (`BR2_TARGET_ROOTFS_INITRAMFS=y`); do **not** also pass `-initrd` to QEMU — the double unpack
  panics in `do_populate_rootfs` (`write error`). QEMU/emulator scripts already omit it.
- **`build-install-kernel.sh` mutates tracked `br2-external/board/ally/linux.config`**
  (`playos.live=1`/`playos.installed=1` swap); restore/check `git status` after running it.
- **Stale Buildroot output:** reused `output/<target>` keeps old `host-python-*` stamps and
  host scripts (`ModuleNotFoundError: flit_core`, `FileExistsError: host/bin/...`) and old
  versioned target files. Clean the output or remove stale dirs before rebuilding; verify
  versions inside artifacts, not in build logs (`G-006`, `G-046`).
- **binutils 2.46+:** `objcopy --target` is strict; use `--output-target=efi-app-x86_64`.
- **`make help` hides digit targets:** its grep is `^[a-zA-Z_-]+:`, so `qemu-update-e2e` and
  `qemu-shell-update-e2e` do not appear; verify them with `make -n <target>` or the Makefile.
- **Kernel hash files:** `br2-external/board/patches/linux/linux.hash` and
  `.../linux-headers/linux-headers.hash`; keep `board/patches/linux/0001-c23-bool-fix.patch`.
  A version subdirectory under `board/patches/linux/` shadows the board patch.
- **Old Buildroot remote:** a stale `buildroot/` checkout on `git.buildroot.net` fails
  `make setup`; point `origin` at GitHub or delete `buildroot/`.
- **Wi-Fi after an update:** if ARP/beacons work but unicast TCP/SSH times out, reconnect
  Wi-Fi from the Ally's Network screen before blaming sshd/image (`G-046`).
- **No publishing during validation:** `git tag`, tag pushes, publishing `gh workflow run`,
  and USB/flash actions stay out of dry-run checks; use `gh workflow view` and dispatch
  dry-run workflows only when authorized. Flashing is destructive: require explicit device
  naming/authorization and never pipe `YES`.

## 6. Evidence and close-out

- Record in the sprint Result: exact commands, exit/check counts (e.g. 21/21, 26/26), image
  paths and hashes (`sha256sum`), package/kernel versions inside artifacts, boot-timeline
  delta, on-device log lines and screenshot hashes, workflow run URLs and tag/bundle names.
- Update `playos-spec` sprint Result/roadmap, `playos-memorymap/STATUS.md` (+ `G-###` for a
  new trap), and pins in `versions.lock`; run `verify-versions.sh`, `check-map.sh`,
  `check-sprints.sh`; commit per repo (`subsystem: imperative summary`) and merge to `main`
  when the user authorizes pushes.
- Pointers: `../playos-memorymap/RECIPES/{01,03,04,05,06,07,12,13,19}-*.md`,
  `../playos-memorymap/08-gotchas.md` (G-006, G-015, G-044, G-046),
  `../playos-memorymap/STATUS.md`, `../playos-spec/src/build-guide.md`, repo `AGENTS.md`,
  root `/home/nikmes/playos/AGENTS.md`, and skills `ally-images`, `rogallydeveloper`,
  `playos-raylib`.
- Update this skill whenever the Makefile targets, scripts, workflows, pins or release
  mechanics change; re-run the dry-run checklist and bump `last-verified`.
