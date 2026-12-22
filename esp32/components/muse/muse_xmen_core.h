/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * The X-Men screen's core: a full-bleed black X-in-a-ring emblem
 * rendered straight into an RGB565 framebuffer, plus the tiny touch
 * state machine behind it. The black ring runs to the round panel's
 * edge, so no background colour shows outside it; the only coloured
 * field is inside the ring, between the X's bars. That field starts
 * red every time the screen is entered (and at boot). Each tap
 * picks a new random colour from the palette (red included, never
 * the colour already showing) and the new colour stays when the
 * finger lifts; it does not fall back to red on release. A press
 * that turns into a page swipe is not a tap: the field reverts to
 * the colour it had before that press. This screen records nothing
 * and plays no cue: touch only changes the field's colour.
 *
 * No LVGL, no ESP-IDF: muse_xmen.c owns the screen and input
 * plumbing (it feeds the core one esp_random() word per press),
 * this file turns state into pixels and press events into colour
 * changes, so the same code renders the desktop preview and runs
 * the logic tests. There is no animation and no step function: the
 * picture changes only on press, swipe-cancel and entering the
 * screen, and repainting touches only the field's pixels (the ring
 * and X are a static mask). Everything visual lives in
 * muse_xmen_style_t; restyling is editing the one style value in
 * muse_xmen_core.c.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct { uint8_t r, g, b; } muse_xmen_rgb_t;

typedef struct {
    muse_xmen_rgb_t bg_rest;    /* the field's start colour (red), shown on entry */
    muse_xmen_rgb_t bg_pressed; /* pressed fallback when no palette is set */
    /* Each tap draws the field's new colour at random from this
     * palette, never the colour already showing; the pick stays
     * after release. The palette's first entry is the start
     * colour (red). NULL or a count under 1 falls back to
     * bg_rest/bg_pressed. */
    const muse_xmen_rgb_t *press_palette;
    int press_palette_n;
    muse_xmen_rgb_t emblem;     /* the ring and X's black */
    float ring_inner_r;         /* ring's inner radius, x panel half-size */
    float bar_half_w;           /* X bar half-width, x panel half-size */
} muse_xmen_style_t;

/* The style in force. Editing this one value restyles the emblem. */
extern const muse_xmen_style_t muse_xmen_style_default;

typedef struct {
    const muse_xmen_style_t *style;
    bool down;       /* a press is being tracked */
    bool cancelled;  /* a swipe claimed the press: its pick was reverted */
    int color_idx;   /* palette index of the colour now showing, -1 = bg_rest */
    int pre_idx;     /* colour showing before this press, for swipe revert */
} muse_xmen_state_t;

/* Puts the emblem at its start colour (red field) in the default style. */
void muse_xmen_init(muse_xmen_state_t *st);
/* Restyles a running emblem; NULL restores the default style. */
void muse_xmen_set_style(muse_xmen_state_t *st, const muse_xmen_style_t *style);
/* The screen was entered: the field goes back to the start colour
 * (red) and any tracked press ends. True when the colour changed. */
bool muse_xmen_reset(muse_xmen_state_t *st);
/* A finger went down: the field takes a random palette colour,
 * never the one already showing, and keeps it after release.
 * rand is one random word from the caller (esp_random() on the
 * device, anything in tests). True when the colour changed. */
bool muse_xmen_press(muse_xmen_state_t *st, uint32_t rand);
/* The finger is still down; swiped: it moved past the slop (a page
 * swipe), so this press was not a tap and the field reverts to
 * the colour it had before the press. True when the colour changed. */
bool muse_xmen_pressing(muse_xmen_state_t *st, bool swiped);
/* The finger lifted, or the press was taken away (tile hidden,
 * press lost): tracking ends and the colour stays. Always false:
 * releasing never changes the colour. */
bool muse_xmen_release(muse_xmen_state_t *st);
/* A finger is down and its press still counts as a tap (not swipe-cancelled). */
bool muse_xmen_pressed(const muse_xmen_state_t *st);
/* The field's colour right now (the start red, or the last tap's pick). */
muse_xmen_rgb_t muse_xmen_field_rgb(const muse_xmen_state_t *st);
/* Palette index of the colour now showing, -1 when the style has
 * no palette. For logs and tests. */
int muse_xmen_press_color_index(const muse_xmen_state_t *st);
/* Draws the whole emblem into fb (w*h RGB565, native order).
 * Returns how many pixels changed value. */
int muse_xmen_render(const muse_xmen_state_t *st, uint16_t *fb, int w, int h);
/* Repaints only the field's pixels (inside the ring, off the X, plus
 * the anti-aliased boundary) for the current colour; the static
 * ring-and-X mask is left untouched. Returns how many pixels
 * changed value. */
int muse_xmen_repaint_field(const muse_xmen_state_t *st, uint16_t *fb, int w, int h);
