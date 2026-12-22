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

#include "muse_xmen.h"
#include "muse_xmen_core.h"
#include "muse_menu.h"
#include "muse_options_ui.h"
#include "muse_state.h"
#include "muse_theme_lvgl.h"
#include "muse_ui.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"

static const char *TAG = "xmen";

static lv_obj_t *s_tile, *s_img, *s_tv;
static lv_image_dsc_t s_dsc;
static uint16_t *s_buf;
static int s_px;           /* the square the emblem draws in */
static muse_xmen_state_t s_state;
static bool s_visible;
static bool s_dirty;       /* the framebuffer's field colour is stale */

/* The tile fully on show, not sliding: repainting waits for this, so
 * a swipe never competes with a redraw and the frame already in the
 * buffer shows at once mid-slide. */
static bool settled(void)
{
    return s_tv && lv_obj_get_scroll_x(s_tv) == lv_obj_get_x(s_tile);
}

static void repaint_if_needed(void)
{
    if (!s_buf || !s_dirty || !s_visible || !settled()) return;
    muse_xmen_repaint_field(&s_state, s_buf, s_px, s_px);
    lv_obj_invalidate(s_img);
    s_dirty = false;
}

/* A colour change the core decided: repaint now if the tile is
 * settled, else when the scroll ends (see scroll_end_cb). */
static void colour_changed(void)
{
    s_dirty = true;
    repaint_if_needed();
}

static void scroll_end_cb(lv_event_t *e)
{
    (void)e;
    repaint_if_needed();   /* a swipe-reverted or entry-reset colour lands as the tile settles */
}

/* Touch counts only with the tile settled on show and nothing over
 * it; mid-slide presses belong to the swipe. */
static bool xmen_touch_allowed(void)
{
    if (!s_visible || muse_ui_dark() || muse_state_asleep()) return false;
    if (muse_menu_is_open() || muse_options_ui_open() || muse_ui_card_shown()) return false;
    if (!s_tv || lv_tileview_get_tile_active(s_tv) != s_tile) return false;
    return settled();
}

/* Touch turns the field a new random colour (never the one
 * already showing) and the colour stays after release; entering
 * the screen resets it to red. Nothing is recorded and no cue
 * sounds; the core decides, fed one esp_random() word per press. */
static void on_touch(lv_event_t *e)
{
    /* Do not treat bubbled events from a child control as emblem touches. */
    if (lv_event_get_target(e) != lv_event_get_current_target(e)) return;
    switch (lv_event_get_code(e)) {
    case LV_EVENT_PRESSED:
        if (xmen_touch_allowed() && muse_xmen_press(&s_state, esp_random())) {
            muse_xmen_rgb_t c = muse_xmen_field_rgb(&s_state);
            ESP_LOGI(TAG, "field colour #%02X%02X%02X (palette %d)",
                     c.r, c.g, c.b, muse_xmen_press_color_index(&s_state));
            (void)c;   /* log macros may compile away */
            colour_changed();
        }
        break;
    case LV_EVENT_PRESSING:
        if (muse_xmen_pressing(&s_state, muse_ui_touch_swiped())) colour_changed();
        break;
    case LV_EVENT_RELEASED:
    case LV_EVENT_PRESS_LOST:
        if (muse_xmen_release(&s_state)) colour_changed();
        break;
    default:
        break;
    }
}

void muse_xmen_build(lv_obj_t *tileview, int col)
{
    s_tv = tileview;
    /* The last tile: it scrolls back toward the face, nothing past it. */
    s_tile = lv_tileview_add_tile(tileview, col, 0, LV_DIR_LEFT);
    muse_theme_set_style_bg_color(s_tile, lv_color_hex(0xC01C20), 0);
    lv_obj_set_style_bg_opa(s_tile, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(s_tile, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(s_tile, LV_OBJ_FLAG_SCROLLABLE);

    int w = lv_display_get_horizontal_resolution(lv_display_get_default());
    int h = lv_display_get_vertical_resolution(lv_display_get_default());
    s_px = w < h ? w : h;
    s_buf = heap_caps_malloc((size_t)s_px * (size_t)s_px * sizeof(uint16_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_buf) {
        ESP_LOGW(TAG, "framebuffer allocation failed: the emblem stays dark");
        return;
    }
    s_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_dsc.header.w = (uint32_t)s_px;
    s_dsc.header.h = (uint32_t)s_px;
    s_dsc.header.stride = (uint32_t)s_px * sizeof(uint16_t);
    s_dsc.data = (const uint8_t *)s_buf;
    s_dsc.data_size = (uint32_t)s_px * (uint32_t)s_px * sizeof(uint16_t);

    muse_xmen_init(&s_state);
    s_img = lv_image_create(s_tile);
    lv_image_set_src(s_img, &s_dsc);
    lv_obj_center(s_img);
    lv_obj_add_flag(s_img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_img, on_touch, LV_EVENT_ALL, NULL);   /* touch: new colour that stays */
    lv_obj_add_event_cb(s_tv, scroll_end_cb, LV_EVENT_SCROLL_END, NULL);
    muse_xmen_render(&s_state, s_buf, s_px, s_px);   /* the rest frame, before the first swipe */
    s_dirty = false;
}

lv_obj_t *muse_xmen_tile(void) { return s_tile; }

void muse_xmen_set_visible(bool visible)
{
    if (visible == s_visible) {
        if (visible) repaint_if_needed();
        return;
    }
    s_visible = visible;
    if (!visible) {
        muse_xmen_release(&s_state);   /* tile went away: end press tracking, colour stays */
    } else if (muse_xmen_reset(&s_state)) {
        s_dirty = true;   /* entering the screen: the field starts red again */
    }
    if (visible) repaint_if_needed();   /* settled at once, or the scroll-end catches it */
}
