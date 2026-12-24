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

/* The Muse text-to-speech provider (muse_tts.h).
 *
 * The session calls start/read/state/cancel on its own task and they must not
 * block: start() hands the sanitized reply to a worker task; the worker
 * streams and decodes the HTTP answer into a queue of MP3 chunks. read()
 * drains the chunks on the session task, dropping chunks from an invalidated
 * request. A failure, or a build without a speaking engine, leaves the reply
 * in text-only silence as the session expects.
 */

#include "muse_tts.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "mbedtls/base64.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "muse_settings.h"
#include "sdkconfig.h"

#include "muse_tts_engine.h"

static const char *TAG = "muse_tts";

#define VOLCANO_TTS_URL "https://openspeech.bytedance.com/api/v3/tts/unidirectional"
#define VOLCANO_LINE_MAX (64 * 1024)
#define VOLCANO_TEXT_MAX 1020
#define TTS_CHUNK 2048

typedef struct {
    char *text;
    uint32_t gen;
} tts_job_t;

typedef struct {
    uint32_t gen;
    size_t len;
    uint8_t data[];
} tts_chunk_t;

static QueueHandle_t s_jobq, s_audioq;
static atomic_uint s_gen;
static atomic_uint s_state;
static tts_chunk_t *s_cur;
static size_t s_cur_off;

static size_t volcano_sanitize(const char *src, char *dst, size_t dst_max)
{
    size_t w = 0, r = 0;
    bool space = false, truncated = false;
    for (; src[r]; r++) {
        char c = src[r];
        if (c == 'h' && (!strncmp(src + r, "https://", 8) || !strncmp(src + r, "http://", 7))) {
            while (src[r] && !isspace((unsigned char)src[r]) && src[r] != ')') r++;
            if (!src[r]) break;
            space = true;
            continue;
        }
        if (c == ']' && src[r + 1] == '(') {
            const char *end = strchr(src + r + 2, ')');
            if (end) {
                r = (size_t)(end - src);
                space = true;
                continue;
            }
        }
        if (c == '[' || c == '*' || c == '`' || c == '#' || c == '~') continue;
        if (isspace((unsigned char)c)) {
            space = true;
            continue;
        }
        size_t need = (space && w) ? 2 : 1;
        if (w + need >= dst_max) {
            truncated = true;
            break;
        }
        if (need == 2) dst[w++] = ' ';
        space = false;
        dst[w++] = c;
    }
    dst[w] = '\0';
    if (truncated) {
        size_t cut = 0;
        for (size_t i = w / 2; i < w; i++) {
            unsigned char a = (unsigned char)dst[i];
            if ((a == '.' || a == '!' || a == '?') && (i + 1 == w || dst[i + 1] == ' ')) cut = i + 1;
            if (a == 0xE3 && i + 2 < w && (unsigned char)dst[i + 1] == 0x80 && (unsigned char)dst[i + 2] == 0x82) cut = i + 3;
            if (a == 0xEF && i + 2 < w && (unsigned char)dst[i + 1] == 0xBC &&
                ((unsigned char)dst[i + 2] == 0x81 || (unsigned char)dst[i + 2] == 0x9F)) cut = i + 3;
        }
        if (cut) {
            w = cut;
            dst[w] = '\0';
        }
    }
    return w;
}

static bool tts_enqueue(const uint8_t *data, size_t len, uint32_t gen)
{
    while (len) {
        if (atomic_load(&s_gen) != gen) return false;
        size_t n = len < TTS_CHUNK ? len : TTS_CHUNK;
        tts_chunk_t *c = (tts_chunk_t *)heap_caps_malloc(sizeof(tts_chunk_t) + n,
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!c) return false;
        c->gen = gen;
        c->len = n;
        memcpy(c->data, data, n);
        bool sent = false;
        while (!sent) {
            if (atomic_load(&s_gen) != gen) {
                heap_caps_free(c);
                return false;
            }
            sent = xQueueSend(s_audioq, &c, pdMS_TO_TICKS(20)) == pdTRUE;
        }
        data += n;
        len -= n;
    }
    return true;
}

static bool volcano_line(char *line, uint32_t gen, bool *done, bool *got_audio)
{
    cJSON *root = cJSON_Parse(line);
    if (!root) return true;
    cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
    bool ok = true;
    if (cJSON_IsNumber(code) && code->valueint == 20000000) {
        *done = true;
    } else if (cJSON_IsNumber(code) && code->valueint == 0) {
        cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
        if (cJSON_IsString(data) && data->valuestring) {
            size_t b64len = strlen(data->valuestring);
            size_t cap = b64len * 3 / 4 + 64;
            uint8_t *audio = (uint8_t *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!audio) {
                ok = false;
            } else {
                size_t out_len = 0;
                if (mbedtls_base64_decode((unsigned char *)audio, cap, &out_len,
                                          (const unsigned char *)data->valuestring, b64len) == 0 && out_len) {
                    *got_audio = true;
                    ok = tts_enqueue(audio, out_len, gen);
                }
                heap_caps_free(audio);
            }
        }
    } else {
        cJSON *msg = cJSON_GetObjectItemCaseSensitive(root, "message");
        ESP_LOGW(TAG, "volcano tts: code %d %s", cJSON_IsNumber(code) ? code->valueint : -1,
                 cJSON_IsString(msg) ? msg->valuestring : "");
        ok = false;
    }
    cJSON_Delete(root);
    return ok;
}

static bool volcano_speak(const char *text, uint32_t gen)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return false;
    cJSON *user = cJSON_AddObjectToObject(root, "user");
    if (user) cJSON_AddStringToObject(user, "uid", "lichuang-muse-gadget");
    cJSON *rp = cJSON_AddObjectToObject(root, "req_params");
    bool built = rp && cJSON_AddStringToObject(rp, "text", text) &&
                 cJSON_AddStringToObject(rp, "speaker", "zh_female_xiaohe_uranus_bigtts");
    cJSON *ap = built ? cJSON_AddObjectToObject(rp, "audio_params") : nullptr;
    if (ap) {
        cJSON_AddStringToObject(ap, "format", "mp3");
        cJSON_AddNumberToObject(ap, "sample_rate", 24000);
        cJSON_AddNumberToObject(ap, "bit_rate", 64000);
    }
    char *body = (built && ap) ? cJSON_PrintUnformatted(root) : nullptr;
    cJSON_Delete(root);
    if (!body) return false;

    char *line = (char *)heap_caps_malloc(VOLCANO_LINE_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!line) {
        cJSON_free(body);
        return false;
    }
    esp_http_client_config_t cfg = {};
    cfg.url = VOLCANO_TTS_URL;
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 20000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 4096;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        heap_caps_free(line);
        cJSON_free(body);
        return false;
    }
    char api_key[MUSE_TTS_API_KEY_MAX + 1];
    muse_settings_tts_volcano_key(api_key);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "X-Api-Key", api_key);
    esp_http_client_set_header(client, "X-Api-Resource-Id", "seed-tts-2.0");
    char reqid[40];
    uint32_t ra = esp_random(), rb = esp_random(), rc = esp_random(), rd = esp_random();
    snprintf(reqid, sizeof(reqid), "%08lx-%04lx-4%03lx-8%03lx-%04lx%08lx",
             (unsigned long)ra, (unsigned long)(rb >> 16), (unsigned long)(rb & 0xfff),
             (unsigned long)(rc & 0xfff), (unsigned long)(rc >> 16), (unsigned long)rd);
    esp_http_client_set_header(client, "X-Api-Request-Id", reqid);

    bool ok = false, done = false, got_audio = false;
    size_t body_len = strlen(body);
    esp_err_t err = esp_http_client_open(client, (int)body_len);
    if (err == ESP_OK && esp_http_client_write(client, body, (int)body_len) == (int)body_len) {
        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        if (status == 200) {
            size_t used = 0;
            ok = true;
            while (!done) {
                if (atomic_load(&s_gen) != gen) {
                    ok = false;
                    break;
                }
                int n = esp_http_client_read(client, line + used, (int)(VOLCANO_LINE_MAX - 1 - used));
                if (n < 0) {
                    ok = false;
                    break;
                }
                if (n == 0) break;
                used += (size_t)n;
                line[used] = '\0';
                char *p = line, *nl;
                while ((nl = strchr(p, '\n')) != nullptr) {
                    *nl = '\0';
                    if (!volcano_line(p, gen, &done, &got_audio)) ok = false;
                    p = nl + 1;
                    if (!ok || done) break;
                }
                size_t rest = strlen(p);
                memmove(line, p, rest + 1);
                used = rest;
                if (!ok) break;
                if (used >= VOLCANO_LINE_MAX - 1) {
                    ok = false;
                    break;
                }
            }
            if (ok && used && !done) {
                if (!volcano_line(line, gen, &done, &got_audio)) ok = false;
            }
        } else {
            ESP_LOGW(TAG, "volcano tts: HTTP %d", status);
        }
    } else {
        ESP_LOGW(TAG, "volcano tts: open/write failed: %s", esp_err_to_name(err));
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    heap_caps_free(line);
    cJSON_free(body);
    return ok && got_audio;
}

static void tts_worker(void *arg)
{
    (void)arg;
    for (;;) {
        tts_job_t job;
        if (xQueueReceive(s_jobq, &job, portMAX_DELAY) != pdTRUE) continue;
        if (!job.text) continue;
        uint32_t gen = job.gen;
        bool was = false;
        if (atomic_load(&s_gen) == gen) {
            if (muse_settings_tts_volcano() && muse_settings_tts_volcano_key_set()) {
                ESP_LOGI(TAG, "speking reply via Volcano TTS");
                was = volcano_speak(job.text, gen);
            } else {
                ESP_LOGW(TAG, "local TTS cannot feed the MP3 provider; showing text only");
            }
        }
        heap_caps_free(job.text);
        if (atomic_load(&s_gen) == gen) {
            atomic_store(&s_state, was ? (uint32_t)MUSE_TTS_DONE : (uint32_t)MUSE_TTS_FAILED);
        }
    }
}

static void tts_drop_chunks(void)
{
    if (s_cur) {
        heap_caps_free(s_cur);
        s_cur = nullptr;
        s_cur_off = 0;
    }
    tts_chunk_t *c;
    while (s_audioq && xQueueReceive(s_audioq, &c, 0) == pdTRUE) {
        heap_caps_free(c);
    }
}

static void tts_drop_jobs(void)
{
    tts_job_t j;
    while (s_jobq && xQueueReceive(s_jobq, &j, 0) == pdTRUE) {
        if (j.text) heap_caps_free(j.text);
    }
}

static bool tts_start(const char *text)
{
    if (!text || !text[0] || !s_jobq) return false;
    char *clean = (char *)heap_caps_malloc(VOLCANO_TEXT_MAX + 1,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!clean) return false;
    if (!volcano_sanitize(text, clean, VOLCANO_TEXT_MAX + 1)) {
        heap_caps_free(clean);
        return false;
    }
    uint32_t gen = atomic_load(&s_gen) + 1;
    atomic_store(&s_gen, gen);
    tts_drop_chunks();
    tts_drop_jobs();
    atomic_store(&s_state, (uint32_t)MUSE_TTS_RUNNING);
    tts_job_t job = {.text = clean, .gen = gen};
    if (xQueueSend(s_jobq, &job, 0) != pdTRUE) {
        heap_caps_free(clean);
        atomic_store(&s_state, (uint32_t)MUSE_TTS_FAILED);
        return false;
    }
    return true;
}

static size_t tts_read(uint8_t *buf, size_t len)
{
    uint32_t gen = atomic_load(&s_gen);
    size_t got = 0;
    while (got < len) {
        if (!s_cur) {
            tts_chunk_t *c;
            if (!s_audioq || xQueueReceive(s_audioq, &c, 0) != pdTRUE) break;
            if (!c) continue;
            if (c->gen != gen) {
                heap_caps_free(c);
                continue;
            }
            s_cur = c;
            s_cur_off = 0;
        }
        size_t n = s_cur->len - s_cur_off;
        if (n > len - got) n = len - got;
        memcpy(buf + got, s_cur->data + s_cur_off, n);
        s_cur_off += n;
        got += n;
        if (s_cur_off >= s_cur->len) {
            heap_caps_free(s_cur);
            s_cur = nullptr;
            s_cur_off = 0;
        }
    }
    return got;
}

static muse_tts_state_t tts_state(void)
{
    return (muse_tts_state_t)atomic_load(&s_state);
}

static void tts_cancel(void)
{
    atomic_store(&s_gen, atomic_load(&s_gen) + 1);
    atomic_store(&s_state, (uint32_t)MUSE_TTS_IDLE);
    tts_drop_chunks();
    tts_drop_jobs();
}

static const muse_tts_provider_t s_provider = {
    .start = tts_start,
    .read = tts_read,
    .state = tts_state,
    .cancel = tts_cancel,
};

void muse_tts_engine_init(void)
{
    if (s_jobq) return;
    s_jobq = xQueueCreate(4, sizeof(tts_job_t));
    s_audioq = xQueueCreate(16, sizeof(tts_chunk_t *));
    if (!s_jobq || !s_audioq) {
        ESP_LOGE(TAG, "TTS queues failed");
        return;
    }
    atomic_store(&s_state, (uint32_t)MUSE_TTS_IDLE);
    if (xTaskCreateWithCaps(tts_worker, "muse_tts", 16384, NULL, 5, NULL,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "TTS worker task failed");
        return;
    }
    muse_tts_set_provider(&s_provider);
}
