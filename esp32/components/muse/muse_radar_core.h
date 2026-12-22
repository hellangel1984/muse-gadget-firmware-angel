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
 * The dragon radar's drawing core: a decorative sweep with seven glowing
 * blips, rendered straight into an RGB565 framebuffer. No LVGL, no ESP-IDF:
 * muse_radar.c owns the screen and timer, this file only turns state into
 * pixels, so the same code renders the desktop preview.
 *
 * Coordinates: blips live in the unit disc (x right, y down, radius <= 1).
 * Angles run clockwise from straight up, the way the sweep travels.
 *
 * Everything visual lives in muse_radar_style_t: colours, square grid,
 * rings, cross, trail, blip look, scanlines. Restyling the radar is
 * editing the one style value in muse_radar_core.c (or passing another
 * to muse_radar_set_style); the animation never changes.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#define MUSE_RADAR_BLIPS 7

typedef struct { uint8_t r, g, b; } muse_radar_rgb_t;

typedef struct {
    muse_radar_rgb_t bg;          /* screen background */
    muse_radar_rgb_t square_grid; /* square background grid, clipped to the disc */
    muse_radar_rgb_t grid;        /* rings and cross */
    muse_radar_rgb_t sweep;       /* leading edge and trail */
    muse_radar_rgb_t blip;        /* dragon-ball orange */
    muse_radar_rgb_t blip_core;   /* the ball's bright centre */
    muse_radar_rgb_t star;        /* the star inside the ball, when shown */
    int rings;                    /* concentric rings, evenly spaced */
    float ring_px;                /* ring stroke, pixels */
    int grid_spacing_px;          /* square grid spacing in px; 0 = no square grid */
    int grid_alpha;               /* square grid strength, 0..255 */
    bool cross;                   /* the centre cross lines */
    float cross_extend;           /* how far the cross pokes past the rim (x radius) */
    float sweep_s;                /* seconds per full turn */
    float trail_rad;              /* trail length behind the edge, radians */
    float trail_alpha;            /* trail strength at the edge, 0..255 */
    float blip_halo;              /* halo radius, x radar radius */
    float blip_core_r;            /* core radius, x radar radius */
    float blip_floor;             /* blip brightness the sweep leaves behind, 0..1 */
    bool star_on;                 /* draw the star inside each ball */
    bool scanlines;               /* retro CRT rows */
    int scanline_alpha;           /* scanline darkening, 0..255 */
} muse_radar_style_t;

/* The style in force. Editing this one value restyles the radar. */
extern const muse_radar_style_t muse_radar_style_default;

typedef struct {
    float x, y;      /* unit-disc position */
    float ang;       /* clockwise from up, [0, 2*pi) */
    float glow;      /* 0..1: lit by the sweep, decaying after it passes */
} muse_radar_blip_t;

typedef struct {
    float sweep;     /* leading edge, clockwise from up, [0, 2*pi) */
    uint32_t rng;
    const muse_radar_style_t *style;
    muse_radar_blip_t blips[MUSE_RADAR_BLIPS];
} muse_radar_state_t;

/* Seeds the blip scatter and puts the sweep at the top, in the default style. */
void muse_radar_init(muse_radar_state_t *st, uint32_t seed);
/* Restyles a running radar; NULL restores the default style. */
void muse_radar_set_style(muse_radar_state_t *st, const muse_radar_style_t *style);
/* New pseudo-random blip positions (the tap gesture). */
void muse_radar_scatter(muse_radar_state_t *st);
/* Advances the sweep dt_s seconds; blips it crosses light up and decay. */
void muse_radar_step(muse_radar_state_t *st, float dt_s);
/* Draws the whole radar into fb (w*h RGB565, native order). */
void muse_radar_render(const muse_radar_state_t *st, uint16_t *fb, int w, int h);

/* A rectangle in framebuffer coordinates, inclusive on both ends. */
typedef struct { int x0, y0, x1, y1; } muse_radar_rect_t;

/* The most rectangles one frame can dirty: the sweep wedge, one per
 * blip, and the centre dot. */
#define MUSE_RADAR_MAX_DIRTY (MUSE_RADAR_BLIPS + 2)

/*
 * Incremental renderer: same pixels as muse_radar_render, at a fraction
 * of the cost. The static layer (background, grid, rings, cross) is
 * rendered once into a caller-owned buffer; each frame restores only
 * the wedge the sweep crossed, the blip boxes and the centre dot,
 * redraws the dynamic parts there, and reports the dirty rectangles
 * so the caller can invalidate just those areas. With static_fb NULL
 * it falls back to the full render every frame.
 */
typedef struct {
    uint16_t *static_fb;      /* caller-owned w*h buffer, or NULL */
    int w, h;
    muse_radar_style_t style; /* the style static_fb was built for */
    bool style_valid;
    float prev_sweep;         /* sweep angle of the last rendered frame */
    bool primed;              /* fb holds the previous frame */
    bool full_dirty;          /* next render repaints everything */
    int scan_alpha;           /* scanline alpha the LUTs hold, -1 = none */
    uint8_t scan5[32];        /* scanline darkening, 5-bit channels */
    uint8_t scan6[64];        /* scanline darkening, 6-bit channel */
    int fall_halo;            /* halo radius fall_lut holds, 0 = none */
    float fall_lut[1024];     /* blip falloff by squared distance */
    muse_radar_rect_t dirty[MUSE_RADAR_MAX_DIRTY];
    int n_dirty;              /* valid entries in dirty after a render */
    int last_dirty_px;        /* pixels repainted by the last render */
} muse_radar_renderer_t;

/* Prepares a renderer for a w*h framebuffer; static_fb may be NULL. */
void muse_radar_renderer_init(muse_radar_renderer_t *r, uint16_t *static_fb, int w, int h);
/* Forces the next render to repaint the whole frame (after a scatter,
 * a style swap, or whenever the framebuffer may be stale). */
void muse_radar_renderer_invalidate(muse_radar_renderer_t *r);
/* Renders st into fb (r->w * r->h) and fills r->dirty with the areas
 * that changed; a full repaint reports one whole-frame rectangle. */
void muse_radar_renderer_render(muse_radar_renderer_t *r, const muse_radar_state_t *st, uint16_t *fb);
