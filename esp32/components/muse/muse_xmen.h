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

#pragma once

#include <stdbool.h>
#include "lvgl.h"

/* LVGL-task-only X-Men screen: the last tile, past Settings, with a
 * full-bleed black X-in-a-ring emblem (muse_xmen_core.c draws it and
 * decides the touch). The ring reaches the round panel's edge, so
 * the only coloured field is inside it: red on entry, a new random
 * colour on each tap (never the one already showing) that stays
 * after release; a press that turns into a page swipe reverts.
 * This screen records nothing and plays no cue; the face keeps its
 * touch-to-talk. There is no animation timer: a colour change
 * repaints only the field's pixels, never mid-swipe (a
 * swipe-reverted change lands when the tile settles). */
void muse_xmen_build(lv_obj_t *tileview, int col);
lv_obj_t *muse_xmen_tile(void);
void muse_xmen_set_visible(bool visible);
