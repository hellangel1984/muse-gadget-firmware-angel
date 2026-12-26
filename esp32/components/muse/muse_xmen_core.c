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

#include "muse_xmen_core.h"

#include <math.h>
#include <stddef.h>

#define INV_SQRT2 0.70710678118f

/*
 * THE style: every colour and visual parameter of the emblem, in one
 * place. Current look (Angel's pick): the thick black X and ring of
 * the previous screen, scaled so the ring reaches the round panel's
 * edge (no red outline), over a flat field that starts red on
 * every entry and takes a new random colour on each tap, keeping
 * it after release. The red is the previous screen's centre red;
 * on the RGB565 panel it shows as #C01C20. The tap palette is
 * comic-bright, keeps the black X legible, and includes the red
 * itself, so a tap can land back on red; the pick always skips
 * the colour already showing, so every tap visibly changes. Panel
 * values are the RGB565 roundings of the hex colours listed.
 */
static const muse_xmen_rgb_t press_palette[] = {
    { 198, 30, 36 },   /* rojo    #C61E24 (the start colour, palette[0]) */
    { 48, 132, 248 },  /* azul    #3084F8 */
    { 30, 180, 90 },   /* verde   #1EB45A */
    { 130, 60, 200 },  /* morado  #823CC8 */
    { 240, 130, 30 },  /* naranja #F0821E */
    { 240, 200, 40 },  /* amarillo #F0C828 */
    { 240, 64, 144 },  /* rosa    #F04090 */
    { 24, 184, 216 },  /* cian    #18B8D8 */
    { 220, 20, 60 },   /* carmesi #DC143C (Angel, 2026-12-25: 16 colores) */
    { 0, 200, 160 },   /* turquesa #00C8A0 */
    { 120, 220, 40 },  /* lima    #78DC28 */
    { 255, 90, 90 },   /* coral   #FF5A5A */
    { 90, 90, 255 },   /* indigo  #5A5AFF */
    { 255, 170, 0 },   /* ambar   #FFAA00 */
    { 180, 0, 255 },   /* violeta #B400FF */
    { 0, 255, 200 },   /* menta   #00FFC8 */
};

const muse_xmen_style_t muse_xmen_style_default = {
    .bg_rest = { 198, 30, 36 },     /* #C61E24, panel #C01C20 */
    .bg_pressed = { 48, 132, 248 }, /* #3084F8, fallback if the palette goes */
    .press_palette = press_palette,
    .press_palette_n = (int)(sizeof(press_palette) / sizeof(press_palette[0])),
    .emblem = { 8, 8, 11 },
    .ring_inner_r = 0.859f,         /* inner radius ~200 px on a 466 px panel: a ~33 px ring */
    .bar_half_w = 0.173f,           /* X bars ~81 px thick */
};

static const muse_xmen_style_t *style_of(const muse_xmen_state_t *st)
{
    return st->style ? st->style : &muse_xmen_style_default;
}

static uint16_t to565(muse_xmen_rgb_t c)
{
    return (uint16_t)(((c.r & 0xF8) << 8) | ((c.g & 0xFC) << 3) | (c.b >> 3));
}

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* src over dst with alpha 0..255 (as the radar's). */
static uint16_t blend565(uint16_t dst, muse_xmen_rgb_t src, int alpha)
{
    if (alpha <= 0) return dst;
    if (alpha > 255) alpha = 255;
    int dr = (dst >> 11) & 0x1F, dg = (dst >> 5) & 0x3F, db = dst & 0x1F;
    int sr = src.r >> 3, sg = src.g >> 2, sb = src.b >> 3;
    int r = dr + ((sr - dr) * alpha) / 255;
    int g = dg + ((sg - dg) * alpha) / 255;
    int b = db + ((sb - db) * alpha) / 255;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

typedef struct {
    float cx, cy;       /* panel centre, in pixel-centre coordinates */
    float inner_r;      /* the ring's inner radius, px */
    float bar_half;     /* the X bars' half-width, px */
} geom_t;

static geom_t geom_of(const muse_xmen_style_t *s, int w, int h)
{
    int size = w < h ? w : h;
    float half = (float)size * 0.5f;
    geom_t g = {
        .cx = ((float)w - 1.0f) * 0.5f,
        .cy = ((float)h - 1.0f) * 0.5f,
        .inner_r = half * s->ring_inner_r,
        .bar_half = half * s->bar_half_w,
    };
    return g;
}

/* Emblem coverage 0..255 at a pixel: the ring (everything from the
 * inner radius outward, so the black runs to the panel's edge) and
 * the two X bars, each anti-aliased over 1 px, combined by max. */
static int emblem_coverage(const geom_t *g, float dx, float dy)
{
    float d = sqrtf(dx * dx + dy * dy);
    float ring = clampf(0.5f + (d - g->inner_r), 0.0f, 1.0f);
    float s1 = (dx - dy) * INV_SQRT2;
    float s2 = (dx + dy) * INV_SQRT2;
    float a1 = s1 < 0.0f ? -s1 : s1;
    float a2 = s2 < 0.0f ? -s2 : s2;
    float bar = clampf(0.5f - ((a1 < a2 ? a1 : a2) - g->bar_half), 0.0f, 1.0f);
    float cov = ring > bar ? ring : bar;
    return (int)(255.0f * cov);
}

static uint16_t pixel_from_coverage(const muse_xmen_style_t *s, uint16_t bg, int cov)
{
    if (cov <= 0) return bg;
    if (cov >= 255) return to565(s->emblem);
    return blend565(bg, s->emblem, cov);
}

static uint16_t pixel_at(const muse_xmen_style_t *s, const geom_t *g,
                         uint16_t bg, int x, int y)
{
    float dx = (float)x - g->cx;
    float dy = (float)y - g->cy;
    return pixel_from_coverage(s, bg, emblem_coverage(g, dx, dy));
}

/* The palette index of the start colour: palette[0] (red) when the
 * style has a palette, -1 (bg_rest) when it does not. */
static int start_idx(const muse_xmen_style_t *s)
{
    return (s->press_palette && s->press_palette_n >= 1) ? 0 : -1;
}

void muse_xmen_init(muse_xmen_state_t *st)
{
    st->style = &muse_xmen_style_default;
    st->down = st->cancelled = false;
    st->color_idx = st->pre_idx = start_idx(&muse_xmen_style_default);
}

void muse_xmen_set_style(muse_xmen_state_t *st, const muse_xmen_style_t *style)
{
    st->style = style ? style : &muse_xmen_style_default;
    st->color_idx = st->pre_idx = start_idx(style_of(st));
}

bool muse_xmen_reset(muse_xmen_state_t *st)
{
    int start = start_idx(style_of(st));
    bool changed = st->color_idx != start;
    st->down = st->cancelled = false;
    st->color_idx = st->pre_idx = start;
    return changed;   /* whatever colour was showing -> the start red */
}

/* Picks this tap's palette index from one random word, skipping
 * the colour already showing so every tap visibly changes.
 * Returns the current index when the style has no usable palette
 * or only one colour (nothing to change to). */
static int pick_press_idx(const muse_xmen_style_t *s, int cur_idx, uint32_t rand)
{
    int n = s->press_palette ? s->press_palette_n : 0;
    if (n < 2) return cur_idx;
    if (cur_idx < 0 || cur_idx >= n) return (int)(rand % (uint32_t)n);
    int r = (int)(rand % (uint32_t)(n - 1));
    return r < cur_idx ? r : r + 1;
}

bool muse_xmen_press(muse_xmen_state_t *st, uint32_t rand)
{
    if (st->down) return false;
    st->down = true;
    st->cancelled = false;
    st->pre_idx = st->color_idx;
    st->color_idx = pick_press_idx(style_of(st), st->color_idx, rand);
    return st->color_idx != st->pre_idx;   /* showing colour -> this tap's pick */
}

bool muse_xmen_pressing(muse_xmen_state_t *st, bool swiped)
{
    if (!st->down || st->cancelled || !swiped) return false;
    st->cancelled = true;   /* the swipe owns the finger now */
    bool changed = st->color_idx != st->pre_idx;
    st->color_idx = st->pre_idx;   /* not a tap: undo this press's pick */
    return changed;
}

bool muse_xmen_release(muse_xmen_state_t *st)
{
    st->down = st->cancelled = false;
    return false;   /* the tap's colour stays; release changes nothing */
}

bool muse_xmen_pressed(const muse_xmen_state_t *st)
{
    return st->down && !st->cancelled;
}

muse_xmen_rgb_t muse_xmen_field_rgb(const muse_xmen_state_t *st)
{
    const muse_xmen_style_t *s = style_of(st);
    if (s->press_palette && st->color_idx >= 0 && st->color_idx < s->press_palette_n)
        return s->press_palette[st->color_idx];
    return muse_xmen_pressed(st) ? s->bg_pressed : s->bg_rest;
}

int muse_xmen_press_color_index(const muse_xmen_state_t *st)
{
    const muse_xmen_style_t *s = style_of(st);
    if (!s->press_palette || st->color_idx < 0 || st->color_idx >= s->press_palette_n)
        return -1;
    return st->color_idx;
}

int muse_xmen_render(const muse_xmen_state_t *st, uint16_t *fb, int w, int h)
{
    if (!fb || w <= 0 || h <= 0) return 0;
    const muse_xmen_style_t *s = style_of(st);
    geom_t g = geom_of(s, w, h);
    uint16_t bg = to565(muse_xmen_field_rgb(st));
    int changed = 0;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint16_t px = pixel_at(s, &g, bg, x, y);
            if (fb[y * w + x] != px) {
                fb[y * w + x] = px;
                changed++;
            }
        }
    }
    return changed;
}

int muse_xmen_repaint_field(const muse_xmen_state_t *st, uint16_t *fb, int w, int h)
{
    if (!fb || w <= 0 || h <= 0) return 0;
    const muse_xmen_style_t *s = style_of(st);
    geom_t g = geom_of(s, w, h);
    uint16_t bg = to565(muse_xmen_field_rgb(st));
    /* Only the field can change colour: inside the ring's inner
     * radius (plus its 1 px anti-aliased rim). The ring and X are
     * the static mask and keep their pixels. */
    float reach = g.inner_r + 1.0f;
    int x0 = (int)(g.cx - reach), x1 = (int)(g.cx + reach) + 1;
    int y0 = (int)(g.cy - reach), y1 = (int)(g.cy + reach) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w - 1) x1 = w - 1;
    if (y1 > h - 1) y1 = h - 1;
    int changed = 0;
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            float dx = (float)x - g.cx;
            float dy = (float)y - g.cy;
            int cov = emblem_coverage(&g, dx, dy);
            if (cov >= 255) continue;   /* static mask */
            uint16_t px = pixel_from_coverage(s, bg, cov);
            if (fb[y * w + x] != px) {
                fb[y * w + x] = px;
                changed++;
            }
        }
    }
    return changed;
}
