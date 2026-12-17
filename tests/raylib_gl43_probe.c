/*
 * playos-refdistro/tests/raylib_gl43_probe.c — Sprint 58 raylib GL43 variant probe
 *
 * Test-only diagnostic (never installed/seeded). Built with the SDK against
 * raylib-playos-gl43.pc and staged as a temporary game on the ROG Ally:
 *   - verifies rlGetVersion() == RL_OPENGL_43
 *   - compiles and renders a native GLSL #version 330 shader (no ES translation)
 *   - measures average FPS over 120 frames at 1920x1080
 *   - keeps rendering until SIGTERM/SIGINT/B so a screenshot can be captured
 *   - exits 0 on clean stop after PASS
 *
 * SPDX-License-Identifier: MIT
 */
#define _POSIX_C_SOURCE 200809L

#include <signal.h>
#include <stdio.h>
#include <string.h>

#include "raylib.h"
#include "rlgl.h"

static volatile sig_atomic_t stop_requested = 0;

static void on_stop_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static const char *rl_version_name(int v)
{
    switch (v) {
    case RL_OPENGL_43:   return "RL_OPENGL_43";
    case RL_OPENGL_33:   return "RL_OPENGL_33";
    case RL_OPENGL_ES_30: return "RL_OPENGL_ES_30";
    case RL_OPENGL_ES_20: return "RL_OPENGL_ES_20";
    default:             return "RL_OPENGL_OTHER";
    }
}

static const char *probe_vs =
    "#version 330\n"
    "in vec3 vertexPosition;\n"
    "in vec4 vertexColor;\n"
    "uniform mat4 matModel;\n"
    "uniform mat4 matProjection;\n"
    "out vec4 fragColor;\n"
    "void main()\n"
    "{\n"
    "    fragColor = vertexColor;\n"
    "    gl_Position = matProjection * matModel * vec4(vertexPosition, 1.0);\n"
    "}\n";

static const char *probe_fs =
    "#version 330\n"
    "in vec4 fragColor;\n"
    "out vec4 finalColor;\n"
    "void main()\n"
    "{\n"
    "    finalColor = fragColor;\n"
    "}\n";

int main(void)
{
    int rlver;

    signal(SIGTERM, on_stop_signal);
    signal(SIGINT, on_stop_signal);

    InitWindow(1920, 1080, "raylib-gl43-probe");
    if (!IsWindowReady()) {
        fprintf(stderr, "PROBE: FAIL InitWindow failed\n");
        fflush(stderr);
        return 1;
    }

    rlver = rlGetVersion();
    fprintf(stderr, "PROBE: raylib=%s rlVersion=%s\n", RAYLIB_VERSION, rl_version_name(rlver));
    fflush(stderr);
    if (rlver != RL_OPENGL_43) {
        fprintf(stderr, "PROBE: FAIL rlGetVersion=%d expected RL_OPENGL_43\n", rlver);
        fflush(stderr);
        CloseWindow();
        return 1;
    }

    SetTargetFPS(60);

    Shader shader = LoadShaderFromMemory(probe_vs, probe_fs);
    if (!IsShaderValid(shader) || shader.id == 0 ||
        shader.id == rlGetShaderIdDefault()) {
        fprintf(stderr, "PROBE: FAIL native GLSL 330 shader invalid (id=%u default=%u)\n",
                shader.id, rlGetShaderIdDefault());
        fflush(stderr);
        CloseWindow();
        return 1;
    }
    fprintf(stderr, "PROBE: shader=ok id=%u\n", shader.id);
    fflush(stderr);

    int frames = 0;
    int reported = 0;
    double t0 = GetTime();

    while (!WindowShouldClose() && !stop_requested) {
        BeginDrawing();
        ClearBackground((Color){ 12, 18, 32, 255 });
        BeginShaderMode(shader);
        DrawRectangle(120, 120, 1680, 240, (Color){ 40, 200, 220, 255 });
        DrawRectangle(120, 420, 1680, 240, (Color){ 230, 170, 40, 255 });
        DrawRectangle(120 + (frames * 6) % 1400, 720, 280, 240,
                      (Color){ 220, 80, 140, 255 });
        EndShaderMode();
        EndDrawing();

        frames++;
        if (!reported && frames == 120) {
            double dt = GetTime() - t0;
            double fps = (dt > 0.0) ? ((double)frames / dt) : 0.0;
            fprintf(stderr, "PROBE: shader=ok frames=%d fps=%.2f\n", frames, fps);
            fprintf(stderr, "PROBE: PASS rlVersion=%s frames=%d fps=%.2f\n",
                    rl_version_name(rlver), frames, fps);
            fflush(stderr);
            reported = 1;
        }
    }

    CloseWindow();

    if (!reported) {
        fprintf(stderr, "PROBE: FAIL stopped after %d frames before verification\n", frames);
        fflush(stderr);
        return 1;
    }
    fprintf(stderr, "PROBE: exiting cleanly frames=%d\n", frames);
    fflush(stderr);
    return 0;
}
