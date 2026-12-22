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

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/*
 * How many bytes minimp3 needs before it can safely decode the next
 * MP3 frame at the front of a streaming buffer.
 *
 * minimp3 only takes a frame once it can also see the next frame's
 * header; given less, it reports the partial tail as bytes to skip,
 * which would drop speech. The old decoder therefore held back a
 * fixed worst case (the largest possible MP3 frame, 1441 bytes):
 * at the 32 kbps the TTS providers send, that is ~0.36 s of audio
 * sitting undecoded before the first sound. Parsing the frame
 * header gives the exact frame length instead (~208 bytes at
 * 32 kbps/22050 Hz), so the first frame decodes as soon as it and
 * the next header have arrived.
 *
 * Header-only, no ESP-IDF dependencies: the desktop tests compile
 * this same code against minimp3 and prove chunked feeding produces
 * byte-identical PCM to whole-buffer decoding.
 */

/* The header is not parseable (free-format bitrate, not Layer III, no
 * sync in sight): the caller falls back to its conservative hold. */
#define MP3_NEED_FALLBACK ((size_t)-1)

/* Layer III bitrates in kbps by bitrate index 1..14. */
static const uint16_t mp3_br_mpeg1_l3[15] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320 };
static const uint16_t mp3_br_mpeg2_l3[15] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160 };
/* Sample rates by version (0=MPEG2.5, 2=MPEG2, 3=MPEG1) and rate index. */
static const uint16_t mp3_sr[4][3] = {
    { 11025, 12000, 8000 },  /* MPEG2.5 */
    { 0, 0, 0 },             /* reserved */
    { 22050, 24000, 16000 }, /* MPEG2 */
    { 44100, 48000, 32000 }, /* MPEG1 */
};

/* Frame length for the header at buf (needs 4 bytes), or 0 when the
 * header is not a usable Layer III header. */
static inline size_t muse_mp3_frame_len(const uint8_t *buf)
{
    if (buf[0] != 0xFF || (buf[1] & 0xE0) != 0xE0) {
        return 0;
    }
    int version = (buf[1] >> 3) & 0x3;
    int layer = (buf[1] >> 1) & 0x3;
    if (version == 1 || layer != 1) { /* reserved version, or not Layer III */
        return 0;
    }
    int br_idx = (buf[2] >> 4) & 0xF;
    int sr_idx = (buf[2] >> 2) & 0x3;
    int padding = (buf[2] >> 1) & 0x1;
    if (br_idx == 0 || br_idx == 15 || sr_idx == 3) { /* free format / bad */
        return 0;
    }
    uint32_t bitrate = (uint32_t)(version == 3 ? mp3_br_mpeg1_l3[br_idx] : mp3_br_mpeg2_l3[br_idx]) * 1000;
    uint32_t rate = mp3_sr[version][sr_idx];
    if (!bitrate || !rate) {
        return 0;
    }
    /* Layer III: 144 * bitrate / rate for MPEG1, 72 * for MPEG2/2.5. */
    uint32_t coef = version == 3 ? 144 : 72;
    return (size_t)(coef * bitrate / rate) + (size_t)padding;
}

/*
 * Bytes that must be buffered before minimp3 may see the buffer:
 * the frame at the front plus the next frame's 4-byte header.
 * Returns 0 when more bytes are needed just to know (a partial ID3v2
 * tag or frame header), MP3_NEED_FALLBACK when the front is not a
 * parseable header, else the exact byte count.
 */
static inline size_t muse_mp3_frame_need(const uint8_t *buf, size_t len)
{
    if (!len) {
        return 0;
    }
    /* ID3v2 tag: minimp3 skips it, but only once it can see past it. */
    if (len >= 3 && !memcmp(buf, "ID3", 3)) {
        if (len < 10) {
            return 10;
        }
        size_t tag = 10 + (((size_t)(buf[6] & 0x7F) << 21) | ((size_t)(buf[7] & 0x7F) << 14) |
                           ((size_t)(buf[8] & 0x7F) << 7) | (size_t)(buf[9] & 0x7F));
        if (buf[5] & 0x10) {
            tag += 10; /* footer */
        }
        if (len < tag + 4) {
            return tag + 4;
        }
        size_t inner = muse_mp3_frame_need(buf + tag, len - tag);
        if (inner == MP3_NEED_FALLBACK) {
            return MP3_NEED_FALLBACK;
        }
        return tag + inner;
    }
    if (len < 4) {
        /* A partial header: ask for the rest if it could still be one. */
        if (buf[0] == 0xFF && (len < 2 || (buf[1] & 0xE0) == 0xE0)) {
            return 4;
        }
        return MP3_NEED_FALLBACK;
    }
    size_t flen = muse_mp3_frame_len(buf);
    if (!flen) {
        /* No header at the front: look for the next sync. minimp3 skips
         * the garbage once it can see a whole frame past it. */
        for (size_t i = 1; i + 4 <= len; i++) {
            if (buf[i] == 0xFF && (buf[i + 1] & 0xE0) == 0xE0) {
                size_t inner = muse_mp3_frame_len(buf + i);
                if (inner) {
                    return i + inner + 4;
                }
            }
        }
        return MP3_NEED_FALLBACK;
    }
    return flen + 4;
}
