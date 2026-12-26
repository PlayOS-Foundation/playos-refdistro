---
name: rogallydeveloper
description: ROG Ally on-device dev loop — SSH, network triage, hot-swap a new shell/assets without reflashing, deploy SDK-built games, read logs, roll back
type: prompt
whenToUse: When asked to SSH to the Ally, run a new shell or an SDK-built game on device, hot-swap without burning USB, debug why the Ally is unreachable, or verify a UI/game change on hardware
arguments:
  - target
---

`$target` is the Ally's IP (for example `192.168.0.115`). If it is empty, ask for it;
start from the refdistro repository:

```sh
cd /home/nikmes/playos/playos-refdistro
```

A shell-only change **does not need a new USB image**. Rebuild the target shell, stream it
to `/data`, bind-mount it over the read-only rootfs, and let `playos-init` restart the shell.

For a game or sample built with the PlayOS SDK rather than the shell, use the recipe at the
end of this file.

## What is already on a dev image

| Path / service | Purpose |
|---|---|
| `/usr/sbin/playos-devd` | dev companion; supervised by init, not in production |
| `/etc/playos/devd.enable` | marker that lets init auto-spawn devd |
| `/etc/playos/build-info` | OS version + pinned spec/shell/init SHAs |
| `/run/playos/devd.token` | per-boot token (0600 root) |
| `/run/playos/devd.ready` | written after the Unix listener is bound |
| `/data/log/devd.log` | audit/startup log of the companion |
| `/data/config/profiles.json` | local user registry (default `Player 1`, active pointer) |
| `/data/profiles/<id>/` | per-user saves, cache, screenshots and settings (Sprint 21) |

The host tooling lives in **`playos-tools/tools/playos-dev/`**:

- `playos_dev.py` — CLI (doctor/status/push/hotswap/deploy/shot/logs/restart/rollback/bench/update/reboot/display/config/games (list/launch/terminate/deploy)/slots/discover/targets/crashes/perf/stream/input/seq/test). `deploy` is the shell/compositor/overlay hot-swap; `games deploy` (Sprint 94) atomically installs a staged payload directory or ustar `.tar` to `/data/games/<id>`.
- `playos_dev_mcp.py` — stdio MCP server (23 tools)

Health check without the CLI:

```sh
ssh root@$target '
  pidof playos-devd
  cat /run/playos/devd.ready 2>/dev/null
  tail -5 /data/log/devd.log
'
```

If `devd.ready` is missing: check `/etc/playos/devd.enable` and `/usr/sbin/playos-devd`, and
`grep "dev companion" /data/log/init.log`. Production images have neither. If the log says
`tcp listener 127.0.0.1:7788 unavailable`, bring `lo` up (`ifconfig lo up`) and restart devd;
newer builds retry the bind automatically. If the port accepts but no `hello` arrives, see
G-038 (console fd bug) — use the fixed image.

If you killed devd several times, init hits its restart limit and leaves it down. Bring it up
by hand for the rest of the boot (the supervised instance returns after reboot):

```sh
ssh root@$target 'setsid /usr/sbin/playos-devd >/data/log/devd-stderr.log 2>&1 </dev/null &'
```

The token is per boot (`/run/playos/devd.token`); the CLI fetches it over the tunnel, so a
manually started devd is still reachable as long as SSH works.

## Local users and the boot picker (Sprint 21)

A normal boot lands on **"Who's using this console?"**, not the Media Bar. A fresh install
seeds exactly one local user: id `default`, name **Player 1**, colour `blue` (existing saves,
screenshots and settings migrate into it on upgrade via `/data/profiles/.migrated-v1`).
`Guest` is an implicit ephemeral profile; `Add User` creates `u2`, `u3`, … with no product
limit (no PIN/age/account restriction).

- **Picker:** the active/last-used user is highlighted; A (`SOUTH`) signs in; X (`WEST`)
  opens Manage (rename, colour, delete with data choice); L1/R1 pages; **START** opens the
  console power menu (Rest Mode / Restart / Turn Off with confirmation); B backs out of
  sub-modals (or cancels Switch User).
- **Log out / switch user:** System rows 8-9 are **Switch User** and **Log Out**. Switch
  User opens the picker and B returns to the signed-in session; Log Out flushes settings,
  clears the signed-in state and forces the picker.
- **Restarting the shell** (hot-swap, `deploy`, `restart shell`) returns to the picker.
  With the devd virtual pad (`input attach` before `restart shell`), press `SOUTH` to sign
  in the active profile. The virtual pad matches the Xbox 360 DB entry, so the shell's X
  action is injected as `NORTH` (and Y as `WEST`) if you need Manage.
- **Paths:** saves/cache/screenshots live under `/data/profiles/<id>/{saves,cache,screenshots}/`;
  `/data/games` stays shared. Pre-S21 `/data/saves` and `/data/screenshots` are moved into
  `default` and are absent on S21 images. Game save paths are handed to games via
  `PLAYOS_PROFILE_ID` / `PLAYOS_SAVE_PATH`; use `/data/profiles/<id>/saves/<game-id>` when
  inspecting (a game can only write its active profile's path — Landlock denies others).
- **Settings split:** `/data/config/settings.json` holds system keys (`hdmi_mode`,
  `time_zone`, `brightness`, `volume`); per-user keys (`theme`, `accent`, `status_bar`,
  `screenshot`, `reduce_motion`, `ui_sounds`, `favorites`) live in
  `/data/profiles/<id>/settings/settings.json`. `playos-dev config get/set` targets the
  active profile (except `hdmi_mode`, which is system-wide).
- **devd awareness:** `status` reports `profile {id, name, color, guest}`; `doctor` includes
  a `profile` check; `shot`/`stream` find the newest screenshot across all profile
  directories (plus legacy `/data/screenshots`), and `download` resolves by filename.

## Fast path: `playos-dev` (Sprint 30)

If the device runs the dev companion, use the typed CLI instead of the manual steps:

```sh
cd /home/nikmes/playos/playos-tools/tools/playos-dev

# health (doctor is green only when build-info, shell, icons, logs, network are sane)
python3 playos_dev.py --host $target doctor
python3 playos_dev.py --host $target status

# verified push + bind mount + shell restart (old/new PIDs returned)
python3 playos_dev.py --host $target deploy \
  ../../../playos-refdistro/output/ally/target/usr/bin/playos-shell \
  --assets ../../../playos-refdistro/output/ally/target/usr/share/playos-shell/assets

# S94: atomic game deploy (payload dir or ustar tar) — or use the SDK CLI:
#   playos deploy . --host $target / playos run --profile device --host $target
python3 playos_dev.py --host $target games deploy /tmp/game-payload --replace-running
python3 playos_dev.py --host $target logs game:<id> -f

# inspect, stream, measure, roll back
python3 playos_dev.py --host $target shot --out /tmp/ally.png
python3 playos_dev.py --host $target logs shell -f
python3 playos_dev.py --host $target bench 6
python3 playos_dev.py --host $target rollback

# S44 observability
python3 playos_dev.py --host $target crashes          # dmesg + newest crash marker + log context
python3 playos_dev.py --host $target perf             # fps p50/p95/max, CPU/RSS, GPU
python3 playos_dev.py --host $target stream --seconds 10 --fps 1 --out /tmp/frames

# resumable raw upload
python3 playos_dev.py --host $target push FILE --dest /data/x --raw
python3 playos_dev.py --host $target push FILE --dest /data/x --raw --resume-id <id>

# S45 device farm
python3 playos_dev.py targets --refresh          # stable ids, labels, caps
python3 playos_dev.py test --suite smoke --target <id>
python3 playos_dev.py test --all --suite smoke --jobs 2 --report /tmp/report.json
```

`targets --refresh` listens for beacons and merges `id`/`caps` into
`~/.config/playos-dev/targets.json`; labels and cap overrides are user data and
survive refreshes. A suite holds a per-device `flock` for the whole run: a
second run returns `device_busy` with the holder, or waits with `--wait-lock`.
Reports land in `output/tests/<run>/report.json` plus one per target. Suite
steps accept `timeout_ms`, `retries`, `requires` (caps/labels; missing →
`skipped` with `missing_cap:<x>`) and `optional`.

`crashes` is the first stop after a service dies: it quotes the lines around the newest
`Assertion`/`segfault`/`signal=` marker from the owning log. Coredumps are **not** produced
(`core_pattern=core`, no `RLIMIT_CORE`), so `/data/cores` is best-effort only.

`perf` reads the shell's 5 s `fps (… p50=… p95=… max=…)` line plus 250 ms CPU/RSS per
service and GPU sysfs. If the fps block is empty the shell is still starting — retry.

`stream` is opt-in, 1–2 fps, at most 60 s; frames are dropped rather than buffered when the
link is slow. A `push --raw` that drops mid-frame detaches its staging file; re-send with
`--resume-id <id>` (returned by the first `push_begin`) to continue from `received`. Resume
only survives while the same devd process runs — a fresh push without an id discards the
stale partial.

It fetches the per-boot token and opens the SSH tunnel itself. If the host key changed after
a reinstall, pass `--ssh-known-hosts ~/.ssh/known_hosts` (after `ssh-keygen -R <ip>`).

### Screenshot every panel without a controller

The shell accepts a dev-only start screen (`PLAYOS_DEBUG_SCREEN` env, or the first line of
`/data/config/shell-debug-screen`). On images with UINPUT (S43+) prefer the virtual-pad
input suite; the debug screen is the quickest way to capture a specific panel. Names:
`users`, `home`, `settings`, `display`, `audio`, `power`, `input`, `appearance`, `network`,
`system`, `recovery`, `installer`. `users` forces the Sprint 21 user picker; `home` jumps
past the picker without signing in (use the normal boot + `SOUTH` for a signed-in Home with
the user chip).

```sh
echo system | ssh root@$target 'cat > /data/config/shell-debug-screen'
python3 playos_dev.py --host $target restart shell
sleep 4
python3 playos_dev.py --host $target shot --out /tmp/ally-system.png
# OCR is the practical eye on the host:
tesseract /tmp/ally-system.png - | sed '/^$/d' | head -20
```

Remove the file (`rm /data/config/shell-debug-screen`) when done so the next boot returns
to the normal **user picker**. This validates rendering/layout only — input handling still
needs a human on hardware.

### MCP

Register the stdio server once (user-level config):

```json
"playos-ally": {
  "command": "python3",
  "args": ["/home/nikmes/playos/playos-tools/tools/playos-dev/playos_dev.py",
           "--host", "<ally-ip>", "mcp"],
  "toolTimeoutMs": 60000
}
```

The tools are `mcp__playos-ally__dev_doctor`, `dev_status`, `dev_deploy`, `dev_hotswap`,
`dev_update`, `dev_reboot`, `dev_display`, `dev_config`, `dev_games` (`action:
list|launch|terminate|deploy`; deploy takes a payload dir/tar and `replace_running`),
`dev_slots`,
`dev_discover`, `dev_targets`, `dev_deploy_all`, `dev_input`, `dev_test`,
`dev_screenshot`, `dev_logs`, `dev_restart`, `dev_rollback`, `dev_bench`,
`dev_crashes`, `dev_perf`, `dev_stream`. Edits apply to new sessions; verify with `/mcp`.

Recipe 13 has the full troubleshooting list; the manual sections below remain the fallback
when devd is absent.

## 1. Confirm it is the Ally, not just any host

```sh
ping -c2 -W1 $target
timeout 5 bash -c "echo > /dev/tcp/$target/22" && echo "22 open"
ssh-keygen -R "$target" 2>/dev/null || true   # reflashed images change host keys
ssh -o StrictHostKeyChecking=accept-new root@$target \
  'uname -a; ps w | grep -E "dropbear|playos-(init|shell|compositor)" | grep -v grep'
```

Expected: Linux `6.12.x`, Dropbear, `playos-compositor`, `playos-shell`. If port 22 is
closed, the device is not the **dev** image (production has no SSH) or `playos-net` failed.

### Network findings (2026-12-04)

- Wi-Fi can associate and still be useless for host→device traffic: the host's `wlo1` was
  on the SSID but its gateway was unreachable, and the Ally's `.115` ARP failed. The fix
  was **USB-C Ethernet**, not Wi-Fi.
- A USB-C cable from the Ally **directly to the host** is not a network link; the Ally does
  not expose a USB Ethernet gadget. The USB-C Ethernet adapter must go to the
  router/switch.
- After Ethernet came up, `.115` resolved (MAC `00:41:0e:f6:33:23`) and port 22 opened.
- Read the IP from **Settings → Network** on the Ally; the router client list is the other
  reliable source.

## 2. Build the target shell and payload

The host build is glibc and will not run on the musl image. Use the Buildroot target:

```sh
make ally-dev-usb-image          # ensures output/ally/target is current
rm -rf /tmp/shell-hotswap && mkdir -p /tmp/shell-hotswap
cp output/ally/target/usr/bin/playos-shell /tmp/shell-hotswap/playos-shell
cp -a output/ally/target/usr/share/playos-shell/assets /tmp/shell-hotswap/assets
tar -czf output/ally/images/playos-shell-hotswap.tar.gz -C /tmp/shell-hotswap .
sha256sum output/ally/images/playos-shell-hotswap.tar.gz
```

The whole `assets/` tree is included so fonts and `media_bar/icons/` stay available when the
directory is bind-mounted.

## 3. Copy it — Dropbear has no SFTP server

`scp` fails with `/usr/libexec/sftp-server: not found` on the dev image. Stream over SSH:

```sh
ssh -o StrictHostKeyChecking=accept-new root@$target \
  'cat > /data/playos-shell-hotswap.tar.gz' \
  < output/ally/images/playos-shell-hotswap.tar.gz
```

(OpenSSH `scp -O` may also work; the cat pipe is the reliable form.)

## 4. Hot-swap and restart

```sh
ssh -o StrictHostKeyChecking=accept-new root@$target '
  set -e
  rm -rf /data/shell-hotswap
  mkdir -p /data/shell-hotswap
  tar -xzf /data/playos-shell-hotswap.tar.gz -C /data/shell-hotswap
  mount --bind /data/shell-hotswap/playos-shell /usr/bin/playos-shell
  mount --bind /data/shell-hotswap/assets /usr/share/playos-shell/assets
  echo "old pid: $(pidof playos-shell)"
  kill $(pidof playos-shell)
  sleep 3
  echo "new pid: $(pidof playos-shell)"
  sha256sum /usr/bin/playos-shell
  strings /usr/bin/playos-shell | grep -m1 media_bar/icons || true
  ls /usr/share/playos-shell/assets/media_bar/icons 2>/dev/null || true
'
```

`playos-init` supervises the shell; killing it is the restart path. The screen blanks
briefly, and the new shell starts on the **user picker** (Sprint 21) — sign in with `SOUTH`
or use a debug screen. Never bind-mount the compositor or init.

## 5. Remote screenshot (SIGUSR1)

The shell accepts `SIGUSR1` as a dev-only screenshot trigger. On Sprint 21 images it writes
the composited frame to the **active profile's** screenshots directory,
`/data/profiles/<profile-id>/screenshots/playos-<epoch>.<ms>.png` (the signed-in user's
profile, or `default` before sign-in). `playos-dev shot` asks devd, which finds the newest
PNG across all profile directories (and legacy `/data/screenshots`).

```sh
# preferred: profile-aware via devd
python3 playos_dev.py --host $target shot --out /tmp/ally.png

# manual fallback (no SFTP on Dropbear; newest across profiles):
ssh root@$target 'kill -USR1 $(pidof playos-shell)'
sleep 2
ssh root@$target 'ls -t /data/profiles/*/screenshots/*.png /data/screenshots/*.png 2>/dev/null | head -1'
ssh root@$target 'cat "$(ls -t /data/profiles/*/screenshots/*.png /data/screenshots/*.png 2>/dev/null | head -1)"' > /tmp/ally.png
```

Then inspect/OCR it locally:

```sh
file /tmp/ally.png
tesseract /tmp/ally.png stdout
```

This is how the S28 Media Bar layout bugs were found: the focused game icon was drawn with its
left edge on the rail axis (overlapping the label) and rows were painted in index order so
neighbours covered the focus. Both were fixed in `f62d63f`.

## 6. Rebinding an existing hot-swap (busy mount)

A running shell keeps `/usr/bin/playos-shell` busy: a plain `umount` returns **Resource busy**
and a second `mount --bind` over the existing mount can fail with `ENOENT`. Use a lazy
unmount, then bind the new files, then restart:

```sh
ssh root@$target '
  umount -l /usr/bin/playos-shell 2>/dev/null || true
  umount -l /usr/share/playos-shell/assets 2>/dev/null || true
  mount --bind /data/shell-hotswap/playos-shell /usr/bin/playos-shell
  mount --bind /data/shell-hotswap/assets /usr/share/playos-shell/assets
  kill $(pidof playos-shell)
'
```

`mount --move` to a file target also failed with `ENOENT` in this BusyBox environment; the
lazy-unmount path is the reliable one. The old mounts are released after the old shell exits.

## 7. Verify

```sh
ssh root@$target '
  ps w | grep playos-shell | grep -v grep
  grep -aE "PlayOS Shell|media_bar|media_bar/icons|entering main loop|fps" \
       /data/log/shell-stderr.log | tail -20
'
```

Healthy evidence from 2026-12-04 (Media Bar icons build):

- new shell PID changed (335 → 575)
- `sha256sum /usr/bin/playos-shell` matched the host target
- all four icons loaded from `/usr/share/playos-shell/assets/media_bar/icons/`
- `media_bar: category 0 (Games), games 14`
- idle `7.4 fps (37 frames, 6.8ms/frame)`

Logs live in `/data/log/` and are append-only across boots: `shell-stderr.log`,
`compositor-stderr.log`, `init.log`, `boot-marks.log`.

## 8. Rollback

```sh
ssh root@$target '
  umount /usr/bin/playos-shell
  umount /usr/share/playos-shell/assets
  kill $(pidof playos-shell)
'
```

## 9. Persistence

The bind mounts last until reboot; after a reboot the image's original shell returns. To make
the change permanent, flash the rebuilt image (`ally-images` skill). Burn USB only for
kernel/initramfs/defconfig/partition changes, dependency changes, or release validation.

## Recipe: run an SDK-built game or sample on the Ally

Use this when the thing you changed is a **game**, not the shell: any sample under
`playos-samples/` or a third-party game built with the PlayOS SDK. No USB image is needed —
install the payload under `/data/games/<id>/` and let `playos-init` launch it through the
normal sandbox. The directory name must be the manifest `id`, not the source directory name.

### 1. Build the device artifact (musl)

```sh
export PLAYOS_SDK=/home/nikmes/playos/playos-tools/sdk
cd /home/nikmes/playos/playos-samples/bunnymark        # or any game with CMakeLists.txt
"$PLAYOS_SDK/scripts/build-device.sh" . build-device
file build-device/bin/game    # interpreter must be ld-musl-x86_64.so.1
```

If the SDK tree is missing or stale, regenerate it from a completed Ally build:

```sh
cd /home/nikmes/playos/playos-refdistro
scripts/export-sdk.sh output/ally
```

### 2. Stage the on-device layout

```sh
GAME_ID=$(sed -n 's/.*"id"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' manifest.json | head -1)
rm -rf /tmp/game-payload && mkdir -p /tmp/game-payload/bin
cp build-device/bin/game /tmp/game-payload/bin/game    # honor "executable" in the manifest
cp manifest.json /tmp/game-payload/
for d in assets resources; do [ -d "$d" ] && cp -a "$d" /tmp/game-payload/; done
tar -czf "/tmp/$GAME_ID.tar.gz" -C /tmp/game-payload .
```

### 3. Install it atomically over SSH

Dropbear has no SFTP server; stream a tar. Stop any running game first, unpack into a
sibling directory, then swap it in so a half-copied tree is never visible:

```sh
DEV=/home/nikmes/playos/playos-tools/tools/playos-dev/playos_dev.py
python3 "$DEV" --host $target games terminate 2>/dev/null || true

ssh root@$target "rm -rf '/data/games/$GAME_ID.new' &&
  mkdir -p '/data/games/$GAME_ID.new' &&
  tar -xzf - -C '/data/games/$GAME_ID.new'" < "/tmp/$GAME_ID.tar.gz"

ssh root@$target "rm -rf '/data/games/$GAME_ID.old';
  mv '/data/games/$GAME_ID' '/data/games/$GAME_ID.old' 2>/dev/null;
  mv '/data/games/$GAME_ID.new' '/data/games/$GAME_ID';
  chmod -R a+rX '/data/games/$GAME_ID';
  ls -l '/data/games/$GAME_ID/bin/game'"
```

### 4. Launch and verify

```sh
python3 "$DEV" --host $target games list                  # id, name, version, running
python3 "$DEV" --host $target games launch "$GAME_ID"     # LaunchGame on control.sock
python3 "$DEV" --host $target logs init --grep "spawning game" --lines 20
ssh root@$target "tail -20 '/data/log/game-$GAME_ID-stderr.log'"
python3 "$DEV" --host $target shot --out /tmp/ally-game.png
```

`games launch` only checks that the manifest is readable; `playos-init` does the real work —
it validates the manifest, applies Landlock/seccomp and the uid drop, then execs the binary.
Game stdout/stderr lands in `/data/log/game-<id>-stderr.log`. A new `/data/games` entry also
appears in the shell library; restart the shell only if the library does not pick it up.

### 5. Stop and clean up

```sh
python3 "$DEV" --host $target games terminate
ssh root@$target "rm -rf '/data/games/$GAME_ID' '/data/games/$GAME_ID.old'"
```

Keep the `.old` tree until the new build is verified, then delete it. Removing the directory
is the uninstall; there is no separate registration step.

Notes:

- Shipped samples are seeded from `/usr/share/playos/games/` **only on first boot** of a fresh
  `/data`, so replacing `/data/games/<id>/` is also how you update a shipped sample without
  reflashing.
- Assets and `resources/` must live inside `/data/games/<id>/`; the Landlock allowlist does not
  let a game read arbitrary paths.
- `touch-demo` and `osk-demo` ship a `CMakeLists.txt` and build with the SDK scripts like
  the other samples; the image package also compiles them directly.
- Exit a game with `games terminate` or the overlay's Quit Game; do not kill it by PID.

## QEMU caveat

QEMU cannot prove Ally frame budget or touch. For QEMU screenshots, use virtio-gpu
(`-vga none -device virtio-gpu-pci`); default stdvga `Virtual-1` can fail
`Atomic commit failed: Out of memory` and produce a black capture (G-037).
