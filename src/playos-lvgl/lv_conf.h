/* SPDX-License-Identifier: MIT */
/**
 * Minimal LVGL configuration for the PlayOS shell (Sprint 18, Path 1).
 *
 * Deliberately minimal: LVGL 9 falls back to sensible defaults in
 * lv_conf_internal.h for anything not set here, so this file only states what the
 * shell actually needs. Colour depth matches raylib's RGBA8 texture, and the
 * widgets enabled are the built-in set the Sprint 18 port composes — no custom
 * widgets, no custom drawing.
 */
#ifndef LV_CONF_H
#define LV_CONF_H

#include <stdint.h>

/* ── Rendering ────────────────────────────────────────────────────────────── */
#define LV_COLOR_DEPTH 32          /* raylib textures are RGBA8 */
#define LV_USE_OS LV_OS_NONE       /* the shell has its own frame loop; no RTOS */

/* Portable software rendering only: LVGL's default auto-detect selected the ARM
 * Helium assembly blend on this x86-64 cross build and failed to assemble it. NONE
 * is the portable C path and the honest choice for a widget layer. */
#define LV_USE_DRAW_SW_ASM LV_DRAW_SW_ASM_NONE

/* ── Logging (routed through LVGL's own log, off by default) ───────────────── */
#define LV_USE_LOG 1
#define LV_LOG_LEVEL LV_LOG_LEVEL_WARN
#define LV_LOG_PRINTF 1

/* ── Widgets the shell uses (Sprint 18: LVGL's built-in set only) ──────────── */
#define LV_USE_LABEL 1
#define LV_USE_BUTTON 1
#define LV_USE_BUTTONMATRIX 1
#define LV_USE_LIST 1
#define LV_USE_IMAGE 1
#define LV_USE_BAR 1
#define LV_USE_TABVIEW 1
#define LV_USE_DROPDOWN 1
#define LV_USE_SWITCH 1
#define LV_USE_ROLLER 1
#define LV_USE_SPINBOX 1
#define LV_USE_SPINNER 1
#define LV_USE_MSGBOX 1

/* ── Memory ────────────────────────────────────────────────────────────────
 * The Settings screen builds a large widget tree (tabview + the 32-row
 * network AP pool) and the concept home decodes a 960x540 backdrop PNG plus
 * game icons, all from the LVGL heap. 8 MiB leaves ample headroom. */
#define LV_MEM_SIZE (8 * 1024 * 1024U)

/* ── Text entry (the OSK this work supports) ──────────────────────────────── */
#define LV_USE_TEXTAREA 1
#define LV_USE_KEYBOARD 1

/* ── Image decoding ────────────────────────────────────────────────────────
 * Game icons are PNG files under /data/games/<id>/assets/; lodepng (bundled)
 * decodes them for lv_image at runtime. */
#define LV_USE_LODEPNG 1

/* ── Filesystem ────────────────────────────────────────────────────────────
 * lv_image opens PNG paths (game icons, the concept backdrop) through the
 * POSIX driver; shell_lvgl_init() calls lv_fs_posix_init() once. Absolute
 * paths ("/data/...") resolve to the '/' driver letter. */
#define LV_USE_FS_POSIX 1
#define LV_FS_POSIX_LETTER '/'
#define LV_FS_POSIX_PATH "/"

/* ── Controller navigation ────────────────────────────────────────────────── */
#define LV_USE_GROUP 1
#define LV_USE_GRIDNAV 1

/* ── Fonts ────────────────────────────────────────────────────────────────── */
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_20 1
/* Sprint 18: 24-28 px body text and 40 px headers at 1080p (the OSK already
 * ships 40 for its keys and the typed text). */
#define LV_FONT_MONTSERRAT_24 1
#define LV_FONT_MONTSERRAT_28 1
#define LV_FONT_MONTSERRAT_40 1
#define LV_FONT_DEFAULT &lv_font_montserrat_20

#endif /* LV_CONF_H */
