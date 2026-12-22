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

#include "muse_radar_core.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

#define TWO_PI 6.28318530718f

/*
 * THE style: every colour and visual parameter of the radar, in one place.
 * Restyling is editing this value; muse_radar_set_style swaps it whole.
 * Current look (Angel's pick): retro CRT - dark phosphor green, square
 * background grid every 25 px, four rings, cross, orange balls with
 * glow, scanlines.
 */
const muse_radar_style_t muse_radar_style_default = {
    .bg = { 5, 25, 10 },
    .square_grid = { 60, 175, 95 },
    .grid = { 90, 220, 120 },
    .sweep = { 140, 255, 170 },
    .blip = { 255, 170, 40 },
    .blip_core = { 255, 230, 160 },
    .star = { 214, 40, 40 },
    .rings = 4,
    .ring_px = 2.0f,
    .grid_spacing_px = 25,   /* Angel asked for the grid tighter: 25 px between lines */
    .grid_alpha = 110,
    .cross = true,
    .cross_extend = 1.04f,
    .sweep_s = 4.0f,
    .trail_rad = 0.79f,
    .trail_alpha = 110.0f,
    .blip_halo = 0.085f,
    .blip_core_r = 0.034f,
    .blip_floor = 0.55f,
    .star_on = false,
    .scanlines = true,
    .scanline_alpha = 60,
};

static const muse_radar_style_t *style_of(const muse_radar_state_t *st)
{
    return st->style ? st->style : &muse_radar_style_default;
}

static uint16_t to565(muse_radar_rgb_t c)
{
    return (uint16_t)(((c.r & 0xF8) << 8) | ((c.g & 0xFC) << 3) | (c.b >> 3));
}

/* t / 255 with C's truncation toward zero, for |t| <= 16065 (a channel
 * difference times an alpha). Multiply-shift instead of a division;
 * exact over the whole range: 0x8081 / 2^23 approximates 1/255 from
 * above by less than the smallest fractional part t/255 can have. */
static int div255(int t)
{
    return t >= 0 ? (t * 0x8081) >> 23 : -(((-t) * 0x8081) >> 23);
}

/* src over dst with alpha 0..255, in place. */
static void blend_px(uint16_t *px, muse_radar_rgb_t src, int alpha)
{
    if (alpha <= 0) return;
    if (alpha > 255) alpha = 255;
    uint16_t d = *px;
    int dr = (d >> 11) & 0x1F, dg = (d >> 5) & 0x3F, db = d & 0x1F;
    int sr = src.r >> 3, sg = src.g >> 2, sb = src.b >> 3;
    int r = dr + div255((sr - dr) * alpha);
    int g = dg + div255((sg - dg) * alpha);
    int b = db + div255((sb - db) * alpha);
    *px = (uint16_t)((r << 11) | (g << 5) | b);
}

/* Round half away from zero, like lroundf, for the small values the
 * sweep steps through (|v| well under 2^22, where v +/- 0.5f is exact). */
static int iround(float v)
{
    return (int)(v >= 0.0f ? v + 0.5f : v - 0.5f);
}

static uint32_t rng_next(muse_radar_state_t *st)
{
    uint32_t x = st->rng;   /* xorshift32 */
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    st->rng = x;
    return x;
}

static float rng_unit(muse_radar_state_t *st)
{
    return (float)(rng_next(st) >> 8) * (1.0f / 16777216.0f);
}

void muse_radar_scatter(muse_radar_state_t *st)
{
    for (int i = 0; i < MUSE_RADAR_BLIPS; i++) {
        float x = 0.0f, y = 0.0f;
        for (int tries = 0; tries < 64; tries++) {
            float r = sqrtf(rng_unit(st)) * 0.86f;
            float a = rng_unit(st) * TWO_PI;
            x = r * sinf(a);
            y = -r * cosf(a);
            bool clear = true;
            for (int j = 0; j < i; j++) {
                float dx = x - st->blips[j].x, dy = y - st->blips[j].y;
                if (dx * dx + dy * dy < 0.05f) { clear = false; break; }   /* ~0.22 apart */
            }
            if (clear) break;
        }
        st->blips[i].x = x;
        st->blips[i].y = y;
        float ang = atan2f(x, -y);
        st->blips[i].ang = ang < 0.0f ? ang + TWO_PI : ang;
        st->blips[i].glow = 0.0f;
    }
}

void muse_radar_init(muse_radar_state_t *st, uint32_t seed)
{
    st->rng = seed ? seed : 0x9E3779B9u;
    st->sweep = 0.0f;
    st->style = &muse_radar_style_default;
    muse_radar_scatter(st);
}

void muse_radar_set_style(muse_radar_state_t *st, const muse_radar_style_t *style)
{
    st->style = style ? style : &muse_radar_style_default;
}

void muse_radar_step(muse_radar_state_t *st, float dt_s)
{
    if (dt_s <= 0.0f) return;
    float prev = st->sweep;
    float next = prev + TWO_PI * dt_s / style_of(st)->sweep_s;
    bool wrapped = next >= TWO_PI;
    if (wrapped) next -= TWO_PI;
    float decay = expf(-dt_s / 0.9f);   /* a lit blip fades over ~2 s */
    for (int i = 0; i < MUSE_RADAR_BLIPS; i++) {
        float a = st->blips[i].ang;
        bool crossed = wrapped ? (a >= prev || a < next) : (a >= prev && a < next);
        st->blips[i].glow = crossed ? 1.0f : st->blips[i].glow * decay;
    }
    st->sweep = next;
}

/* The static layer: background, square grid, rings and cross in one pass
 * over squared distances. The square grid sits under the rings, clipped
 * to the outer disc, anchored on the centre so its lines meet the cross.
 * Nothing here moves, so the incremental renderer runs it once and
 * copies from it; the full render runs it every frame. */
static void render_static(const muse_radar_style_t *style, uint16_t *fb, int w, int h)
{
    int size = w < h ? w : h;
    int cx = w / 2, cy = h / 2;
    float radius = (float)size * 0.44f;
    float r2 = radius * radius;
    float ext = radius * style->cross_extend;   /* the cross pokes a little past the outer ring */
    int rings = style->rings < 1 ? 1 : style->rings;

    uint16_t bg = to565(style->bg);
    int spacing = style->grid_spacing_px;
    for (int y = 0; y < h; y++) {
        int dy = y - cy;
        for (int x = 0; x < w; x++) {
            int dx = x - cx;
            uint16_t *px = &fb[y * w + x];
            *px = bg;
            float d2 = (float)(dx * dx + dy * dy);
            if (spacing > 0 && d2 <= r2 &&
                (dx % spacing == 0 || dy % spacing == 0)) {
                blend_px(px, style->square_grid, style->grid_alpha);
            }
            for (int i = 1; i <= rings; i++) {
                float frac = (float)i / (float)rings;
                float band = radius * frac * style->ring_px;   /* stroke, in d2 terms */
                float diff = d2 - r2 * frac * frac;
                if (diff < 0.0f) diff = -diff;
                if (diff <= band) { blend_px(px, style->grid, 235); break; }
            }
            if (style->cross &&
                ((dx >= -1 && dx <= 1 && (float)(dy * dy) <= ext * ext) ||
                 (dy >= -1 && dy <= 1 && (float)(dx * dx) <= ext * ext))) {
                blend_px(px, style->grid, 235);
            }
        }
    }
}

/* One radial line from the centre, alpha-blended: the sweep is a fan of
 * these behind the leading edge, brightest at the edge. */
static void draw_ray(uint16_t *fb, int w, int h, int cx, int cy, float radius,
                     float ang, muse_radar_rgb_t color, int alpha)
{
    float dx = sinf(ang), dy = -cosf(ang);
    int steps = (int)radius;
    for (int s = 0; s <= steps; s++) {
        int x = cx + iround(dx * (float)s);
        int y = cy + iround(dy * (float)s);
        if (x >= 0 && x < w && y >= 0 && y < h) blend_px(&fb[y * w + x], color, alpha);
    }
}

/* The sweep: a fan of rays trailing behind the edge. */
static void draw_sweep(const muse_radar_state_t *st, const muse_radar_style_t *style,
                       uint16_t *fb, int w, int h)
{
    int size = w < h ? w : h;
    int cx = w / 2, cy = h / 2;
    float radius = (float)size * 0.44f;
    const int rays = 56;
    for (int i = rays; i >= 1; i--) {
        float back = style->trail_rad * (float)i / (float)rays;
        float fade = 1.0f - (float)i / (float)rays;
        draw_ray(fb, w, h, cx, cy, radius, st->sweep - back, style->sweep,
                 (int)(style->trail_alpha * fade * fade));
    }
    draw_ray(fb, w, h, cx, cy, radius, st->sweep, style->sweep, 235);
    /* A second pass one pixel over makes the edge read as a solid line. */
    draw_ray(fb, w, h, cx, cy, radius, st->sweep + 0.004f, style->sweep, 160);
}

/* A small four-point star at the ball's centre, the classic look. */
static void draw_star(uint16_t *fb, int w, int h, int bx, int by, int r,
                      muse_radar_rgb_t color, int alpha)
{
    for (int d = -r; d <= r; d++) {
        int taper = r - (d < 0 ? -d : d);
        for (int t = -taper / 3; t <= taper / 3; t++) {
            int x1 = bx + d, y1 = by + t, x2 = bx + t, y2 = by + d;
            if (x1 >= 0 && x1 < w && y1 >= 0 && y1 < h) blend_px(&fb[y1 * w + x1], color, alpha);
            if (x2 >= 0 && x2 < w && y2 >= 0 && y2 < h) blend_px(&fb[y2 * w + x2], color, alpha);
        }
    }
}

static void blip_box(const muse_radar_state_t *st, const muse_radar_style_t *style,
                     int w, int h, int i, int *bx, int *by, int *halo, int *core)
{
    int size = w < h ? w : h;
    float radius = (float)size * 0.44f;
    *bx = w / 2 + iround(st->blips[i].x * radius);
    *by = h / 2 + iround(st->blips[i].y * radius);
    *halo = (int)(radius * style->blip_halo) + 4;
    *core = (int)(radius * style->blip_core_r) + 2;
}

/* fall_lut, when given, holds the exact falloff float per squared
 * distance (indexed by d2, for this halo), so the per-pixel division
 * becomes a lookup with identical results. */
static void draw_blip(uint16_t *fb, int w, int h, int cx, int cy, float radius,
                      const muse_radar_style_t *style, const muse_radar_blip_t *blip,
                      const float *fall_lut)
{
    int bx = cx + iround(blip->x * radius);
    int by = cy + iround(blip->y * radius);
    float lit = style->blip_floor + (1.0f - style->blip_floor) * blip->glow;
    int halo = (int)(radius * style->blip_halo) + 4;
    int core = (int)(radius * style->blip_core_r) + 2;
    for (int y = by - halo; y <= by + halo; y++) {
        if (y < 0 || y >= h) continue;
        for (int x = bx - halo; x <= bx + halo; x++) {
            if (x < 0 || x >= w) continue;
            int dx = x - bx, dy = y - by;
            int d2 = dx * dx + dy * dy;
            if (d2 > halo * halo) continue;
            float fall = fall_lut ? fall_lut[d2]
                                  : 1.0f - (float)d2 / (float)(halo * halo);
            blend_px(&fb[y * w + x], style->blip, (int)(150.0f * lit * fall));
            if (d2 <= core * core) {
                blend_px(&fb[y * w + x], style->blip, (int)(235.0f * lit));
                if (!style->star_on && d2 * 4 <= core * core) {
                    blend_px(&fb[y * w + x], style->blip_core, (int)(220.0f * lit));
                }
            }
        }
    }
    if (style->star_on) draw_star(fb, w, h, bx, by, core, style->star, (int)(235.0f * lit));
}

static void draw_blips(const muse_radar_state_t *st, const muse_radar_style_t *style,
                       uint16_t *fb, int w, int h, const float *fall_lut)
{
    int size = w < h ? w : h;
    float radius = (float)size * 0.44f;
    for (int i = 0; i < MUSE_RADAR_BLIPS; i++) {
        draw_blip(fb, w, h, w / 2, h / 2, radius, style, &st->blips[i], fall_lut);
    }
}

/* Centre dot, drawn over the sweep and blips like the full render. */
static void draw_centre(const muse_radar_style_t *style, uint16_t *fb, int w, int h)
{
    int cx = w / 2, cy = h / 2;
    for (int y = cy - 2; y <= cy + 2; y++) {
        for (int x = cx - 2; x <= cx + 2; x++) {
            int dx = x - cx, dy = y - cy;
            if (dx * dx + dy * dy <= 5 && x >= 0 && x < w && y >= 0 && y < h) {
                blend_px(&fb[y * w + x], style->sweep, 255);
            }
        }
    }
}

/* Retro CRT: every second row darkened toward black. */
static void apply_scanlines(const muse_radar_style_t *style, uint16_t *fb, int w, int h)
{
    if (!style->scanlines) return;
    muse_radar_rgb_t black = { 0, 0, 0 };
    for (int y = 1; y < h; y += 2) {
        for (int x = 0; x < w; x++) blend_px(&fb[y * w + x], black, style->scanline_alpha);
    }
}

void muse_radar_render(const muse_radar_state_t *st, uint16_t *fb, int w, int h)
{
    if (!fb || w <= 0 || h <= 0) return;
    const muse_radar_style_t *style = style_of(st);
    render_static(style, fb, w, h);
    draw_sweep(st, style, fb, w, h);
    draw_blips(st, style, fb, w, h, NULL);
    draw_centre(style, fb, w, h);
    apply_scanlines(style, fb, w, h);
}

/* ---- incremental renderer ---- */

/* Angular slack around the wedge the sweep crossed, so ray pixels
 * rounded off the ideal sector still land inside the dirty spans.
 * With the 3 px span growth and the centre box below, the spans
 * provably cover every pixel a ray can touch: a rounded ray point
 * sits at most 0.71 px off its ray, the margin keeps rays that far
 * inside the sector past ~12 px out, and nearer the centre the
 * span growth plus centre box absorb the rest. */
#define WEDGE_MARGIN_RAD 0.06f
#define SPAN_GROW_PX 3
#define CENTRE_BOX_PX 10

typedef struct {
    float sa0, ca0, sa1, ca1;   /* boundary directions of the sector */
    float radius;
    int cx, cy;
    int blip_x0[MUSE_RADAR_BLIPS], blip_y0[MUSE_RADAR_BLIPS];
    int blip_x1[MUSE_RADAR_BLIPS], blip_y1[MUSE_RADAR_BLIPS];
} frame_ctx_t;

typedef struct { int x0, x1; } rspan_t;

/* The sector's span on row y (before growth), or false when the row
 * misses it. The sector is the disc cut by two half-planes through
 * the centre, so each row's span is one interval: two divisions and
 * a square root per row, no per-pixel angle work. */
static bool wedge_row_span(const frame_ctx_t *ctx, int y, int *x0, int *x1)
{
    int dy = y - ctx->cy;
    float rr = ctx->radius + 2.0f;
    float rem = rr * rr - (float)(dy * dy);
    if (rem < 0.0f) return false;
    int dxmax = (int)sqrtf(rem) + 1;
    int lo = -dxmax, hi = dxmax;
    /* theta >= a0  <=>  sin(a0)*dy + cos(a0)*dx >= 0 */
    if (ctx->ca0 > 1e-6f) {
        int b = (int)ceilf(-ctx->sa0 * (float)dy / ctx->ca0);
        if (b > lo) lo = b;
    } else if (ctx->ca0 < -1e-6f) {
        int b = (int)floorf(-ctx->sa0 * (float)dy / ctx->ca0);
        if (b < hi) hi = b;
    } else if (ctx->sa0 * (float)dy < 0.0f) return false;
    /* theta <= a1  <=>  sin(a1)*dy + cos(a1)*dx <= 0 */
    if (ctx->ca1 > 1e-6f) {
        int b = (int)floorf(-ctx->sa1 * (float)dy / ctx->ca1);
        if (b < hi) hi = b;
    } else if (ctx->ca1 < -1e-6f) {
        int b = (int)ceilf(-ctx->sa1 * (float)dy / ctx->ca1);
        if (b > lo) lo = b;
    } else if (ctx->sa1 * (float)dy > 0.0f) return false;
    if (lo > hi) return false;
    *x0 = ctx->cx + lo;
    *x1 = ctx->cx + hi;
    return true;
}

/* Merged dirty spans for row y: the wedge, any blip boxes crossing
 * the row, and the centre box. Spans grow by SPAN_GROW_PX so rounded
 * ray pixels stay inside; restoring a few extra static pixels is
 * harmless because the full render produces the same pixels there. */
static int row_spans(const frame_ctx_t *ctx, int w, int y, rspan_t *out)
{
    rspan_t cand[MUSE_RADAR_BLIPS + 2];
    int n = 0;
    int x0, x1;
    if (wedge_row_span(ctx, y, &x0, &x1)) {
        cand[n].x0 = x0 - SPAN_GROW_PX;
        cand[n].x1 = x1 + SPAN_GROW_PX;
        n++;
    }
    for (int i = 0; i < MUSE_RADAR_BLIPS; i++) {
        if (y >= ctx->blip_y0[i] && y <= ctx->blip_y1[i]) {
            cand[n].x0 = ctx->blip_x0[i];
            cand[n].x1 = ctx->blip_x1[i];
            n++;
        }
    }
    if (y >= ctx->cy - CENTRE_BOX_PX && y <= ctx->cy + CENTRE_BOX_PX) {
        cand[n].x0 = ctx->cx - CENTRE_BOX_PX;
        cand[n].x1 = ctx->cx + CENTRE_BOX_PX;
        n++;
    }
    /* Insertion sort by x0 (n <= 9), then merge overlaps. */
    for (int i = 1; i < n; i++) {
        rspan_t v = cand[i];
        int j = i - 1;
        while (j >= 0 && cand[j].x0 > v.x0) { cand[j + 1] = cand[j]; j--; }
        cand[j + 1] = v;
    }
    int m = 0;
    for (int i = 0; i < n; i++) {
        int a = cand[i].x0 < 0 ? 0 : cand[i].x0;
        int b = cand[i].x1 > w - 1 ? w - 1 : cand[i].x1;
        if (a > b) continue;
        if (m > 0 && a <= out[m - 1].x1 + 1) {
            if (b > out[m - 1].x1) out[m - 1].x1 = b;
        } else {
            out[m].x0 = a;
            out[m].x1 = b;
            m++;
        }
    }
    return m;
}

/* Scanline darkening through the LUTs: the same arithmetic as
 * blending toward black (v - v*alpha/255 per channel), tabled. */
static uint16_t darken565(const muse_radar_renderer_t *r, uint16_t p)
{
    int rr = r->scan5[(p >> 11) & 0x1F];
    int gg = r->scan6[(p >> 5) & 0x3F];
    int bb = r->scan5[p & 0x1F];
    return (uint16_t)((rr << 11) | (gg << 5) | bb);
}

static void build_scan_luts(muse_radar_renderer_t *r, int alpha)
{
    if (alpha < 0) alpha = 0;
    if (alpha > 255) alpha = 255;
    for (int v = 0; v < 32; v++) r->scan5[v] = (uint8_t)(v - (v * alpha) / 255);
    for (int v = 0; v < 64; v++) r->scan6[v] = (uint8_t)(v - (v * alpha) / 255);
    r->scan_alpha = alpha;
}

static const float *fall_lut_for(muse_radar_renderer_t *r, int halo)
{
    if (halo <= 0 || halo * halo >= (int)(sizeof(r->fall_lut) / sizeof(r->fall_lut[0]))) {
        return NULL;   /* oversized halo: draw_blip divides directly */
    }
    if (r->fall_halo != halo) {
        for (int d2 = 0; d2 <= halo * halo; d2++) {
            r->fall_lut[d2] = 1.0f - (float)d2 / (float)(halo * halo);
        }
        r->fall_halo = halo;
    }
    return r->fall_lut;
}

void muse_radar_renderer_init(muse_radar_renderer_t *r, uint16_t *static_fb, int w, int h)
{
    memset(r, 0, sizeof(*r));
    r->static_fb = static_fb;
    r->w = w;
    r->h = h;
    r->scan_alpha = -1;
    r->full_dirty = true;
}

void muse_radar_renderer_invalidate(muse_radar_renderer_t *r)
{
    r->full_dirty = true;
}

static void renderer_full(muse_radar_renderer_t *r, const muse_radar_state_t *st,
                          const muse_radar_style_t *style, uint16_t *fb)
{
    int w = r->w, h = r->h;
    if (r->static_fb) memcpy(fb, r->static_fb, (size_t)w * (size_t)h * sizeof(uint16_t));
    else render_static(style, fb, w, h);
    draw_sweep(st, style, fb, w, h);
    int bx, by, halo, core;
    blip_box(st, style, w, h, 0, &bx, &by, &halo, &core);
    draw_blips(st, style, fb, w, h, fall_lut_for(r, halo));
    draw_centre(style, fb, w, h);
    if (style->scanlines) {
        if (r->scan_alpha != style->scanline_alpha) build_scan_luts(r, style->scanline_alpha);
        for (int y = 1; y < h; y += 2) {
            uint16_t *row = &fb[y * w];
            for (int x = 0; x < w; x++) row[x] = darken565(r, row[x]);
        }
    }
    r->dirty[0] = (muse_radar_rect_t){ 0, 0, w - 1, h - 1 };
    r->n_dirty = 1;
    r->last_dirty_px = w * h;
    r->prev_sweep = st->sweep;
    r->primed = true;
    r->full_dirty = false;
}

void muse_radar_renderer_render(muse_radar_renderer_t *r, const muse_radar_state_t *st, uint16_t *fb)
{
    if (!fb || r->w <= 0 || r->h <= 0) return;
    const muse_radar_style_t *style = style_of(st);
    int w = r->w, h = r->h;

    if (!r->static_fb) {   /* no static buffer: the full render, every frame */
        muse_radar_render(st, fb, w, h);
        r->dirty[0] = (muse_radar_rect_t){ 0, 0, w - 1, h - 1 };
        r->n_dirty = 1;
        r->last_dirty_px = w * h;
        r->prev_sweep = st->sweep;
        r->primed = true;
        return;
    }

    if (!r->style_valid || memcmp(&r->style, style, sizeof(*style)) != 0) {
        render_static(style, r->static_fb, w, h);
        r->style = *style;
        r->style_valid = true;
        r->full_dirty = true;
    }

    /* How far the sweep travelled since the frame in fb. Anything but
     * a small forward step (a jump, a backwards set) repaints fully:
     * the wedge math assumes a sector narrower than a half circle. */
    float delta = st->sweep - r->prev_sweep;
    if (delta < 0.0f) delta += TWO_PI;
    float span = style->trail_rad + delta + 2.0f * WEDGE_MARGIN_RAD;
    if (!r->primed || r->full_dirty || span >= 3.0f) {
        renderer_full(r, st, style, fb);
        return;
    }

    frame_ctx_t ctx;
    float a0 = r->prev_sweep - style->trail_rad - WEDGE_MARGIN_RAD;
    float a1 = st->sweep + WEDGE_MARGIN_RAD;
    ctx.sa0 = sinf(a0); ctx.ca0 = cosf(a0);
    ctx.sa1 = sinf(a1); ctx.ca1 = cosf(a1);
    int size = w < h ? w : h;
    ctx.radius = (float)size * 0.44f;
    ctx.cx = w / 2;
    ctx.cy = h / 2;
    int halo = 0;
    for (int i = 0; i < MUSE_RADAR_BLIPS; i++) {
        int bx, by, core;
        blip_box(st, style, w, h, i, &bx, &by, &halo, &core);
        ctx.blip_x0[i] = bx - halo;
        ctx.blip_x1[i] = bx + halo;
        ctx.blip_y0[i] = by - halo;
        ctx.blip_y1[i] = by + halo;
    }

    /* Restore the dirty spans from the static layer, tracking the
     * wedge's own bounding box for the caller's invalidation. */
    int dirty_px = 0;
    int wx0 = w, wy0 = h, wx1 = -1, wy1 = -1;
    rspan_t spans[MUSE_RADAR_BLIPS + 2];
    for (int y = 0; y < h; y++) {
        int x0, x1;
        if (wedge_row_span(&ctx, y, &x0, &x1)) {
            x0 -= SPAN_GROW_PX;
            x1 += SPAN_GROW_PX;
            if (x0 < 0) x0 = 0;
            if (x1 > w - 1) x1 = w - 1;
            if (x0 < wx0) wx0 = x0;
            if (x1 > wx1) wx1 = x1;
            if (y < wy0) wy0 = y;
            if (y > wy1) wy1 = y;
        }
        int m = row_spans(&ctx, w, y, spans);
        for (int i = 0; i < m; i++) {
            int len = spans[i].x1 - spans[i].x0 + 1;
            memcpy(&fb[y * w + spans[i].x0], &r->static_fb[y * w + spans[i].x0],
                   (size_t)len * sizeof(uint16_t));
            dirty_px += len;
        }
    }

    draw_sweep(st, style, fb, w, h);
    draw_blips(st, style, fb, w, h, fall_lut_for(r, halo));
    draw_centre(style, fb, w, h);

    /* Scanlines over the dirty spans only, once per pixel: the spans
     * are merged, so overlaps cannot darken twice. */
    if (style->scanlines) {
        if (r->scan_alpha != style->scanline_alpha) build_scan_luts(r, style->scanline_alpha);
        for (int y = 1; y < h; y += 2) {
            int m = row_spans(&ctx, w, y, spans);
            for (int i = 0; i < m; i++) {
                uint16_t *row = &fb[y * w];
                for (int x = spans[i].x0; x <= spans[i].x1; x++) row[x] = darken565(r, row[x]);
            }
        }
    }

    /* Dirty rectangles for the caller: the wedge's box, the centre
     * box, then each blip box, all clipped. */
    int n = 0;
    if (wx1 >= 0) r->dirty[n++] = (muse_radar_rect_t){ wx0, wy0, wx1, wy1 };
    r->dirty[n++] = (muse_radar_rect_t){
        ctx.cx - CENTRE_BOX_PX < 0 ? 0 : ctx.cx - CENTRE_BOX_PX,
        ctx.cy - CENTRE_BOX_PX < 0 ? 0 : ctx.cy - CENTRE_BOX_PX,
        ctx.cx + CENTRE_BOX_PX > w - 1 ? w - 1 : ctx.cx + CENTRE_BOX_PX,
        ctx.cy + CENTRE_BOX_PX > h - 1 ? h - 1 : ctx.cy + CENTRE_BOX_PX,
    };
    for (int i = 0; i < MUSE_RADAR_BLIPS; i++) {
        int x0 = ctx.blip_x0[i] < 0 ? 0 : ctx.blip_x0[i];
        int y0 = ctx.blip_y0[i] < 0 ? 0 : ctx.blip_y0[i];
        int x1 = ctx.blip_x1[i] > w - 1 ? w - 1 : ctx.blip_x1[i];
        int y1 = ctx.blip_y1[i] > h - 1 ? h - 1 : ctx.blip_y1[i];
        if (x0 <= x1 && y0 <= y1) r->dirty[n++] = (muse_radar_rect_t){ x0, y0, x1, y1 };
    }
    r->n_dirty = n;
    r->last_dirty_px = dirty_px;
    r->prev_sweep = st->sweep;
}
