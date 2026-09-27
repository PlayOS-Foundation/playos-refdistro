/*
 * playos-overlay/osk.h — Sprint 17 on-screen keyboard interface.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef PLAYOS_OVERLAY_OSK_H
#define PLAYOS_OVERLAY_OSK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** Raise the OSK (called on the compositor's osk_show event). */
void osk_show(int w, int h, const char *prompt, uint32_t max_len, int masked);

/** Lower the OSK (osk_hide, about_to_hide, or after a commit/cancel). */
void osk_hide(void);

/** True while the OSK is up. */
bool osk_visible(void);

/** Controller snapshot for keypad navigation, refreshed once per frame. */
void osk_set_input(int a, int b, int up, int down, int left, int right);

/** Run LVGL and draw the keyboard. Call once per frame while visible. */
void osk_frame(float dt_seconds);

/**
 * Drain one pending result. Each returns 1 and fills `out` when an event is
 * waiting, 0 otherwise. Call changed/commit/cancel in a loop after osk_frame().
 */
int osk_take_changed(char *out, size_t outsz);
int osk_take_commit(char *out, size_t outsz);
int osk_take_cancel(void);

#endif /* PLAYOS_OVERLAY_OSK_H */
