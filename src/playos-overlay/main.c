/**
 * main.c — PlayOS trusted in-game overlay
 *
 * A Raylib client, pre-spawned by playos-init and hidden. The compositor
 * maps/unmaps it in response to the reserved SYSTEM button; this process
 * never manages its own visibility, it only listens for about_to_show /
 * about_to_hide and renders a status card while visible.
 *
 * Control flows over the Wayland protocol (playos_overlay_v1): the overlay
 * requests dismissal (Resume) and asks playos-init to terminate the active
 * game (Quit) over the trusted /run/playos/control.sock socket via
 * libplayos-trusted. It is a trusted system component and must NOT be
 * confused with a game client.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 199309L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <time.h>

#include <wayland-client.h>
#include <sys/ioctl.h>

/* raylib.h must be included before <linux/input.h>: the kernel headers
 * #define KEY_* macros that collide with raylib's KeyboardKey enum. */
#include "raylib.h"

#include <linux/input.h>
#include <linux/input-event-codes.h>

#include "playos-v1-client-protocol.h"
#include "playos-runtime/trusted_control.h"
#include "playos/playos.h"
#include "playos/playos_input.h"
#include "playos/playos_device.h"
#include "osk.h"

/* ── Raylib PlayOS backend accessors ─────────────────────────────────────
 * Declared here because the vendored raylib builds the PlayOS backend
 * (rcore_playos.c) without exporting these through a public header. */
extern struct playos_manager_v1 *platform_get_playos_manager(void);
extern struct playos_overlay_v1 *platform_get_playos_overlay(void);
extern struct wl_surface *platform_get_wl_surface(void);
extern void platform_playos_flush(void);
extern int  platform_playos_preconnect(void);

/* ── Overlay interaction modes (Sprint 9) ──────────────────────────────── */

enum overlay_mode {
    OVERLAY_MODE_NORMAL,       /* Focus list: Resume / Quit / Performance Profile */
    OVERLAY_MODE_PROFILE,      /* Performance profile selector */
    OVERLAY_MODE_POWER,        /* Sleep / Restart / Shutdown menu */
    OVERLAY_MODE_QUIT_CONFIRM, /* "Quit Game?" confirmation popup */
};

/* Focus items in the quick menu (OVERLAY_MODE_NORMAL). */
enum overlay_quick_item {
    OVERLAY_QUICK_RESUME = 0,
    OVERLAY_QUICK_QUIT,
    OVERLAY_QUICK_PROFILE,
    OVERLAY_QUICK_COUNT,
};

/* ── Overlay state ─────────────────────────────────────────────────────── */

struct overlay_state {
    struct playos_overlay_v1 *overlay;
    bool visible;
    int output_width;
    int output_height;
    uint32_t refresh_mhz;
    uint32_t scale_100;
    char status_buf[512];
    bool status_valid;
    struct timespec shown_at;
    bool shown_at_valid;

    /* Sprint 9: live power status + profile/power selection. */
    enum overlay_mode mode;
    int               profile_index;    /* 0=balanced,1=power_save,2=performance */
    int               power_cursor;     /* 0=Sleep,1=Restart,2=Shutdown */
    PlayOSPowerInfo   power_info;
    bool              power_info_valid;

    /* S14 focus list. */
    int               quick_cursor;
    int               quitting;         /* terminate sent; wait for hide */

    /* Hardware volume-key nodes (ROG Ally vendor keyboard). */
    int               volume_fds[8];
    int               volume_fd_count;

    /* Set by about_to_show: the first poll after becoming visible returns the
     * presses the game received while the overlay was hidden (its frame loop
     * blocks waiting for a frame callback then, so the evdev queue fills up),
     * and acting on them dismissed the menu instantly. Throw that poll away. */
    int               just_shown;

    /* Sprint 17: a pending OSK request, applied on about_to_show so the output
     * geometry from output_info is already known. */
    int               osk_pending;
    char              osk_prompt[128];
    uint32_t          osk_max_len;
    uint32_t          osk_masked;
};

/* ── playos_overlay_v1 listener ───────────────────────────────────────── */

static void
overlay_handle_about_to_show(void *data, struct playos_overlay_v1 *overlay)
{
    (void)overlay;
    struct overlay_state *st = data;

    st->visible = true;
    clock_gettime(CLOCK_MONOTONIC, &st->shown_at);
    st->shown_at_valid = true;

    /* Always open on the top of the menu, with no half-charged confirm. */
    st->mode = OVERLAY_MODE_NORMAL;
    st->quick_cursor = OVERLAY_QUICK_RESUME;
    st->quitting = 0;

    /* Ignore the first input poll: everything queued while we were hidden is
     * gameplay input, and a stale B/A edge would dismiss (or activate) a menu
     * item before the user ever sees it. */
    st->just_shown = 1;

    /* Refresh the active-game status every time the overlay is raised. */
    memset(st->status_buf, 0, sizeof(st->status_buf));
    st->status_valid =
        (playos_trusted_query_status(-1, st->status_buf,
                                     sizeof(st->status_buf)) == 0);

    /* Sprint 17: raise the OSK if a text request is pending. output_info has
     * already delivered the geometry by the time this event arrives. */
    if (st->osk_pending) {
        osk_show(st->output_width, st->output_height, st->osk_prompt,
                 st->osk_max_len, st->osk_masked ? 1 : 0);
        st->osk_pending = 0;
    }
}

static void
overlay_handle_about_to_hide(void *data, struct playos_overlay_v1 *overlay)
{
    (void)overlay;
    struct overlay_state *st = data;

    st->visible = false;
    st->shown_at_valid = false;
    st->quitting = 0;

    /* Sprint 17: the OSK goes down with the overlay. */
    osk_hide();

    /* Never leave a sub-menu armed across a hide: the next show must start on
     * the top-level pause menu. */
    st->mode = OVERLAY_MODE_NORMAL;
}

static void
overlay_handle_output_info(void *data, struct playos_overlay_v1 *overlay,
                           int32_t width, int32_t height,
                           uint32_t refresh_mhz, uint32_t scale_100)
{
    (void)overlay;
    struct overlay_state *st = data;

    st->output_width = width;
    st->output_height = height;
    st->refresh_mhz = refresh_mhz;
    st->scale_100 = scale_100;
}

/* Sprint 17 (v2): the compositor asks for the OSK. Remember the request; it is
 * applied on about_to_show (or immediately if the overlay is already up). */
static void
overlay_handle_osk_show(void *data, struct playos_overlay_v1 *overlay,
                        const char *prompt, uint32_t max_len, uint32_t masked)
{
    (void)overlay;
    struct overlay_state *st = data;

    snprintf(st->osk_prompt, sizeof(st->osk_prompt), "%s",
             prompt ? prompt : "");
    st->osk_max_len = max_len;
    st->osk_masked  = masked;
    st->osk_pending = 1;

    if (st->visible) {
        osk_show(st->output_width, st->output_height, st->osk_prompt,
                 st->osk_max_len, st->osk_masked ? 1 : 0);
        st->osk_pending = 0;
    }
}

static void
overlay_handle_osk_hide(void *data, struct playos_overlay_v1 *overlay)
{
    (void)data;
    (void)overlay;
    osk_hide();
}

static const struct playos_overlay_v1_listener overlay_listener = {
    .about_to_show = overlay_handle_about_to_show,
    .about_to_hide = overlay_handle_about_to_hide,
    .output_info  = overlay_handle_output_info,
    .osk_show     = overlay_handle_osk_show,
    .osk_hide     = overlay_handle_osk_hide,
};

/* ── Direct evdev controller input ───────────────────────────────────────
 * The overlay is trusted, so it reads the controller directly for the two
 * reserved actions. It only needs A (Resume) and B (Quit game). */

#define BITS_PER_LONG  (sizeof(unsigned long) * 8)
#define NBITS(x)       (((unsigned long)(x) / BITS_PER_LONG) + 1)
#define EVDEV_BITS(x)  NBITS(x)
#define TEST_BIT(bit, array) \
    (((array)[(unsigned long)(bit) / BITS_PER_LONG] >> \
      ((unsigned long)(bit) % BITS_PER_LONG)) & 1)

static int
is_gamepad_device(int fd)
{
    unsigned long abs_bits[EVDEV_BITS(ABS_MAX)] = {0};
    unsigned long key_bits[EVDEV_BITS(KEY_MAX)] = {0};

    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) < 0)
        return 0;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0)
        return 0;

    if (!TEST_BIT(ABS_X, abs_bits) || !TEST_BIT(ABS_Y, abs_bits) ||
        !TEST_BIT(ABS_RX, abs_bits) || !TEST_BIT(ABS_RY, abs_bits))
        return 0;
    if (!TEST_BIT(BTN_SOUTH, key_bits))
        return 0;

    return 1;
}

static int
find_gamepad(void)
{
    DIR *dir = opendir("/dev/input");
    int preferred_fd = -1;
    int fallback_fd = -1;
    struct dirent *entry;

    if (!dir)
        return -1;

    while ((entry = readdir(dir)) != NULL) {
        char path[320];
        char name[256] = {0};
        int fd;

        if (strncmp(entry->d_name, "event", 5) != 0)
            continue;
        snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name);
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (!is_gamepad_device(fd)) {
            close(fd);
            continue;
        }
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);

        /* Dev companion virtual gamepad wins when present so on-device
         * injection reaches the overlay; otherwise prefer Xbox/ASUS. */
        if (strstr(name, "PlayOS Virtual Gamepad")) {
            if (preferred_fd >= 0)
                close(preferred_fd);
            preferred_fd = fd;
            break;
        }
        if (strstr(name, "Xbox") || strstr(name, "xbox") ||
            strstr(name, "Microsoft") || strstr(name, "ASUE") ||
            strstr(name, "ASUS") || strstr(name, "ROG Ally") ||
            strstr(name, "Gamepad")) {
            if (preferred_fd >= 0)
                close(preferred_fd);
            preferred_fd = fd;
        } else if (fallback_fd < 0) {
            fallback_fd = fd;
        } else {
            close(fd);
        }
    }

    closedir(dir);
    if (preferred_fd >= 0) {
        if (fallback_fd >= 0)
            close(fallback_fd);
        return preferred_fd;
    }
    return fallback_fd;
}

static int
is_volume_device(int fd)
{
    unsigned long key_bits[EVDEV_BITS(KEY_MAX)] = {0};

    if (is_gamepad_device(fd))
        return 0;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0)
        return 0;
    return TEST_BIT(KEY_VOLUMEUP, key_bits) ||
           TEST_BIT(KEY_VOLUMEDOWN, key_bits);
}

static void
open_volume_nodes(struct overlay_state *st)
{
    DIR *dir = opendir("/dev/input");
    struct dirent *entry;

    st->volume_fd_count = 0;
    if (!dir)
        return;
    while ((entry = readdir(dir)) != NULL &&
           st->volume_fd_count < (int)(sizeof(st->volume_fds) /
                                       sizeof(st->volume_fds[0]))) {
        char path[320];
        int fd;

        if (strncmp(entry->d_name, "event", 5) != 0)
            continue;
        snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name);
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (!is_volume_device(fd)) {
            close(fd);
            continue;
        }
        st->volume_fds[st->volume_fd_count++] = fd;
    }
    closedir(dir);
}

static void
poll_volume_nodes(struct overlay_state *st, int *up, int *down)
{
    struct input_event ev;

    *up = 0;
    *down = 0;
    for (int i = 0; i < st->volume_fd_count; i++) {
        for (;;) {
            ssize_t n = read(st->volume_fds[i], &ev, sizeof(ev));
            if (n != (ssize_t)sizeof(ev))
                break;
            if (ev.type != EV_KEY)
                continue;
            PlayOSDeviceInputAction act = playos_device_input_action(ev.code);
            if (act == PLAYOS_DEVICE_ACTION_VOLUME_UP && ev.value)
                (*up)++;
            else if (act == PLAYOS_DEVICE_ACTION_VOLUME_DOWN && ev.value)
                (*down)++;
        }
    }
}

static int
poll_input(int fd, int *a_pressed, int *b_pressed,
           int *vol_up_pressed, int *vol_down_pressed,
           int *dpad_left_pressed, int *dpad_right_pressed,
           int *select_pressed)
{
    *a_pressed = 0;
    *b_pressed = 0;
    *vol_up_pressed = 0;
    *vol_down_pressed = 0;
    *dpad_left_pressed = 0;
    *dpad_right_pressed = 0;
    *select_pressed = 0;

    if (fd < 0)
        return 0;

    struct input_event ev;
    for (;;) {
        ssize_t n = read(fd, &ev, sizeof(ev));
        if (n != (ssize_t)sizeof(ev)) {
            if (n == 0)
                return -1;
            if (n < 0 && (errno == ENODEV || errno == EBADF || errno == EIO))
                return -1;
            break;
        }
        /* D-pad via ABS_HAT (xpad / hid-asus on the ROG Ally). The kernel
         * emits one EV_ABS event per change (-1/0/1), so a non-zero value is
         * this frame's press edge. The overlay previously decoded only
         * BTN_DPAD_*, so on the Ally the d-pad was invisible: no volume step,
         * no profile change, and the power-menu cursor could not move. */
        if (ev.type == EV_ABS) {
            if (ev.code == ABS_HAT0Y) {
                if (ev.value < 0)
                    *vol_up_pressed = 1;
                else if (ev.value > 0)
                    *vol_down_pressed = 1;
            } else if (ev.code == ABS_HAT0X) {
                if (ev.value < 0)
                    *dpad_left_pressed = 1;
                else if (ev.value > 0)
                    *dpad_right_pressed = 1;
            }
            continue;
        }

        if (ev.type != EV_KEY)
            continue;

        PlayOSDeviceInputAction act = playos_device_input_action(ev.code);

        if (act == PLAYOS_DEVICE_ACTION_BUTTON_A) {
            if (ev.value == 1)
                *a_pressed = 1;
            continue;
        }

        if (ev.value != 1) /* press edge only */
            continue;
        switch (act) {
        case PLAYOS_DEVICE_ACTION_BUTTON_B:
            *b_pressed = 1;
            break;
        case PLAYOS_DEVICE_ACTION_DPAD_UP:
            *vol_up_pressed = 1;
            break;
        case PLAYOS_DEVICE_ACTION_DPAD_DOWN:
            *vol_down_pressed = 1;
            break;
        case PLAYOS_DEVICE_ACTION_DPAD_LEFT:
            *dpad_left_pressed = 1;
            break;
        case PLAYOS_DEVICE_ACTION_DPAD_RIGHT:
            *dpad_right_pressed = 1;
            break;
        case PLAYOS_DEVICE_ACTION_SELECT:
            *select_pressed = 1;
            break;
        default:
            break;
        }
    }
    return 0;
}

/* ── Minimal JSON field extraction ────────────────────────────────────── */

static void
extract_game_id(const char *json, char *out, size_t outsz)
{
    out[0] = '\0';
    if (!json)
        return;

    const char *key = strstr(json, "\"game_id\"");
    if (!key)
        return;
    const char *colon = strchr(key, ':');
    if (!colon)
        return;

    colon++;
    while (*colon == ' ' || *colon == '\t')
        colon++;

    if (*colon != '"')
        return;
    colon++;

    size_t i = 0;
    while (*colon && *colon != '"' && (i + 1) < outsz)
        out[i++] = *colon++;
    out[i] = '\0';
}

/* ── Power / profile presentation helpers (Sprint 9) ───────────────────── */

static const char *
overlay_profile_name(int profile)
{
    switch (profile) {
    case PLAYOS_PERF_POWER_SAVE:  return "Power Save";
    case PLAYOS_PERF_PERFORMANCE: return "Performance";
    case PLAYOS_PERF_BALANCED:
    default:                      return "Balanced";
    }
}

static const char *
overlay_thermal_name(int state)
{
    switch (state) {
    case PLAYOS_THERMAL_WARM:     return "Warm";
    case PLAYOS_THERMAL_HOT:      return "Hot";
    case PLAYOS_THERMAL_CRITICAL: return "Critical";
    case PLAYOS_THERMAL_NORMAL:
    default:                      return "Normal";
    }
}

/* ── PlayOS-themed popup rendering ──────────────────────────────────────
 * The overlay shares the shell's default blue palette and modal geometry:
 * a dimmed game backdrop, a rounded deep-navy panel with a bright focus
 * border, accent-blue rows and shell-style action pills. Inter is loaded
 * from the shell asset tree when present, with raylib's default as fallback. */

static Font g_font_body;
static Font g_font_semibold;
static int  g_font_body_ok;
static int  g_font_semibold_ok;

static void
overlay_load_fonts(void)
{
    static const char *body_paths[] = {
        "/usr/share/playos-shell/assets/fonts/Inter-Regular.ttf",
        "assets/fonts/Inter-Regular.ttf",
        NULL
    };
    static const char *bold_paths[] = {
        "/usr/share/playos-shell/assets/fonts/Inter-SemiBold.ttf",
        "assets/fonts/Inter-SemiBold.ttf",
        NULL
    };

    for (int i = 0; body_paths[i]; i++) {
        if (access(body_paths[i], R_OK) != 0)
            continue;
        g_font_body = LoadFontEx(body_paths[i], 64, NULL, 0);
        if (IsFontValid(g_font_body)) {
            SetTextureFilter(g_font_body.texture, TEXTURE_FILTER_BILINEAR);
            g_font_body_ok = 1;
            break;
        }
    }
    for (int i = 0; bold_paths[i]; i++) {
        if (access(bold_paths[i], R_OK) != 0)
            continue;
        g_font_semibold = LoadFontEx(bold_paths[i], 64, NULL, 0);
        if (IsFontValid(g_font_semibold)) {
            SetTextureFilter(g_font_semibold.texture, TEXTURE_FILTER_BILINEAR);
            g_font_semibold_ok = 1;
            break;
        }
    }
}

static void
overlay_unload_fonts(void)
{
    if (g_font_body_ok)
        UnloadFont(g_font_body);
    if (g_font_semibold_ok)
        UnloadFont(g_font_semibold);
    g_font_body_ok = 0;
    g_font_semibold_ok = 0;
}

static Font
overlay_font(int bold)
{
    if (bold && g_font_semibold_ok)
        return g_font_semibold;
    if (g_font_body_ok)
        return g_font_body;
    return GetFontDefault();
}

static float
overlay_text_width(const char *text, float size, int bold)
{
    if (!text || !text[0])
        return 0.0f;
    return MeasureTextEx(overlay_font(bold), text, size, size * 0.015f).x;
}

static float
overlay_text_height(const char *text, float size, int bold)
{
    if (!text || !text[0])
        return size;
    return MeasureTextEx(overlay_font(bold), text, size, size * 0.015f).y;
}

static void
overlay_text(const char *text, float x, float y, float size, Color color,
             int bold)
{
    DrawTextEx(overlay_font(bold), text, (Vector2){ x, y }, size,
               size * 0.015f, color);
}

static float
overlay_roundness(Rectangle r, float radius)
{
    float m = r.width < r.height ? r.width : r.height;
    float rn;

    if (m <= 0.0f)
        return 0.0f;
    rn = (2.0f * radius) / m;
    if (rn > 1.0f)
        rn = 1.0f;
    return rn;
}

static void
overlay_round_rect(Rectangle r, float radius, Color c)
{
    DrawRectangleRounded(r, overlay_roundness(r, radius), 16, c);
}

static void
overlay_round_outline(Rectangle r, float radius, float thick, Color c)
{
    DrawRectangleRoundedLinesEx(r, overlay_roundness(r, radius), 16, thick, c);
}

static void
overlay_draw_backdrop(int w, int h)
{
    DrawRectangle(0, 0, w, h, (Color){ 0, 0, 0, 150 });
    DrawRectangle(0, 0, w, h, (Color){ 6, 20, 46, 45 });
}

static void
overlay_draw_panel(Rectangle r, float s)
{
    Rectangle shadow = { r.x, r.y + 10.0f * s, r.width, r.height };
    Rectangle halo = { r.x - 3.0f * s, r.y - 3.0f * s,
                       r.width + 6.0f * s, r.height + 6.0f * s };

    overlay_round_rect(shadow, 22.0f * s, (Color){ 0, 0, 0, 90 });
    overlay_round_outline(halo, 25.0f * s, 2.0f * s,
                          (Color){ 77, 153, 255, 45 });
    overlay_round_rect(r, 22.0f * s, (Color){ 12, 28, 58, 255 });
    overlay_round_outline(r, 22.0f * s, 2.0f * s,
                          (Color){ 115, 170, 255, 235 });
}

static void
overlay_draw_header(Rectangle panel, float s, const char *title,
                    const char *subtitle)
{
    float pad = 32.0f * s;

    overlay_text("PlayOS", panel.x + pad, panel.y + pad, 13.0f * s,
                 (Color){ 144, 207, 255, 255 }, 1);
    overlay_text(title, panel.x + pad, panel.y + pad + 20.0f * s,
                 30.0f * s, (Color){ 237, 242, 255, 255 }, 1);
    if (subtitle && subtitle[0])
        overlay_text(subtitle, panel.x + pad, panel.y + pad + 58.0f * s,
                     14.0f * s, (Color){ 190, 200, 210, 255 }, 0);
    DrawRectangleRec((Rectangle){ panel.x + pad, panel.y + pad + 86.0f * s,
                                  panel.width - pad * 2.0f, 1.0f * s },
                     (Color){ 35, 74, 101, 220 });
}

static float
overlay_chip_width(const char *text, float s)
{
    float fs = 13.0f * s;
    return overlay_text_width(text, fs, 1) + 18.0f * s;
}

static void
overlay_draw_chip(float x, float y, float s, const char *text, Color fill)
{
    float fs = 13.0f * s;
    float h = 24.0f * s;
    float w = overlay_chip_width(text, s);
    float th = overlay_text_height(text, fs, 1);

    overlay_round_rect((Rectangle){ x, y, w, h }, h * 0.5f, fill);
    overlay_text(text, x + 9.0f * s, y + (h - th) * 0.5f, fs,
                 (Color){ 230, 242, 255, 255 }, 1);
}

static void
overlay_draw_status_chips(const struct overlay_state *st, Rectangle panel,
                          float s)
{
    char batt[48] = "Battery --";
    char therm[32] = "Thermal --";
    Color therm_fill = (Color){ 21, 50, 99, 235 };
    float pad = 32.0f * s;
    float gap = 8.0f * s;
    float x_right = panel.x + panel.width - pad;
    float y = panel.y + pad;
    float tw, bw;

    if (st->power_info_valid) {
        if (st->power_info.battery_percent >= 0) {
            const char *suffix = "";
            if (st->power_info.power_state == PLAYOS_POWER_STATE_CHARGING)
                suffix = " CHG";
            else if (st->power_info.power_state == PLAYOS_POWER_STATE_CHARGED)
                suffix = " AC";
            snprintf(batt, sizeof(batt), "%d%%%s",
                     st->power_info.battery_percent, suffix);
        }
        snprintf(therm, sizeof(therm), "%s",
                 overlay_thermal_name(st->power_info.thermal_state));
        if (st->power_info.thermal_state == PLAYOS_THERMAL_WARM)
            therm_fill = (Color){ 126, 90, 38, 235 };
        else if (st->power_info.thermal_state == PLAYOS_THERMAL_HOT ||
                 st->power_info.thermal_state == PLAYOS_THERMAL_CRITICAL)
            therm_fill = (Color){ 150, 55, 45, 235 };
    }

    tw = overlay_chip_width(therm, s);
    overlay_draw_chip(x_right - tw, y, s, therm, therm_fill);
    bw = overlay_chip_width(batt, s);
    overlay_draw_chip(x_right - tw - gap - bw, y, s, batt,
                      (Color){ 21, 50, 99, 235 });
}

static void
overlay_draw_row(float x, float y, float w, float h, float s,
                 const char *label, const char *value,
                 int selected, int danger)
{
    Rectangle r = { x, y, w, h };
    Color text_col;
    Color sub_col;
    float lsize = 22.0f * s;
    float vsize = 15.0f * s;
    float lh = overlay_text_height(label, lsize, 1);

    if (selected) {
        Color fill = danger ? (Color){ 228, 86, 78, 255 }
                            : (Color){ 77, 153, 255, 255 };
        Color halo = danger ? (Color){ 255, 170, 160, 110 }
                            : (Color){ 190, 225, 255, 120 };
        overlay_round_rect(r, 14.0f * s, fill);
        overlay_round_outline((Rectangle){ x - 2.0f * s, y - 2.0f * s,
                                           w + 4.0f * s, h + 4.0f * s },
                              16.0f * s, 1.5f * s, halo);
        text_col = (Color){ 7, 18, 38, 255 };
        sub_col = (Color){ 22, 42, 70, 255 };
    } else {
        overlay_round_rect(r, 14.0f * s, (Color){ 15, 38, 68, 235 });
        overlay_round_outline(r, 14.0f * s, 1.2f * s,
                              (Color){ 35, 74, 101, 220 });
        text_col = (Color){ 237, 242, 255, 255 };
        sub_col = (Color){ 190, 200, 210, 255 };
    }

    overlay_text(label, x + 20.0f * s, y + (h - lh) * 0.5f - 1.0f * s,
                 lsize, text_col, 1);
    if (value && value[0]) {
        float vw = overlay_text_width(value, vsize, 0);
        float vh = overlay_text_height(value, vsize, 0);
        overlay_text(value, x + w - 20.0f * s - vw,
                     y + (h - vh) * 0.5f, vsize, sub_col, 0);
    }
}

static void
overlay_draw_action_pill(float x, float y, float w, float h, float s,
                         const char *text, int filled, Color fill)
{
    float fs = 16.0f * s;
    float tw = overlay_text_width(text, fs, 1);
    float th = overlay_text_height(text, fs, 1);
    Rectangle r = { x, y, w, h };

    if (filled) {
        overlay_round_rect(r, h * 0.5f, fill);
        overlay_text(text, x + (w - tw) * 0.5f, y + (h - th) * 0.5f - 1.0f * s,
                     fs, (Color){ 7, 18, 38, 255 }, 1);
    } else {
        overlay_round_rect(r, h * 0.5f, (Color){ 15, 38, 68, 220 });
        overlay_round_outline(r, h * 0.5f, 1.4f * s,
                              (Color){ 100, 148, 190, 220 });
        overlay_text(text, x + (w - tw) * 0.5f, y + (h - th) * 0.5f - 1.0f * s,
                     fs, (Color){ 237, 242, 255, 255 }, 1);
    }
}

static void
overlay_draw_volume(float x, float y, float w, float s,
                    const PlayOSAudioInfo *audio)
{
    char label[64];
    float fs = 14.0f * s;
    float frac = audio->master_volume;
    Color fill = (Color){ 77, 153, 255, 255 };
    float bar_y = y + 22.0f * s;
    float bar_h = 8.0f * s;

    if (frac < 0.0f)
        frac = 0.0f;
    if (frac > 1.0f)
        frac = 1.0f;
    if (audio->muted) {
        fill = (Color){ 120, 130, 145, 255 };
        snprintf(label, sizeof(label), "Volume  %.0f%%  (muted)",
                 frac * 100.0f);
    } else {
        snprintf(label, sizeof(label), "Volume  %.0f%%", frac * 100.0f);
    }
    overlay_text(label, x, y, fs, (Color){ 190, 200, 210, 255 }, 0);
    overlay_round_rect((Rectangle){ x, bar_y, w, bar_h }, bar_h * 0.5f,
                       (Color){ 21, 50, 99, 235 });
    if (frac > 0.0f) {
        float fw = w * frac;
        if (fw < bar_h)
            fw = bar_h;
        overlay_round_rect((Rectangle){ x, bar_y, fw, bar_h },
                           bar_h * 0.5f, fill);
    }
}

static void
overlay_draw_hints(Rectangle panel, float s, const char *text)
{
    float fs = 13.0f * s;
    float tw = overlay_text_width(text, fs, 0);
    float th = overlay_text_height(text, fs, 0);
    overlay_text(text, panel.x + (panel.width - tw) * 0.5f,
                 panel.y + panel.height - 32.0f * s - th, fs,
                 (Color){ 190, 200, 210, 255 }, 0);
}

static void
overlay_draw_normal(const struct overlay_state *st,
                    const PlayOSAudioInfo *audio, float s, Rectangle panel)
{
    static const char *labels[OVERLAY_QUICK_COUNT] = {
        "Resume Game", "Quit Game", "Performance Profile"
    };
    char game_line[192];
    char game_id[128] = {0};
    float pad = 32.0f * s;
    float row_x = panel.x + pad;
    float row_w = panel.width - pad * 2.0f;
    float row_h = 58.0f * s;
    float gap = 10.0f * s;
    float row_y = panel.y + pad + 104.0f * s;
    const char *profile = st->power_info_valid
        ? overlay_profile_name(st->power_info.active_profile)
        : "Balanced";

    if (st->status_valid) {
        extract_game_id(st->status_buf, game_id, sizeof(game_id));
        snprintf(game_line, sizeof(game_line), "Game: %s",
                 game_id[0] ? game_id : "(no active game)");
    } else {
        snprintf(game_line, sizeof(game_line), "Game: (status unavailable)");
    }

    overlay_draw_header(panel, s, "Paused", game_line);
    overlay_draw_status_chips(st, panel, s);
    for (int i = 0; i < OVERLAY_QUICK_COUNT; i++) {
        overlay_draw_row(row_x, row_y + (float)i * (row_h + gap),
                         row_w, row_h, s, labels[i],
                         (i == OVERLAY_QUICK_PROFILE) ? profile : NULL,
                         i == st->quick_cursor,
                         i == OVERLAY_QUICK_QUIT);
    }
    overlay_draw_volume(row_x, panel.y + panel.height - pad - 62.0f * s,
                        row_w, s, audio);
    overlay_draw_hints(panel, s,
                       "A Select    B Resume    Up/Down Menu    Left/Right Volume    Select Power");
}

static void
overlay_draw_profile(const struct overlay_state *st, float s, Rectangle panel)
{
    static const char *profiles[3] = {
        "Balanced", "Power Save", "Performance"
    };
    float pad = 32.0f * s;
    float row_x = panel.x + pad;
    float row_w = panel.width - pad * 2.0f;
    float row_h = 58.0f * s;
    float gap = 10.0f * s;
    float row_y = panel.y + pad + 104.0f * s;

    overlay_draw_header(panel, s, "Performance Profile",
                        "Choose how PlayOS balances power and performance");
    for (int i = 0; i < 3; i++) {
        const char *value = NULL;
        if (st->power_info_valid &&
            (int)st->power_info.active_profile == i)
            value = "Current";
        overlay_draw_row(row_x, row_y + (float)i * (row_h + gap),
                         row_w, row_h, s, profiles[i], value,
                         i == st->profile_index, 0);
    }
    overlay_draw_hints(panel, s, "A Apply    B Back    Up/Down or Left/Right Change");
}

static void
overlay_draw_power(const struct overlay_state *st, float s, Rectangle panel)
{
    static const char *powers[3] = {
        "Sleep", "Restart", "Shutdown"
    };
    float pad = 32.0f * s;
    float row_x = panel.x + pad;
    float row_w = panel.width - pad * 2.0f;
    float row_h = 58.0f * s;
    float gap = 10.0f * s;
    float row_y = panel.y + pad + 104.0f * s;

    overlay_draw_header(panel, s, "Power",
                        "Sleep, restart, or shut down PlayOS");
    for (int i = 0; i < 3; i++) {
        overlay_draw_row(row_x, row_y + (float)i * (row_h + gap),
                         row_w, row_h, s, powers[i], NULL,
                         i == st->power_cursor, i == 2);
    }
    overlay_draw_hints(panel, s, "A Confirm    B Back    Up/Down Select");
}

static void
overlay_draw_quit_confirm(const struct overlay_state *st, float s,
                          Rectangle panel)
{
    char game_line[192];
    char game_id[128] = {0};
    float pad = 32.0f * s;
    float btn_h = 46.0f * s;
    float gap = 12.0f * s;
    const char *quit_label = "A  Quit Game";
    const char *cancel_label = "B  Cancel";
    float w1 = overlay_text_width(quit_label, 16.0f * s, 1) + 32.0f * s;
    float w2 = overlay_text_width(cancel_label, 16.0f * s, 1) + 32.0f * s;
    float total = w1 + gap + w2;
    float ax = panel.x + (panel.width - total) * 0.5f;
    float ay = panel.y + panel.height - pad - btn_h;
    float title_size = 32.0f * s;
    float body_size = 18.0f * s;

    if (st->status_valid) {
        extract_game_id(st->status_buf, game_id, sizeof(game_id));
        snprintf(game_line, sizeof(game_line), "Game: %s",
                 game_id[0] ? game_id : "(no active game)");
    } else {
        snprintf(game_line, sizeof(game_line), "Game: (status unavailable)");
    }

    overlay_text("PlayOS", panel.x + pad, panel.y + pad, 13.0f * s,
                 (Color){ 144, 207, 255, 255 }, 1);
    overlay_text("Quit Game?", panel.x + pad, panel.y + pad + 20.0f * s,
                 title_size, (Color){ 237, 242, 255, 255 }, 1);
    overlay_text(game_line, panel.x + pad, panel.y + pad + 66.0f * s,
                 14.0f * s, (Color){ 190, 200, 210, 255 }, 0);
    overlay_text("Are you sure you want to quit the current game?",
                 panel.x + pad, panel.y + pad + 98.0f * s, body_size,
                 (Color){ 230, 238, 248, 255 }, 0);
    overlay_text("Unsaved progress will be lost.", panel.x + pad,
                 panel.y + pad + 124.0f * s, 14.0f * s,
                 (Color){ 190, 200, 210, 255 }, 0);

    overlay_draw_action_pill(ax, ay, w1, btn_h, s, quit_label, 1,
                             (Color){ 228, 86, 78, 255 });
    overlay_draw_action_pill(ax + w1 + gap, ay, w2, btn_h, s,
                             cancel_label, 0, (Color){ 0, 0, 0, 0 });
}

static void
overlay_draw_frame(const struct overlay_state *st,
                   const PlayOSAudioInfo *audio, int w, int h)
{
    float s = (float)h / 720.0f;
    float pw, ph;
    Rectangle panel;

    if (w <= 0 || h <= 0)
        return;
    if (s < 0.5f)
        s = 0.5f;

    if (st->mode == OVERLAY_MODE_QUIT_CONFIRM) {
        pw = 600.0f * s;
        ph = 300.0f * s;
    } else if (st->mode == OVERLAY_MODE_NORMAL) {
        pw = 600.0f * s;
        ph = 470.0f * s;
    } else {
        pw = 600.0f * s;
        ph = 430.0f * s;
    }
    if (pw > (float)w * 0.88f)
        pw = (float)w * 0.88f;
    if (ph > (float)h * 0.90f)
        ph = (float)h * 0.90f;
    panel = (Rectangle){ ((float)w - pw) * 0.5f,
                         ((float)h - ph) * 0.5f, pw, ph };

    overlay_draw_backdrop(w, h);
    overlay_draw_panel(panel, s);
    switch (st->mode) {
    case OVERLAY_MODE_QUIT_CONFIRM:
        overlay_draw_quit_confirm(st, s, panel);
        break;
    case OVERLAY_MODE_PROFILE:
        overlay_draw_profile(st, s, panel);
        break;
    case OVERLAY_MODE_POWER:
        overlay_draw_power(st, s, panel);
        break;
    case OVERLAY_MODE_NORMAL:
    default:
        overlay_draw_normal(st, audio, s, panel);
        break;
    }
}

/* ── Entry point ───────────────────────────────────────────────────────── */

int
main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    /* Connect to Wayland and bind the PlayOS globals BEFORE creating any
     * surface. The compositor classifies a client's role when its
     * xdg_toplevel is created, so registration must come first — otherwise
     * this window would be misclassified as a GAME surface. */
    if (platform_playos_preconnect() != 0) {
        fprintf(stderr, "overlay: wayland preconnect failed\n");
        return EXIT_FAILURE;
    }

    struct playos_manager_v1 *mgr = platform_get_playos_manager();
    if (!mgr) {
        fprintf(stderr, "overlay: playos_manager_v1 unavailable\n");
        return EXIT_FAILURE;
    }

    playos_manager_v1_register_overlay(mgr);
    platform_playos_flush();

    /* Now create the fullscreen overlay surface. */
    InitWindow(1280, 720, "PlayOS Overlay");
    if (!IsWindowReady()) {
        fprintf(stderr, "overlay: InitWindow failed\n");
        return EXIT_FAILURE;
    }

    struct overlay_state st;
    memset(&st, 0, sizeof(st));
    st.output_width = 1280;
    st.output_height = 720;
    st.refresh_mhz = 60000;
    st.scale_100 = 100;

    struct playos_overlay_v1 *overlay = platform_get_playos_overlay();
    st.overlay = overlay;
    if (overlay) {
        playos_overlay_v1_add_listener(overlay, &overlay_listener, &st);

        struct wl_surface *surface = platform_get_wl_surface();
        if (surface)
            playos_overlay_v1_set_surface(overlay, surface);

        platform_playos_flush();
    }

    fprintf(stderr, "overlay: device profile %s (schema %d) active\n",
            playos_device_profile_id(),
            playos_device_profile_schema_version());
    int evdev_fd = find_gamepad();
    if (evdev_fd < 0)
        fprintf(stderr, "overlay: no gamepad found — input disabled\n");
    open_volume_nodes(&st);

    bool first_frame = true;
    bool audio_defaults_applied = false;

    overlay_load_fonts();

    while (!WindowShouldClose()) {
        int a_pressed = 0;
        int b_pressed = 0;
        int vol_up_pressed = 0;
        int vol_down_pressed = 0;
        int dpad_left_pressed = 0;
        int dpad_right_pressed = 0;
        int select_pressed = 0;
        int hw_vol_up = 0;
        int hw_vol_down = 0;
        if (poll_input(evdev_fd, &a_pressed, &b_pressed,
                       &vol_up_pressed, &vol_down_pressed,
                       &dpad_left_pressed, &dpad_right_pressed,
                       &select_pressed) != 0) {
            /* A dev virtual gamepad or a hot-unplugged controller can leave
             * a dead evdev fd; re-scan so the physical pad takes over. */
            if (evdev_fd >= 0)
                close(evdev_fd);
            evdev_fd = find_gamepad();
            if (evdev_fd < 0)
                fprintf(stderr, "overlay: no gamepad found — input disabled\n");
        }
        poll_volume_nodes(&st, &hw_vol_up, &hw_vol_down);

        /* The overlay only owns input while it is visible; when it is hidden
         * the game must receive its buttons. poll_input() above has already
         * drained the device, so simply discard the decoded actions. Without
         * this the hidden overlay still acted on them — pressing B during
         * normal gameplay quit the game (and A sent a spurious dismiss). */
        if (!st.visible) {
            a_pressed = 0;
            b_pressed = 0;
            vol_up_pressed = 0;
            vol_down_pressed = 0;
            dpad_left_pressed = 0;
            dpad_right_pressed = 0;
            select_pressed = 0;
        }

        /* Just became visible: this poll drained the presses the player made
         * in game (the frame loop blocks while hidden, so the evdev queue
         * backs up). Acting on them dismissed the menu two milliseconds after
         * it appeared. Discard this one poll. */
        if (st.just_shown) {
            st.just_shown = 0;
            a_pressed = 0;
            b_pressed = 0;
            vol_up_pressed = 0;
            vol_down_pressed = 0;
            dpad_left_pressed = 0;
            dpad_right_pressed = 0;
            select_pressed = 0;
        }

        /* Sprint 17: feed the OSK's keypad device from the decoded gamepad. */
        osk_set_input(a_pressed, b_pressed, vol_up_pressed, vol_down_pressed,
                      dpad_left_pressed, dpad_right_pressed);

        /* Read the system master volume once per frame for the card and
         * use it as the baseline for d-pad volume steps. */
        PlayOSAudioInfo audio_info;
        (void)playos_audio_get_info(&audio_info);
        if (st.visible && (hw_vol_up || hw_vol_down)) {
            float vol = audio_info.master_volume +
                        0.05f * (float)(hw_vol_up - hw_vol_down);
            if (vol < 0.0f)
                vol = 0.0f;
            if (vol > 1.0f)
                vol = 1.0f;
            if (playos_audio_set_master_volume(vol) == 0)
                (void)playos_audio_get_info(&audio_info);
        }

        /* Live power/thermal status (Sprint 9). playos_power_get_info()
         * caches sysfs reads for 1s internally, so per-frame calls are cheap. */
        if (st.visible) {
            if (playos_power_get_info(&st.power_info) == 0)
                st.power_info_valid = true;
        }

        /* SELECT toggles the power menu (Sleep / Restart / Shutdown). */
        if (select_pressed) {
            if (st.mode == OVERLAY_MODE_POWER)
                st.mode = OVERLAY_MODE_NORMAL;
            else if (st.mode == OVERLAY_MODE_NORMAL)
                st.mode = OVERLAY_MODE_POWER;
        }

        if (osk_visible()) {
            /* Sprint 17: the OSK owns the controller while it is up. */
        } else if (st.mode == OVERLAY_MODE_QUIT_CONFIRM) {
            if (st.quitting) {
                /* Wait for the game to exit; compositor hides us. */
            } else if (a_pressed) {
                if (playos_trusted_terminate_game(-1) != 0) {
                    fprintf(stderr, "overlay: TerminateGame failed\n");
                    st.mode = OVERLAY_MODE_NORMAL;
                } else {
                    /* Keep the confirmation panel up instead of flashing the
                     * pause menu back while the game terminates. */
                    st.quitting = 1;
                }
                platform_playos_flush();
            } else if (b_pressed) {
                st.mode = OVERLAY_MODE_NORMAL;
            }
        } else if (st.mode == OVERLAY_MODE_POWER) {
            if (vol_up_pressed) {
                if (st.power_cursor > 0)
                    st.power_cursor--;
            }
            if (vol_down_pressed) {
                if (st.power_cursor < 2)
                    st.power_cursor++;
            }
            if (a_pressed) {
                if (st.power_cursor == 0) {
                    if (playos_trusted_suspend(-1) != 0)
                        fprintf(stderr, "overlay: Suspend failed\n");
                } else if (st.power_cursor == 1) {
                    if (playos_trusted_reboot(-1) != 0)
                        fprintf(stderr, "overlay: Reboot failed\n");
                } else {
                    if (playos_trusted_shutdown(-1) != 0)
                        fprintf(stderr, "overlay: Shutdown failed\n");
                }
                platform_playos_flush();
                st.mode = OVERLAY_MODE_NORMAL;
            }
            if (b_pressed)
                st.mode = OVERLAY_MODE_NORMAL;
        } else if (st.mode == OVERLAY_MODE_PROFILE) {
            if (vol_up_pressed || dpad_left_pressed) {
                if (st.profile_index > 0)
                    st.profile_index--;
            }
            if (vol_down_pressed || dpad_right_pressed) {
                if (st.profile_index < 2)
                    st.profile_index++;
            }
            if (a_pressed) {
                if (playos_trusted_set_perf_profile(-1, st.profile_index) != 0)
                    fprintf(stderr, "overlay: SetPerfProfile failed\n");
                platform_playos_flush();
                st.mode = OVERLAY_MODE_NORMAL;
            }
            if (b_pressed)
                st.mode = OVERLAY_MODE_NORMAL;
        } else {
            /* NORMAL: Resume Game / Quit Game / Performance Profile.
             * Up/Down moves focus, A activates the focused item, B resumes
             * (hides the overlay) and never quits, Left/Right steps volume.
             * Quit opens the confirmation popup instead of quitting at once. */
            if (vol_up_pressed) {
                st.quick_cursor = (st.quick_cursor + OVERLAY_QUICK_COUNT - 1)
                                  % OVERLAY_QUICK_COUNT;
            }
            if (vol_down_pressed) {
                st.quick_cursor = (st.quick_cursor + 1) % OVERLAY_QUICK_COUNT;
            }

            if (dpad_left_pressed || dpad_right_pressed) {
                float vol = audio_info.master_volume;
                vol += dpad_right_pressed ? 0.05f : -0.05f;
                if (vol < 0.0f)
                    vol = 0.0f;
                if (vol > 1.0f)
                    vol = 1.0f;
                if (playos_audio_set_master_volume(vol) == 0)
                    (void)playos_audio_get_info(&audio_info);
            }

            if (b_pressed && overlay) {
                /* B = resume: hide the overlay, never quit the game. */
                playos_overlay_v1_request_dismiss(overlay);
                platform_playos_flush();
            }

            if (a_pressed) {
                if (st.quick_cursor == OVERLAY_QUICK_RESUME) {
                    if (overlay) {
                        playos_overlay_v1_request_dismiss(overlay);
                        platform_playos_flush();
                    }
                } else if (st.quick_cursor == OVERLAY_QUICK_QUIT) {
                    st.mode = OVERLAY_MODE_QUIT_CONFIRM;
                } else {
                    st.mode = OVERLAY_MODE_PROFILE;
                    st.profile_index = st.power_info_valid
                                       ? (int)st.power_info.active_profile
                                       : PLAYOS_PERF_BALANCED;
                }
            }
        }

        BeginDrawing();

        /* The game stays visible behind the dimmed popup; the OSK is
         * transparent and replaces the pause menu while it is up. */
        ClearBackground(BLANK);
        if (osk_visible()) {
            /* Sprint 17: the OSK replaces the pause menu while it is up. */
            osk_frame(GetFrameTime());
        } else if (st.visible) {
            overlay_draw_frame(&st, &audio_info, GetScreenWidth(),
                               GetScreenHeight());
        }

        EndDrawing();

        /* Sprint 17: publish OSK results to the compositor, which relays them
         * to the requester and nowhere else. */
        if (overlay) {
            char osk_text[PLAYOS_TEXT_MAX];

            if (osk_take_changed(osk_text, sizeof(osk_text))) {
                playos_overlay_v1_osk_changed(overlay, osk_text);
                platform_playos_flush();
            } else if (osk_take_commit(osk_text, sizeof(osk_text))) {
                playos_overlay_v1_osk_commit(overlay, osk_text);
                platform_playos_flush();
                osk_hide();
            } else if (osk_take_cancel()) {
                playos_overlay_v1_osk_cancel(overlay);
                platform_playos_flush();
                osk_hide();
            }
        }

        /* One-time bootstrap: the Realtek codec powers up with its speaker
         * volume at minimum and the speaker pin muted. The mixer card may not
         * be registered yet on the first frame (CS35L41 calibration takes a
         * few seconds), so retry until both operations actually succeed
         * instead of relying on first-frame timing. */
        if (!audio_defaults_applied) {
            if (playos_audio_set_master_volume(0.7f) == 0 &&
                playos_audio_set_muted(0) == 0) {
                audio_defaults_applied = true;
            }
        }

        /* Tell the compositor we've rendered our first frame. */
        if (first_frame && overlay) {
            playos_overlay_v1_surface_ready(overlay);
            platform_playos_flush();
            first_frame = false;
        }
    }

    overlay_unload_fonts();
    CloseWindow();
    if (evdev_fd >= 0)
        close(evdev_fd);
    for (int i = 0; i < st.volume_fd_count; i++)
        close(st.volume_fds[i]);

    return EXIT_SUCCESS;
}
