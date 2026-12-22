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
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/*
 * The spoken-reply speed, kept in hundredths so the console, NVS and both
 * providers share one exact value (85 means 0.85, spoken 15% slower than
 * the provider's normal pace). ElevenLabs Flash v2.5 accepts a shared
 * speed control from 0.7 to 1.2; this firmware deliberately allows only
 * 0.70 to 1.10, the measured range Angel asked to tune by ear.
 */
#define MUSE_TTS_SPEED_MIN_X100 70
#define MUSE_TTS_SPEED_MAX_X100 110
#define MUSE_TTS_SPEED_DEFAULT_X100 85

static inline bool muse_tts_speed_valid_x100(uint16_t speed_x100)
{
    return speed_x100 >= MUSE_TTS_SPEED_MIN_X100 && speed_x100 <= MUSE_TTS_SPEED_MAX_X100;
}

/* Parses "1", "1.0", "0.85" or "0,85" (at most hundredths). No sign,
 * spaces or trailing text; values outside the firmware range reject. */
static inline bool muse_tts_speed_parse_x100(const char *text, uint16_t *out)
{
    if (!text || !out || !text[0]) {
        return false;
    }
    unsigned whole = 0;
    unsigned digits = 0;
    const char *p = text;
    while (*p >= '0' && *p <= '9') {
        whole = whole * 10 + (unsigned)(*p - '0');
        if (whole > 10) {
            return false;
        }
        digits++;
        p++;
    }
    if (!digits) {
        return false;
    }
    unsigned frac = 0;
    if (*p == '.' || *p == ',') {
        p++;
        unsigned frac_digits = 0;
        while (*p >= '0' && *p <= '9') {
            if (frac_digits == 2) {
                return false;   /* hundredths are the stored precision */
            }
            frac = frac * 10 + (unsigned)(*p - '0');
            frac_digits++;
            p++;
        }
        if (!frac_digits) {
            return false;
        }
        if (frac_digits == 1) {
            frac *= 10;
        }
    }
    if (*p != '\0') {
        return false;
    }
    unsigned value = whole * 100 + frac;
    if (!muse_tts_speed_valid_x100((uint16_t)value)) {
        return false;
    }
    *out = (uint16_t)value;
    return true;
}

static inline bool muse_tts_speed_format_x100(uint16_t speed_x100, char *buf, size_t cap)
{
    if (!buf || !muse_tts_speed_valid_x100(speed_x100)) {
        return false;
    }
    int n = snprintf(buf, cap, "%u.%02u", speed_x100 / 100, speed_x100 % 100);
    return n > 0 && (size_t)n < cap;
}

/* Azure SSML <prosody rate> takes a relative percentage: the same factor,
 * written as -30% .. +10% for this firmware's speed range. */
static inline bool muse_tts_speed_format_azure_rate(uint16_t speed_x100, char *buf, size_t cap)
{
    if (!buf || !muse_tts_speed_valid_x100(speed_x100)) {
        return false;
    }
    int percent = (int)speed_x100 - 100;
    int n = percent > 0 ? snprintf(buf, cap, "+%d%%", percent) : snprintf(buf, cap, "%d%%", percent);
    return n > 0 && (size_t)n < cap;
}
