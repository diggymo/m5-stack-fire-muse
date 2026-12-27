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

/*
 * A reply is fetched in pieces, cut at sentence ends: the first is short, so
 * speech starts soon, and the later ones are fetched while it plays. Each
 * answer is JSON with the MP3 in base64, decoded as it arrives into a ring
 * in PSRAM that the session's read() empties.
 */
#include "muse_tts_google.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "muse_tts.h"
#include "network_proxy.h"
#include "network_proxy_tls.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "muse_tts_google";

#define URL "https://texttospeech.googleapis.com/v1/text:synthesize"
#define NVS_SPACE "muse_tts"
#define NVS_KEY "google_key"
#define KEY_MAX 128
#define RING (128 * 1024)      /* half a minute of MP3 at 32 kbps */
#define FIRST_MIN 24           /* bytes before the first piece may end: a few words */
#define SECOND_MAX 240         /* bytes in the second piece, ready while the first plays */
#define PIECE_MAX 600          /* bytes in the later ones */
#define IDLE_CLOSE_MS 20000    /* the connection is kept this long for the next reply */
#define STACK 8192

static SemaphoreHandle_t s_wake;   /* a request is waiting for the task */
static SemaphoreHandle_t s_lock;   /* everything down to s_state */
static char s_key[KEY_MAX + 1];
static char *s_text;               /* the next request's, until the task takes it */
static unsigned s_gen;             /* moves on with every start and cancel */
static bool s_discard;             /* google_tts_say: count the bytes only */
static uint8_t *s_ring;
static size_t s_head, s_fill;
static muse_tts_state_t s_state;
static TaskHandle_t s_task;

/* The answer being read (the task's). */
typedef struct {
    unsigned gen;
    enum { SEEK, COLON, QUOTE, AUDIO, END } at;
    size_t matched;
    uint32_t bits;
    int nbits;
    size_t bytes;                  /* of MP3 */
    int64_t first_us;
    char error[512];               /* the start of an answer that isn't 200 */
    size_t error_len;
} answer_t;

static answer_t s_answer;

static bool current(unsigned gen)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = gen == s_gen;
    xSemaphoreGive(s_lock);
    return ok;
}

/* Waits for room; false if the request was dropped meanwhile. */
static bool put(unsigned gen, const uint8_t *data, size_t len)
{
    while (len) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (gen != s_gen) {
            xSemaphoreGive(s_lock);
            return false;
        }
        size_t n = 0;
        if (s_discard) {
            n = len;
        } else if (s_fill < RING) {
            size_t tail = (s_head + s_fill) % RING;
            n = RING - s_fill < len ? RING - s_fill : len;
            n = n < RING - tail ? n : RING - tail;
            memcpy(s_ring + tail, data, n);
            s_fill += n;
        }
        xSemaphoreGive(s_lock);
        data += n;
        len -= n;
        if (!n) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    return true;
}

static int base64(char c)
{
    return c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52
        : c == '+' ? 62 : c == '/' ? 63 : -1;
}

static void feed(answer_t *a, const char *data, size_t len)
{
    static const char FIELD[] = "\"audioContent\"";
    uint8_t out[256];
    size_t n = 0;
    for (size_t i = 0; i < len && a->at != END; i++) {
        char c = data[i];
        switch (a->at) {
        case SEEK:
            a->matched = c == FIELD[a->matched] ? a->matched + 1 : c == FIELD[0];
            if (a->matched == sizeof(FIELD) - 1) {
                a->at = COLON;
            }
            break;
        case COLON:
            a->at = c == ':' ? QUOTE : COLON;
            break;
        case QUOTE:
            a->at = c == '"' ? AUDIO : QUOTE;
            break;
        case AUDIO: {
            if (c == '"') {
                a->at = END;
                break;
            }
            int v = base64(c);
            if (v < 0) {
                break;   /* padding, or an escape's backslash */
            }
            a->bits = a->bits << 6 | v;
            a->nbits += 6;
            if (a->nbits >= 8) {
                a->nbits -= 8;
                out[n++] = a->bits >> a->nbits;
            }
            if (n == sizeof(out)) {
                a->bytes += n;
                put(a->gen, out, n);
                n = 0;
            }
            break;
        }
        case END:
            break;
        }
    }
    if (n) {
        a->bytes += n;
        put(a->gen, out, n);
    }
}

static esp_err_t on_http(esp_http_client_event_t *evt)
{
    if (evt->event_id != HTTP_EVENT_ON_DATA) {
        return ESP_OK;
    }
    answer_t *a = &s_answer;
    if (!a->first_us) {
        a->first_us = esp_timer_get_time();
    }
    if (esp_http_client_get_status_code(evt->client) == 200) {
        feed(a, evt->data, evt->data_len);
    } else {
        size_t n = sizeof(a->error) - 1 - a->error_len;
        n = (size_t)evt->data_len < n ? (size_t)evt->data_len : n;
        memcpy(a->error + a->error_len, evt->data, n);
        a->error_len += n;
    }
    return ESP_OK;
}

static esp_http_client_handle_t client_open(void)
{
    network_proxy_config_t proxy;
    network_proxy_get_active(&proxy);
    bool use_proxy = proxy.type != NETWORK_PROXY_OFF;
    network_proxy_wipe(&proxy, sizeof(proxy));
    if (use_proxy) {
        ESP_LOGE(TAG, "not supported on a Wi-Fi network with a proxy");
        return NULL;
    }
    esp_http_client_config_t cfg = {
        .url = URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 15000,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .event_handler = on_http,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
        .keep_alive_enable = true,
    };
    return esp_http_client_init(&cfg);
}

/* Only Google's own words for what went wrong, never the request. */
static void log_error(int status)
{
    cJSON *root = cJSON_ParseWithLength(s_answer.error, s_answer.error_len);
    const cJSON *error = cJSON_GetObjectItem(root, "error");
    const char *message = cJSON_GetStringValue(cJSON_GetObjectItem(error, "message"));
    if (!message && (message = strstr(s_answer.error, "\"message\""))) {   /* cut short: its line */
        s_answer.error[strcspn(message, "\n") + (message - s_answer.error)] = '\0';
    }
    ESP_LOGE(TAG, "HTTP %d: %s", status, message ? message : "(no message)");
    cJSON_Delete(root);
}

/* Fetches one piece; true once all of it is in the ring. */
static bool fetch(esp_http_client_handle_t *client, unsigned gen, const char *text)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *input = cJSON_AddObjectToObject(root, "input");
    cJSON *voice = cJSON_AddObjectToObject(root, "voice");
    cJSON *audio = cJSON_AddObjectToObject(root, "audioConfig");
    cJSON_AddStringToObject(input, "text", text);
    cJSON_AddStringToObject(voice, "languageCode", CONFIG_MUSE_TTS_GOOGLE_LANGUAGE);
    cJSON_AddStringToObject(voice, "name", CONFIG_MUSE_TTS_GOOGLE_VOICE);
    cJSON_AddStringToObject(audio, "audioEncoding", "MP3");
    cJSON_AddNumberToObject(audio, "sampleRateHertz", 16000);
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) {
        return false;
    }
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = ESP_FAIL;
    int status = 0;
    for (int attempt = 0; attempt < 2 && current(gen); attempt++) {
        bool reused = *client != NULL;
        if (!reused && !(*client = client_open())) {
            break;
        }
        memset(&s_answer, 0, sizeof(s_answer));
        s_answer.gen = gen;
        char key[KEY_MAX + 1];
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(key, s_key, sizeof(key));
        xSemaphoreGive(s_lock);
        esp_http_client_set_header(*client, "X-Goog-Api-Key", key);
        memset(key, 0, sizeof(key));
        esp_http_client_set_header(*client, "Content-Type", "application/json");
        esp_http_client_set_post_field(*client, body, strlen(body));
        err = esp_http_client_perform(*client);
        status = esp_http_client_get_status_code(*client);
        if (err == ESP_OK || s_answer.first_us) {
            break;
        }
        /* The server closes a connection left idle: that one goes again, once. */
        ESP_LOGW(TAG, "%s: %s", reused ? "kept connection" : "request", esp_err_to_name(err));
        esp_http_client_cleanup(*client);
        *client = NULL;
        if (!reused) {
            break;
        }
    }
    cJSON_free(body);
    if (status && status != 200 && s_answer.first_us) {
        log_error(status);
        return false;
    }
    int64_t now = esp_timer_get_time();
    bool ok = err == ESP_OK && s_answer.at == END && s_answer.bytes;
    if (s_answer.first_us) {
        ESP_LOGI(TAG, "%u bytes of text: first data %d ms, all %d ms, %u bytes of MP3%s", (unsigned)strlen(text),
                 (int)((s_answer.first_us - t0) / 1000), (int)((now - t0) / 1000), (unsigned)s_answer.bytes,
                 ok ? "" : " (cut short)");
    }
    return ok;
}

/* The length of the sentence end at p, or 0. */
static size_t sentence_end(const char *p)
{
    static const char *const ENDS[] = { "。", "！", "？", "\n", "! ", "? ", ". " };
    for (size_t i = 0; i < sizeof(ENDS) / sizeof(ENDS[0]); i++) {
        size_t n = strlen(ENDS[i]);
        if (!strncmp(p, ENDS[i], n)) {
            return n;
        }
    }
    return 0;
}

/* How much of text the next piece takes: to the first sentence end past
 * FIRST_MIN for the first, else to the last one within max, or, with none,
 * max cut at a whole character. */
static size_t piece_len(const char *text, bool first, size_t max)
{
    size_t len = strlen(text), best = 0;
    for (size_t i = 0; i < len && i < max;) {
        size_t n = sentence_end(text + i);
        if (n) {
            i += n;
            best = i;
            if (first && i >= FIRST_MIN) {
                return i;
            }
        } else {
            i++;
        }
    }
    if (len <= max) {
        return len;
    }
    if (best) {
        return best;
    }
    while (max && ((uint8_t)text[max] & 0xC0) == 0x80) {
        max--;
    }
    return max;
}

static bool blank(const char *text)
{
    return !text[strspn(text, " \t\r\n")];
}

static void speak(esp_http_client_handle_t *client, unsigned gen, const char *text)
{
    bool ok = true;
    static char piece[PIECE_MAX + 4];
    for (int k = 0; ok && *text && current(gen); k++) {
        size_t n = piece_len(text, k == 0, k == 1 ? SECOND_MAX : PIECE_MAX);
        memcpy(piece, text, n);
        piece[n] = '\0';
        text += n;
        ok = blank(piece) || fetch(client, gen, piece);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (gen == s_gen) {
        s_state = ok ? MUSE_TTS_DONE : MUSE_TTS_FAILED;
    }
    bool say = s_discard;
    xSemaphoreGive(s_lock);
    if (say) {
        printf("@google_tts_say %s\n", ok ? "ok" : "error (see the log)");
        fflush(stdout);
    }
}

static void task(void *arg)
{
    (void)arg;
    esp_http_client_handle_t client = NULL;
    for (;;) {
        if (!xSemaphoreTake(s_wake, client ? pdMS_TO_TICKS(IDLE_CLOSE_MS) : portMAX_DELAY)) {
            esp_http_client_cleanup(client);
            client = NULL;
            continue;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        char *text = s_text;
        s_text = NULL;
        unsigned gen = s_gen;
        xSemaphoreGive(s_lock);
        if (text) {
            speak(&client, gen, text);
            free(text);
        }
    }
}

/* A copy without Markdown's marks, which would be read out. */
static char *plain(const char *text)
{
    char *out = heap_caps_malloc(strlen(text) + 1, MALLOC_CAP_SPIRAM);
    char *o = out;
    for (; out && *text; text++) {
        if (!strchr("*`#", *text)) {
            *o++ = *text;
        }
    }
    if (out) {
        *o = '\0';
    }
    return out;
}

static bool begin(const char *text, bool discard)
{
    char *copy = plain(text);
    if (!copy || blank(copy)) {
        free(copy);
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool have_key = s_key[0];
    char *old = copy;
    if (have_key) {
        old = s_text;
        s_text = copy;
        s_gen++;
        s_head = s_fill = 0;
        s_discard = discard;
        s_state = MUSE_TTS_RUNNING;
    }
    xSemaphoreGive(s_lock);
    free(old);
    if (!have_key) {
        ESP_LOGW(TAG, "no API key: the reply stays text");
        return false;
    }
    xSemaphoreGive(s_wake);
    return true;
}

static bool start(const char *text)
{
    return begin(text, false);
}

static size_t read_mp3(uint8_t *buf, size_t len)
{
    size_t got = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    while (got < len && s_fill) {
        size_t n = s_fill < len - got ? s_fill : len - got;
        n = n < RING - s_head ? n : RING - s_head;
        memcpy(buf + got, s_ring + s_head, n);
        s_head = (s_head + n) % RING;
        s_fill -= n;
        got += n;
    }
    xSemaphoreGive(s_lock);
    return got;
}

static muse_tts_state_t state(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    muse_tts_state_t st = s_state;
    xSemaphoreGive(s_lock);
    return st;
}

static void cancel(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    char *old = s_text;
    s_text = NULL;
    s_gen++;
    s_head = s_fill = 0;
    s_state = MUSE_TTS_IDLE;
    xSemaphoreGive(s_lock);
    free(old);
}

void muse_tts_google_start(void)
{
    static const muse_tts_provider_t PROVIDER = { .start = start, .read = read_mp3, .state = state, .cancel = cancel };
    s_lock = xSemaphoreCreateMutex();
    s_wake = xSemaphoreCreateBinary();
    s_ring = heap_caps_malloc(RING, MALLOC_CAP_SPIRAM);
    /* The stack in PSRAM: nothing here writes flash (the console's task stores the key). */
    if (!s_lock || !s_wake || !s_ring
        || xTaskCreatePinnedToCoreWithCaps(task, "tts_google", STACK, NULL, 4, &s_task, tskNO_AFFINITY,
                                           MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "no memory: replies stay text");
        s_task = NULL;
        return;
    }
    nvs_handle_t nvs;
    if (nvs_open(NVS_SPACE, NVS_READONLY, &nvs) == ESP_OK) {
        size_t len = sizeof(s_key);
        if (nvs_get_str(nvs, NVS_KEY, s_key, &len) != ESP_OK) {
            s_key[0] = '\0';
        }
        nvs_close(nvs);
    }
    ESP_LOGI(TAG, "voice %s, API key %s", CONFIG_MUSE_TTS_GOOGLE_VOICE, s_key[0] ? "set" : "not set");
    muse_tts_set_provider(&PROVIDER);
}

static const char *store_key(const char *key)
{
    size_t len = strlen(key);
    if (len > KEY_MAX || strspn(key, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.") != len) {
        return "error invalid";
    }
    nvs_handle_t nvs;
    if (nvs_open(NVS_SPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        return "error storage";
    }
    esp_err_t err = len ? nvs_set_str(nvs, NVS_KEY, key) : nvs_erase_key(nvs, NVS_KEY);
    if (err == ESP_OK || (!len && err == ESP_ERR_NVS_NOT_FOUND)) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    if (err != ESP_OK) {
        return "error storage";
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_key, key, sizeof(s_key));
    xSemaphoreGive(s_lock);
    return len ? "ok" : "removed";
}

bool muse_tts_google_console(const char *line)
{
    static const char KEY[] = "google_tts_key=", SAY[] = "google_tts_say=";
    bool key = !strncmp(line, KEY, sizeof(KEY) - 1);
    if (!key && strncmp(line, SAY, sizeof(SAY) - 1)) {
        return false;
    }
    if (!s_task) {
        printf("@google_tts error not running\n");
    } else if (key) {
        printf("@google_tts_key %s\n", store_key(line + sizeof(KEY) - 1));
    } else if (!begin(line + sizeof(SAY) - 1, true)) {
        printf("@google_tts_say error no key or text\n");
    }
    fflush(stdout);
    return true;
}
