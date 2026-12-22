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
#include <string.h>

/*
 * Incremental HTTP/1.1 response parser for the TTS streaming fetch
 * (muse_tts.c). Bytes are fed as they arrive off the TLS connection;
 * body bytes reach the sink the moment they are known to be body
 * (chunked framing stripped), so playback can start on the first
 * frames instead of after the whole download.
 *
 * Header-only with no ESP-IDF dependencies on purpose: the desktop
 * tests compile this same code and feed it canned responses in
 * arbitrary chunkings.
 *
 * The parser is deliberately small: it understands the status line,
 * Content-Length, Transfer-Encoding: chunked and Location (for the
 * 3xx diagnostic). Anything else in the head is skipped. A head that
 * grows past the buffer, or a malformed chunk-size line, is a
 * protocol error and the fetch fails (the reply still shows as text).
 */

typedef bool (*tts_http_sink_t)(void *ctx, const uint8_t *data, size_t len);

typedef enum {
    TTS_HTTP_HEAD,         /* accumulating the status line and headers */
    TTS_HTTP_BODY_LEN,     /* Content-Length body */
    TTS_HTTP_BODY_CHUNKED, /* chunked transfer coding */
    TTS_HTTP_BODY_EOF,     /* body runs to connection close */
    TTS_HTTP_DONE,
    TTS_HTTP_ERROR,
} tts_http_state_t;

#define TTS_HTTP_HEAD_MAX 2048
#define TTS_HTTP_LOCATION_MAX 256

typedef struct {
    tts_http_state_t state;
    int status;            /* 0 until the head is parsed */
    int64_t content_length; /* -1 when the head did not carry one */
    bool chunked;
    char location[TTS_HTTP_LOCATION_MAX]; /* Location header, "" when absent */

    char head[TTS_HTTP_HEAD_MAX];
    size_t head_len;

    /* Chunked decoding. */
    int chunk_state;   /* 0 size line, 1 data, 2 CRLF after data, 3 trailers */
    size_t chunk_left; /* data bytes left in the current chunk */
    int crlf_left;     /* \r\n bytes still expected after chunk data */
    char line[80];     /* chunk-size or trailer line being accumulated */
    size_t line_len;

    uint32_t body_bytes; /* body bytes delivered to the sink */
    tts_http_sink_t sink;
    void *sink_ctx;
} tts_http_parser_t;

static inline void tts_http_init(tts_http_parser_t *p, tts_http_sink_t sink, void *sink_ctx)
{
    memset(p, 0, sizeof(*p));
    p->state = TTS_HTTP_HEAD;
    p->content_length = -1;
    p->sink = sink;
    p->sink_ctx = sink_ctx;
}

static inline bool tts_http_deliver(tts_http_parser_t *p, const uint8_t *data, size_t len)
{
    if (!len) {
        return true;
    }
    p->body_bytes += (uint32_t)len;
    return p->sink(p->sink_ctx, data, len);
}

/* Case-insensitive "name:" match at the start of a header line. */
static inline bool tts_http_header_is(const char *line, const char *name)
{
    size_t n = strlen(name);
    for (size_t i = 0; i < n; i++) {
        char a = line[i], b = name[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = (char)(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return line[n] == ':';
}

static inline const char *tts_http_header_value(const char *line)
{
    const char *v = strchr(line, ':');
    if (!v) {
        return "";
    }
    v++;
    while (*v == ' ' || *v == '\t') {
        v++;
    }
    return v;
}

static inline bool tts_http_contains_ci(const char *haystack, const char *needle)
{
    size_t nn = strlen(needle);
    for (const char *h = haystack; *h; h++) {
        size_t i = 0;
        while (i < nn && h[i]) {
            char a = h[i], b = needle[i];
            if (a >= 'A' && a <= 'Z') {
                a = (char)(a - 'A' + 'a');
            }
            if (b >= 'A' && b <= 'Z') {
                b = (char)(b - 'A' + 'a');
            }
            if (a != b) {
                break;
            }
            i++;
        }
        if (i == nn) {
            return true;
        }
    }
    return false;
}

/* The head is complete in p->head (NUL-terminated, CRLF lines). Parse the
 * status and the headers we care about, then pick the body state. */
static inline bool tts_http_parse_head(tts_http_parser_t *p)
{
    if (strncmp(p->head, "HTTP/", 5) != 0) {
        return false;
    }
    const char *sp = strchr(p->head, ' ');
    if (!sp) {
        return false;
    }
    int status = 0;
    const char *s = sp + 1;
    if (*s < '0' || *s > '9') {
        return false;
    }
    while (*s >= '0' && *s <= '9') {
        status = status * 10 + (*s - '0');
        s++;
    }
    p->status = status;

    const char *line = strstr(p->head, "\r\n");
    if (!line) {
        return false;
    }
    line += 2;
    while (*line && !(line[0] == '\r' && line[1] == '\n')) {
        const char *eol = strstr(line, "\r\n");
        if (!eol) {
            return false;
        }
        if (tts_http_header_is(line, "content-length")) {
            int64_t v = 0;
            const char *d = tts_http_header_value(line);
            bool any = false;
            while (*d >= '0' && *d <= '9') {
                v = v * 10 + (*d - '0');
                d++;
                any = true;
            }
            if (any) {
                p->content_length = v;
            }
        } else if (tts_http_header_is(line, "transfer-encoding")) {
            if (tts_http_contains_ci(tts_http_header_value(line), "chunked")) {
                p->chunked = true;
            }
        } else if (tts_http_header_is(line, "location")) {
            const char *v = tts_http_header_value(line);
            size_t n = (size_t)(eol - v);
            if (n >= sizeof(p->location)) {
                n = sizeof(p->location) - 1;
            }
            memcpy(p->location, v, n);
            p->location[n] = '\0';
        }
        line = eol + 2;
    }
    if (p->chunked) {
        p->state = TTS_HTTP_BODY_CHUNKED;
        p->chunk_state = 0;
    } else if (p->content_length >= 0) {
        p->state = p->content_length == 0 ? TTS_HTTP_DONE : TTS_HTTP_BODY_LEN;
    } else {
        p->state = TTS_HTTP_BODY_EOF;
    }
    return true;
}

static inline bool tts_http_feed_chunked(tts_http_parser_t *p, const uint8_t *data, size_t len)
{
    size_t off = 0;
    while (off < len && p->state == TTS_HTTP_BODY_CHUNKED) {
        if (p->chunk_state == 0 || p->chunk_state == 3) {
            /* A size line (state 0) or a trailer line (state 3), CRLF-ended. */
            uint8_t c = data[off++];
            if (c == '\n') {
                if (p->line_len && p->line[p->line_len - 1] == '\r') {
                    p->line_len--;
                }
                p->line[p->line_len] = '\0';
                if (p->chunk_state == 3) {
                    if (p->line_len == 0) {
                        p->state = TTS_HTTP_DONE; /* empty trailer line ends it */
                    }
                    p->line_len = 0;
                    continue;
                }
                /* Chunk size: hex, extensions after ';' ignored. */
                size_t size = 0;
                bool any = false;
                for (size_t i = 0; i < p->line_len; i++) {
                    char ch = p->line[i];
                    if (ch == ';') {
                        break;
                    }
                    int v;
                    if (ch >= '0' && ch <= '9') {
                        v = ch - '0';
                    } else if (ch >= 'a' && ch <= 'f') {
                        v = ch - 'a' + 10;
                    } else if (ch >= 'A' && ch <= 'F') {
                        v = ch - 'A' + 10;
                    } else {
                        return false;
                    }
                    size = size * 16 + (size_t)v;
                    any = true;
                }
                if (!any) {
                    return false;
                }
                p->line_len = 0;
                if (size == 0) {
                    p->chunk_state = 3; /* trailers follow */
                } else {
                    p->chunk_left = size;
                    p->chunk_state = 1;
                }
            } else {
                if (p->line_len + 1 >= sizeof(p->line)) {
                    return false;
                }
                p->line[p->line_len++] = (char)c;
            }
        } else if (p->chunk_state == 1) {
            size_t n = len - off < p->chunk_left ? len - off : p->chunk_left;
            if (!tts_http_deliver(p, data + off, n)) {
                return false;
            }
            off += n;
            p->chunk_left -= n;
            if (!p->chunk_left) {
                p->chunk_state = 2;
                p->crlf_left = 2;
            }
        } else { /* CRLF after chunk data */
            uint8_t c = data[off++];
            uint8_t want = p->crlf_left == 2 ? (uint8_t)'\r' : (uint8_t)'\n';
            if (c != want) {
                return false;
            }
            if (--p->crlf_left == 0) {
                p->chunk_state = 0;
            }
        }
    }
    return true;
}

/* Feeds received bytes. False on protocol error or sink refusal (cancel).
 * Bytes past the end of the body are ignored: the connection closes next. */
static inline bool tts_http_feed(tts_http_parser_t *p, const uint8_t *data, size_t len)
{
    size_t off = 0;
    if (p->state == TTS_HTTP_HEAD) {
        while (off < len) {
            if (p->head_len + 1 >= sizeof(p->head)) {
                p->state = TTS_HTTP_ERROR;
                return false;
            }
            p->head[p->head_len++] = (char)data[off++];
            p->head[p->head_len] = '\0';
            if (p->head_len >= 4 && !memcmp(p->head + p->head_len - 4, "\r\n\r\n", 4)) {
                if (!tts_http_parse_head(p)) {
                    p->state = TTS_HTTP_ERROR;
                    return false;
                }
                break;
            }
        }
        if (p->state == TTS_HTTP_HEAD) {
            return true; /* head still incomplete */
        }
    }
    if (off >= len) {
        return true;
    }
    switch (p->state) {
    case TTS_HTTP_BODY_LEN: {
        size_t avail = len - off;
        size_t n = (int64_t)avail < p->content_length ? avail : (size_t)p->content_length;
        if (!tts_http_deliver(p, data + off, n)) {
            return false;
        }
        p->content_length -= (int64_t)n;
        if (p->content_length == 0) {
            p->state = TTS_HTTP_DONE;
        }
        return true;
    }
    case TTS_HTTP_BODY_CHUNKED:
        if (!tts_http_feed_chunked(p, data + off, len - off)) {
            p->state = TTS_HTTP_ERROR;
            return false;
        }
        return true;
    case TTS_HTTP_BODY_EOF:
        return tts_http_deliver(p, data + off, len - off);
    case TTS_HTTP_DONE:
        return true;
    default:
        return false;
    }
}

/* The connection closed. An EOF body is complete; anything else is short. */
static inline bool tts_http_eof(tts_http_parser_t *p)
{
    if (p->state == TTS_HTTP_BODY_EOF) {
        p->state = TTS_HTTP_DONE;
        return true;
    }
    return p->state == TTS_HTTP_DONE;
}

/*
 * Connection accounting for the TTS module. Every TLS connection the
 * module opens is counted, and every close is counted, so the socket
 * log can prove the module holds nothing open between replies: the
 * board has 16 lwIP sockets in total, and a connection left open per
 * reply would exhaust them. Only the TTS task touches these.
 */
typedef struct {
    uint32_t opened; /* TLS connections established */
    uint32_t closed; /* TLS connections destroyed */
    bool held;       /* a preconnected connection is being held */
} tts_conn_counters_t;

static inline void tts_conn_opened(tts_conn_counters_t *c)
{
    c->opened++;
}

static inline void tts_conn_closed(tts_conn_counters_t *c)
{
    c->closed++;
    c->held = false;
}

static inline int tts_conn_open_now(const tts_conn_counters_t *c)
{
    return (int)c->opened - (int)c->closed;
}
