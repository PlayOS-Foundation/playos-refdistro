---
name: playos-raylib
description: Build a PlayOS game, demo, or tool with the PlayOS SDK and the vendored Raylib 6.0 bundle — scaffold, device/desktop/emulator builds, assets, audio, shaders, .gpk packaging, PlayOS Store publishing, Ally deployment
whenToUse: When asked to build or prototype a game, demo, or program for PlayOS with raylib, add a raylib sample, get raylib assets/audio/shaders working under the SDK, package an SDK-built game into the image or publish a .gpk to the PlayOS Store/marketplace, or run one on the Ally
arguments:
  - project
---

`$project` is the project directory. If it is empty, use a new directory under
`~/playos-games/` and say which one you chose. The SDK is self-contained: the project does
**not** need to live inside the PlayOS workspace.

This is the canonical procedure for writing a Raylib 6.0 program against the PlayOS SDK
(current layered Sprint-57+ layout: raylib lives under `sdk/frameworks/raylib/`). The
reference implementation is `playos-samples/sdk-reference/`; read it when you need a second
example or the exact evidence shape for all three profiles.

For SDL3/Meson projects, raw GL/Vulkan, cloud services (leaderboards/achievements), or the
SDK layout/export itself, use the generic `playos-sdk` skill instead. For Ally deployment
mechanics see `rogallydeveloper`; for distribution/image builds see `playos-build-release`.

## 0. The three profiles — one source, three builds

| Profile | Toolchain | Raylib backend | libplayos | Use |
|---|---|---|---|---|
| `device` | musl cross | `PLATFORM_PLAYOS` (Wayland/EGL, **GLES 3.0** ES3 default, or desktop **GL 4.3 core** with `PLAYOS_RAYLIB_VARIANT=gl43`) | real evdev | the shippable `bin/game` |
| `desktop` | host gcc | upstream desktop backend (**GL 3.3 core**) | stub shim | fast iteration in a window |
| `emulator` | musl cross | same as `device` | same as `device` | the device binary inside QEMU |

Never fork the source per profile, and never build the device profile with the host compiler.
A glibc binary cannot run on the device.

## 1. Preconditions

```sh
export PLAYOS_SDK=/home/nikmes/playos/playos-tools/sdk

test -x "$PLAYOS_SDK/toolchain/bin/x86_64-buildroot-linux-musl-gcc" || echo "SDK toolchain missing"
ls "$PLAYOS_SDK/frameworks/raylib/include/raylib.h" \
   "$PLAYOS_SDK/frameworks/raylib/lib/libraylib.so" \
   "$PLAYOS_SDK/frameworks/raylib/lib/libraylib-gl43.so" \
   "$PLAYOS_SDK/frameworks/raylib/desktop/lib/libraylib.so" \
   "$PLAYOS_SDK/desktop/install/lib/libplayos.so" \
   "$PLAYOS_SDK/pkgconfig/playos.pc" \
   "$PLAYOS_SDK/frameworks/raylib/pkgconfig/raylib-playos.pc"
```

If any artifact is missing or older than the image you are targeting, regenerate the SDK
from a completed Ally build:

```sh
cd /home/nikmes/playos/playos-refdistro
scripts/export-sdk.sh output/ally
```

`PLAYOS_SDK` must be exported for every build script and for the CMake toolchain file.
The generated SDK payload (`toolchain/`, `include/`, `lib/`, `desktop/`, `frameworks/`,
`share/`) is gitignored and may contain stale files; re-run `export-sdk.sh` rather than
hand-editing it.

## 2. Scaffold

Copy the canonical raylib starter template, then rename the project and its manifest id:

```sh
TEMPLATE=/home/nikmes/playos/playos-tools/templates/raylib-game
PROJECT="$HOME/playos-games/my-playos-game"   # replace with the requested path
mkdir -p "$(dirname "$PROJECT")"
[ -e "$PROJECT" ] || cp -a "$TEMPLATE" "$PROJECT"
```

Layout (all files come from the canonical template):

```text
<project>/
├── CMakeLists.txt          # same file works for all three profiles
├── manifest.json           # id, name, version, executable, api_version, ...
├── src/main.c              # the program
├── assets/icon.png         # icon and other assets
├── README.md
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
  "description": "One sentence shown in the library.",
  "icon": "assets/icon.png"
}
```

- `executable` is relative to the game directory. Keep `bin/game`.
- `api_version` must be `<= PLAYOS_API_VERSION` (currently `1`).
- `icon` points at a shipped PNG (the template ships `assets/icon.png`).
- `network` stays `false`: there is no network path for games in the MVP.
- Optional `leaderboards`/`achievements` arrays are validated by
  `python3 "$PLAYOS_SDK/scripts/validate-manifest.py" manifest.json .` (see the
  `playos-sdk` skill and `playos-tools/docs/cloud-services.md`).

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

# Device (musl) — shippable artifact, ES3 default (raylib-playos.pc)
"$PLAYOS_SDK/scripts/build-device.sh" . build-device
file build-device/bin/game      # interpreter must be ld-musl-x86_64.so.1

# Optional: device GL 4.3 core variant (raylib-playos-gl43.pc, libraylib-gl43.so.600)
"$PLAYOS_SDK/scripts/build-device.sh" . build-gl43 -DPLAYOS_RAYLIB_VARIANT=gl43

# Desktop (native window) — same source, host toolchain
"$PLAYOS_SDK/scripts/build-desktop.sh" . build-desktop
file build-desktop/bin/game     # glibc, links the SDK's raylib framework + libplayos shim
```

The script runs CMake for you; you do not need to configure by hand. Build output stays in
`build-device/` and `build-desktop/` — never commit them. `"$PLAYOS_SDK/scripts/validate-templates.sh"`
builds all four canonical templates (including `raylib-game` ES3/GL43/desktop) as an SDK
sanity check.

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

**Device** — use the `rogallydeveloper` skill. On a dev image with `playos-devd`, deploy,
run and tail logs through the atomic Sprint 94 loop (no manual tar/SSH):

```sh
ALLY=<ally-ip>   # from rogallydeveloper; Settings → Network on the device
P="$PLAYOS_SDK/bin/playos"
"$P" deploy . --host "$ALLY" --json                         # build device + atomic deploy
"$P" run . --profile device --host "$ALLY" --timeout 15    # deploy, launch, tail log
"$P" logs "$(sed -n 's/.*"id"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' manifest.json | head -1)" \
  --profile device --host "$ALLY" --follow
```

`playos deploy` accepts the project directory or a `.gpk` (`--key <pub>`), stages the
device build into an uncompressed ustar, pushes upload kind `game_tar` and calls devd
`games_deploy`: manifest/id/executable/arch/API validation, running-game check
(`game_running`; `--replace-running` terminates and waits up to 5 s), executable `0755`,
and an atomic `<id>.new`/`<id>.old` swap with rollback. Saves and cache are never touched.
`playos run --profile device` builds (unless `--no-build`), deploys, launches via
`games_launch` and follows `game:<id>` logs for `--timeout` seconds (`0` returns after
launch).

`playos-dev` equivalent (staged payload directory or ustar tar):

```sh
DEV=/home/nikmes/playos/playos-tools/tools/playos-dev/playos_dev.py
python3 "$DEV" --host "$ALLY" games deploy /tmp/game-payload --replace-running
python3 "$DEV" --host "$ALLY" games launch "$GAME_ID"
python3 "$DEV" --host "$ALLY" logs "game:$GAME_ID" -f
```

Keep `assets/` and `resources/` in the payload: the device runs with the game directory as
cwd, so relative paths resolve there. Use `games terminate`/`--replace-running`, never
`kill` by PID.

Manual fallback (only if the dev image has no `playos-devd`): stage `/data/games/<id>.new`
with an uncompressed tar over SSH, swap `.old`/`<id>`/`.new`, `chmod -R a+rX`, then
`games launch` and read `/data/log/game-<id>-stderr.log`. Never replace a running game's
files.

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
`/data/games/<id>/` (the `playos deploy` path above) or by wiping `/data` on a fresh flash.

After changing a local package, rebuild it for the specific output and verify the binary
inside `images/rootfs.squashfs`; Buildroot sometimes ships a stale one (see the
`rebuild-stale-package` recipe in the memory map).

## 6a. Publish to the PlayOS Store (marketplace)

The hosted Store (`https://store.playos.dev`) is API-first; there is no web storefront or
publisher portal. Publishing is CLI/API and needs a Keycloak publisher token plus an allowed
package-signing key.

1. **Keep the icon ready:** `manifest.json` must point `"icon"` at a square PNG
   (`assets/icon.png`; 64×64 is the sample convention). The marketplace extracts this file
   from the `.gpk` on upload, serves it at `/packages/<app_id>/<version>/icon.png`, and
   records `icon_url` in the signed catalog; it is what the Store uses for the game tile.
2. **Build a clean staging directory:** `build-device.sh` writes the binary under
   `<build>/bin/game`; stage only the installable project (`manifest.json`, `assets/`,
   `resources/` if any, `README.md`, and the binary copied to `bin/game`) so `build-*`/`.gpk`
   files are not collected into the package.
3. **Package and verify:**
   ```sh
   export PLAYOS_SDK=/home/nikmes/playos/playos-tools/sdk
   P="$PLAYOS_SDK/bin/playos"
   "$P" pkg package /tmp/stage/<id> /tmp/<id>-<version>.gpk \
        --key /home/nikmes/playos/playos-refdistro/keys/dev/manifest-key.sec --json
   "$P" pkg verify /tmp/<id>-<version>.gpk
   ```
4. **Publish:**
   ```sh
   PLAYOS_MARKETPLACE_TOKEN="$TOKEN" \
     "$P" publish --store https://store.playos.dev /tmp/<id>-<version>.gpk --json
   ```
   `TOKEN` is a Keycloak realm-`playos` access token with realm role `publisher` (or
   `admin`) from client `playos-publisher` (client-credentials service account, secret in
   the VPS `/opt/playos-cloud/identity/.env`) or `playos-web`. Normal Sign Up creates a
   `player` account only; there is no self-service developer signup or web upload UI.
5. **Updates:** marketplace packages are immutable per `(app_id, version)`; bump
   `manifest.version` (e.g. 1.0.0 → 1.0.1), rebuild, verify and publish again. The catalog
   collapses to the highest version per app in the device Store, and Store Detail offers
   **Update** when the installed version is older. If an item is already installed,
   uninstall it from Store Detail (**X Uninstall**, saves kept); Library Game Detail has no
   uninstall action.

On the device, Store → Sources → **A Select + Refresh** fetches the signed catalog
(`store.playos.dev` is seeded by default); pending downloads use the global persisted
`/data/config/downloads.json` queue. See `playos-sdk` for the `playos_store.h` API, mock
seam and debug routes, and `playos-marketplace/docs/selfhost.md` for the hosted API.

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
| Custom shaders | yes, with variants | device ES3 build is GLSL ES 3.00 (translates `#version 330`), GL43 build is native desktop GLSL, desktop is GLSL 330 |
| Cloud leaderboards/achievements | yes (linked profiles) | local-first `playos_cloud.h`; manifest `leaderboards`/`achievements`; see `playos-sdk` |

Audio rules: one process owns the ALSA PCM at a time (ADR-0007). Call
`InitAudioDevice()` after `InitWindow()`, stop or pause streams on `BACKGROUND`/`SUSPEND`,
resume on `FOREGROUND`/`RESUME`, and `CloseAudioDevice()` before exit. `playos_audio_*` only
controls the system master volume; it is not a streaming API.

## 8. Custom shaders: two variants, one loader

The device ES3 raylib is built with `OPENGL_VERSION "ES 3.0"` (the S54 compat layer
translates `#version 330` shaders to ES 3.00 automatically, and native `#version 300 es`
shaders pass through unchanged); the optional GL43 device variant and the desktop raylib use
desktop OpenGL 3.3/4.3 core contexts. A `#version 300 es` shader fails on desktop, and a
`#version 330` shader fails on device without translation. Shipping both with a fallback is
the most portable option:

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
| `raylib.h not found` / stale paths | SDK not exported (or pre-S57 layout assumptions) | re-run `playos-refdistro/scripts/export-sdk.sh output/ally`; headers are in `sdk/frameworks/raylib/include` |
| device binary runs on host / `not found` on device | built with host gcc | rebuild with `build-device.sh`; check `file` says `ld-musl-x86_64.so.1` |
| desktop window fails to open | no `DISPLAY`/`WAYLAND_DISPLAY` | run in a graphical session; rebuild the desktop raylib with Wayland support if needed |
| shader fails only on desktop | `#version 300 es` | ship a `#version 330` variant and use `IsShaderValid` fallback |
| shader fails only on device | `#version 330` rejected / no precision | ship the ES 3.00 variant with `precision mediump float;` (or use the GL43 variant with desktop GLSL) |
| assets load on desktop, not on device | relative path resolved outside the game dir | keep assets under the project and run the desktop binary from the project root |
| `cannot open file` for saves | writing into the game dir | use `playos_storage_get_saves_path()` / `_get_cache_path()` |
| game disappears after the overlay opens | backgrounded path skipped `EndDrawing()` | draw and `EndDrawing()` before sleeping |
| `game executable not runnable` on launch | manifest `executable` wrong or tar missing `bin/game` | keep `"executable": "bin/game"`; verify the staged tree |
| game missing from the library | manifest invalid or `id` != directory name | the shell requires the directory name to equal `id`; validate with `validate-manifest.py` |
| black/hung session after a failed launch | G-027: first-frame rule | ensure the program presents a frame; recover by reboot if the compositor is stuck |
| ALSA busy / no sound | another process owns the PCM | stop the other audio owner; close the device on exit |

## 10. Done checklist

- [ ] `manifest.json` id/name/version/description edited; `id` will be the directory name.
- [ ] `manifest.json` icon points at a square PNG (`assets/icon.png`) that ships in the package.
- [ ] `validate-manifest.py` passes on the manifest.
- [ ] Device build succeeds and `file` reports the musl interpreter.
- [ ] Desktop build succeeds; the program runs in a window from the project root.
- [ ] Emulator run exits 0 (if an emulator image is available).
- [ ] Backgrounding keeps the process alive and near-idle; foreground resumes.
- [ ] Saves/cache use the storage API; no writes inside the game dir.
- [ ] Assets and shaders are inside `assets/` / `resources/` and work on the device.
- [ ] Logs show a clean start and a clean `TERMINATE` exit, not a crash.
- [ ] On-device launch shows a first frame and returns to the shell on Quit Game.
- [ ] `playos pkg verify` passes on the clean staged `.gpk` before publishing (see §6a).

## 11. Porting an existing fixed-resolution raylib game (PSP/Vita sample → PlayOS)

Validated on `raylib-psp` `psp_2d_jungle_cave` (Sprint JC-A1, 2026-12-26; G-052..G-054 and
`RECIPES/23-port-psp-sample-to-playos.md` in `playos-memorymap`):

- **Keep the sample directory.** Put `CMakeLists.txt`, `manifest.json`, `assets/icon.png` and the
  compat/light2d/counter shims at the project root; guard shared source with `CAVE_PLAYOS` and
  verify the PSP/Vita preprocessed source has 0 PlayOS tokens. Define test macros (`CAVE_TEST`,
  `TITLE_TEST`) only when ON — the code uses `#if defined(...)`, so `=0` enables them.
- **Scaling instead of a canvas RT.** PlayOS raylib `BeginTextureMode`/`EndTextureMode` are
  single-level (no FBO stack; `EndTextureMode` restores the window) and `BeginMode2D`/`EndMode2D`
  are identity+matrix resets. Scale screen/world `Camera2D`s (`scale = min(w/480, h/272)`,
  centred letterbox offset) and keep the lightmap as the only RT switch; re-apply the screen
  camera after `EndTextureMode`.
- **Lightmap on a render target.** 240×136 `LoadRenderTexture`, 64×64 white-RGB/alpha-`(1-d)^2`
  falloff, `BLEND_ADDITIVE` into the RT, then `BLEND_MULTIPLIED` composite with a
  **negative-height** source rect (FBO textures are bottom-up); ambient alpha 255 keeps the
  multiply opaque.
- **Pacing:** `platform_playos_set_frame_pacing(VSYNC ? 1 : 0, 60.0)` (exported by
  `libraylib.so.600`) + `SetTargetFPS(0)` on device; `SetTargetFPS(60)` nanosleep pacing measured
  ~55.6 fps on the Ally. Desktop keeps `SetTargetFPS(60)`. `FRAME` fps evidence: measure a
  60-frame wall-clock window (`GetFPS()` reads low when sampled once per second); `STATS` is wall
  elapsed so backgrounded time inflates it.
- **Lifecycle:** poll `playos_lifecycle_poll(&ev)` in `main.c` (it needs file-static save/audio
  state); log events; `SUSPEND` saves, `BACKGROUND`/`SUSPEND` pause simulation + mute/pause audio
  without changing OPTIONS prefs, `FOREGROUND`/`RESUME` resume; while backgrounded draw a cheap
  frame + `EndDrawing()` (Wayland pump) + `WaitTime(0.05)` and freeze the frame counter;
  `TERMINATE` exits cleanly within 2 s. Never call `PollInputEvents()` mid-frame on PlayOS.
- **Saves/logs:** `playos_storage_get_saves_path()` + `playos_storage_atomic_write()`; `TraceLog`
  stdout is captured in `/data/log/game-<id>-stderr.log`. Do not use raylib `TakeScreenshot()` on
  device (it prefixes the read-only cwd); use `playos-dev shot` (shell wlr-screencopy) or
  `ExportImage` with an absolute cache path.
- **Ally dev loop:** on dev images without S94 `playos-devd` (`playos deploy` → `not_a_dev_device`)
  stage a deterministic ustar of `manifest.json` + `bin/game` + `assets/icon.png` into
  `/data/games/<id>` and use `playos-dev games launch`/`logs`/`shot`/`perf`. `playos-dev input`:
  use `SOUTH`/`WEST`/`EAST` and `DPAD_Y`/`DPAD_X` axes (BTN_DPAD buttons were ignored); unbind
  the physical xpad (`1-2:1.0`) before attaching the virtual pad and rebind after; overlay tests
  need a uinput keyboard emitting `KEY_PROG1`.
