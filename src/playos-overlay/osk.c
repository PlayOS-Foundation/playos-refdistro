/*
 * playos-overlay/osk.c — Sprint 17 on-screen keyboard (overlay-rendered).
 *
 * The overlay owns the keyboard so an untrusted game cannot present a fake one
 * (ADR-0013). The compositor raises it over the foreground game or the shell
 * (playos_overlay_v1 osk_show); the overlay owns the edit buffer and publishes
 * every change and the final commit back over the same interface, which the
 * compositor relays to the requester only.
 *
 * Rendering is the Sprint 22 Path 1 pattern, verified on the Ally: LVGL draws
 * into an ARGB8888 buffer whose flush_cb uploads into a raylib texture (B,G,R ->
 * R,G,B swap included, alpha kept), and raylib composites that texture in the
 * same EndDrawing() that pumps the frame. The buffer carries alpha so the
 * keyboard can be translucent over the game or shell beneath it.
 *
 * Input: touch (libplayos, evdev) drives a pointer indev; the controller the
 * overlay already decodes drives a keypad indev for d-pad + A/B.
 *
 * SPDX-License-Identifier: MIT
 */

#include "osk.h"

#include <lvgl.h>
#include <raylib.h>

#include "playos/playos_input.h"

#include <stdio.h>
#include <string.h>

/* ── State ──────────────────────────────────────────────────────────── */

struct osk_state {
    int          w, h;
    bool         inited;
    bool         visible;

    Texture2D    tex;
    lv_display_t *disp;
    uint8_t      *buf;

    lv_obj_t     *prompt_label;
    lv_obj_t     *ta;      /* textarea: the edit buffer */
    lv_obj_t     *kb;      /* keyboard */
    lv_group_t   *group;
    lv_indev_t   *ptr;
    lv_indev_t   *keypad;

    /* Results, drained by the overlay's frame loop. */
    int          pending_changed;
    int          pending_commit;
    int          pending_cancel;
    char         out[PLAYOS_TEXT_MAX];

    /* Latched controller key events (P4-S5). The overlay's poll_input()
     * reports one-frame press edges while LVGL samples keypad indev every
     * ~33 ms, so a short press could be missed entirely. Latch each edge into
     * a small queue; keypad_read_cb emits one PRESSED + RELEASED pair per key
     * so every tap registers regardless of LVGL's read cadence. */
    uint32_t     keyq[16];
    int          keyq_head;
    int          keyq_tail;
    int          key_release_pending;
    uint32_t     last_key;
};

static struct osk_state g;

/* Upload-volume counters, so the log can show that PARTIAL mode really does
 * send sub-rects rather than the whole screen (Sprint 22). */
static unsigned long flush_rects;
static unsigned long flush_pixels;

/* ── Colour-correct flush (Sprint 22 finding) ───────────────────────── */

static void
flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    int32_t w = area->x2 - area->x1 + 1;
    int32_t h = area->y2 - area->y1 + 1;

    flush_rects++;
    flush_pixels += (unsigned long)w * (unsigned long)h;

    /* LVGL ARGB8888 is stored B,G,R,A in memory; raylib's R8G8B8A8 is R,G,B,A.
     * Swap the outer colour bytes and keep alpha, so the keyboard composites
     * over what is beneath the overlay instead of covering it. */
    {
        uint8_t *px = px_map;
        size_t   n  = (size_t)w * (size_t)h;

        for (size_t i = 0; i < n; i++, px += 4) {
            uint8_t tmp = px[0];
            px[0] = px[2];
            px[2] = tmp;
        }
    }

    UpdateTextureRec(g.tex,
                     (Rectangle){ (float)area->x1, (float)area->y1,
                                  (float)w, (float)h },
                     px_map);
    lv_display_flush_ready(disp);
}

/* ── Input ──────────────────────────────────────────────────────────── */

static void
ptr_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    PlayOSTouchPoint pts[PLAYOS_TOUCH_POINT_MAX];
    int n;

    (void)indev;

    n = playos_input_get_touch_state(pts, PLAYOS_TOUCH_POINT_MAX);
    for (int i = 0; i < n; i++) {
        if (!pts[i].active)
            continue;

        data->point.x = (int32_t)(pts[i].x * (float)g.w);
        data->point.y = (int32_t)(pts[i].y * (float)g.h);
        data->state   = LV_INDEV_STATE_PRESSED;
        return;
    }

    data->state = LV_INDEV_STATE_RELEASED;
}

/* One key per poll, like the Sprint 22 keypad device. The arrows move focus on
 * a button matrix (the widget convention), ENTER activates, ESC is back. */
static void
keypad_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;

    if (g.key_release_pending) {
        data->key   = g.last_key;
        data->state = LV_INDEV_STATE_RELEASED;
        g.key_release_pending = 0;
        return;
    }
    if (g.keyq_head != g.keyq_tail) {
        uint32_t key = g.keyq[g.keyq_head];
        g.keyq_head = (g.keyq_head + 1) %
                      (int)(sizeof(g.keyq) / sizeof(g.keyq[0]));
        g.last_key = key;
        data->key   = key;
        data->state = LV_INDEV_STATE_PRESSED;
        g.key_release_pending = 1;
        return;
    }
    data->key   = g.last_key;
    data->state = LV_INDEV_STATE_RELEASED;
}

static void
osk_push_key(uint32_t key)
{
    int next = (g.keyq_tail + 1) %
               (int)(sizeof(g.keyq) / sizeof(g.keyq[0]));

    if (next == g.keyq_head)
        return;
    g.keyq[g.keyq_tail] = key;
    g.keyq_tail = next;
}

/* ── LVGL events ────────────────────────────────────────────────────── */

static void
ta_event_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_VALUE_CHANGED)
        return;

    const char *txt = lv_textarea_get_text(g.ta);

    snprintf(g.out, sizeof(g.out), "%s", txt ? txt : "");
    g.pending_changed = 1;
}

static void
kb_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_READY) {
        const char *txt = lv_textarea_get_text(g.ta);

        snprintf(g.out, sizeof(g.out), "%s", txt ? txt : "");
        g.pending_commit = 1;
    } else if (code == LV_EVENT_CANCEL) {
        g.pending_cancel = 1;
    }
}

/* ── Build / init ───────────────────────────────────────────────────── */

static void
osk_build(void)
{
    lv_obj_t *scr = lv_screen_active();

    /* Transparent, so the game or shell beneath the overlay stays visible
     * around the keyboard. The keyboard's own widgets are opaque. */
    lv_obj_set_style_bg_opa(scr, LV_OPA_TRANSP, LV_PART_MAIN);

    g.prompt_label = lv_label_create(scr);
    lv_label_set_text(g.prompt_label, "Enter text");
    lv_obj_set_style_text_color(g.prompt_label, lv_color_hex(0xE0E6F0),
                                LV_PART_MAIN);
    lv_obj_align(g.prompt_label, LV_ALIGN_TOP_MID, 0, 12);

    g.ta = lv_textarea_create(scr);
    lv_textarea_set_one_line(g.ta, true);
    lv_textarea_set_max_length(g.ta, 64);
    lv_obj_set_width(g.ta, lv_pct(80));
    lv_obj_align(g.ta, LV_ALIGN_TOP_MID, 0, 40);
    lv_obj_add_event_cb(g.ta, ta_event_cb, LV_EVENT_VALUE_CHANGED, NULL);
    /* Double the default 20 so the typed text is legible on the panel. */
    lv_obj_set_style_text_font(g.ta, &lv_font_montserrat_40, LV_PART_MAIN);

    g.kb = lv_keyboard_create(scr);
    lv_obj_set_size(g.kb, lv_pct(100), lv_pct(52));
    lv_obj_align(g.kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(g.kb, g.ta);
    lv_obj_add_event_cb(g.kb, kb_event_cb, LV_EVENT_ALL, NULL);
    /* Same for the key glyphs. The button matrix keeps its percentage layout;
     * only the glyphs grow. */
    lv_obj_set_style_text_font(g.kb, &lv_font_montserrat_40, LV_PART_MAIN);

    g.group = lv_group_create();
    lv_group_set_default(g.group);
    lv_group_add_obj(g.group, g.kb);
    lv_group_focus_obj(g.kb);
}

static void
osk_init(int w, int h)
{
    lv_init();

    g.w = w;
    g.h = h;

    Image img = GenImageColor(w, h, BLANK);

    /* The texture format must match what LVGL hands us. ARGB8888 (not RGB888)
     * so the transparent parts of the screen really are transparent: the
     * keyboard then composites over whatever is beneath the overlay. */
    ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    g.tex = LoadTextureFromImage(img);
    UnloadImage(img);
    SetTextureFilter(g.tex, TEXTURE_FILTER_POINT);

    g.buf = (uint8_t *)MemAlloc((size_t)w * (size_t)h * 4);

    g.disp = lv_display_create(w, h);
    lv_display_set_color_format(g.disp, LV_COLOR_FORMAT_ARGB8888);
    /* PARTIAL: LVGL renders and flushes only the invalidated rectangles, so
     * typing (a textarea change, the cursor blink) uploads a small sub-rect
     * into the texture instead of the whole 1920x1080 ARGB buffer. The buffer
     * itself is still full-size. FULL mode re-uploaded ~8 MB per invalidate. */
    lv_display_set_buffers(g.disp, g.buf, NULL, w * h * 4,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(g.disp, flush_cb);

    osk_build();

    g.ptr = lv_indev_create();
    lv_indev_set_type(g.ptr, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(g.ptr, ptr_read_cb);

    g.keypad = lv_indev_create();
    lv_indev_set_type(g.keypad, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_read_cb(g.keypad, keypad_read_cb);
    lv_indev_set_group(g.keypad, g.group);

    g.inited = true;
    TraceLog(LOG_INFO, "OSK: LVGL display %dx%d (RGB888)", w, h);
}

/* ── Public interface ───────────────────────────────────────────────── */

void
osk_show(int w, int h, const char *prompt, uint32_t max_len, int masked)
{
    if (!g.inited || g.w != w || g.h != h) {
        if (g.inited)
            return;   /* resized hot: not supported yet, keep the old display */
        osk_init(w, h);
    }

    g.visible        = true;
    g.pending_changed = 0;
    g.pending_commit  = 0;
    g.pending_cancel  = 0;
    g.out[0]          = '\0';
    g.keyq_head       = 0;
    g.keyq_tail       = 0;
    g.key_release_pending = 0;

    lv_label_set_text(g.prompt_label,
                      (prompt && prompt[0]) ? prompt : "Enter text");
    lv_textarea_set_max_length(g.ta, max_len ? (uint32_t)max_len : 64u);
    lv_textarea_set_password_mode(g.ta, masked ? true : false);
    lv_textarea_set_text(g.ta, "");
    lv_group_focus_obj(g.kb);

    /* PARTIAL mode only repaints invalidated areas and the texture persists
     * between frames, so repaint the whole screen on raise; otherwise the
     * previous frame's contents would linger. */
    lv_obj_invalidate(lv_screen_active());

    TraceLog(LOG_INFO, "OSK: raised (%s, max_len=%u)",
             masked ? "masked" : "plain", (unsigned)max_len);
}

void
osk_hide(void)
{
    if (!g.visible)
        return;

    g.visible = false;
    lv_textarea_set_text(g.ta, "");
    g.pending_changed = 0;
    g.pending_commit  = 0;
    g.pending_cancel  = 0;
    g.keyq_head       = 0;
    g.keyq_tail       = 0;
    g.key_release_pending = 0;
    TraceLog(LOG_INFO, "OSK: lowered");
}

bool
osk_visible(void)
{
    return g.visible;
}

void
osk_set_input(int a, int b, int up, int down, int left, int right)
{
    if (left || up)
        osk_push_key(LV_KEY_LEFT);
    if (right || down)
        osk_push_key(LV_KEY_RIGHT);
    if (a)
        osk_push_key(LV_KEY_ENTER);
    if (b)
        osk_push_key(LV_KEY_ESC);
}

void
osk_frame(float dt_seconds)
{
    if (!g.visible)
        return;

    lv_tick_inc((uint32_t)(dt_seconds * 1000.0f));
    lv_timer_handler();
    DrawTexture(g.tex, 0, 0, WHITE);

    /* Upload-volume evidence for the PARTIAL change (Sprint 22). Logs only
     * while something actually flushed, i.e. while the user is typing. */
    {
        static double acc;

        acc += (double)dt_seconds;
        if (acc >= 2.0) {
            if (flush_rects)
                TraceLog(LOG_INFO,
                         "OSK: %lu flush rects, avg %.1f KiB each "
                         "(a full frame is %.1f KiB)",
                         flush_rects,
                         (double)flush_pixels * 4.0 /
                             (double)flush_rects / 1024.0,
                         (double)g.w * (double)g.h * 4.0 / 1024.0);
            flush_rects  = 0;
            flush_pixels = 0;
            acc          = 0.0;
        }
    }
}

int
osk_take_changed(char *out, size_t outsz)
{
    if (!g.pending_changed)
        return 0;

    g.pending_changed = 0;
    if (out && outsz)
        snprintf(out, outsz, "%s", g.out);
    return 1;
}

int
osk_take_commit(char *out, size_t outsz)
{
    if (!g.pending_commit)
        return 0;

    g.pending_commit = 0;
    if (out && outsz)
        snprintf(out, outsz, "%s", g.out);
    return 1;
}

int
osk_take_cancel(void)
{
    if (!g.pending_cancel)
        return 0;

    g.pending_cancel = 0;
    return 1;
}
