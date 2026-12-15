---
name: playos-raylib
description: Build a PlayOS game, demo, or tool with the PlayOS SDK and the vendored Raylib 6.0 bundle — scaffold, device/desktop/emulator builds, assets, audio, shaders, packaging, Ally deployment
whenToUse: When asked to build or prototype a game, demo, or program for PlayOS with raylib, add a raylib sample, get raylib assets/audio/shaders working under the SDK, package an SDK-built game into the image, or run one on the Ally
arguments:
  - project
---

`$project` is the project directory. If it is empty, use a new directory under
`~/playos-games/` and say which one you chose. The SDK is self-contained: the project does
**not** need to live inside the PlayOS workspace.

This is the canonical procedure for writing a Raylib 6.0 program against the PlayOS SDK.
The reference implementation it is derived from is `playos-samples/sdk-reference/`; read it
when you need a second example or the exact evidence shape for all three profiles.

## 0. The three profiles — one source, three builds

| Profile | Toolchain | Raylib backend | libplayos | Use |
|---|---|---|---|---|
| `device` | musl cross | `PLATFORM_PLAYOS` (Wayland/EGL, **GLES 3.0**) | real evdev | the shippable `bin/game` |
| `desktop` | host gcc | upstream desktop backend (**GL 3.3 core**) | stub shim | fast iteration in a window |
| `emulator` | musl cross | same as `device` | same as `device` | the device binary inside QEMU |

Never fork the source per profile, and never build the device profile with the host compiler.
A glibc binary cannot run on the device.

## 1. Preconditions

```sh
export PLAYOS_SDK=/home/nikmes/playos/playos-tools/sdk

test -x "$PLAYOS_SDK/toolchain/bin/x86_64-buildroot-linux-musl-gcc" || echo "SDK toolchain missing"
ls "$PLAYOS_SDK/include/raylib.h" "$PLAYOS_SDK/lib/libraylib.so" \
   "$PLAYOS_SDK/desktop/raylib/lib/libraylib.so" "$PLAYOS_SDK/desktop/install/lib/libplayos.so"
```

If any artifact is missing or older than the image you are targeting, regenerate the SDK
from a completed Ally build:

```sh
cd /home/nikmes/playos/playos-refdistro
scripts/export-sdk.sh output/ally
```

`PLAYOS_SDK` must be exported for every build script and for the CMake toolchain file.

## 2. Scaffold

Copy the runnable template, then rename the project and its manifest id:

```sh
SKILL=/home/nikmes/playos/playos-refdistro/.kimi-code/skills/playos-raylib
PROJECT="$HOME/playos-games/my-playos-game"   # replace with the requested path
mkdir -p "$(dirname "$PROJECT")"
[ -e "$PROJECT" ] || cp -a "$SKILL/templates" "$PROJECT"
```

Layout:

```text
<project>/
├── CMakeLists.txt          # same file works for all three profiles
├── manifest.json           # id, name, version, executable, api_version, ...
├── src/main.c              # the program
├── assets/                 # optional: icon.png, textures, fonts
└── resources/              # optional: shaders, models, audio, data
```

Edit `manifest.json` first. At minimum change `id`, `name`, `version`, and `description`.
The `id` must be unique and becomes the on-device directory name
(`/data/games/<id>/`); the shell rejects a manifest whose `id` differs from its directory.

Required fields:

```json
{
  "id": "com.example.mygame",
  "name": "My PlayOS Game",
  "version": "1.0.0",
  "executable": "bin/game",
  "api_version": 1,
  "graphics": "gles3",
  "architecture": "x86_64",
  "controllers": true,
  "network": false,
  "description": "One sentence shown in the library."
}
```

- `executable` is relative to the game directory. Keep `bin/game`.
- `api_version` must be `<= PLAYOS_API_VERSION` (currently `1`).
- Add `"icon": "assets/icon.png"` only when you ship `assets/icon.png`.
- `network` stays `false`: there is no network path for games in the MVP.

## 3. Source contract — encode these invariants

The template already does all of this. Keep them when you replace its body.

1. **One mutable state struct per process.** No other globals.
2. **Poll the lifecycle every frame** and act on all five events. `TERMINATE` is the only
   reliable exit; on the device `WindowShouldClose()` is never fed by the PlayOS backend.
3. **Never skip `EndDrawing()`.** On the PlayOS backend `PollInputEvents()` runs inside
   `EndDrawing()`, so skipping it stops pumping Wayland and the compositor kills the client
   (~1.5 s). While backgrounded draw a cheap frame (or an empty one) and *then* sleep.
   `WaitTime(0.05); continue;` before `EndDrawing()` is the bug — do not copy it from the
   older samples; only `invaders` was fixed.
4. **`playos-init` will `SIGSTOP` a backgrounded game after 500 ms.** That is the
   non-cooperative fallback, not an error. Keep the loop in a state where `SIGCONT` resumes
   cleanly.
5. **Write only through the storage API.** The game directory is read-only (Landlock
   `LL_GAME_RO`). Writable paths are the per-game `saves/` and `cache/` returned by
   `playos_storage_get_saves_path()` / `_get_cache_path()`, plus `/tmp`.
6. **Assets must live inside the game directory.** Landlock allows the game dir, the musl
   loader/libs, `/dev/snd`, `/dev/input`, `/dev/dri`, `/dev/shm`, `/sys` and the ALSA config.
   Reading `~/...`, `/usr/share/...`, or `../` assets is denied on the device.
7. **Use `PLAYOS_LOG_*`, not `printf`**, for anything worth keeping. Logs land in
   `/data/log/game-<id>-stderr.log`.
8. **UI dimensions are fractions of `GetScreenWidth()`/`GetScreenHeight()`.** On the device
   the window is fullscreen and the compositor overrides the `InitWindow()` size; do not
   assume 1280x720.
9. **Do not use mouse/keyboard for gameplay.** The PlayOS backend ignores keyboard and mouse
   (the shell owns evdev). Use raylib gamepad index 0 and touch; keyboard fallbacks are for
   the desktop profile only.
10. **Do not open the control socket, DRM/KMS, or compositor internals.** `libplayos` plus
    raylib is the whole surface.

## 4. Build

```sh
cd "$PROJECT"

# Device (musl) — shippable artifact
"$PLAYOS_SDK/scripts/build-device.sh" . build-device
file build-device/bin/game      # interpreter must be ld-musl-x86_64.so.1

# Desktop (native window) — same source, host toolchain
"$PLAYOS_SDK/scripts/build-desktop.sh" . build-desktop
file build-desktop/bin/game     # glibc, links the SDK's libraylib/libplayos
```

The scripts run CMake for you; you do not need to configure by hand. Build output stays in
`build-device/` and `build-desktop/` — never commit them.

## 5. Run and iterate

**Desktop** (fastest loop; needs a display):

```sh
cd "$PROJECT"                   # cwd matters: asset paths are relative
./build-desktop/bin/game
```

The desktop shim makes lifecycle calls no-ops, maps host input to the controller API, stores
saves under `$XDG_DATA_HOME/playos` (or `~/.local/share/playos`), and logs to stderr.
Keyboard-as-controller (Linux): WASD = left stick, arrows = d-pad, Z/X/C/V = A/B/X/Y,
Q/E = L1/R1, Enter/Backspace = Start/Select. Raylib's own keyboard/gamepad input also works.

**Emulator** (device artifact, no hardware):

```sh
# once, from refdistro:
(cd /home/nikmes/playos/playos-refdistro && make emulator-build)

cd "$PROJECT"
PLAYOS_REFDISTRO=/home/nikmes/playos/playos-refdistro \
  "$PLAYOS_SDK/scripts/build-emulator.sh" . build-emulator --timeout 150
```

The runner exits `0` only when init launched the game and the compositor rendered a surface.
It is headless by default; add `--display sdl` for a window and `--gamepad /dev/input/eventN`
to pass a real pad through. Input fidelity remains a human check.

Without KVM access QEMU falls back to TCG: the default 90 s timeout can expire before
autostart, so pass `--timeout 150` (or more) and `--keep` to inspect the serial log.

**Device** — use the `rogallydeveloper` skill and its SDK-game recipe. The short form:

```sh
ALLY=<ally-ip>   # from the rogallydeveloper skill; Settings → Network on the device
GAME_ID=$(sed -n 's/.*"id"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' manifest.json | head -1)
DEV=/home/nikmes/playos/playos-tools/tools/playos-dev/playos_dev.py

rm -rf /tmp/game-payload && mkdir -p /tmp/game-payload/bin
cp build-device/bin/game /tmp/game-payload/bin/game
cp manifest.json /tmp/game-payload/
for d in assets resources; do [ -d "$d" ] && cp -a "$d" /tmp/game-payload/; done
tar -czf "/tmp/$GAME_ID.tar.gz" -C /tmp/game-payload .

python3 "$DEV" --host "$ALLY" games terminate 2>/dev/null || true
ssh root@"$ALLY" "rm -rf '/data/games/$GAME_ID.new' && mkdir -p '/data/games/$GAME_ID.new' &&
  tar -xzf - -C '/data/games/$GAME_ID.new'" < "/tmp/$GAME_ID.tar.gz"
ssh root@"$ALLY" "rm -rf '/data/games/$GAME_ID.old';
  mv '/data/games/$GAME_ID' '/data/games/$GAME_ID.old' 2>/dev/null;
  mv '/data/games/$GAME_ID.new' '/data/games/$GAME_ID';
  chmod -R a+rX '/data/games/$GAME_ID'"

python3 "$DEV" --host "$ALLY" games launch "$GAME_ID"
python3 "$DEV" --host "$ALLY" logs init --grep "spawning game" --lines 20
ssh root@"$ALLY" "tail -20 '/data/log/game-$GAME_ID-stderr.log'"
```

Add `assets/` and `resources/` to the tar exactly as above: the device runs with the game
directory as cwd, so relative paths resolve there. Use `games terminate`, never `kill` by PID.

## 6. Ship it in the image (optional)

To make the program a first-boot library title, it must be built and installed by Buildroot:

- For a demo that belongs with the reference samples, add build/install commands to
  `playos-refdistro/br2-external/package/playos-samples/playos-samples.mk` (the package
  compiles each sample directly with `$(TARGET_CC)`, not through its CMakeLists).
- Otherwise create a small `generic-package` under `br2-external/package/<name>/` and add it
  to the relevant defconfig and `versions.lock`.
- Install the binary, manifest, icon, and resources under
  `$(TARGET_DIR)/usr/share/playos/games/<id>/`.

`playos-init` copies `/usr/share/playos/games/*` into `/data/games/` **only on the first boot
of a fresh `/data`**. An existing device keeps its old copy; update it by replacing
`/data/games/<id>/` (the SSH path above) or by wiping `/data` on a fresh flash.

After changing a local package, rebuild it for the specific output and verify the binary
inside `images/rootfs.squashfs`; Buildroot sometimes ships a stale one (see the
`rebuild-stale-package` recipe in the memory map).

## 7. What the Raylib bundle gives you

| Capability | Works on device | Notes |
|---|---|---|
| 2D shapes, textures, render textures, text | yes | use `GetScreenWidth()/Height()` fractions |
| 3D models, glTF/GLB/OBJ, camera | yes | custom shaders need the ES/desktop variant rule |
| Fonts (TTF/OTF), sprites, animation | yes | ship the font file in `assets/` |
| Audio: WAV/OGG/MP3/FLAC | yes | raylib audio via miniaudio/ALSA; see below |
| Gamepad (index 0) | yes | fed from `libplayos`; reserved SYSTEM/QUICK_MENU are stripped |
| Touch | yes | `GetTouchPosition()` is fed from the panel on device |
| Keyboard/mouse | desktop only | the PlayOS backend intentionally ignores them |
| Screenshots via `TakeScreenshot()` | yes, with a cache path | cwd is read-only; pass an absolute path under `playos_storage_get_cache_path()` |
| Networking | no | no game network path in the MVP |
| Custom shaders | yes, with variants | device is GLSL ES 3.00, desktop is GLSL 330 |

Audio rules: one process owns the ALSA PCM at a time (ADR-0007). Call
`InitAudioDevice()` after `InitWindow()`, stop or pause streams on `BACKGROUND`/`SUSPEND`,
resume on `FOREGROUND`/`RESUME`, and `CloseAudioDevice()` before exit. `playos_audio_*` only
controls the system master volume; it is not a streaming API.

## 8. Custom shaders: two variants, one loader

The device raylib is built with `OPENGL_VERSION "ES 3.0"`; the desktop raylib uses raylib's
default OpenGL 3.3 **core** context. A `#version 300 es` shader fails on desktop, and a
`#version 330` shader fails on device. Ship both and fall back:

```c
static Shader load_portable_shader(const char *name)
{
    char gl_vs[512], gl_fs[512], es_vs[512], es_fs[512];
    snprintf(gl_vs, sizeof(gl_vs), "resources/%s_gl.vs", name);
    snprintf(gl_fs, sizeof(gl_fs), "resources/%s_gl.fs", name);
    snprintf(es_vs, sizeof(es_vs), "resources/%s_es.vs", name);
    snprintf(es_fs, sizeof(es_fs), "resources/%s_es.fs", name);

    Shader s = LoadShader(gl_vs, gl_fs);          /* desktop GL 3.3 */
    if (!IsShaderValid(s)) {
        UnloadShader(s);                          /* safe on a failed shader */
        s = LoadShader(es_vs, es_fs);             /* device GLES 3.0 */
    }
    return s;
}
```

- ES fragment shaders need `#version 300 es` and `precision mediump float;`.
- Desktop shaders need `#version 330` and `out vec4 finalColor;`.
- Raylib's built-in shaders are portable; only `LoadShader()` with your own files needs this.
- Keep both files in `resources/`; they are part of the payload.

## 9. Troubleshooting

| Symptom | Cause | Fix |
|---|---|---|
| `error: PLAYOS_SDK must point...` | env not exported | `export PLAYOS_SDK=...` in the same shell |
| device binary runs on host / `not found` on device | built with host gcc | rebuild with `build-device.sh`; check `file` says `ld-musl-x86_64.so.1` |
| desktop window fails to open | no `DISPLAY`/`WAYLAND_DISPLAY` | run in a graphical session; rebuild the desktop raylib with Wayland support if needed |
| shader fails only on desktop | `#version 300 es` | ship a `#version 330` variant and use `IsShaderValid` fallback |
| shader fails only on device | `#version 330` / no precision | ship the ES 3.00 variant with `precision mediump float;` |
| assets load on desktop, not on device | relative path resolved outside the game dir | keep assets under the project and run the desktop binary from the project root |
| `cannot open file` for saves | writing into the game dir | use `playos_storage_get_saves_path()` / `_get_cache_path()` |
| game disappears after the overlay opens | backgrounded path skipped `EndDrawing()` | draw and `EndDrawing()` before sleeping |
| `game executable not runnable` on launch | manifest `executable` wrong or tar missing `bin/game` | keep `"executable": "bin/game"`; verify the staged tree |
| game missing from the library | manifest invalid or `id` != directory name | the shell requires the directory name to equal `id` |
| black/hung session after a failed launch | G-027: first-frame rule | ensure the program presents a frame; recover by reboot if the compositor is stuck |
| ALSA busy / no sound | another process owns the PCM | stop the other audio owner; close the device on exit |

## 10. Done checklist

- [ ] `manifest.json` id/name/version/description edited; `id` will be the directory name.
- [ ] Device build succeeds and `file` reports the musl interpreter.
- [ ] Desktop build succeeds; the program runs in a window from the project root.
- [ ] Emulator run exits 0 (if an emulator image is available).
- [ ] Backgrounding keeps the process alive and near-idle; foreground resumes.
- [ ] Saves/cache use the storage API; no writes inside the game dir.
- [ ] Assets and shaders are inside `assets/` / `resources/` and work on the device.
- [ ] Logs show a clean start and a clean `TERMINATE` exit, not a crash.
- [ ] On-device launch shows a first frame and returns to the shell on Quit Game.
