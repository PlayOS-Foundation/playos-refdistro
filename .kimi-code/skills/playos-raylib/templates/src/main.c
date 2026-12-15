/*
 * My PlayOS Game — starter template for the PlayOS SDK + Raylib 6.0.
 *
 * One source builds for all three SDK profiles:
 *   device    musl cross toolchain, raylib PLATFORM_PLAYOS, real libplayos
 *   desktop   host gcc, raylib's desktop backend, libplayos host shim
 *   emulator  the device build, run in the PlayOS QEMU image
 *
 * Keep the lifecycle and storage rules below: they are the platform contract,
 * not boilerplate. See the playos-raylib skill for the full checklist.
 *
 * SPDX-License-Identifier: MIT
 */
#include <raylib.h>
#include <playos/playos.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define GAME_VERSION "1.0.0"
#define SAVE_FILE    "state.txt"

typedef struct {
    int  running;
    int  backgrounded;
    int  score;
    long frames;
    char last_event[32];
    char saves_path[512];
} GameState;

static GameState g; /* one mutable state struct per process */

static const char *event_name(PlayOSLifecycleEvent ev)
{
    switch (ev) {
    case PLAYOS_LIFECYCLE_FOREGROUND: return "FOREGROUND";
    case PLAYOS_LIFECYCLE_BACKGROUND: return "BACKGROUND";
    case PLAYOS_LIFECYCLE_SUSPEND:    return "SUSPEND";
    case PLAYOS_LIFECYCLE_RESUME:     return "RESUME";
    case PLAYOS_LIFECYCLE_TERMINATE:  return "TERMINATE";
    }
    return "UNKNOWN";
}

static const char *save_path(char *out, size_t out_size)
{
    if (g.saves_path[0] == '\0')
        return NULL;
    snprintf(out, out_size, "%s/%s", g.saves_path, SAVE_FILE);
    return out;
}

static void save_state(void)
{
    char path[768];
    char text[64];

    if (save_path(path, sizeof(path)) == NULL)
        return;

    int len = snprintf(text, sizeof(text), "%d\n", g.score);
    if (playos_storage_atomic_write(path, text, (size_t)len) != 0)
        PLAYOS_LOG_W("save", "could not write %s", path);
}

static void load_state(void)
{
    char path[768];

    if (save_path(path, sizeof(path)) == NULL)
        return;

    FILE *f = fopen(path, "r");
    if (f == NULL)
        return;

    if (fscanf(f, "%d", &g.score) != 1)
        g.score = 0;
    fclose(f);
}

static void handle_lifecycle(void)
{
    PlayOSLifecycleEvent ev;

    while (playos_lifecycle_poll(&ev) == 1) {
        snprintf(g.last_event, sizeof(g.last_event), "%s", event_name(ev));
        PLAYOS_LOG_I("lifecycle", "%s", g.last_event);

        switch (ev) {
        case PLAYOS_LIFECYCLE_FOREGROUND:
        case PLAYOS_LIFECYCLE_RESUME:
            g.backgrounded = 0;
            break;
        case PLAYOS_LIFECYCLE_BACKGROUND:
            g.backgrounded = 1;
            break;
        case PLAYOS_LIFECYCLE_SUSPEND:
            g.backgrounded = 1;
            save_state();
            break;
        case PLAYOS_LIFECYCLE_TERMINATE:
            save_state();
            g.running = 0;
            break;
        }
    }
}

static void draw_frame(void)
{
    const float w = (float)GetScreenWidth();
    const float h = (float)GetScreenHeight();
    const float t = (float)GetTime();

    float px = w * 0.5f;
    float py = h * 0.5f;

    /* Raylib gamepad 0 is fed from libplayos on the device and from the host
     * backend on desktop, so this input path is portable. Reserved PlayOS
     * buttons never reach it. */
    if (IsGamepadAvailable(0)) {
        px += GetGamepadAxisMovement(0, GAMEPAD_AXIS_LEFT_X) * w * 0.25f;
        py += GetGamepadAxisMovement(0, GAMEPAD_AXIS_LEFT_Y) * h * 0.25f;
    }

    /* Keyboard is a desktop-only convenience: the PlayOS backend ignores it. */
    if (IsKeyDown(KEY_RIGHT)) px += w * 0.01f;
    if (IsKeyDown(KEY_LEFT))  px -= w * 0.01f;
    if (IsKeyDown(KEY_DOWN))  py += h * 0.01f;
    if (IsKeyDown(KEY_UP))    py -= h * 0.01f;

    /* Touch works on the device through the same raylib API. */
    if (GetTouchPointCount() > 0) {
        Vector2 touch = GetTouchPosition(0);
        px = touch.x;
        py = touch.y;
    }

    if (IsGamepadButtonPressed(0, GAMEPAD_BUTTON_RIGHT_FACE_DOWN) ||
        IsKeyPressed(KEY_SPACE))
        g.score++;

    if (px < w * 0.05f) px = w * 0.05f;
    if (px > w * 0.95f) px = w * 0.95f;
    if (py < h * 0.05f) py = h * 0.05f;
    if (py > h * 0.95f) py = h * 0.95f;

    BeginDrawing();
    ClearBackground((Color){ 20, 30, 48, 255 });

    float radius = h * 0.04f;
    float pulse  = 1.0f + 0.08f * (float)sin(t * 4.0);
    DrawCircleV((Vector2){ px, py }, radius * pulse, (Color){ 255, 170, 60, 255 });
    DrawCircleLinesV((Vector2){ px, py }, radius * pulse, RAYWHITE);

    DrawText(TextFormat("PlayOS + raylib  %s", GAME_VERSION),
             (int)(w * 0.02f), (int)(h * 0.03f), 24, RAYWHITE);
    DrawText(TextFormat("score %d   frames %ld   last %s",
                        g.score, g.frames, g.last_event),
             (int)(w * 0.02f), (int)(h * 0.03f) + 34, 20,
             (Color){ 160, 200, 255, 255 });
    DrawText("A / Space scores   stick or D-pad moves   touch moves",
             (int)(w * 0.02f), (int)(h * 0.94f), 18, LIGHTGRAY);
    DrawFPS((int)(w - w * 0.06f), (int)(h * 0.03f));

    EndDrawing();
}

int main(void)
{
    memset(&g, 0, sizeof(g));
    g.running = 1;
    snprintf(g.last_event, sizeof(g.last_event), "none");

    PLAYOS_LOG_I("boot", "my-playos-game %s (libplayos %u, os %s)",
                 GAME_VERSION,
                 (unsigned)playos_system_api_version(),
                 playos_system_os_version());

    if (playos_system_api_version() != (uint32_t)PLAYOS_API_VERSION)
        PLAYOS_LOG_W("boot", "API mismatch: runtime %u, headers %u",
                     (unsigned)playos_system_api_version(),
                     (unsigned)PLAYOS_API_VERSION);

    const char *saves = playos_storage_get_saves_path();
    if (saves != NULL) {
        snprintf(g.saves_path, sizeof(g.saves_path), "%s", saves);
        load_state();
        PLAYOS_LOG_I("save", "saves at %s (%lld bytes free)",
                     g.saves_path, (long long)playos_storage_free_bytes());
    } else {
        PLAYOS_LOG_W("save", "no saves path available");
    }

    InitWindow(1280, 720, "My PlayOS Game");
    SetTargetFPS(60);

    while (g.running) {
        handle_lifecycle();

        if (g.backgrounded) {
            /* The platform contract: keep pumping the Wayland connection.
             * EndDrawing() is where PollInputEvents() runs, so never skip it
             * and then `continue`; draw a cheap frame, end it, then sleep. */
            BeginDrawing();
            ClearBackground(BLACK);
            EndDrawing();
            WaitTime(0.05);
            continue;
        }

        draw_frame();
        g.frames++;

        /* On the device this is never fed; TERMINATE is the exit path.
         * On desktop it lets Esc close the window. */
        if (WindowShouldClose())
            g.running = 0;
    }

    save_state();
    CloseWindow();
    PLAYOS_LOG_I("exit", "my-playos-game exiting after %ld frames", g.frames);
    return 0;
}
