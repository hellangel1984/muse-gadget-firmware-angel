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

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Spoken replies through an external TTS provider (ElevenLabs streaming MP3
 * or Azure AI Speech SSML -> MP3), fetched on this module's own task. The
 * chat session (muse_chat_session.cpp) hands over one finished message at a
 * time and drains the MP3 into its reply decoder, which plays it on the
 * speaker with the captions following. The provider key comes from NVS
 * (muse_settings, set over the wired console); it is never compiled in.
 *
 * The fetch is a streaming one: a small HTTP/1.1 client over esp_tls
 * (muse_tts_http.h parses the response) pushes MP3 bytes into the stream
 * buffer as they arrive, and the session decodes frame by frame, so the
 * first sound comes after the first frames, not after the whole reply.
 * The TLS connection is pre-opened while the user is still recording
 * (muse_tts_preconnect), so the handshake does not add to the wait after
 * they let go. Every connection is closed as soon as its audio ends (or
 * fails, or a preconnection goes stale): the board has 16 lwIP sockets
 * in total, and a connection kept open per reply would exhaust them.
 * With a proxy configured the fetch falls back to esp_http_client and
 * does not preconnect.
 *
 * Failure is ordinary: with no key, nothing speakable in the text, a network
 * error or a provider error (quota, a rejected key), the job ends FAILED
 * and the session shows the message at reading pace instead, so the text is
 * never lost and the screen never shows an error for it.
 */

typedef enum {
    MUSE_TTS_START_OK,           /* the fetch is running */
    MUSE_TTS_START_BUSY,         /* the last fetch is still unwinding: ask again next tick */
    MUSE_TTS_START_UNAVAILABLE,  /* no key, no usable voice, nothing speakable, or no memory */
} muse_tts_start_result_t;

typedef enum {
    MUSE_TTS_IDLE,
    MUSE_TTS_FETCHING,
    MUSE_TTS_DONE,    /* the whole MP3 crossed into the stream buffer */
    MUSE_TTS_FAILED,  /* nothing (more) is coming; what crossed may still play */
} muse_tts_state_t;

/* Starts the fetch task. Soft-fails: without memory for its buffers, every
 * start answers UNAVAILABLE and replies stay silent. Call once, before the
 * first turn. */
void muse_tts_init(void);

/* Begins speaking text (a finished message's kept text) for turn gen,
 * message msg. The text is cleaned for speech here (markdown, links and
 * emoji dropped, capped at CONFIG_MUSE_TTS_MAX_CHARS characters) and copied;
 * the caller keeps its own buffer. Session task only. */
muse_tts_start_result_t muse_tts_start(uint32_t gen, int msg, const char *text);

/* Whether the running (or just finished) job is turn gen's message msg. */
bool muse_tts_matches(uint32_t gen, int msg);
muse_tts_state_t muse_tts_state(void);
/* MP3 bytes the fetch has accepted so far. */
uint32_t muse_tts_bytes_total(void);
/* MP3 bytes waiting in the stream buffer for muse_tts_read. */
size_t muse_tts_pending(void);
/* Takes up to cap fetched bytes without blocking; 0 when none are waiting. */
size_t muse_tts_read(uint8_t *buf, size_t cap);
/* The session settled a DONE/FAILED job (its tail drained): back to IDLE. */
void muse_tts_release(void);
/* The turn ended (barge-in, failure, done): abort any fetch. A fetch still
 * unwinding answers BUSY to the next start until it stops. Also drops a
 * held preconnection: its turn is over. */
void muse_tts_cancel(void);

/* The user started recording (touch-down on the face): open the TLS
 * connection to the configured provider now, on the TTS task, so the
 * handshake overlaps the recording and the reply's generation instead of
 * adding to the wait after release. Non-blocking; a no-op without a
 * stored key, with a proxy active, or while a fetch is running. The held
 * connection is used by the next muse_tts_start if it is still fresh,
 * and closed when it goes stale (60 s), when the recording is cancelled,
 * or after its audio ends. */
void muse_tts_preconnect(void);
/* The recording was cancelled before it became a turn (a tap or a swipe):
 * close the held preconnection. */
void muse_tts_preconnect_cancel(void);

/* Latency marks for the release-to-first-sound measurement: logs
 * "latencia evento=<event> t_ms=<esp_timer ms>". Events: fin_grabacion
 * (voice task, release), respuesta_recibida (session, first reply
 * message complete), peticion_tts (this module, request written),
 * primer_byte (first audio byte), primer_frame (session, first frame
 * decoded), primer_sonido (voice task, first speech written to the
 * speaker). mide-latencia.py turns the marks into seconds per leg. */
void muse_tts_latency_mark(const char *event);
/* True between a successful muse_tts_start and its release/cancel: the
 * voice task uses it to mark primer_sonido only for real speech, never
 * for the silent pacing's zeros. */
bool muse_tts_speech_active(void);

#ifdef __cplusplus
}
#endif
