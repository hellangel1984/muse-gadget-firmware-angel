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

#include "muse_radar.h"
#include "muse_radar_core.h"
#include "muse_theme_lvgl.h"
#include "muse_ui.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"

static const char *TAG = "radar";
#define RADAR_TICK_MS 50   /* 20 fps: a smooth sweep, a cheap redraw */

static lv_obj_t *s_tile, *s_img, *s_tv;
static lv_timer_t *s_timer;
static lv_image_dsc_t s_dsc;
static uint16_t *s_buf;
static uint16_t *s_static;   /* the pre-rendered static layer, or NULL */
static muse_radar_renderer_t s_renderer;
static int s_px;           /* the square the radar draws in */
static muse_radar_state_t s_state;
static bool s_visible;

/* The tile fully on show, not sliding: the sweep steps on, but the
 * redraw waits, so a swipe never competes with a full-frame render
 * and the frame already in the buffer shows at once mid-slide. */
static bool settled(void)
{
    return s_tv && lv_obj_get_scroll_x(s_tv) == lv_obj_get_x(s_tile);
}

/* Repaints the changed areas only: the renderer restores the wedge
 * the sweep crossed plus the blip boxes from the static layer, so a
 * settled radar costs a few percent of a full-frame redraw, and LVGL
 * is told exactly which rectangles moved. */
static void render(void)
{
    if (!s_buf) return;
    muse_radar_renderer_render(&s_renderer, &s_state, s_buf);
    for (int i = 0; i < s_renderer.n_dirty; i++) {
        const muse_radar_rect_t *d = &s_renderer.dirty[i];
        lv_area_t a = { d->x0, d->y0, d->x1, d->y1 };
        lv_obj_invalidate_area(s_img, &a);
    }
    if (s_renderer.n_dirty == 0) lv_obj_invalidate(s_img);
}

static void tick_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_visible || muse_ui_dark()) return;   /* dark screen: nothing to light */
    muse_radar_step(&s_state, RADAR_TICK_MS / 1000.0f);
    if (settled()) render();
}

static void on_tap(lv_event_t *e)
{
    (void)e;
    muse_radar_scatter(&s_state);   /* a tap throws the seven balls anew */
    muse_radar_renderer_invalidate(&s_renderer);   /* the blips moved: repaint whole */
    render();
}

void muse_radar_build(lv_obj_t *tileview, int col)
{
    s_tv = tileview;
    /* Past Settings; the X-Men emblem sits one tile further when built. */
#if CONFIG_MUSE_XMEN
    s_tile = lv_tileview_add_tile(tileview, col, 0, LV_DIR_HOR);
#else
    s_tile = lv_tileview_add_tile(tileview, col, 0, LV_DIR_LEFT);
#endif
    muse_theme_set_style_bg_color(s_tile, lv_color_hex(0x04150b), 0);
    lv_obj_set_style_bg_opa(s_tile, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(s_tile, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(s_tile, LV_OBJ_FLAG_SCROLLABLE);

    int w = lv_display_get_horizontal_resolution(lv_display_get_default());
    int h = lv_display_get_vertical_resolution(lv_display_get_default());
    s_px = w < h ? w : h;
    s_buf = heap_caps_malloc((size_t)s_px * (size_t)s_px * sizeof(uint16_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_buf) {
        ESP_LOGW(TAG, "framebuffer allocation failed: radar stays dark");
        return;
    }
    /* The static layer the incremental renderer copies from. Without
     * it the radar still works, repainting the whole frame each tick. */
    s_static = heap_caps_malloc((size_t)s_px * (size_t)s_px * sizeof(uint16_t),
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_static) ESP_LOGW(TAG, "static layer allocation failed: full redraws");
    muse_radar_renderer_init(&s_renderer, s_static, s_px, s_px);
    s_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_dsc.header.w = (uint32_t)s_px;
    s_dsc.header.h = (uint32_t)s_px;
    s_dsc.header.stride = (uint32_t)s_px * sizeof(uint16_t);
    s_dsc.data = (const uint8_t *)s_buf;
    s_dsc.data_size = (uint32_t)s_px * (uint32_t)s_px * sizeof(uint16_t);

    muse_radar_init(&s_state, esp_random());
    s_img = lv_image_create(s_tile);
    lv_image_set_src(s_img, &s_dsc);
    lv_obj_center(s_img);
    lv_obj_add_flag(s_img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_img, on_tap, LV_EVENT_CLICKED, NULL);
    render();

    s_timer = lv_timer_create(tick_cb, RADAR_TICK_MS, NULL);
    lv_timer_pause(s_timer);   /* muse_radar_set_visible wakes it */
}

lv_obj_t *muse_radar_tile(void) { return s_tile; }

void muse_radar_set_visible(bool visible)
{
    if (visible == s_visible) return;
    s_visible = visible;
    if (!s_timer) return;
    if (visible) {
        /* Back on show: one full repaint, so nothing stale survives
         * the time off screen; settled ticks repaint partially. */
        muse_radar_renderer_invalidate(&s_renderer);
        if (settled()) render();   /* the sweep as it was left, lit at once */
        lv_timer_resume(s_timer);   /* mid-slide, the first settled tick draws */
    } else {
        lv_timer_pause(s_timer);
    }
}
