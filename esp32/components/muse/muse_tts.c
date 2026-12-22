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

#include "muse_tts.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "esp_tls_errors.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "lwip/priv/sockets_priv.h"
#include "lwip/tcpip.h"
#include "mbedtls/platform_util.h"
#include "network_proxy_tls.h"
#include "sdkconfig.h"

#include <sys/socket.h>
#include <sys/time.h>

#include "muse_settings.h"
#include "muse_tts_http.h"
#include "muse_tts_request.h"

static const char *TAG = "muse_tts";

/* Fetched MP3 waiting for the session to drain it into the reply decoder.
 * The decoder's own buffer (512 KB) holds the bulk; this absorbs the gap
 * between the network's pace and the speaker's. */
#define TTS_STREAM_BYTES (96 * 1024)
/* Small reads: a TLS read waits until it has data or its 3 s timeout, so
 * this bounds how long the first audio (and a cancel) can wait. */
#define READ_CHUNK 1024
/* Worst case UTF-8 for the spoken cap, plus room for the terminator. */
#define TTS_TEXT_BYTES (CONFIG_MUSE_TTS_MAX_CHARS * 4 + 64)
#define NO_PROGRESS_MS 25000   /* no byte read or accepted this long: the fetch is stuck */
/* A preconnected TLS connection older than this is closed and reopened:
 * providers and CDNs drop idle connections around a minute, and a held
 * socket is a socket the rest of the system cannot use. */
#define PRECONNECT_MAX_AGE_MS 60000
#define SOCKET_LOG_PERIOD_MS 60000

typedef enum { JOB_IDLE, JOB_FETCHING, JOB_DONE, JOB_FAILED } job_state_t;

static bool s_ready;
static StreamBufferHandle_t s_mp3_stream;
static SemaphoreHandle_t s_wake;
static uint8_t *s_read_buf;   /* READ_CHUNK, the fetch task's */

static _Atomic int s_state;              /* job_state_t */
static _Atomic bool s_cancel;
static _Atomic uint32_t s_bytes;         /* MP3 bytes accepted into the stream */
static _Atomic uint32_t s_last_progress_ms;   /* esp_timer ms; differences are wrap-safe */
static _Atomic bool s_preconnect_req;
static _Atomic bool s_preconnect_cancel_req;
static _Atomic bool s_speech_active;
/* Written by the session before the job goes FETCHING, read by it after. */
static uint32_t s_gen;
static int s_msg;
static char *s_text;                     /* cleaned text, TTS_TEXT_BYTES */
static muse_tts_config_t s_cfg;          /* snapshot for the job; wiped when it ends */

/* The preconnected TLS connection, held between the touch-down that
 * starts a recording and the reply that needs it. Only the TTS task
 * touches it (and s_conns); other tasks ask through the atomic flags
 * above. A held connection is closed on use, on staleness, on cancel
 * and on turn end: nothing stays open between replies. */
static esp_tls_t *s_held_tls;
static char s_held_host[128];
static uint32_t s_held_since_ms;
static tts_conn_counters_t s_conns;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

void muse_tts_latency_mark(const char *event)
{
    ESP_LOGI(TAG, "latencia evento=%s t_ms=%u", event, (unsigned)now_ms());
}

bool muse_tts_speech_active(void)
{
    return atomic_load(&s_speech_active);
}

/* ---- Text cleanup: what the provider is asked to say ---- */

static uint32_t utf8_next(const char **pp)
{
    const uint8_t *p = (const uint8_t *)*pp;
    uint32_t cp;
    int n;
    if (p[0] < 0x80) {
        cp = p[0];
        n = 1;
    } else if ((p[0] & 0xE0) == 0xC0) {
        cp = p[0] & 0x1F;
        n = 2;
    } else if ((p[0] & 0xF0) == 0xE0) {
        cp = p[0] & 0x0F;
        n = 3;
    } else if ((p[0] & 0xF8) == 0xF0) {
        cp = p[0] & 0x07;
        n = 4;
    } else {
        *pp += 1;
        return 0xFFFD;
    }
    for (int i = 1; i < n; i++) {
        if ((p[i] & 0xC0) != 0x80) {
            *pp += 1;
            return 0xFFFD;
        }
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    *pp += n;
    return cp;
}

/* Letters (Latin, accents included), digits and sentence punctuation speak;
 * emoji, symbols and other scripts' characters drop. */
static bool speakable(uint32_t cp)
{
    if (cp < 0x80) {
        return (cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') ||
               strchr(" .,;:!?()'\"-", (int)cp) != NULL;
    }
    if (cp >= 0xC0 && cp <= 0x24F) {
        return cp != 0xD7 && cp != 0xF7;   /* × and ÷ are signs, not letters */
    }
    if (cp >= 0x300 && cp <= 0x36F) {
        return true;   /* combining accents */
    }
    switch (cp) {
    case 0xA1: case 0xBF:                              /* ¡ ¿ */
    case 0x2013: case 0x2014:                          /* – — */
    case 0x2018: case 0x2019: case 0x201C: case 0x201D:
    case 0x2026:                                       /* … */
        return true;
    default:
        return false;
    }
}

static bool put_cp(char *dst, size_t cap, size_t *len, uint32_t cp)
{
    char enc[4];
    int n;
    if (cp < 0x80) {
        enc[0] = (char)cp;
        n = 1;
    } else if (cp < 0x800) {
        enc[0] = (char)(0xC0 | (cp >> 6));
        enc[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        enc[0] = (char)(0xE0 | (cp >> 12));
        enc[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        enc[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        enc[0] = (char)(0xF0 | (cp >> 18));
        enc[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        enc[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        enc[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    if (*len + (size_t)n >= cap) {
        return false;
    }
    memcpy(dst + *len, enc, (size_t)n);
    *len += (size_t)n;
    return true;
}

/* One speakable codepoint into dst, with the pending space before it (never
 * before closing punctuation). False when dst is full or the cap is hit. */
static bool emit_cp(char *dst, size_t cap, size_t *len, int *chars, bool *space_pending, uint32_t cp)
{
    if (*space_pending && cp != '.' && cp != ',' && cp != ';' && cp != ':' && cp != '!' &&
        cp != '?' && cp != ')' && cp != 0x2026) {
        if (!put_cp(dst, cap, len, ' ')) {
            return false;
        }
        (*chars)++;
    }
    *space_pending = false;
    if (*chars >= CONFIG_MUSE_TTS_MAX_CHARS) {
        return false;
    }
    if (!put_cp(dst, cap, len, cp)) {
        return false;
    }
    (*chars)++;
    return true;
}

/* Markdown, links, URLs, HTML tags and widget markers never speak; the cap
 * cuts at a sentence end where it can. Returns the spoken length. */
static size_t clean_text(char *dst, size_t cap, const char *src)
{
    size_t len = 0;
    int chars = 0;
    bool space_pending = false;
    bool truncated = false;
    bool line_start = true;
    const char *p = src;
    while (*p) {
        if (chars >= CONFIG_MUSE_TTS_MAX_CHARS) {
            truncated = true;
            break;
        }
        if (p[0] == '[' && p[1] == '[') {   /* [[hatch_widget:...]] */
            const char *end = strstr(p + 2, "]]");
            if (end) {
                p = end + 2;
                continue;
            }
        }
        if (p[0] == '[' || (p[0] == '!' && p[1] == '[')) {   /* [words](target) speaks the words */
            const char *close = strchr(p, ']');
            const char *end = close && close[1] == '(' ? strchr(close + 2, ')') : NULL;
            if (end) {
                const char *q = p + (p[0] == '!' ? 2 : 1);
                while (q < close && chars < CONFIG_MUSE_TTS_MAX_CHARS) {
                    uint32_t cp = utf8_next(&q);
                    if (cp == ' ' || cp == '\n' || cp == '\t') {
                        space_pending = len > 0;
                        continue;
                    }
                    if (speakable(cp) && !emit_cp(dst, cap, &len, &chars, &space_pending, cp)) {
                        break;
                    }
                }
                p = end + 1;
                line_start = false;
                continue;
            }
            p++;   /* a lone bracket drops; what follows still speaks */
            continue;
        }
        if (!strncmp(p, "http://", 7) || !strncmp(p, "https://", 8) || !strncmp(p, "www.", 4)) {
            while (*p && *p != ' ' && *p != '\n' && *p != '\t') {
                p++;
            }
            space_pending = len > 0;
            continue;
        }
        if (p[0] == '<' && (isalpha((uint8_t)p[1]) || p[1] == '/' || p[1] == '!')) {
            const char *end = strchr(p, '>');
            const char *nl = strchr(p, '\n');
            if (end && (!nl || end < nl)) {
                p = end + 1;
                continue;
            }
        }
        if (line_start && p[0] == '`' && p[1] == '`' && p[2] == '`') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        if (line_start && (p[0] == '-' || p[0] == '+') && p[1] == ' ') {
            p += 2;   /* a list bullet */
            continue;
        }
        uint32_t cp = utf8_next(&p);
        line_start = cp == '\n';
        if (cp == '\n' || cp == '\t' || cp == '\r' || cp == ' ' || cp == '_') {
            space_pending = len > 0;
            continue;
        }
        if (!speakable(cp)) {
            continue;   /* markdown marks, emoji, symbols */
        }
        if (!emit_cp(dst, cap, &len, &chars, &space_pending, cp)) {
            truncated = true;
            break;
        }
    }
    dst[len] = '\0';
    if (truncated && len) {
        /* End on a sentence where one is near, else on a word. ASCII marks
         * never occur inside a multibyte sequence, so bytes are safe here. */
        size_t cut = len;
        for (size_t i = len; i > len * 3 / 4; i--) {
            if (dst[i - 1] == '.' || dst[i - 1] == '!' || dst[i - 1] == '?') {
                cut = i;
                break;
            }
        }
        if (cut == len) {
            for (size_t i = len; i > 0; i--) {
                if (dst[i - 1] == ' ') {
                    cut = i - 1;
                    break;
                }
            }
        }
        len = cut;
        dst[len] = '\0';
    }
    return len;
}

/* ---- Provider requests ---- */

static bool id_ok(const char *s, bool underscore)
{
    if (!s[0]) {
        return false;
    }
    for (const char *p = s; *p; p++) {
        char c = *p;
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '-' || (underscore && c == '_');
        if (!ok) {
            return false;
        }
    }
    return true;
}

static bool region_ok(const char *s)
{
    if (!s[0]) {
        return false;
    }
    for (const char *p = s; *p; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
            return false;
        }
    }
    return true;
}

typedef struct {
    char url[256];
    char *body;              /* heap_caps_malloc'd; wiped and freed after the fetch */
    size_t body_len;
    const char *content_type;
    const char *accept;          /* or NULL */
    const char *key_header;      /* the header carrying the key */
    const char *output_format;   /* Azure's X-Microsoft-OutputFormat, or NULL */
} request_t;

static bool build_elevenlabs(request_t *req)
{
    int un = snprintf(req->url, sizeof(req->url),
                      "https://api.elevenlabs.io/v1/text-to-speech/%s/stream?output_format=%s",
                      s_cfg.voice, CONFIG_MUSE_TTS_ELEVEN_FORMAT);
    if (un <= 0 || (size_t)un >= sizeof(req->url)) {
        return false;
    }
    cJSON *root = cJSON_CreateObject();
    bool built = root && cJSON_AddStringToObject(root, "text", s_text) &&
                 cJSON_AddStringToObject(root, "model_id", CONFIG_MUSE_TTS_ELEVEN_MODEL) &&
                 cJSON_AddStringToObject(root, "language_code", "es") &&
                 muse_tts_add_eleven_voice_settings(root, s_cfg.speed_x100);
    char *json = built ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    if (!json) {
        return false;
    }
    req->body_len = strlen(json);
    req->body = heap_caps_malloc_prefer(req->body_len + 1, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                        MALLOC_CAP_DEFAULT);
    if (req->body) {
        memcpy(req->body, json, req->body_len + 1);
    }
    cJSON_free(json);
    req->content_type = "application/json";
    req->accept = "audio/mpeg";
    req->key_header = "xi-api-key";
    return req->body != NULL;
}

static bool build_azure(request_t *req)
{
    int un = snprintf(req->url, sizeof(req->url),
                      "https://%s.tts.speech.microsoft.com/cognitiveservices/v1", s_cfg.region);
    if (un <= 0 || (size_t)un >= sizeof(req->url)) {
        return false;
    }
    /* xml:lang from the voice name: es-MX-JorgeNeural -> es-MX. */
    char lang[16] = "es-MX";
    const char *dash = strchr(s_cfg.voice, '-');
    const char *dash2 = dash ? strchr(dash + 1, '-') : NULL;
    if (dash2 && (size_t)(dash2 - s_cfg.voice) < sizeof(lang)) {
        memcpy(lang, s_cfg.voice, (size_t)(dash2 - s_cfg.voice));
        lang[dash2 - s_cfg.voice] = '\0';
    }
    size_t cap = strlen(s_text) * 6 + 512;   /* escaping: & -> &amp; is the widest */
    req->body = heap_caps_malloc_prefer(cap, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
    if (!req->body) {
        return false;
    }
    /* <prosody> makes the stock voice graver (a calm counsellor rather
     * than a neutral announcer). Pitch stays a build-time constant; rate
     * is the same runtime speed factor ElevenLabs receives, converted to
     * SSML's relative percentage (0.85 -> -15%). */
    char rate[8];
    if (!muse_tts_speed_format_azure_rate(s_cfg.speed_x100, rate, sizeof(rate))) {
        heap_caps_free(req->body);
        req->body = NULL;
        return false;
    }
    int n = snprintf(req->body, cap,
                     "<speak version=\"1.0\" xmlns=\"http://www.w3.org/2001/10/synthesis\" "
                     "xml:lang=\"%s\"><voice name=\"%s\">"
                     "<prosody pitch=\"%s\" rate=\"%s\">",
                     lang, s_cfg.voice,
                     CONFIG_MUSE_TTS_AZURE_PITCH, rate);
    if (n <= 0 || (size_t)n >= cap) {
        heap_caps_free(req->body);
        req->body = NULL;
        return false;
    }
    size_t len = (size_t)n;
    /* Keep room for the closing tags and the terminator. */
    for (const char *p = s_text; *p && len + 48 < cap; p++) {
        const char *esc = NULL;
        switch (*p) {
        case '&': esc = "&amp;"; break;
        case '<': esc = "&lt;"; break;
        case '>': esc = "&gt;"; break;
        case '"': esc = "&quot;"; break;
        case '\'': esc = "&apos;"; break;
        default: break;
        }
        if (esc) {
            size_t e = strlen(esc);
            memcpy(req->body + len, esc, e);
            len += e;
        } else {
            req->body[len++] = *p;
        }
    }
    n = snprintf(req->body + len, cap - len, "</prosody></voice></speak>");
    if (n <= 0 || (size_t)n >= cap - len) {
        heap_caps_free(req->body);
        req->body = NULL;
        return false;
    }
    len += (size_t)n;
    req->body_len = len;
    req->content_type = "application/ssml+xml";
    req->key_header = "Ocp-Apim-Subscription-Key";
    req->output_format = "audio-24khz-48kbitrate-mono-mp3";
    return true;
}

/* ---- The fetch (this module's task) ---- */

static bool mp3_starts(const uint8_t *b, size_t n)
{
    if (n >= 3 && b[0] == 'I' && b[1] == 'D' && b[2] == '3') {
        return true;
    }
    return n >= 2 && b[0] == 0xFF && (b[1] & 0xE0) == 0xE0;
}

static bool push(const uint8_t *data, size_t len)
{
    size_t off = 0;
    while (off < len) {
        if (atomic_load(&s_cancel)) {
            return false;
        }
        size_t sent = xStreamBufferSend(s_mp3_stream, data + off, len - off, pdMS_TO_TICKS(200));
        if (sent) {
            atomic_store(&s_last_progress_ms, (uint32_t)(esp_timer_get_time() / 1000));
        }
        off += sent;
    }
    return true;
}

/* ---- Direct fetch: a small HTTP/1.1 client over esp_tls ----
 *
 * esp_http_client cannot adopt a connection opened earlier (its SSL
 * transport reconnects unconditionally, leaking the preconnected one),
 * so the streaming fetch speaks HTTP itself over esp_tls: the same TLS
 * stack and certificate bundle, but the connection can be opened while
 * the user is still recording. The response parser is muse_tts_http.h.
 *
 * Connection discipline, on purpose: every connection this module
 * opens is closed when its audio ends, when it fails, or when a
 * preconnection goes stale. Nothing is kept open between replies and
 * no connection is reused for a second request: the board has 16 lwIP
 * sockets in total (CONFIG_LWIP_MAX_SOCKETS), shared with the chat
 * connection, and one leaked socket per reply would exhaust them.
 * s_conns counts opens and closes so the socket log can prove it. */

static void log_tls_error(const char *prefix, esp_tls_t *tls)
{
    esp_err_t err = ESP_FAIL;
    int mb = 0;
    esp_tls_error_handle_t eh = NULL;
    if (tls && esp_tls_get_error_handle(tls, &eh) == ESP_OK && eh) {
        err = eh->last_error;
        mb = eh->esp_tls_error_code;
    }
    ESP_LOGW(TAG, "%s: %s (mbedtls -0x%04x)", prefix, esp_err_to_name(err), mb < 0 ? -mb : mb);
}

static esp_tls_t *tls_connect(const char *host, const char *what)
{
    esp_tls_t *tls = esp_tls_init();
    if (!tls) {
        ESP_LOGW(TAG, "tts connect failed: ESP_ERR_NO_MEM (%s)", what);
        return NULL;
    }
    esp_tls_cfg_t cfg = {
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,   /* connect + handshake; reads get 3 s below */
    };
    int64_t t0 = esp_timer_get_time();
    if (esp_tls_conn_new_sync(host, strlen(host), 443, &cfg, tls) <= 0) {
        log_tls_error("tts connect failed", tls);
        ESP_LOGW(TAG, "tts conexión fallida a %s (%s)", host, what);
        esp_tls_conn_destroy(tls);
        return NULL;
    }
    tts_conn_opened(&s_conns);
    /* Reads get 3 s from here, so a stalled provider (or a cancel)
     * surfaces quickly; the handshake above had its 15 s. */
    int fd = -1;
    if (esp_tls_get_conn_sockfd(tls, &fd) == ESP_OK && fd >= 0) {
        struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    ESP_LOGI(TAG, "tts TLS conectado a %s en %lld ms (%s)", host,
             (esp_timer_get_time() - t0) / 1000, what);
    return tls;
}

static void tls_close(esp_tls_t *tls)
{
    if (!tls) {
        return;
    }
    esp_tls_conn_destroy(tls);
    tts_conn_closed(&s_conns);
}

/* TTS task only: closes the held preconnection, naming why. */
static void drop_held(const char *why)
{
    if (!s_held_tls) {
        return;
    }
    ESP_LOGI(TAG, "tts preconexión cerrada: %s (edad %u ms)", why,
             (unsigned)(now_ms() - s_held_since_ms));
    tls_close(s_held_tls);
    s_held_tls = NULL;
    s_held_host[0] = '\0';
}

static bool proxy_active(void)
{
    network_proxy_config_t proxy;
    network_proxy_get_active(&proxy);
    bool active = proxy.type != NETWORK_PROXY_OFF;
    network_proxy_wipe(&proxy, sizeof(proxy));
    return active;
}

/* The provider host for a config snapshot (no key needed to connect). */
static bool provider_host(const muse_tts_config_t *cfg, char *host, size_t cap)
{
    if (cfg->provider == MUSE_TTS_AZURE) {
        const char *region = region_ok(cfg->region) ? cfg->region : CONFIG_MUSE_TTS_AZURE_REGION;
        int n = snprintf(host, cap, "%s.tts.speech.microsoft.com", region);
        return n > 0 && (size_t)n < cap;
    }
    return snprintf(host, cap, "api.elevenlabs.io") > 0;
}

/* TTS task only: opens and holds the provider connection. */
static void preconnect_now(void)
{
    if (s_held_tls || atomic_load(&s_state) == JOB_FETCHING) {
        return;
    }
    muse_tts_config_t cfg;
    muse_settings_tts_config(&cfg);
    bool has_key = cfg.key[0] != '\0';
    char host[128];
    bool host_ok = has_key && provider_host(&cfg, host, sizeof(host));
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
    if (!has_key) {
        ESP_LOGI(TAG, "tts preconexión omitida: sin llave guardada");
        return;
    }
    if (!host_ok) {
        ESP_LOGW(TAG, "tts preconexión omitida: proveedor sin host válido");
        return;
    }
    if (proxy_active()) {
        ESP_LOGI(TAG, "tts preconexión omitida: proxy activo (ruta esp_http_client)");
        return;
    }
    esp_tls_t *tls = tls_connect(host, "preconexión");
    if (!tls) {
        return;   /* tls_connect logged the exact error */
    }
    s_held_tls = tls;
    strlcpy(s_held_host, host, sizeof(s_held_host));
    s_held_since_ms = now_ms();
    s_conns.held = true;
    ESP_LOGI(TAG, "tts preconexión lista: %s", host);
}

/* Body sink for the direct fetch: MP3 bytes go to the stream buffer as
 * they arrive; an error status's body is collected as a snippet. */
typedef struct {
    tts_http_parser_t *parser;
    uint8_t first[3];
    size_t first_len;
    bool mp3_checked;
    bool bad_mp3;
    bool first_byte_marked;
    char snippet[161];
    size_t snippet_len;
} body_sink_t;

static bool body_sink(void *ctx, const uint8_t *data, size_t len)
{
    body_sink_t *s = ctx;
    if (s->parser->status != 200) {
        size_t room = sizeof(s->snippet) - 1 - s->snippet_len;
        size_t n = len < room ? len : room;
        for (size_t i = 0; i < n; i++) {
            uint8_t c = data[i];
            s->snippet[s->snippet_len++] = c < 0x20 || c > 0x7E ? '.' : (char)c;
        }
        s->snippet[s->snippet_len] = '\0';
        return true;
    }
    if (!s->first_byte_marked) {
        s->first_byte_marked = true;
        muse_tts_latency_mark("primer_byte");
    }
    if (!s->mp3_checked) {
        size_t n = len < sizeof(s->first) - s->first_len ? len : sizeof(s->first) - s->first_len;
        memcpy(s->first + s->first_len, data, n);
        s->first_len += n;
        if (s->first_len >= 3) {
            s->mp3_checked = true;
            if (!mp3_starts(s->first, s->first_len)) {
                ESP_LOGW(TAG, "tts provider did not return MP3");
                s->bad_mp3 = true;
                return false;
            }
        }
    }
    if (!push(data, len)) {
        return false;   /* cancelled */
    }
    atomic_fetch_add(&s_bytes, (uint32_t)len);
    atomic_store(&s_last_progress_ms, now_ms());
    return true;
}

static bool tls_write_all(esp_tls_t *tls, const uint8_t *data, size_t len)
{
    size_t off = 0;
    while (off < len) {
        if (atomic_load(&s_cancel)) {
            return false;
        }
        int w = esp_tls_conn_write(tls, data + off, len - off);
        if (w > 0) {
            off += (size_t)w;
        } else if (w == ESP_TLS_ERR_SSL_WANT_WRITE || w == ESP_TLS_ERR_SSL_WANT_READ) {
            vTaskDelay(pdMS_TO_TICKS(5));
        } else {
            log_tls_error("tts send failed", tls);
            return false;
        }
    }
    return true;
}

/* One request/response over an open TLS connection. *got_response says
 * whether any response byte arrived (a stale preconnection fails with
 * none, and only then is a fresh retry safe). The caller closes the
 * connection either way. */
static bool http_exchange(esp_tls_t *tls, const request_t *req, const char *host,
                          const char *path, bool *got_response)
{
    *got_response = false;
    char head[1024];
    int hn = snprintf(head, sizeof(head),
                      "POST %s HTTP/1.1\r\nHost: %s\r\n%s: %s\r\nContent-Type: %s\r\n",
                      path, host, req->key_header, s_cfg.key, req->content_type);
    if (hn <= 0 || (size_t)hn >= sizeof(head)) {
        mbedtls_platform_zeroize(head, sizeof(head));
        ESP_LOGW(TAG, "tts request could not be built");
        return false;
    }
    size_t hlen = (size_t)hn;
    if (req->accept) {
        hn = snprintf(head + hlen, sizeof(head) - hlen, "Accept: %s\r\n", req->accept);
        if (hn <= 0 || (size_t)hn >= sizeof(head) - hlen) {
            goto build_fail;
        }
        hlen += (size_t)hn;
    }
    if (req->output_format) {
        hn = snprintf(head + hlen, sizeof(head) - hlen, "X-Microsoft-OutputFormat: %s\r\n",
                      req->output_format);
        if (hn <= 0 || (size_t)hn >= sizeof(head) - hlen) {
            goto build_fail;
        }
        hlen += (size_t)hn;
    }
    hn = snprintf(head + hlen, sizeof(head) - hlen,
                  "User-Agent: MuseGadget\r\nContent-Length: %u\r\nConnection: close\r\n\r\n",
                  (unsigned)req->body_len);
    if (hn <= 0 || (size_t)hn >= sizeof(head) - hlen) {
        goto build_fail;
    }
    hlen += (size_t)hn;
    bool sent = tls_write_all(tls, (const uint8_t *)head, hlen) &&
                tls_write_all(tls, (const uint8_t *)req->body, req->body_len);
    mbedtls_platform_zeroize(head, sizeof(head));
    if (!sent) {
        return false;
    }
    muse_tts_latency_mark("peticion_tts");

    tts_http_parser_t parser;
    body_sink_t sink = { .parser = &parser };
    tts_http_init(&parser, body_sink, &sink);
    atomic_store(&s_last_progress_ms, now_ms());
    for (;;) {
        if (atomic_load(&s_cancel)) {
            return false;
        }
        int n = esp_tls_conn_read(tls, s_read_buf, READ_CHUNK);
        if (n > 0) {
            *got_response = true;
            atomic_store(&s_last_progress_ms, now_ms());
            if (!tts_http_feed(&parser, s_read_buf, (size_t)n)) {
                if (sink.bad_mp3 || atomic_load(&s_cancel)) {
                    return false;
                }
                ESP_LOGW(TAG, "tts respuesta HTTP inválida");
                return false;
            }
            if (parser.state == TTS_HTTP_DONE) {
                break;
            }
            if (parser.status != 0 && parser.status != 200 && sink.snippet_len >= 160) {
                break;   /* enough of the error body to name it */
            }
        } else if (n == 0) {
            break;   /* the provider closed: EOF decides completeness */
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            if (parser.status != 0 && parser.status != 200) {
                break;   /* an error status needs no more body */
            }
            if ((int32_t)(now_ms() - atomic_load(&s_last_progress_ms)) > NO_PROGRESS_MS) {
                ESP_LOGW(TAG, "tts stream stalled");
                return false;
            }
        } else {
            log_tls_error("tts read failed", tls);
            return false;
        }
    }
    bool complete = tts_http_eof(&parser);
    if (parser.status != 200) {
        if (parser.status >= 300 && parser.status < 400 && parser.location[0]) {
            ESP_LOGW(TAG, "tts provider HTTP %d (redirect not followed): %s",
                     parser.status, parser.location);
        }
        if (sink.snippet_len) {
            ESP_LOGW(TAG, "tts provider HTTP %d: %s", parser.status, sink.snippet);
        } else {
            ESP_LOGW(TAG, "tts provider HTTP %d", parser.status);
        }
        return false;
    }
    if (!complete) {
        ESP_LOGW(TAG, "tts conexión cerrada antes de completar (%u bytes)",
                 (unsigned)parser.body_bytes);
        return false;
    }
    if (parser.body_bytes > 0 && !sink.mp3_checked && !mp3_starts(sink.first, sink.first_len)) {
        ESP_LOGW(TAG, "tts provider did not return MP3");
        return false;
    }
    return true;

build_fail:
    mbedtls_platform_zeroize(head, sizeof(head));
    ESP_LOGW(TAG, "tts request could not be built");
    return false;
}

/* Splits "https://host/path..." (the builders' fixed forms). */
static bool parse_https_url(const char *url, char *host, size_t host_cap,
                            char *path, size_t path_cap)
{
    const char *p = strstr(url, "://");
    if (!p) {
        return false;
    }
    p += 3;
    const char *slash = strchr(p, '/');
    if (!slash || (size_t)(slash - p) >= host_cap || strlen(slash) >= path_cap) {
        return false;
    }
    memcpy(host, p, (size_t)(slash - p));
    host[slash - p] = '\0';
    strlcpy(path, slash, path_cap);
    return true;
}

static bool fetch_direct(const request_t *req)
{
    char host[128], path[256];
    if (!parse_https_url(req->url, host, sizeof(host), path, sizeof(path))) {
        ESP_LOGW(TAG, "tts request could not be built");
        return false;
    }
    esp_tls_t *tls = NULL;
    bool reused = false;
    if (s_held_tls) {
        uint32_t age = now_ms() - s_held_since_ms;
        if (!strcmp(s_held_host, host) && age <= PRECONNECT_MAX_AGE_MS) {
            tls = s_held_tls;
            reused = true;
            ESP_LOGI(TAG, "tts usando preconexión a %s (edad %u ms)", host, (unsigned)age);
        } else {
            drop_held(strcmp(s_held_host, host) ? "otro proveedor" : "caducó");
        }
        s_held_tls = NULL;
        s_conns.held = false;
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!tls) {
            tls = tls_connect(host, "petición");
            if (!tls) {
                return false;
            }
        }
        bool got_response = false;
        bool ok = http_exchange(tls, req, host, path, &got_response);
        tls_close(tls);   /* every connection closes when its audio ends */
        tls = NULL;
        if (ok) {
            return true;
        }
        if (reused && !got_response && !atomic_load(&s_cancel)) {
            /* The held connection died idle before any response byte:
             * one fresh retry. The request may have been sent into a
             * dead socket, so nothing was billed for it. */
            ESP_LOGW(TAG, "tts preconexión caduca; reconectando");
            reused = false;
            continue;
        }
        return false;
    }
    return false;
}

/* ---- Proxy fallback: the previous esp_http_client fetch ----
 * Kept for proxied networks, where the direct TLS path cannot go.
 * It creates and destroys its client per job, so it also holds no
 * connection open between replies; it just cannot preconnect. */

static bool read_mp3(esp_http_client_handle_t c)
{
    atomic_store(&s_last_progress_ms, now_ms());
    bool first = true;
    for (;;) {
        if (atomic_load(&s_cancel)) {
            return false;
        }
        int n = esp_http_client_read(c, (char *)s_read_buf, READ_CHUNK);
        if (n > 0) {
            if (first) {
                first = false;
                muse_tts_latency_mark("primer_byte");
                if (!mp3_starts(s_read_buf, (size_t)n)) {
                    ESP_LOGW(TAG, "tts provider did not return MP3");
                    return false;
                }
            }
            if (!push(s_read_buf, (size_t)n)) {
                return false;
            }
            atomic_fetch_add(&s_bytes, (uint32_t)n);
            atomic_store(&s_last_progress_ms, now_ms());
        } else if (n == 0) {
            if (esp_http_client_is_complete_data_received(c)) {
                return true;
            }
            if ((int32_t)(now_ms() - atomic_load(&s_last_progress_ms)) > NO_PROGRESS_MS) {
                ESP_LOGW(TAG, "tts stream stalled");
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        } else {
            ESP_LOGW(TAG, "tts read failed");
            return false;
        }
    }
}

static bool fetch_proxy(const request_t *req)
{
    esp_http_client_config_t cfg = {
        .url = req->url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 15000,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
    };
    /* The same proxy handling as muse_account_api.c. */
    esp_transport_handle_t transport = network_proxy_http_transport(true);
    if (!transport) {
        return false;
    }
#if CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT
    cfg.transport = transport;
#else
    esp_transport_destroy(transport);
    ESP_LOGE(TAG, "proxy requires CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT=y");
    return false;
#endif
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        esp_transport_destroy(transport);
        ESP_LOGW(TAG, "tts http client init failed");
        return false;
    }
    bool ok = false;
    bool opened = false;
    if (esp_http_client_set_header(c, req->key_header, s_cfg.key) != ESP_OK) {
        ESP_LOGE(TAG, "couldn't set the key header");
        goto out;
    }
    esp_http_client_set_header(c, "Content-Type", req->content_type);
    if (req->accept) {
        esp_http_client_set_header(c, "Accept", req->accept);
    }
    if (req->output_format) {
        esp_http_client_set_header(c, "X-Microsoft-OutputFormat", req->output_format);
    }
    esp_http_client_set_header(c, "User-Agent", "MuseGadget");
    esp_err_t open_err = esp_http_client_open(c, (int)req->body_len);
    if (open_err != ESP_OK) {
        ESP_LOGW(TAG, "tts connect failed: %s", esp_err_to_name(open_err));
        goto out;
    }
    opened = true;
    size_t sent = 0;
    while (sent < req->body_len) {
        if (atomic_load(&s_cancel)) {
            goto out;
        }
        int w = esp_http_client_write(c, req->body + sent, (int)(req->body_len - sent));
        if (w <= 0) {
            ESP_LOGW(TAG, "tts send failed");
            goto out;
        }
        sent += (size_t)w;
    }
    muse_tts_latency_mark("peticion_tts");
    esp_http_client_fetch_headers(c);   /* the status decides; chunked bodies report no length */
    /* The connect got its 15 s; reads from here get 3 s, so a stalled
     * provider (or a cancel) surfaces quickly. */
    esp_http_client_set_timeout_ms(c, 3000);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        if (status >= 300 && status < 400) {
            char *location = NULL;
            if (esp_http_client_get_header(c, "Location", &location) == ESP_OK && location) {
                ESP_LOGW(TAG, "tts provider HTTP %d (redirect not followed): %s", status, location);
            }
        }
        char snippet[161];
        int n = esp_http_client_read(c, snippet, sizeof(snippet) - 1);
        if (n > 0) {
            snippet[n] = '\0';
            for (int i = 0; i < n; i++) {
                if (snippet[i] < 0x20 || snippet[i] > 0x7E) {
                    snippet[i] = '.';
                }
            }
            ESP_LOGW(TAG, "tts provider HTTP %d: %s", status, snippet);
        } else {
            ESP_LOGW(TAG, "tts provider HTTP %d", status);
        }
        goto out;
    }
    ok = read_mp3(c);   /* its own 25 s no-progress limit decides a stall */
out:
    if (opened) {
        esp_http_client_close(c);
    }
    esp_http_client_cleanup(c);
    esp_transport_destroy(transport);
    return ok;
}

/* Once a minute: how many lwIP sockets are open system-wide, and what
 * this module holds. The count walks lwIP's socket table under the
 * TCP/IP core lock (the table is assigned and freed under that lock),
 * so it is the exact number of open sockets, not an estimate. The TTS
 * figures beside it are this module's own open/close accounting: at
 * rest they must read 0 open (or 1 while a preconnection is held). */
static void log_sockets(void)
{
    int open = 0;
    LOCK_TCPIP_CORE();
    for (int fd = LWIP_SOCKET_OFFSET; fd < LWIP_SOCKET_OFFSET + NUM_SOCKETS; fd++) {
        struct lwip_sock *sock = lwip_socket_dbg_get_socket(fd);
        if (sock && sock->conn) {
            open++;
        }
    }
    UNLOCK_TCPIP_CORE();
    ESP_LOGI(TAG, "sockets abiertos: %d/%d (tts: conexiones abiertas %d, preconexión %s; "
                  "tts total abiertas %u, cerradas %u)",
             open, NUM_SOCKETS, tts_conn_open_now(&s_conns),
             s_conns.held ? "sí" : "no", (unsigned)s_conns.opened, (unsigned)s_conns.closed);
}

static void run_job(void)
{
    request_t req = { 0 };
    bool ok = s_cfg.provider == MUSE_TTS_AZURE ? build_azure(&req) : build_elevenlabs(&req);
    if (ok) {
        char speed[8];
        muse_tts_speed_format_x100(s_cfg.speed_x100, speed, sizeof(speed));
        ESP_LOGI(TAG, "tts velocidad %s (%s)", speed,
                 muse_settings_tts_provider_name(s_cfg.provider));
        int64_t t0 = esp_timer_get_time();
        ok = proxy_active() ? fetch_proxy(&req) : fetch_direct(&req);
        ESP_LOGI(TAG, "tts %s: %u bytes in %.1fs%s",
                 muse_settings_tts_provider_name(s_cfg.provider),
                 (unsigned)atomic_load(&s_bytes), (esp_timer_get_time() - t0) / 1e6,
                 atomic_load(&s_cancel) ? " (cancelled)" : ok ? "" : " (failed)");
        log_sockets();   /* per-reply proof that no connection stayed open */
    } else {
        ESP_LOGW(TAG, "tts request could not be built");
    }
    if (req.body) {
        mbedtls_platform_zeroize(req.body, req.body_len);
        heap_caps_free(req.body);
    }
    mbedtls_platform_zeroize(&s_cfg, sizeof(s_cfg));
    atomic_store(&s_state, atomic_load(&s_cancel) ? JOB_IDLE : ok ? JOB_DONE : JOB_FAILED);
}

static void tts_task(void *arg)
{
    (void)arg;
    uint32_t last_socket_log_ms = now_ms();
    for (;;) {
        /* A 1 s tick even when idle: a held preconnection must expire
         * and the socket count must log once a minute. */
        xSemaphoreTake(s_wake, pdMS_TO_TICKS(1000));
        if (atomic_exchange(&s_preconnect_cancel_req, false)) {
            drop_held("cancelada");
        }
        if (atomic_load(&s_state) == JOB_FETCHING) {
            atomic_store(&s_preconnect_req, false);   /* the job consumes it */
            run_job();
        } else if (atomic_exchange(&s_preconnect_req, false)) {
            preconnect_now();
        }
        if (s_held_tls && (int32_t)(now_ms() - s_held_since_ms) > PRECONNECT_MAX_AGE_MS) {
            drop_held("caducó sin respuesta");
        }
        if ((int32_t)(now_ms() - last_socket_log_ms) >= SOCKET_LOG_PERIOD_MS) {
            last_socket_log_ms = now_ms();
            log_sockets();
        }
    }
}

/* ---- Session side ---- */

/* Session task only, and only while the fetch task is out of the job. */
static void job_reset(void)
{
    xStreamBufferReset(s_mp3_stream);
    mbedtls_platform_zeroize(&s_cfg, sizeof(s_cfg));
    atomic_store(&s_bytes, 0);
    atomic_store(&s_speech_active, false);
    atomic_store(&s_state, JOB_IDLE);
}

void muse_tts_init(void)
{
    if (s_ready) {
        return;
    }
    s_text = heap_caps_malloc_prefer(TTS_TEXT_BYTES, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                     MALLOC_CAP_DEFAULT);
    s_read_buf = heap_caps_malloc_prefer(READ_CHUNK, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                         MALLOC_CAP_DEFAULT);
    s_mp3_stream = xStreamBufferCreateWithCaps(TTS_STREAM_BYTES, 1, MALLOC_CAP_SPIRAM);
    if (!s_mp3_stream) {
        s_mp3_stream = xStreamBufferCreate(32 * 1024, 1);
    }
    s_wake = xSemaphoreCreateBinary();
    /* Stack in PSRAM, as the chat session's: TLS runs here too. */
    if (!s_text || !s_read_buf || !s_mp3_stream || !s_wake ||
        xTaskCreatePinnedToCoreWithCaps(tts_task, "muse_tts", 24 * 1024, NULL, 4, NULL, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGW(TAG, "tts unavailable (no memory); replies stay silent");
        return;
    }
    s_ready = true;
    ESP_LOGI(TAG, "tts ready");
}

muse_tts_start_result_t muse_tts_start(uint32_t gen, int msg, const char *text)
{
    if (!s_ready || !text) {
        ESP_LOGW(TAG, "tts start unavailable: %s", s_ready ? "no text" : "not ready (init failed)");
        return MUSE_TTS_START_UNAVAILABLE;
    }
    int st = atomic_load(&s_state);
    if (st == JOB_FETCHING) {
        return MUSE_TTS_START_BUSY;
    }
    if (st != JOB_IDLE) {
        job_reset();   /* a terminal job nobody settled (its turn ended first) */
    }
    muse_settings_tts_config(&s_cfg);
    if (!s_cfg.key[0]) {
        ESP_LOGW(TAG, "tts start unavailable: no key stored");
        mbedtls_platform_zeroize(&s_cfg, sizeof(s_cfg));
        return MUSE_TTS_START_UNAVAILABLE;
    }
    if (s_cfg.provider == MUSE_TTS_ELEVENLABS) {
        if (!id_ok(s_cfg.voice, true)) {
            ESP_LOGW(TAG, "tts: no ElevenLabs voice set");
            mbedtls_platform_zeroize(&s_cfg, sizeof(s_cfg));
            return MUSE_TTS_START_UNAVAILABLE;
        }
    } else {
        if (!id_ok(s_cfg.voice, false) || !strchr(s_cfg.voice, '-')) {
            strlcpy(s_cfg.voice, CONFIG_MUSE_TTS_AZURE_VOICE, sizeof(s_cfg.voice));
        }
        if (!region_ok(s_cfg.region)) {
            strlcpy(s_cfg.region, CONFIG_MUSE_TTS_AZURE_REGION, sizeof(s_cfg.region));
        }
    }
    if (!clean_text(s_text, TTS_TEXT_BYTES, text)) {
        ESP_LOGW(TAG, "tts start unavailable: nothing speakable in the text");
        mbedtls_platform_zeroize(&s_cfg, sizeof(s_cfg));
        return MUSE_TTS_START_UNAVAILABLE;
    }
    xStreamBufferReset(s_mp3_stream);
    atomic_store(&s_bytes, 0);
    atomic_store(&s_cancel, false);
    atomic_store(&s_preconnect_req, false);   /* this start consumes the preconnection */
    atomic_store(&s_speech_active, true);
    s_gen = gen;
    s_msg = msg;
    atomic_store(&s_state, JOB_FETCHING);
    xSemaphoreGive(s_wake);
    return MUSE_TTS_START_OK;
}

void muse_tts_preconnect(void)
{
    if (!s_ready) {
        return;
    }
    atomic_store(&s_preconnect_cancel_req, false);
    atomic_store(&s_preconnect_req, true);
    xSemaphoreGive(s_wake);
}

void muse_tts_preconnect_cancel(void)
{
    if (!s_ready) {
        return;
    }
    atomic_store(&s_preconnect_req, false);
    atomic_store(&s_preconnect_cancel_req, true);
    xSemaphoreGive(s_wake);
}

bool muse_tts_matches(uint32_t gen, int msg)
{
    return atomic_load(&s_state) != JOB_IDLE && s_gen == gen && s_msg == msg;
}

muse_tts_state_t muse_tts_state(void)
{
    switch (atomic_load(&s_state)) {
    case JOB_FETCHING: return MUSE_TTS_FETCHING;
    case JOB_DONE: return MUSE_TTS_DONE;
    case JOB_FAILED: return MUSE_TTS_FAILED;
    default: return MUSE_TTS_IDLE;
    }
}

uint32_t muse_tts_bytes_total(void)
{
    return atomic_load(&s_bytes);
}

size_t muse_tts_pending(void)
{
    return s_mp3_stream ? xStreamBufferBytesAvailable(s_mp3_stream) : 0;
}

size_t muse_tts_read(uint8_t *buf, size_t cap)
{
    return s_mp3_stream ? xStreamBufferReceive(s_mp3_stream, buf, cap, 0) : 0;
}

void muse_tts_release(void)
{
    atomic_store(&s_speech_active, false);
    int st = atomic_load(&s_state);
    if (st == JOB_DONE || st == JOB_FAILED) {
        job_reset();
    }
}

void muse_tts_cancel(void)
{
    if (!s_ready) {
        return;
    }
    atomic_store(&s_cancel, true);
    atomic_store(&s_speech_active, false);
    /* The turn is over: a held preconnection has nothing left to serve. */
    atomic_store(&s_preconnect_req, false);
    atomic_store(&s_preconnect_cancel_req, true);
    xSemaphoreGive(s_wake);
    int st = atomic_load(&s_state);
    if (st == JOB_DONE || st == JOB_FAILED) {
        job_reset();
    }
    /* FETCHING: the task unwinds and lands in IDLE. */
}
