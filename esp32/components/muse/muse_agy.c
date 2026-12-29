/* Antigravity usage & quota page (CONFIG_MUSE_AGY_PAGE).
 *
 * Fetches a compact JSON payload from a user-hosted HTTPS/HTTP relay
 * (e.g. tools/agy-relay/agy_relay.py on a VPS) with optional Bearer token:
 *
 * {
 *   "plan": "AI Pro",
 *   "credits": 1240,
 *   "overage_on": true,
 *   "tokens_today": 184200,
 *   "tokens_in": 152000,
 *   "tokens_out": 32200,
 *   "quotas": [
 *     { "label": "Gemini 5h",     "left_pct": 65, "reset_in_s": 6120 },
 *     { "label": "Gemini Weekly", "left_pct": 78, "reset_in_s": 367200 },
 *     { "label": "3rd Party",     "left_pct": 90, "reset_in_s": 6120 }
 *   ],
 *   "updated_at": 1766839600
 * }
 */
#include "muse_agy.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "muse_state.h"

static const char *TAG = "muse_agy";

#define AGY_MAX_QUOTAS   4
#define AGY_RESP_MAX     4096
#define AGY_REFRESH_MS   60000
#define AGY_STALE_SEC    600

#define COL_BG_CARD      0x0d1422
#define COL_BORDER       0x22324c
#define COL_LABEL        0x8096b6
#define COL_SUB          0x7488a4
#define COL_TEXT         0xe6eefc
#define COL_CREDITS      0xffd460
#define COL_TOKENS       0x55e0ff
#define COL_BAR_BG       0x182234
#define COL_Q0           0x00d9ff
#define COL_Q1           0x688cff
#define COL_Q2           0xd87aff
#define COL_Q3           0x9a68ff
#define COL_OK           0x28e19b
#define COL_STALE        0xf0a840
#define COL_ERR          0xf05868
#define COL_OFF          0x586a84

typedef struct {
    char label[24];
    int left_pct;
    int reset_in_s;
    bool valid;
} agy_quota_t;

typedef struct {
    uint32_t magic;
    char plan[20];
    int64_t credits;
    bool overage_on;
    float wk_gem_used_pct;
    float wk_3p_used_pct;
    int64_t wk_est_tokens;
    agy_quota_t quotas[AGY_MAX_QUOTAS];
    int nquotas;
    int64_t updated_at;   /* unix seconds (or fetch time if missing) */
    int64_t fetched_at;   /* local unix seconds of last good fetch */
} agy_snap_t;

#define AGY_SNAP_MAGIC 0x41475934u

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} agy_acc_t;

EXT_RAM_BSS_ATTR static char s_url[MUSE_AGY_URL_MAX];
EXT_RAM_BSS_ATTR static char s_token[MUSE_AGY_TOKEN_MAX];
EXT_RAM_BSS_ATTR static agy_snap_t s_snap;
EXT_RAM_BSS_ATTR static char s_resp[AGY_RESP_MAX];
EXT_RAM_BSS_ATTR static char s_err[48];

static bool s_cfg_loaded;
static bool s_has_snap;
static volatile bool s_active;
static volatile bool s_fetching;
static volatile bool s_dirty;
static volatile bool s_fetch_ok;
static int64_t s_last_attempt_ms;
static SemaphoreHandle_t s_lock;

/* LVGL widgets */
static lv_obj_t *s_tile;
static lv_obj_t *s_plan_lbl;
static lv_obj_t *s_dot;
static lv_obj_t *s_age_lbl;
static lv_obj_t *s_overage_pill;
static lv_obj_t *s_overage_lbl;
static lv_obj_t *s_credits_lbl;
static lv_obj_t *s_used_sub;
static lv_obj_t *s_tokens_lbl;
static lv_obj_t *s_tokens_sub;
static lv_obj_t *s_q_name[AGY_MAX_QUOTAS];
static lv_obj_t *s_q_reset[AGY_MAX_QUOTAS];
static lv_obj_t *s_q_pct[AGY_MAX_QUOTAS];
static lv_obj_t *s_q_bar[AGY_MAX_QUOTAS];
static lv_obj_t *s_hint_lbl;
static lv_timer_t *s_ui_timer;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000LL;
}

static bool lock_take(TickType_t tmo)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    return s_lock && xSemaphoreTake(s_lock, tmo) == pdTRUE;
}

static void cfg_load(void)
{
    if (s_cfg_loaded) return;
    s_cfg_loaded = true;
    strlcpy(s_url, CONFIG_MUSE_AGY_URL, sizeof(s_url));
    strlcpy(s_token, CONFIG_MUSE_AGY_TOKEN, sizeof(s_token));
    nvs_handle_t h;
    if (nvs_open("museagy", NVS_READONLY, &h) != ESP_OK) return;
    size_t n = sizeof(s_url);
    if (nvs_get_str(h, "url", s_url, &n) != ESP_OK || !s_url[0]) {
        strlcpy(s_url, CONFIG_MUSE_AGY_URL, sizeof(s_url));
    }
    n = sizeof(s_token);
    if (nvs_get_str(h, "tok", s_token, &n) != ESP_OK || !s_token[0]) {
        strlcpy(s_token, CONFIG_MUSE_AGY_TOKEN, sizeof(s_token));
    }
    agy_snap_t cached;
    n = sizeof(cached);
    if (nvs_get_blob(h, "snap", &cached, &n) == ESP_OK &&
        n == sizeof(cached) && cached.magic == AGY_SNAP_MAGIC) {
        s_snap = cached;
        s_has_snap = true;
    }
    nvs_close(h);
}

static void snap_save(const agy_snap_t *sn)
{
    nvs_handle_t h;
    if (nvs_open("museagy", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "snap", sn, sizeof(*sn));
        nvs_commit(h);
        nvs_close(h);
    }
}

const char *muse_agy_url(void)
{
    cfg_load();
    return s_url;
}

void muse_agy_set_url(const char *url)
{
    cfg_load();
    strlcpy(s_url, url ? url : "", sizeof(s_url));
    nvs_handle_t h;
    if (nvs_open("museagy", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "url", s_url);
        nvs_commit(h);
        nvs_close(h);
    }
    s_last_attempt_ms = 0;
    s_dirty = true;
}

bool muse_agy_token_set(void)
{
    cfg_load();
    return s_token[0] != '\0';
}

void muse_agy_token(char *out, size_t cap)
{
    cfg_load();
    if (out && cap) strlcpy(out, s_token, cap);
}

void muse_agy_set_token(const char *token)
{
    cfg_load();
    strlcpy(s_token, token ? token : "", sizeof(s_token));
    nvs_handle_t h;
    if (nvs_open("museagy", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "tok", s_token);
        nvs_commit(h);
        nvs_close(h);
    }
    s_last_attempt_ms = 0;
    s_dirty = true;
}

void muse_agy_status(char *out, size_t cap)
{
    if (!out || !cap) return;
    cfg_load();
    if (!s_url[0]) {
        strlcpy(out, "Set relay URL to enable", cap);
    } else if (s_fetching) {
        strlcpy(out, "Refreshing...", cap);
    } else if (s_err[0]) {
        snprintf(out, cap, "Error: %s", s_err);
    } else if (s_has_snap) {
        strlcpy(out, "OK (cached in NVS)", cap);
    } else {
        strlcpy(out, "Waiting for first fetch", cap);
    }
}

static esp_err_t http_ev(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        agy_acc_t *a = (agy_acc_t *)evt->user_data;
        if (!a || !a->buf) return ESP_OK;
        size_t room = (a->cap > a->len + 1) ? (a->cap - a->len - 1) : 0;
        size_t copy = (size_t)evt->data_len < room ? (size_t)evt->data_len : room;
        if (copy) {
            memcpy(a->buf + a->len, evt->data, copy);
            a->len += copy;
            a->buf[a->len] = '\0';
        }
    }
    return ESP_OK;
}

static bool parse_snap(const char *json, agy_snap_t *out)
{
    cJSON *root = cJSON_Parse(json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->magic = AGY_SNAP_MAGIC;

    cJSON *j_plan = cJSON_GetObjectItemCaseSensitive(root, "plan");
    strlcpy(out->plan, cJSON_IsString(j_plan) && j_plan->valuestring[0] ? j_plan->valuestring : "AI Pro",
            sizeof(out->plan));

    cJSON *j_cr = cJSON_GetObjectItemCaseSensitive(root, "credits");
    if (cJSON_IsNumber(j_cr)) out->credits = (int64_t)j_cr->valuedouble;

    cJSON *j_ov = cJSON_GetObjectItemCaseSensitive(root, "overage_on");
    out->overage_on = cJSON_IsTrue(j_ov);

    cJSON *j_wg = cJSON_GetObjectItemCaseSensitive(root, "wk_gem_used_pct");
    cJSON *j_wp = cJSON_GetObjectItemCaseSensitive(root, "wk_3p_used_pct");
    cJSON *j_we = cJSON_GetObjectItemCaseSensitive(root, "wk_est_tokens");
    if (cJSON_IsNumber(j_wg)) out->wk_gem_used_pct = (float)j_wg->valuedouble;
    if (cJSON_IsNumber(j_wp)) out->wk_3p_used_pct = (float)j_wp->valuedouble;
    if (cJSON_IsNumber(j_we)) out->wk_est_tokens = (int64_t)j_we->valuedouble;

    cJSON *j_up = cJSON_GetObjectItemCaseSensitive(root, "updated_at");
    if (cJSON_IsNumber(j_up)) out->updated_at = (int64_t)j_up->valuedouble;
    out->fetched_at = (int64_t)time(NULL);
    if (out->updated_at <= 0) out->updated_at = out->fetched_at;

    cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "quotas");
    int n = 0;
    if (cJSON_IsArray(arr)) {
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, arr) {
            if (n >= AGY_MAX_QUOTAS || !cJSON_IsObject(it)) break;
            cJSON *jl = cJSON_GetObjectItemCaseSensitive(it, "label");
            cJSON *jp = cJSON_GetObjectItemCaseSensitive(it, "left_pct");
            cJSON *ju = cJSON_GetObjectItemCaseSensitive(it, "used_pct");
            cJSON *jr = cJSON_GetObjectItemCaseSensitive(it, "reset_in_s");
            strlcpy(out->quotas[n].label,
                    cJSON_IsString(jl) && jl->valuestring[0] ? jl->valuestring : "Quota",
                    sizeof(out->quotas[n].label));
            int pct = 0;
            if (cJSON_IsNumber(jp)) pct = (int)(jp->valuedouble + 0.5);
            else if (cJSON_IsNumber(ju)) pct = 100 - (int)(ju->valuedouble + 0.5);
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            out->quotas[n].left_pct = pct;
            out->quotas[n].reset_in_s = cJSON_IsNumber(jr) ? (int)jr->valuedouble : -1;
            out->quotas[n].valid = true;
            n++;
        }
    }
    out->nquotas = n;
    cJSON_Delete(root);
    return true;
}

static void fetch_task(void *arg)
{
    (void)arg;
    char url[MUSE_AGY_URL_MAX];
    char tok[MUSE_AGY_TOKEN_MAX];
    if (lock_take(pdMS_TO_TICKS(100))) {
        strlcpy(url, s_url, sizeof(url));
        strlcpy(tok, s_token, sizeof(tok));
        xSemaphoreGive(s_lock);
    } else {
        s_fetching = false;
        vTaskDelete(NULL);
        return;
    }

    s_resp[0] = '\0';
    agy_acc_t acc = { .buf = s_resp, .len = 0, .cap = sizeof(s_resp) };
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 12000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = http_ev,
        .user_data = &acc,
        .buffer_size = 1024,
        .buffer_size_tx = 512,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    bool ok = false;
    if (!c) {
        strlcpy(s_err, "http init fail", sizeof(s_err));
    } else {
        if (tok[0]) {
            char auth[MUSE_AGY_TOKEN_MAX + 16];
            snprintf(auth, sizeof(auth), "Bearer %s", tok);
            esp_http_client_set_header(c, "Authorization", auth);
        }
        esp_http_client_set_header(c, "Accept", "application/json");
        esp_err_t err = esp_http_client_perform(c);
        int status = esp_http_client_get_status_code(c);
        if (err != ESP_OK) {
            snprintf(s_err, sizeof(s_err), "net %s", esp_err_to_name(err));
        } else if (status != 200) {
            snprintf(s_err, sizeof(s_err), "HTTP %d", status);
        } else if (acc.len == 0) {
            strlcpy(s_err, "empty body", sizeof(s_err));
        } else {
            agy_snap_t parsed;
            if (parse_snap(s_resp, &parsed)) {
                if (lock_take(pdMS_TO_TICKS(100))) {
                    s_snap = parsed;
                    s_has_snap = true;
                    s_err[0] = '\0';
                    xSemaphoreGive(s_lock);
                }
                snap_save(&parsed);
                ok = true;
                ESP_LOGI(TAG, "updated: plan=%s gem=%.1f%% 3rd=%.1f%% est=%" PRId64,
                         parsed.plan, parsed.wk_gem_used_pct, parsed.wk_3p_used_pct, parsed.wk_est_tokens);
            } else {
                strlcpy(s_err, "bad json", sizeof(s_err));
            }
        }
        esp_http_client_cleanup(c);
    }
    s_fetch_ok = ok;
    s_dirty = true;
    s_fetching = false;
    vTaskDelete(NULL);
}

void muse_agy_refresh(void)
{
    cfg_load();
    if (!s_url[0] || s_fetching) return;
    s_fetching = true;
    s_last_attempt_ms = now_ms();
    s_dirty = true;
    if (xTaskCreateWithCaps(fetch_task, "agy_fetch", 10240, NULL, 4, NULL,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_fetching = false;
        strlcpy(s_err, "no task mem", sizeof(s_err));
        s_dirty = true;
    }
}

static void fmt_est_tokens(int64_t v, char *out, size_t cap)
{
    if (v < 0) v = 0;
    if (v >= 1000000) {
        snprintf(out, cap, "~%.2fM", v / 1e6);
    } else if (v >= 1000) {
        snprintf(out, cap, "~%" PRId64 "K", v / 1000);
    } else {
        snprintf(out, cap, "~%" PRId64, v);
    }
}

static void fmt_reset_short(int sec, char *out, size_t cap)
{
    if (sec < 0) {
        strlcpy(out, "Full", cap);
    } else if (sec >= 86400) {
        int d = sec / 86400;
        int h = (sec % 86400) / 3600;
        snprintf(out, cap, "%dd %02dh", d, h);
    } else if (sec >= 3600) {
        int h = sec / 3600;
        int m = (sec % 3600) / 60;
        snprintf(out, cap, "%dh %02dm", h, m);
    } else if (sec >= 60) {
        snprintf(out, cap, "%dm", sec / 60);
    } else {
        strlcpy(out, "<1m", cap);
    }
}

static void fmt_reset(int sec, char *out, size_t cap)
{
    if (sec < 0) {
        out[0] = '\0';
    } else if (sec >= 86400) {
        int d = sec / 86400;
        int h = (sec % 86400) / 3600;
        snprintf(out, cap, "reset %dd %02dh", d, h);
    } else if (sec >= 3600) {
        int h = sec / 3600;
        int m = (sec % 3600) / 60;
        snprintf(out, cap, "reset %dh %02dm", h, m);
    } else if (sec >= 60) {
        snprintf(out, cap, "reset %dm", sec / 60);
    } else {
        strlcpy(out, "reset soon", cap);
    }
}

static void render_ui(void)
{
    if (!s_tile) return;
    agy_snap_t sn;
    bool has = false;
    char err[48];
    if (lock_take(pdMS_TO_TICKS(10))) {
        sn = s_snap;
        has = s_has_snap;
        strlcpy(err, s_err, sizeof(err));
        xSemaphoreGive(s_lock);
    } else {
        return;
    }

    int64_t now_s = (int64_t)time(NULL);
    bool stale = has && sn.fetched_at > 1000000000LL && now_s > 1000000000LL &&
                 (now_s - sn.fetched_at) > AGY_STALE_SEC;

    if (!s_url[0]) {
        lv_obj_set_style_bg_color(s_dot, lv_color_hex(COL_OFF), 0);
        lv_label_set_text(s_age_lbl, "--");
        lv_label_set_text(s_hint_lbl, "SET URL IN SETTINGS");
    } else if (s_fetching) {
        lv_obj_set_style_bg_color(s_dot, lv_color_hex(COL_TOKENS), 0);
        lv_label_set_text(s_age_lbl, "...");
        lv_label_set_text(s_hint_lbl, "SYNCING RELAY...");
    } else if (err[0]) {
        lv_obj_set_style_bg_color(s_dot, lv_color_hex(has ? COL_STALE : COL_ERR), 0);
        lv_label_set_text(s_age_lbl, has ? "STALE" : "ERR");
        char hbuf[64];
        snprintf(hbuf, sizeof(hbuf), "TAP: REFRESH | %s", err);
        lv_label_set_text(s_hint_lbl, hbuf);
    } else if (has) {
        lv_obj_set_style_bg_color(s_dot, lv_color_hex(stale ? COL_STALE : COL_OK), 0);
        char abuf[16];
        if (sn.fetched_at > 1000000000LL && now_s >= sn.fetched_at) {
            int d = (int)(now_s - sn.fetched_at);
            if (d >= 3600) snprintf(abuf, sizeof(abuf), "%dh", d / 3600);
            else if (d >= 60) snprintf(abuf, sizeof(abuf), "%dm", d / 60);
            else strlcpy(abuf, "now", sizeof(abuf));
        } else {
            strlcpy(abuf, "ok", sizeof(abuf));
        }
        lv_label_set_text(s_age_lbl, abuf);
        lv_label_set_text(s_hint_lbl, stale ? "TAP: REFRESH | CACHE: STALE"
                                            : "TAP: REFRESH | CACHE: OK");
    } else {
        lv_obj_set_style_bg_color(s_dot, lv_color_hex(COL_OFF), 0);
        lv_label_set_text(s_age_lbl, "--");
        lv_label_set_text(s_hint_lbl, "TAP TO FETCH USAGE");
    }

    if (has) {
        char buf[48];
        lv_label_set_text(s_plan_lbl, sn.plan[0] ? sn.plan : "AI Pro");
        fmt_est_tokens(sn.wk_est_tokens, buf, sizeof(buf));
        lv_label_set_text(s_credits_lbl, buf);
        lv_obj_set_style_bg_color(s_overage_pill, lv_color_hex(0x342a12), 0);
        lv_obj_set_style_border_color(s_overage_pill, lv_color_hex(0xb48c30), 0);
        lv_obj_set_style_text_color(s_overage_lbl, lv_color_hex(0xffd75f), 0);
        lv_label_set_text(s_overage_lbl, "EST");
        snprintf(buf, sizeof(buf), "Gem %.0f%% | 3rd %.0f%%", sn.wk_gem_used_pct, sn.wk_3p_used_pct);
        lv_label_set_text(s_used_sub, buf);

        /* Find soonest reset across all active quota buckets */
        int best_idx = -1;
        int best_sec = 0;
        for (int i = 0; i < sn.nquotas && i < AGY_MAX_QUOTAS; i++) {
            if (sn.quotas[i].valid && sn.quotas[i].reset_in_s >= 0) {
                if (best_idx < 0 || sn.quotas[i].reset_in_s < best_sec) {
                    best_idx = i;
                    best_sec = sn.quotas[i].reset_in_s;
                }
            }
        }
        if (best_idx >= 0) {
            /* Adjust countdown by local elapsed time since snapshot fetch */
            int elapsed = (sn.fetched_at > 1000000000LL && now_s > sn.fetched_at)
                          ? (int)(now_s - sn.fetched_at) : 0;
            int rem = best_sec - elapsed;
            if (rem < 0) rem = 0;
            fmt_reset_short(rem, buf, sizeof(buf));
            lv_label_set_text(s_tokens_lbl, buf);
            if (now_s > 1000000000LL) {
                time_t rt = (time_t)(now_s + rem);
                struct tm lt;
                localtime_r(&rt, &lt);
                snprintf(buf, sizeof(buf), "%s | %02d:%02d",
                         sn.quotas[best_idx].label, lt.tm_hour, lt.tm_min);
            } else {
                strlcpy(buf, sn.quotas[best_idx].label, sizeof(buf));
            }
            lv_label_set_text(s_tokens_sub, buf);
        } else {
            lv_label_set_text(s_tokens_lbl, "Full");
            lv_label_set_text(s_tokens_sub, "All quotas 100%");
        }

        static const char *const def_names[AGY_MAX_QUOTAS] = {
            "Gemini 5h", "Gemini Weekly", "3rd Party 5h", "3rd Party Weekly"
        };
        for (int i = 0; i < AGY_MAX_QUOTAS; i++) {
            if (i < sn.nquotas && sn.quotas[i].valid) {
                char rbuf[24], pbuf[16];
                lv_label_set_text(s_q_name[i], sn.quotas[i].label);
                int rsec = sn.quotas[i].reset_in_s;
                if (rsec >= 0 && sn.fetched_at > 1000000000LL && now_s > sn.fetched_at) {
                    rsec -= (int)(now_s - sn.fetched_at);
                    if (rsec < 0) rsec = 0;
                }
                fmt_reset(rsec, rbuf, sizeof(rbuf));
                lv_label_set_text(s_q_reset[i], rbuf);
                snprintf(pbuf, sizeof(pbuf), "%d%% left", sn.quotas[i].left_pct);
                lv_label_set_text(s_q_pct[i], pbuf);
                lv_bar_set_value(s_q_bar[i], sn.quotas[i].left_pct, LV_ANIM_OFF);
            } else {
                lv_label_set_text(s_q_name[i], def_names[i]);
                lv_label_set_text(s_q_reset[i], "--");
                lv_label_set_text(s_q_pct[i], "--");
                lv_bar_set_value(s_q_bar[i], 0, LV_ANIM_OFF);
            }
        }
    } else {
        lv_label_set_text(s_plan_lbl, "AI Pro");
        lv_label_set_text(s_credits_lbl, "--");
        lv_label_set_text(s_overage_lbl, "EST");
        lv_label_set_text(s_used_sub, "Gem -- | 3rd --");
        lv_label_set_text(s_tokens_lbl, "--");
        lv_label_set_text(s_tokens_sub, "Waiting data");
        static const char *const def_names[AGY_MAX_QUOTAS] = {
            "Gemini 5h", "Gemini Weekly", "3rd Party 5h", "3rd Party Weekly"
        };
        for (int i = 0; i < AGY_MAX_QUOTAS; i++) {
            lv_label_set_text(s_q_name[i], def_names[i]);
            lv_label_set_text(s_q_reset[i], "--");
            lv_label_set_text(s_q_pct[i], "--");
            lv_bar_set_value(s_q_bar[i], 0, LV_ANIM_OFF);
        }
    }
}

static void ui_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_active || muse_state_asleep()) return;
    if (s_dirty) {
        s_dirty = false;
        render_ui();
    }
    int64_t t_ms = now_ms();
    if (s_url[0] && !s_fetching && (s_last_attempt_ms == 0 || t_ms - s_last_attempt_ms >= AGY_REFRESH_MS)) {
        muse_agy_refresh();
        render_ui();
    }
}

static void on_tap_refresh(lv_event_t *e)
{
    (void)e;
    if (!s_url[0]) {
        render_ui();
        return;
    }
    muse_agy_refresh();
    render_ui();
}

static lv_obj_t *make_card(lv_obj_t *parent, int x, int y, int w, int h, int radius)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_bg_color(c, lv_color_hex(COL_BG_CARD), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(c, lv_color_hex(COL_BORDER), 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_radius(c, radius, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(c, on_tap_refresh, LV_EVENT_CLICKED, NULL);
    return c;
}

static lv_obj_t *make_lbl(lv_obj_t *parent, const lv_font_t *font, uint32_t col, int x, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_obj_set_pos(l, x, y);
    lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
    return l;
}

void muse_agy_build(lv_obj_t *tile)
{
    cfg_load();
    s_tile = tile;
    lv_obj_set_style_bg_color(tile, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);

    /* Minimal sparkle emblem (rotated squares, 0 image flash) */
    lv_obj_t *sp1 = lv_obj_create(tile);
    lv_obj_remove_style_all(sp1);
    lv_obj_set_size(sp1, 10, 10);
    lv_obj_set_pos(sp1, 12, 11);
    lv_obj_set_style_bg_color(sp1, lv_color_hex(0x5fb9ff), 0);
    lv_obj_set_style_bg_opa(sp1, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(sp1, 2, 0);
    lv_obj_set_style_transform_rotation(sp1, 450, 0);
    lv_obj_set_style_transform_pivot_x(sp1, 5, 0);
    lv_obj_set_style_transform_pivot_y(sp1, 5, 0);
    lv_obj_remove_flag(sp1, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *sp2 = lv_obj_create(tile);
    lv_obj_remove_style_all(sp2);
    lv_obj_set_size(sp2, 5, 5);
    lv_obj_set_pos(sp2, 22, 6);
    lv_obj_set_style_bg_color(sp2, lv_color_hex(0xbe82ff), 0);
    lv_obj_set_style_bg_opa(sp2, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(sp2, 1, 0);
    lv_obj_set_style_transform_rotation(sp2, 450, 0);
    lv_obj_set_style_transform_pivot_x(sp2, 2, 0);
    lv_obj_set_style_transform_pivot_y(sp2, 2, 0);
    lv_obj_remove_flag(sp2, LV_OBJ_FLAG_CLICKABLE);

    /* Title + AI Pro pill + live dot (320x240 landscape) */
    lv_obj_t *title = make_lbl(tile, &lv_font_montserrat_16, COL_TEXT, 32, 7);
    lv_label_set_text(title, "Antigravity");

    lv_obj_t *pill = lv_obj_create(tile);
    lv_obj_remove_style_all(pill);
    lv_obj_set_size(pill, 54, 18);
    lv_obj_set_pos(pill, 130, 7);
    lv_obj_set_style_bg_color(pill, lv_color_hex(0x261c4c), 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(pill, lv_color_hex(0x705ce6), 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    s_plan_lbl = lv_label_create(pill);
    lv_obj_set_style_text_font(s_plan_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_plan_lbl, lv_color_hex(0xd6caff), 0);
    lv_obj_center(s_plan_lbl);

    s_dot = lv_obj_create(tile);
    lv_obj_remove_style_all(s_dot);
    lv_obj_set_size(s_dot, 8, 8);
    lv_obj_set_pos(s_dot, 260, 12);
    lv_obj_set_style_radius(s_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_dot, lv_color_hex(COL_OFF), 0);
    lv_obj_remove_flag(s_dot, LV_OBJ_FLAG_CLICKABLE);

    s_age_lbl = make_lbl(tile, &lv_font_montserrat_12, 0x9bb4cd, 273, 9);

    /* Hero card left: Weekly Used (weekly delta % + estimated tokens) */
    lv_obj_t *c_left = make_card(tile, 8, 30, 148, 58, 10);
    lv_obj_t *cl_t = make_lbl(c_left, &lv_font_montserrat_12, COL_LABEL, 9, 4);
    lv_label_set_text(cl_t, "WEEKLY USED");

    s_overage_pill = lv_obj_create(c_left);
    lv_obj_remove_style_all(s_overage_pill);
    lv_obj_set_size(s_overage_pill, 34, 15);
    lv_obj_set_pos(s_overage_pill, 106, 4);
    lv_obj_set_style_bg_opa(s_overage_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_overage_pill, 1, 0);
    lv_obj_set_style_radius(s_overage_pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_remove_flag(s_overage_pill, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    s_overage_lbl = lv_label_create(s_overage_pill);
    lv_obj_set_style_text_font(s_overage_lbl, &lv_font_montserrat_12, 0);
    lv_obj_center(s_overage_lbl);

    s_credits_lbl = make_lbl(c_left, &lv_font_montserrat_20, COL_CREDITS, 9, 18);
    s_used_sub = make_lbl(c_left, &lv_font_montserrat_12, COL_SUB, 9, 40);

    /* Hero card right: Next Reset */
    lv_obj_t *c_right = make_card(tile, 164, 30, 148, 58, 10);
    lv_obj_t *cr_t = make_lbl(c_right, &lv_font_montserrat_12, COL_LABEL, 9, 4);
    lv_label_set_text(cr_t, "NEXT RESET");
    s_tokens_lbl = make_lbl(c_right, &lv_font_montserrat_20, COL_TOKENS, 9, 18);
    s_tokens_sub = make_lbl(c_right, &lv_font_montserrat_12, COL_SUB, 9, 40);

    /* Quota bars card (4 rows: Gemini 5h/Weekly, 3rd Party 5h/Weekly) */
    lv_obj_t *c_q = make_card(tile, 8, 94, 304, 126, 11);
    lv_obj_t *cq_t = make_lbl(c_q, &lv_font_montserrat_12, COL_LABEL, 10, 5);
    lv_label_set_text(cq_t, "MODEL QUOTA (LEFT)");
    lv_obj_t *cq_r = make_lbl(c_q, &lv_font_montserrat_12, 0x627a98, 224, 5);
    lv_label_set_text(cq_r, "5h / Weekly");

    static const uint32_t bar_cols[AGY_MAX_QUOTAS] = { COL_Q0, COL_Q1, COL_Q2, COL_Q3 };
    for (int i = 0; i < AGY_MAX_QUOTAS; i++) {
        int yy = 22 + i * 25;
        s_q_name[i] = make_lbl(c_q, &lv_font_montserrat_12, COL_TEXT, 10, yy);
        s_q_reset[i] = make_lbl(c_q, &lv_font_montserrat_12, 0x7084a2, 124, yy);
        s_q_pct[i] = lv_label_create(c_q);
        lv_obj_set_style_text_font(s_q_pct[i], &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(s_q_pct[i], lv_color_hex(bar_cols[i]), 0);
        lv_obj_set_pos(s_q_pct[i], 226, yy);
        lv_obj_set_width(s_q_pct[i], 68);
        lv_obj_set_style_text_align(s_q_pct[i], LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_remove_flag(s_q_pct[i], LV_OBJ_FLAG_CLICKABLE);

        s_q_bar[i] = lv_bar_create(c_q);
        lv_obj_set_pos(s_q_bar[i], 10, yy + 15);
        lv_obj_set_size(s_q_bar[i], 284, 6);
        lv_bar_set_range(s_q_bar[i], 0, 100);
        lv_obj_set_style_bg_color(s_q_bar[i], lv_color_hex(COL_BAR_BG), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(s_q_bar[i], LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(s_q_bar[i], LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_q_bar[i], lv_color_hex(bar_cols[i]), LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(s_q_bar[i], LV_OPA_COVER, LV_PART_INDICATOR);
        lv_obj_set_style_radius(s_q_bar[i], LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
        lv_obj_remove_flag(s_q_bar[i], LV_OBJ_FLAG_CLICKABLE);
    }

    s_hint_lbl = lv_label_create(tile);
    lv_obj_set_style_text_font(s_hint_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_hint_lbl, lv_color_hex(0x607a96), 0);
    lv_obj_set_width(s_hint_lbl, 304);
    lv_obj_set_style_text_align(s_hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_hint_lbl, LV_ALIGN_TOP_MID, 0, 223);
    lv_obj_remove_flag(s_hint_lbl, LV_OBJ_FLAG_CLICKABLE);

    render_ui();

    if (!s_ui_timer) {
        s_ui_timer = lv_timer_create(ui_timer_cb, 1000, NULL);
        lv_timer_pause(s_ui_timer);
    }
}

void muse_agy_set_active(bool active)
{
    if (s_active == active) return;
    s_active = active;
    if (active) {
        s_dirty = true;
        if (s_ui_timer) lv_timer_resume(s_ui_timer);
        if (s_url[0] && !s_fetching && !muse_state_asleep() &&
            (s_last_attempt_ms == 0 || now_ms() - s_last_attempt_ms >= AGY_REFRESH_MS)) {
            muse_agy_refresh();
        }
        render_ui();
    } else {
        if (s_ui_timer) lv_timer_pause(s_ui_timer);
    }
}
