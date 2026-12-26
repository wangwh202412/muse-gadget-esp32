/*
 * Internet radio page (CONFIG_MUSE_RADIO_PAGE) — yoRadio / Yoradio_lvgl style.
 *
 * Streams live HTTP/HTTPS MP3 stations using esp_http_client (with redirect
 * handling and Icy-MetaData: 1 StreamTitle parsing) into a 256 KB PSRAM ring
 * buffer, decoded by minimp3 and resampled to MUSE_AUDIO_RATE (16 kHz mono)
 * for muse_audio_write(). Drives a real-time 20-band tricolor LED VU meter
 * rendered directly into a lightweight RGB565 PSRAM image buffer.
 */

#include "muse_radio.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include "minimp3.h"
#include "muse_audio.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_tf.h"
#include "muse_voice.h"
#include "muse_wifi.h"

static const char *TAG = "muse_radio";

/* Palette matching the approved yoRadio-style 480x480 AMOLED preview. */
#define RCOL_BG         0x080c12
#define RCOL_CARD       0x101a26
#define RCOL_CARD2      0x162230
#define RCOL_TICKER_BG  0x0e1824
#define RCOL_VU_BG      0x0a121a
#define RCOL_BORDER     0x22364a
#define RCOL_AMBER      0xffb347
#define RCOL_AMBER_BG   0x30220e
#define RCOL_AMBER_HALO 0x36260e
#define RCOL_CYAN       0x38d9c0
#define RCOL_CYAN_BG    0x102c2c
#define RCOL_CYAN_BD    0x24706c
#define RCOL_GREEN      0x38d36c
#define RCOL_RED        0xf85149
#define RCOL_RED_BG     0x341618
#define RCOL_RED_BD     0x702a2a
#define RCOL_TEXT       0xffffff
#define RCOL_DIM        0x92a8ba
#define RCOL_MUTED      0x607688

/* Audio / stream buffering constants.
 * Non-Qingting direct MP3 streams (AsiaFM, TW, RTHK, SomaFM) fill continuously,
 * so 16 KB initial prebuffer starts quickly while the 256 KB PSRAM ring absorbs
 * Wi-Fi jitter; underruns refill to 32 KB before resuming. */
#define RADIO_RING_SIZE   (256 * 1024)
#define RADIO_PREBUF_SIZE (16 * 1024)
#define RADIO_REBUF_SIZE  (32 * 1024)
#define RADIO_READ_CHUNK  (4096)
#define RADIO_HTTP_TMO_MS (12000)
#define RADIO_IN_BYTES    8192
#define RADIO_MONO_CAP    8192
#define RADIO_MAX_ST      64
#define RADIO_NAME_MAX    64
#define RADIO_URL_MAX     512
#define RADIO_META_MAX    128

/* VU meter pixel dimensions (20 cols x 10 LEDs). */
#define VU_COLS    20
#define VU_SEGS    10
#define VU_COL_W   14
#define VU_COL_GAP 6
#define VU_SEG_H   4
#define VU_SEG_GAP 2
#define VU_IMG_W   (VU_COLS * VU_COL_W + (VU_COLS - 1) * VU_COL_GAP)  /* 394 */
#define VU_IMG_H   (VU_SEGS * VU_SEG_H + (VU_SEGS - 1) * VU_SEG_GAP)  /* 58 */

LV_FONT_DECLARE(muse_font_cjk_noto_16);
LV_FONT_DECLARE(muse_font_cjk_extra_16);
LV_FONT_DECLARE(muse_font_digit_480);

typedef enum {
    RADIO_ST_STOPPED = 0,
    RADIO_ST_CONNECTING,
    RADIO_ST_BUFFERING,
    RADIO_ST_PLAYING,
    RADIO_ST_PAUSED,
    RADIO_ST_RECONNECT,
    RADIO_ST_ERROR,
} radio_state_t;

typedef struct {
    char name[RADIO_NAME_MAX];
    char url[RADIO_URL_MAX];
    bool is_tf;
} radio_station_t;

typedef struct {
    const char *name;
    const char *url;
} builtin_station_t;

static const builtin_station_t BUILTIN_STATIONS[] = {
    /* 极速直链华语 / 古典 (非蜻蜓 CDN，HTTP/1.0 200 连续流) */
    { "AsiaFM 亚洲热歌",     "http://hot.asiafm.net:8000/asiafm" },
    { "好家庭古典 97.7",     "http://test.taiwan-radio.tw:8000/TC.FM97.7" },
    { "台北健康电台",        "http://fm901.cityfm.tw:8080/901.mp3" },
    { "台湾台北一台",        "http://test.taiwan-radio.tw:8000/TP.AM1323" },
    { "古典音乐台 97.7",     "http://59.120.88.155:8000/live.mp3" },
    { "宝岛联播网 98.5",     "http://125.227.87.206:8000/FM98.5" },
    /* 香港电台 RTHK (直链 MP3) */
    { "RTHK 普通话台",       "http://stm.rthk.hk/radiopth" },
    { "RTHK 2 音乐",         "http://stm.rthk.hk/radio2" },
    { "RTHK 1 新闻",         "http://stm.rthk.hk/radio1" },
    { "RTHK 5 文化戏曲",     "http://stm1.rthk.hk/radio5" },
    /* 国际音乐台 (SomaFM 128k MP3，稳定连续流 + ICY 实时歌名) */
    { "SomaFM Groove Salad", "http://ice4.somafm.com/groovesalad-128-mp3" },
    { "SomaFM Secret Agent", "http://ice4.somafm.com/secretagent-128-mp3" },
    { "SomaFM Space",        "http://ice4.somafm.com/spacestation-128-mp3" },
    { "SomaFM Lush",         "http://ice4.somafm.com/lush-128-mp3" },
    { "SomaFM DeepSpace",    "http://ice4.somafm.com/deepspaceone-128-mp3" },
    { "SomaFM DroneZone",    "http://ice4.somafm.com/dronezone-128-mp3" },
    { "MANGORADIO (DE)",     "http://mangoradio.stream.laut.fm/mangoradio" },
    /* 怀旧 / 特色 / 华语主题流 */
    { "上海丽都老歌",        "https://radio.nitro-server.uk/listen/1940sshanghaioldtimesmusicradio/radio.mp3" },
    { "中国古典音乐",        "https://radio.chinesemusicworld.com/chinesemusic.mp3" },
    { "德云社相声",          "http://stream.zeno.fm/yqawwmweq8mtv" },
    { "中国风歌曲",          "http://stream.zeno.fm/ftaareifzcyvv" },
    { "雨声轻音乐",          "http://stream.zeno.fm/689zc32y4x8uv" },
    { "俄中音乐台",          "http://stream.zeno.fm/txtltqtgns3vv" },
    /* 上海本地台 (蜻蜓 CDN，脉冲推流，换网络环境可用) */
    { "动感101 (FM101.7)",   "http://lhttp.qingting.fm/live/274/64k.mp3" },
    { "Love Radio 103.7",    "http://lhttp.qingting.fm/live/273/64k.mp3" },
    { "经典947 (FM94.7)",    "http://lhttp.qingting.fm/live/267/64k.mp3" },
    { "上海新闻 (FM93.4)",   "http://lhttp.qingting.fm/live/270/64k.mp3" },
    { "长三角之声 (90.9)",   "http://lhttp.qingting.fm/live/275/64k.mp3" },
    { "第一财经 (FM97.7)",   "http://lhttp.qingting.fm/live/276/64k.mp3" },
    { "上海戏剧曲艺 97.2",   "http://lhttp.qingting.fm/live/269/64k.mp3" },
    { "海上财经",            "http://lhttp.qingting.fm/live/20500170/64k.mp3" },
    { "听·越剧",             "http://lhttp.qingting.fm/live/20500178/64k.mp3" },
    { "上海天气台",          "http://lhttp.qingting.fm/live/20500176/64k.mp3" },
    /* 国内音乐 / 地方台 (蜻蜓 CDN) */
    { "500首华语经典",       "http://lhttp.qtfm.cn/live/5022308/64k.mp3" },
    { "AsiaFM 亚洲音乐",     "http://lhttp.qingting.fm/live/5022405/64k.mp3" },
    { "AsiaFM 亚洲经典",     "http://lhttp.qingting.fm/live/5021912/64k.mp3" },
    { "湾区音乐台",          "http://lhttp.qingting.fm/live/20500163/64k.mp3" },
    { "广东音乐之声",        "http://lhttp.qingting.fm/live/1260/64k.mp3" },
    { "深圳音乐广播",        "http://lhttp.qingting.fm/live/1278/64k.mp3" },
    { "北京交通广播",        "http://lhttp.qingting.fm/live/332/64k.mp3" },
    { "北京文艺广播",        "http://lhttp.qingting.fm/live/336/64k.mp3" },
    /* 来自 passport-os 城市电台预置 (蜻蜓 CDN) */
    { "怀旧音乐 (经典老歌)", "http://lhttp.qingting.fm/live/4804/64k.mp3" },
    { "清晨音乐 (轻松旋律)", "http://lhttp.qingting.fm/live/4915/64k.mp3" },
    { "两广之声 (粤语音乐)", "http://lhttp.qingting.fm/live/20500149/64k.mp3" },
    { "羊城交通",            "http://lhttp.qingting.fm/live/1262/64k.mp3" },
};
#define BUILTIN_COUNT (int)(sizeof(BUILTIN_STATIONS) / sizeof(BUILTIN_STATIONS[0]))

/* Ring buffer (PSRAM). */
typedef struct {
    uint8_t *buf;
    size_t head, tail, count;
    bool eof;
    bool err;
    SemaphoreHandle_t lock;
} radio_ring_t;

static radio_ring_t s_ring;
static radio_station_t *s_stations;   /* PSRAM array [RADIO_MAX_ST] */
static int s_st_count;
static int s_st_idx;

/* Playback state shared across HTTP, decode, and LVGL tasks. */
static volatile bool s_active;
static volatile bool s_stop;
static volatile bool s_paused;
static volatile uint32_t s_gen;
static volatile radio_state_t s_state = RADIO_ST_STOPPED;
static volatile uint32_t s_hz;
static volatile uint32_t s_bitrate;
static volatile int s_ch;
static volatile uint32_t s_ring_pct;
static volatile size_t s_prebuf_target = RADIO_PREBUF_SIZE;
static volatile bool s_http_running;
static volatile bool s_dec_running;
static volatile uint8_t s_vu_target[VU_COLS];
static SemaphoreHandle_t s_meta_lock;
static char s_meta_title[RADIO_META_MAX];
static char s_icy_name[RADIO_NAME_MAX];
static volatile bool s_meta_dirty;

/* UI widgets. */
static lv_obj_t *s_tile;
static lv_obj_t *s_idx_lbl;
static lv_obj_t *s_name_lbl;
static lv_obj_t *s_src_lbl;
static lv_obj_t *s_clock_hh;
static lv_obj_t *s_clock_mm;
static lv_obj_t *s_clock_ss;
static lv_obj_t *s_st_dot;
static lv_obj_t *s_st_lbl;
static lv_obj_t *s_br_lbl;
static lv_obj_t *s_hz_lbl;
static lv_obj_t *s_buf_bar;
static lv_obj_t *s_meta_lbl;
static lv_obj_t *s_toggle_lbl;
static lv_obj_t *s_toggle_btn;
static lv_obj_t *s_vol_slider;
static lv_obj_t *s_vol_lbl;
static lv_obj_t *s_list_ovl;
static lv_obj_t *s_list_cont;
static bool s_vol_dragging;
static int s_last_sec = -1;
static int s_last_min = -1;
static bool s_clock_ok;

/* VU meter image buffer (PSRAM). */
static lv_obj_t *s_vu_img;
static lv_image_dsc_t s_vu_dsc;
static uint16_t *s_vu_px;
static uint8_t s_vu_level[VU_COLS];
static uint8_t s_vu_peak[VU_COLS];
static uint8_t s_vu_hold[VU_COLS];

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static const lv_font_t *radio_font(const lv_font_t *plain)
{
    static lv_font_t s_copies[6];
    static lv_font_t s_cjk;
    static bool s_cjk_ready;
    static const lv_font_t *s_plains[6];
    if (!s_cjk_ready) {
        s_cjk = muse_font_cjk_noto_16;
        s_cjk.fallback = &muse_font_cjk_extra_16;
        s_cjk_ready = true;
    }
    for (int i = 0; i < 6; i++) {
        if (s_plains[i] == plain) return &s_copies[i];
        if (!s_plains[i]) {
            s_plains[i] = plain;
            s_copies[i] = *plain;
            s_copies[i].fallback = &s_cjk;
            return &s_copies[i];
        }
    }
    return plain;
}

static inline uint16_t rgb565(uint32_t hex)
{
    uint32_t r = (hex >> 16) & 0xff;
    uint32_t g = (hex >> 8) & 0xff;
    uint32_t b = hex & 0xff;
    return (uint16_t)(((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3));
}

static void radio_sanitize(char *dst, size_t dst_len, const char *src)
{
#if CONFIG_MUSE_LICHUANG_SD
    muse_tf_sanitize_name(dst, dst_len, src);
#else
    if (dst_len == 0) return;
    snprintf(dst, dst_len, "%s", src ? src : "");
#endif
}

static void set_meta(const char *msg)
{
    if (!s_meta_lock) return;
    xSemaphoreTake(s_meta_lock, portMAX_DELAY);
    radio_sanitize(s_meta_title, sizeof(s_meta_title), msg ? msg : "");
    s_meta_dirty = true;
    xSemaphoreGive(s_meta_lock);
}

static void save_station_idx(int idx)
{
    nvs_handle_t h;
    if (nvs_open("museradio", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "idx", (uint8_t)idx);
        nvs_commit(h);
        nvs_close(h);
    }
}

static int load_station_idx(void)
{
    int idx = 0;
    nvs_handle_t h;
    if (nvs_open("museradio", NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, "idx", &v) == ESP_OK) idx = (int)v;
        nvs_close(h);
    }
    return idx;
}

static void trim_ws(char *s)
{
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n' ||
                       s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

static void add_station(const char *name, const char *url, bool is_tf)
{
    if (!s_stations || s_st_count >= RADIO_MAX_ST) return;
    if (!url || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
        return;
    }
    snprintf(s_stations[s_st_count].name, RADIO_NAME_MAX, "%s",
             (name && name[0]) ? name : "自定义电台");
    snprintf(s_stations[s_st_count].url, RADIO_URL_MAX, "%s", url);
    s_stations[s_st_count].is_tf = is_tf;
    s_st_count++;
}

static void load_tf_playlist(void)
{
    if (!s_stations) return;
    s_st_count = 0;
    for (int i = 0; i < BUILTIN_COUNT; i++) {
        add_station(BUILTIN_STATIONS[i].name, BUILTIN_STATIONS[i].url, false);
    }
#if CONFIG_MUSE_LICHUANG_SD
    /* Optional custom stations from /sdcard/radio.txt (Name,URL). */
    FILE *f = fopen("/sdcard/radio.txt", "r");
    if (f) {
        char line[384];
        while (fgets(line, sizeof(line), f) && s_st_count < RADIO_MAX_ST) {
            trim_ws(line);
            if (!line[0] || line[0] == '#') continue;
            char *comma = strchr(line, ',');
            if (!comma) continue;
            *comma = '\0';
            char *name = line;
            char *url = comma + 1;
            trim_ws(name);
            trim_ws(url);
            add_station(name, url, true);
        }
        fclose(f);
    }
    /* Optional M3U playlist from /sdcard/radio.m3u. */
    f = fopen("/sdcard/radio.m3u", "r");
    if (f) {
        char line[384];
        char pending_name[RADIO_NAME_MAX] = "";
        while (fgets(line, sizeof(line), f) && s_st_count < RADIO_MAX_ST) {
            trim_ws(line);
            if (!line[0]) continue;
            if (strncmp(line, "#EXTINF:", 8) == 0) {
                char *comma = strchr(line, ',');
                if (comma) {
                    comma++;
                    trim_ws(comma);
                    snprintf(pending_name, sizeof(pending_name), "%s", comma);
                }
                continue;
            }
            if (line[0] == '#') continue;
            add_station(pending_name[0] ? pending_name : "M3U 电台", line, true);
            pending_name[0] = '\0';
        }
        fclose(f);
    }
#endif
    if (s_st_idx < 0 || s_st_idx >= s_st_count) s_st_idx = 0;
}

/* ------------------------------------------------------------------ */
/* Ring buffer                                                         */
/* ------------------------------------------------------------------ */

static void ring_reset(void)
{
    xSemaphoreTake(s_ring.lock, portMAX_DELAY);
    s_ring.head = 0;
    s_ring.tail = 0;
    s_ring.count = 0;
    s_ring.eof = false;
    s_ring.err = false;
    xSemaphoreGive(s_ring.lock);
    s_ring_pct = 0;
}

static size_t ring_write_gen(uint32_t gen, const uint8_t *data, size_t len)
{
    xSemaphoreTake(s_ring.lock, portMAX_DELAY);
    if (gen != s_gen || s_stop) {
        xSemaphoreGive(s_ring.lock);
        return len; /* stale HTTP task: silently discard */
    }
    size_t space = RADIO_RING_SIZE - s_ring.count;
    if (len > space) len = space;
    if (len > 0) {
        size_t first = RADIO_RING_SIZE - s_ring.head;
        if (first > len) first = len;
        memcpy(s_ring.buf + s_ring.head, data, first);
        if (len > first) {
            memcpy(s_ring.buf, data + first, len - first);
        }
        s_ring.head = (s_ring.head + len) % RADIO_RING_SIZE;
        s_ring.count += len;
    }
    s_ring_pct = (uint32_t)(s_ring.count * 100 / RADIO_RING_SIZE);
    xSemaphoreGive(s_ring.lock);
    return len;
}

static size_t ring_read(uint8_t *dst, size_t max_len, bool *eof_out)
{
    xSemaphoreTake(s_ring.lock, portMAX_DELAY);
    size_t n = s_ring.count;
    if (n > max_len) n = max_len;
    if (n > 0) {
        size_t first = RADIO_RING_SIZE - s_ring.tail;
        if (first > n) first = n;
        memcpy(dst, s_ring.buf + s_ring.tail, first);
        if (n > first) {
            memcpy(dst + first, s_ring.buf, n - first);
        }
        s_ring.tail = (s_ring.tail + n) % RADIO_RING_SIZE;
        s_ring.count -= n;
    }
    if (eof_out) *eof_out = s_ring.eof || s_ring.err;
    s_ring_pct = (uint32_t)(s_ring.count * 100 / RADIO_RING_SIZE);
    xSemaphoreGive(s_ring.lock);
    return n;
}

static size_t ring_count(void)
{
    xSemaphoreTake(s_ring.lock, portMAX_DELAY);
    size_t c = s_ring.count;
    xSemaphoreGive(s_ring.lock);
    return c;
}

/* ------------------------------------------------------------------ */
/* HTTP stream task with redirects + ICY metadata                      */
/* ------------------------------------------------------------------ */

typedef struct {
    char redirect_url[RADIO_URL_MAX];
    int icy_metaint;
    int icy_br;
    char icy_name[RADIO_NAME_MAX];
} hdr_ctx_t;

static esp_err_t http_hdr_cb(esp_http_client_event_t *evt)
{
    hdr_ctx_t *hc = evt->user_data;
    if (!hc || evt->event_id != HTTP_EVENT_ON_HEADER || !evt->header_key || !evt->header_value) {
        return ESP_OK;
    }
    if (strcasecmp(evt->header_key, "Location") == 0) {
        snprintf(hc->redirect_url, sizeof(hc->redirect_url), "%s", evt->header_value);
    } else if (strcasecmp(evt->header_key, "icy-metaint") == 0) {
        hc->icy_metaint = atoi(evt->header_value);
    } else if (strcasecmp(evt->header_key, "icy-br") == 0) {
        hc->icy_br = atoi(evt->header_value);
    } else if (strcasecmp(evt->header_key, "icy-name") == 0) {
        snprintf(hc->icy_name, sizeof(hc->icy_name), "%s", evt->header_value);
    }
    return ESP_OK;
}

static void parse_icy_meta(const char *meta, size_t len)
{
    /* Format: StreamTitle='Artist - Song';StreamUrl='...'; */
    const char *key = "StreamTitle='";
    const char *p = NULL;
    for (size_t i = 0; i + 13 < len; i++) {
        if (strncasecmp(meta + i, key, 13) == 0) {
            p = meta + i + 13;
            break;
        }
    }
    if (!p) return;
    size_t rem = len - (size_t)(p - meta);
    const char *end = NULL;
    for (size_t i = 0; i + 1 < rem; i++) {
        if (p[i] == '\'' && p[i + 1] == ';') {
            end = p + i;
            break;
        }
    }
    if (!end) end = memchr(p, '\'', rem);
    size_t tl = end ? (size_t)(end - p) : rem;
    if (tl >= RADIO_META_MAX) tl = RADIO_META_MAX - 1;
    char title[RADIO_META_MAX];
    memcpy(title, p, tl);
    title[tl] = '\0';
    trim_ws(title);
    if (title[0]) {
        set_meta(title);
        ESP_LOGI(TAG, "ICY: %s", title);
    }
}

typedef struct {
    char url[RADIO_URL_MAX];
    uint32_t gen;
} radio_job_t;

static void radio_http_task(void *arg)
{
    radio_job_t *job = arg;
    uint32_t gen = job->gen;
    char *cur_url = heap_caps_malloc(RADIO_URL_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *rx = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *meta_buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    hdr_ctx_t *hc = heap_caps_calloc(1, sizeof(*hc), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!cur_url || !rx || !meta_buf || !hc) {
        s_state = RADIO_ST_ERROR;
        set_meta("内存不足");
        goto done;
    }

    int retries = 0;
    while (!s_stop && gen == s_gen && retries < 8) {
        if (!muse_wifi_connected()) {
            s_state = RADIO_ST_CONNECTING;
            set_meta("等待 Wi-Fi 连接...");
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        snprintf(cur_url, RADIO_URL_MAX, "%s", job->url);
        esp_http_client_handle_t client = NULL;
        bool connected = false;
        int metaint = 0;

        for (int hop = 0; hop < 4 && !s_stop && gen == s_gen; hop++) {
            memset(hc, 0, sizeof(*hc));
            esp_http_client_config_t cfg = {
                .url = cur_url,
                .method = HTTP_METHOD_GET,
                .timeout_ms = RADIO_HTTP_TMO_MS,
                .buffer_size = 4096,
                .buffer_size_tx = 1024,
                .crt_bundle_attach = esp_crt_bundle_attach,
                .event_handler = http_hdr_cb,
                .user_data = hc,
                .disable_auto_redirect = true,
            };
            client = esp_http_client_init(&cfg);
            if (!client) break;
            esp_http_client_set_header(client, "Icy-MetaData", "1");
            esp_http_client_set_header(client, "User-Agent", "ESP32-yoRadio/1.0");
            if (esp_http_client_open(client, 0) != ESP_OK) {
                esp_http_client_cleanup(client);
                client = NULL;
                break;
            }
            (void)esp_http_client_fetch_headers(client);
            int status = esp_http_client_get_status_code(client);
            if ((status == 301 || status == 302 || status == 303 ||
                 status == 307 || status == 308) && hc->redirect_url[0]) {
                ESP_LOGI(TAG, "redirect %d -> %s", status, hc->redirect_url);
                snprintf(cur_url, RADIO_URL_MAX, "%s", hc->redirect_url);
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
                client = NULL;
                continue;
            }
            if (status == 200 || status == 206) {
                connected = true;
                metaint = hc->icy_metaint;
                if (hc->icy_br > 0) s_bitrate = (uint32_t)hc->icy_br;
                if (hc->icy_name[0]) {
                    xSemaphoreTake(s_meta_lock, portMAX_DELAY);
                    snprintf(s_icy_name, sizeof(s_icy_name), "%s", hc->icy_name);
                    if (!s_meta_title[0]) {
                        radio_sanitize(s_meta_title, sizeof(s_meta_title), hc->icy_name);
                        s_meta_dirty = true;
                    }
                    xSemaphoreGive(s_meta_lock);
                }
                ESP_LOGI(TAG, "stream open: HTTP %d, metaint=%d, br=%d",
                         status, metaint, hc->icy_br);
                break;
            }
            ESP_LOGW(TAG, "stream HTTP %d: %s", status, cur_url);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            client = NULL;
            break;
        }

        if (!connected || !client) {
            retries++;
            if (s_stop || gen != s_gen) break;
            s_state = RADIO_ST_RECONNECT;
            set_meta("连接失败，正在重试...");
            for (int w = 0; w < 20 && !s_stop && gen == s_gen; w++) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            continue;
        }

        retries = 0;
        if (s_state == RADIO_ST_CONNECTING || s_state == RADIO_ST_RECONNECT) {
            s_state = RADIO_ST_BUFFERING;
        }
        int audio_rem = metaint;
        size_t meta_need = 0, meta_got = 0;
        bool reading_meta_len = false;

        while (!s_stop && gen == s_gen) {
            if (s_paused) {
                vTaskDelay(pdMS_TO_TICKS(80));
                continue;
            }
            if (ring_count() > RADIO_RING_SIZE - RADIO_READ_CHUNK) {
                vTaskDelay(pdMS_TO_TICKS(25));
                continue;
            }
            int r = esp_http_client_read(client, (char *)rx, RADIO_READ_CHUNK);
            if (r <= 0) {
                ESP_LOGW(TAG, "stream read ended: %d", r);
                break;
            }
            if (metaint <= 0) {
                size_t off = 0;
                while (off < (size_t)r && !s_stop && gen == s_gen) {
                    size_t w = ring_write_gen(gen, rx + off, (size_t)r - off);
                    off += w;
                    if (w == 0) vTaskDelay(pdMS_TO_TICKS(10));
                }
            } else {
                size_t off = 0;
                while (off < (size_t)r && !s_stop && gen == s_gen) {
                    if (reading_meta_len) {
                        uint8_t blocks = rx[off++];
                        meta_need = (size_t)blocks * 16;
                        meta_got = 0;
                        reading_meta_len = false;
                        if (meta_need == 0) audio_rem = metaint;
                    } else if (meta_need > 0) {
                        size_t take = (size_t)r - off;
                        if (take > meta_need - meta_got) take = meta_need - meta_got;
                        if (meta_got + take < 4096) {
                            memcpy(meta_buf + meta_got, rx + off, take);
                        }
                        meta_got += take;
                        off += take;
                        if (meta_got >= meta_need) {
                            size_t mlen = meta_need < 4095 ? meta_need : 4095;
                            meta_buf[mlen] = '\0';
                            if (gen == s_gen) parse_icy_meta(meta_buf, mlen);
                            meta_need = 0;
                            audio_rem = metaint;
                        }
                    } else {
                        size_t take = (size_t)r - off;
                        if (take > (size_t)audio_rem) take = (size_t)audio_rem;
                        size_t w = ring_write_gen(gen, rx + off, take);
                        off += w;
                        audio_rem -= (int)w;
                        if (audio_rem == 0) reading_meta_len = true;
                        else if (w == 0) vTaskDelay(pdMS_TO_TICKS(10));
                    }
                }
            }
        }

        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        if (s_stop || gen != s_gen) break;
        retries++;
        s_state = RADIO_ST_RECONNECT;
        set_meta("流中断，正在重连...");
        for (int w = 0; w < 6 && !s_stop && gen == s_gen; w++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    if (!s_stop && gen == s_gen) {
        xSemaphoreTake(s_ring.lock, portMAX_DELAY);
        s_ring.err = true;
        xSemaphoreGive(s_ring.lock);
        s_state = RADIO_ST_ERROR;
        set_meta("连接失败，请切台重试");
    }

done:
    xSemaphoreTake(s_ring.lock, portMAX_DELAY);
    if (gen == s_gen) {
        s_ring.eof = true;
    }
    xSemaphoreGive(s_ring.lock);
    heap_caps_free(cur_url);
    heap_caps_free(rx);
    heap_caps_free(meta_buf);
    heap_caps_free(hc);
    free(job);
    if (gen == s_gen) s_http_running = false;
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/* MP3 decode + audio output + VU energy task                          */
/* ------------------------------------------------------------------ */

static size_t radio_resample(int16_t *in, size_t *mono_len, uint32_t *pos,
                             uint32_t step, int16_t *out, size_t out_cap)
{
    size_t n = 0;
    while (n < out_cap && (int)*mono_len - (int)(*pos >> 16) >= 2) {
        size_t idx = *pos >> 16;
        uint32_t frac = *pos & 0xFFFF;
        int32_t a = in[idx], b = in[idx + 1];
        out[n++] = (int16_t)(a + (((b - a) * (int32_t)frac) >> 16));
        *pos += step;
    }
    size_t k = *pos >> 16;
    if (*mono_len > 0) {
        if (k >= *mono_len) k = *mono_len - 1;
        if (k > 0) {
            memmove(in, in + k, (*mono_len - k) * sizeof(int16_t));
            *mono_len -= k;
            *pos -= (uint32_t)k << 16;
        }
    }
    return n;
}

static void vu_feed_pcm(const int16_t *pcm, int samples, int ch)
{
    if (samples <= 0) return;
    /* Split frame into 4 pseudo-energy features (RMS + low/mid/high diffs)
     * to animate the 20 LED columns organically with real audio dynamics. */
    int64_t sum_abs = 0, sum_low = 0, sum_mid = 0, sum_hi = 0;
    int32_t lp = 0, prev = 0;
    int step = samples > 256 ? samples / 256 : 1;
    int cnt = 0;
    for (int i = 0; i < samples; i += step) {
        int32_t s = (ch >= 2) ? ((int32_t)pcm[2 * i] + (int32_t)pcm[2 * i + 1]) / 2
                              : (int32_t)pcm[i];
        int32_t a = s < 0 ? -s : s;
        lp += (s - lp) >> 3;
        int32_t lpa = lp < 0 ? -lp : lp;
        int32_t diff = s - prev;
        int32_t da = diff < 0 ? -diff : diff;
        prev = s;
        sum_abs += a;
        sum_low += lpa;
        sum_mid += a > lpa ? (a - lpa) : 0;
        sum_hi += da;
        cnt++;
    }
    if (cnt == 0) return;
    /* Map energy softly to 0..10 LEDs. */
    int e_all = (int)(sum_abs / cnt);
    int e_low = (int)(sum_low / cnt);
    int e_mid = (int)(sum_mid / cnt);
    int e_hi = (int)(sum_hi / cnt);

    int b0 = (e_low * 10) / 5200;
    int b1 = (e_all * 10) / 5600;
    int b2 = (e_mid * 10) / 4000;
    int b3 = (e_hi * 10) / 6200;

    static const int8_t shape[VU_COLS] = {
        0, 1, 2, 1, 0,  1, 2, 3, 2, 1,
        1, 2, 3, 2, 1,  0, 1, 2, 1, 0
    };
    uint32_t salt = (uint32_t)xTaskGetTickCount();
    for (int c = 0; c < VU_COLS; c++) {
        int val;
        if (c < 5)       val = (b0 * 3 + b1) / 4;
        else if (c < 10) val = (b1 * 2 + b2 * 2) / 4;
        else if (c < 15) val = (b2 * 3 + b3) / 4;
        else             val = (b3 * 3 + b0) / 4;
        int wob = (int)((salt / 37U + (uint32_t)c * 7U) % 3U) - 1;
        val = val + (shape[c] > 1 ? 1 : 0) + (val > 1 ? wob : 0);
        if (val < 0) val = 0;
        if (val > VU_SEGS) val = VU_SEGS;
        s_vu_target[c] = (uint8_t)val;
    }
}

static void radio_dec_task(void *arg)
{
    uint32_t gen = (uint32_t)(uintptr_t)arg;
    uint8_t *inbuf = heap_caps_malloc(RADIO_IN_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *pcm = heap_caps_malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *in = heap_caps_malloc(RADIO_MONO_CAP * sizeof(int16_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *out = heap_caps_malloc(MUSE_AUDIO_CHUNK * sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    mp3dec_t *dec = heap_caps_malloc(sizeof(mp3dec_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!inbuf || !pcm || !in || !out || !dec) {
        goto cleanup;
    }

    mp3dec_init(dec);
    size_t in_off = 0, in_len = 0, mono_len = 0, out_len = 0;
    uint32_t resamp_pos = 0, step = 0;
    bool primed = false;
    s_prebuf_target = RADIO_PREBUF_SIZE;

    while (!s_stop && gen == s_gen) {
        if (s_paused) {
            memset((void *)s_vu_target, 0, sizeof(s_vu_target));
            vTaskDelay(pdMS_TO_TICKS(80));
            continue;
        }
        /* Yield cleanly to Muse speech or live microphone. */
        if (muse_state_mode(NULL) == MUSE_MODE_SPEAKING || muse_voice_mic_live()) {
            ESP_LOGI(TAG, "radio yielding to Muse audio/mic");
            s_stop = true;
            break;
        }
        size_t avail = ring_count();
        if (!primed) {
            if (avail < s_prebuf_target) {
                bool eof = false;
                (void)ring_read(inbuf, 0, &eof);
                if (eof && avail == 0) break;
                if (!eof) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                    continue;
                }
            }
            primed = true;
            s_state = RADIO_ST_PLAYING;
        }
        if (in_len < 2048) {
            if (in_len > 0) memmove(inbuf, inbuf + in_off, in_len);
            in_off = 0;
            bool eof = false;
            size_t got = ring_read(inbuf + in_len, RADIO_IN_BYTES - in_len, &eof);
            in_len += got;
            if (got == 0 && in_len < 512) {
                if (eof) break;
                s_state = RADIO_ST_BUFFERING;
                s_prebuf_target = RADIO_REBUF_SIZE;
                memset((void *)s_vu_target, 0, sizeof(s_vu_target));
                primed = false;
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
        }
        mp3dec_frame_info_t info;
        int samples = mp3dec_decode_frame(dec, inbuf + in_off, (int)in_len, pcm, &info);
        in_off += (size_t)info.frame_bytes;
        in_len -= (size_t)info.frame_bytes;
        if (samples <= 0) {
            if (info.frame_bytes == 0) {
                if (in_len >= RADIO_IN_BYTES) {
                    in_off++;
                    in_len--;
                } else {
                    vTaskDelay(pdMS_TO_TICKS(15));
                }
            }
            continue;
        }
        if (step == 0) {
            if (info.hz <= 0) continue;
            step = (uint32_t)(((uint64_t)info.hz << 16) / MUSE_AUDIO_RATE);
            s_hz = (uint32_t)info.hz;
            s_ch = info.channels;
            if (info.bitrate_kbps > 0) s_bitrate = (uint32_t)info.bitrate_kbps;
            s_state = RADIO_ST_PLAYING;
            ESP_LOGI(TAG, "radio decode: %d Hz %d ch %d kbps", info.hz, info.channels, info.bitrate_kbps);
        } else if (info.bitrate_kbps > 0) {
            s_bitrate = (uint32_t)info.bitrate_kbps;
        }
        int ch = info.channels > 0 ? info.channels : 1;
        vu_feed_pcm(pcm, samples, ch);
        for (int i = 0; i < samples; i++) {
            if (mono_len >= RADIO_MONO_CAP) break;
            int32_t v = (ch >= 2) ? ((int32_t)pcm[2 * i] + (int32_t)pcm[2 * i + 1]) / 2
                                  : pcm[i];
            in[mono_len++] = (int16_t)v;
        }
        while (!s_stop && !s_paused && gen == s_gen) {
            size_t n = radio_resample(in, &mono_len, &resamp_pos, step,
                                      out + out_len, MUSE_AUDIO_CHUNK - out_len);
            out_len += n;
            if (out_len < MUSE_AUDIO_CHUNK) break;
            if (muse_audio_write(out, MUSE_AUDIO_CHUNK) != ESP_OK) {
                s_stop = true;
                break;
            }
            out_len = 0;
        }
    }

cleanup:
    memset((void *)s_vu_target, 0, sizeof(s_vu_target));
    heap_caps_free(inbuf);
    heap_caps_free(pcm);
    heap_caps_free(in);
    heap_caps_free(out);
    heap_caps_free(dec);
    s_dec_running = false;
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/* Playback control                                                    */
/* ------------------------------------------------------------------ */

static void radio_stop_internal(void)
{
    s_stop = true;
    s_paused = false;
    s_gen++;
    memset((void *)s_vu_target, 0, sizeof(s_vu_target));
    s_state = RADIO_ST_STOPPED;
    s_hz = 0;
    s_bitrate = 0;
    s_ch = 0;
    s_ring_pct = 0;
}

void muse_radio_stop(void)
{
    radio_stop_internal();
}

static bool radio_tune(int idx)
{
    if (!s_stations || s_st_count <= 0) return false;
    if (idx < 0) idx = s_st_count - 1;
    if (idx >= s_st_count) idx = 0;
    s_st_idx = idx;
    save_station_idx(idx);

    s_stop = true;
    s_paused = false;
    s_gen++;
    /* Only wait briefly for the decoder so two writers never overlap on I2S;
     * stale HTTP tasks check gen and close themselves without blocking switch. */
    for (int i = 0; i < 40 && s_dec_running; i++) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    if (!s_ring.buf) return false;
    ring_reset();
    s_stop = false;
    s_paused = false;
    s_hz = 0;
    s_bitrate = 0;
    s_ch = 0;
    s_state = RADIO_ST_CONNECTING;
    memset((void *)s_vu_target, 0, sizeof(s_vu_target));
    xSemaphoreTake(s_meta_lock, portMAX_DELAY);
    s_meta_title[0] = '\0';
    s_icy_name[0] = '\0';
    s_meta_dirty = true;
    xSemaphoreGive(s_meta_lock);
    set_meta("正在连接电台...");

    radio_job_t *job = malloc(sizeof(*job));
    if (!job) {
        s_state = RADIO_ST_ERROR;
        return false;
    }
    snprintf(job->url, sizeof(job->url), "%s", s_stations[idx].url);
    job->gen = s_gen;

    s_http_running = true;
    if (xTaskCreateWithCaps(radio_http_task, "radio_http", 12288, job, 6, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        s_http_running = false;
        free(job);
        s_state = RADIO_ST_ERROR;
        set_meta("网络任务启动失败");
        return false;
    }
    s_dec_running = true;
    if (xTaskCreateWithCaps(radio_dec_task, "radio_dec", 32768,
                            (void *)(uintptr_t)s_gen, 4, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        s_dec_running = false;
        s_stop = true;
        s_state = RADIO_ST_ERROR;
        set_meta("解码任务启动失败");
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* VU meter renderer                                                   */
/* ------------------------------------------------------------------ */

static void vu_render(void)
{
    if (!s_vu_px || !s_vu_img) return;
    static uint16_t c_bg, c_grn, c_grn_d, c_amb, c_amb_d, c_red, c_red_d;
    static bool colors_init;
    if (!colors_init) {
        c_bg = rgb565(RCOL_VU_BG);
        c_grn = rgb565(RCOL_GREEN);
        c_grn_d = rgb565(0x102418);
        c_amb = rgb565(RCOL_AMBER);
        c_amb_d = rgb565(0x2a2010);
        c_red = rgb565(RCOL_RED);
        c_red_d = rgb565(0x2c1416);
        colors_init = true;
    }

    size_t total = (size_t)VU_IMG_W * VU_IMG_H;
    for (size_t i = 0; i < total; i++) s_vu_px[i] = c_bg;

    for (int c = 0; c < VU_COLS; c++) {
        int x0 = c * (VU_COL_W + VU_COL_GAP);
        for (int s = 0; s < VU_SEGS; s++) {
            int y0 = VU_IMG_H - (s + 1) * (VU_SEG_H + VU_SEG_GAP) + VU_SEG_GAP;
            uint16_t lit, dim;
            if (s >= 8)      { lit = c_red; dim = c_red_d; }
            else if (s >= 5) { lit = c_amb; dim = c_amb_d; }
            else             { lit = c_grn; dim = c_grn_d; }
            bool on = (s < (int)s_vu_level[c]) ||
                      (s_vu_peak[c] > 0 && s == (int)s_vu_peak[c] - 1);
            uint16_t col = on ? lit : dim;
            for (int y = y0; y < y0 + VU_SEG_H; y++) {
                uint16_t *row = s_vu_px + (size_t)y * VU_IMG_W;
                for (int x = x0; x < x0 + VU_COL_W; x++) {
                    row[x] = col;
                }
            }
        }
    }
    lv_obj_invalidate(s_vu_img);
}

static void vu_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_active || (s_list_ovl && !lv_obj_has_flag(s_list_ovl, LV_OBJ_FLAG_HIDDEN))) {
        return;
    }
    bool playing = (s_state == RADIO_ST_PLAYING && !s_paused);
    bool changed = false;
    for (int c = 0; c < VU_COLS; c++) {
        int tgt = playing ? (int)s_vu_target[c] : 0;
        int cur = (int)s_vu_level[c];
        if (tgt > cur) cur = tgt;
        else if (cur > tgt) cur = cur - 1;
        if (cur != (int)s_vu_level[c]) {
            s_vu_level[c] = (uint8_t)cur;
            changed = true;
        }
        if (cur >= (int)s_vu_peak[c]) {
            s_vu_peak[c] = (uint8_t)cur;
            s_vu_hold[c] = 8;
        } else if (s_vu_hold[c] > 0) {
            s_vu_hold[c]--;
        } else if (s_vu_peak[c] > 0) {
            s_vu_peak[c]--;
            changed = true;
        }
    }
    if (changed) vu_render();
}

/* ------------------------------------------------------------------ */
/* UI refresh + callbacks                                              */
/* ------------------------------------------------------------------ */

static void update_ui(void)
{
    if (!s_tile) return;
    char buf[160];

    /* Clock (HH:MM:SS). */
    time_t now = time(NULL);
    if (now >= 1704067200) {
        struct tm tmv;
        localtime_r(&now, &tmv);
        if (!s_clock_ok || tmv.tm_min != s_last_min) {
            s_clock_ok = true;
            s_last_min = tmv.tm_min;
            lv_obj_set_style_text_font(s_clock_hh, &muse_font_digit_480, 0);
            lv_obj_set_style_text_font(s_clock_mm, &muse_font_digit_480, 0);
            snprintf(buf, sizeof(buf), "%02d", tmv.tm_hour);
            lv_label_set_text(s_clock_hh, buf);
            snprintf(buf, sizeof(buf), "%02d", tmv.tm_min);
            lv_label_set_text(s_clock_mm, buf);
        }
        if (tmv.tm_sec != s_last_sec) {
            s_last_sec = tmv.tm_sec;
            snprintf(buf, sizeof(buf), ":%02d", tmv.tm_sec);
            lv_label_set_text(s_clock_ss, buf);
        }
    }

    /* Station header. */
    if (s_stations && s_st_count > 0 && s_st_idx < s_st_count) {
        snprintf(buf, sizeof(buf), "%02d", s_st_idx + 1);
        lv_label_set_text(s_idx_lbl, buf);
        char sname[RADIO_NAME_MAX];
        radio_sanitize(sname, sizeof(sname), s_stations[s_st_idx].name);
        if (strcmp(lv_label_get_text(s_name_lbl), sname) != 0) {
            lv_label_set_text(s_name_lbl, sname);
        }
        bool is_https = strncmp(s_stations[s_st_idx].url, "https://", 8) == 0;
        snprintf(buf, sizeof(buf), "%s | %s",
                 s_stations[s_st_idx].is_tf ? "TF" : "LIVE",
                 is_https ? "HTTPS MP3" : "HTTP MP3");
        lv_label_set_text(s_src_lbl, buf);
    }

    /* Status line + dot color. */
    uint32_t dot_col = RCOL_MUTED, txt_col = RCOL_DIM;
    const char *st_txt = "已停止";
    switch (s_state) {
    case RADIO_ST_CONNECTING: dot_col = RCOL_CYAN;  txt_col = RCOL_CYAN;  st_txt = "连接中"; break;
    case RADIO_ST_BUFFERING:  dot_col = RCOL_AMBER; txt_col = RCOL_AMBER; st_txt = "缓冲中"; break;
    case RADIO_ST_PLAYING:    dot_col = RCOL_RED;   txt_col = RCOL_GREEN; st_txt = "直播中"; break;
    case RADIO_ST_PAUSED:     dot_col = RCOL_AMBER; txt_col = RCOL_AMBER; st_txt = "已暂停"; break;
    case RADIO_ST_RECONNECT:  dot_col = RCOL_AMBER; txt_col = RCOL_AMBER; st_txt = "重连中"; break;
    case RADIO_ST_ERROR:      dot_col = RCOL_RED;   txt_col = RCOL_RED;   st_txt = "连接失败"; break;
    default: break;
    }
    lv_obj_set_style_bg_color(s_st_dot, lv_color_hex(dot_col), 0);
    lv_obj_set_style_text_color(s_st_lbl, lv_color_hex(txt_col), 0);
    if (s_state == RADIO_ST_BUFFERING) {
        size_t kb = ring_count() / 1024;
        size_t tgt_kb = s_prebuf_target / 1024;
        snprintf(buf, sizeof(buf), "%s | %u/%uKB", st_txt, (unsigned)kb, (unsigned)tgt_kb);
    } else {
        snprintf(buf, sizeof(buf), "%s | %u%%", st_txt, (unsigned)s_ring_pct);
    }
    lv_label_set_text(s_st_lbl, buf);
    lv_bar_set_value(s_buf_bar, (int)s_ring_pct, LV_ANIM_OFF);

    /* Codec badges. */
    if (s_bitrate > 0) snprintf(buf, sizeof(buf), "%luk", (unsigned long)s_bitrate);
    else snprintf(buf, sizeof(buf), "--k");
    lv_label_set_text(s_br_lbl, buf);

    if (s_hz > 0) {
        if (s_hz % 1000 == 0) snprintf(buf, sizeof(buf), "%luk", (unsigned long)(s_hz / 1000));
        else snprintf(buf, sizeof(buf), "%lu.%luk", (unsigned long)(s_hz / 1000),
                      (unsigned long)((s_hz % 1000) / 100));
    } else {
        snprintf(buf, sizeof(buf), "--k");
    }
    lv_label_set_text(s_hz_lbl, buf);

    /* Metadata ticker. */
    if (s_meta_dirty && s_meta_lock) {
        xSemaphoreTake(s_meta_lock, portMAX_DELAY);
        s_meta_dirty = false;
        snprintf(buf, sizeof(buf), "%s", s_meta_title);
        xSemaphoreGive(s_meta_lock);
        lv_label_set_text(s_meta_lbl, buf[0] ? buf : "点击中间播放按钮开始收听");
    }

    /* Play/pause button glyph. */
    bool show_pause = (s_state == RADIO_ST_PLAYING || s_state == RADIO_ST_CONNECTING ||
                       s_state == RADIO_ST_BUFFERING || s_state == RADIO_ST_RECONNECT) && !s_paused;
    lv_label_set_text(s_toggle_lbl, show_pause ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);

    /* Volume sync. */
    if (!s_vol_dragging && s_vol_slider) {
        int v = muse_settings_volume();
        if ((int)lv_slider_get_value(s_vol_slider) != v) {
            lv_slider_set_value(s_vol_slider, v, LV_ANIM_OFF);
        }
        snprintf(buf, sizeof(buf), "%d%%", v);
        lv_label_set_text(s_vol_lbl, buf);
    }
}

static void radio_tick(lv_timer_t *t)
{
    (void)t;
    if (!s_active) return;
    update_ui();
}

static void on_list_row(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_list_ovl) lv_obj_add_flag(s_list_ovl, LV_OBJ_FLAG_HIDDEN);
    radio_tune(idx);
    update_ui();
}

static void on_list_close(lv_event_t *e)
{
    (void)e;
    if (s_list_ovl) lv_obj_add_flag(s_list_ovl, LV_OBJ_FLAG_HIDDEN);
}

static void on_list_open(lv_event_t *e)
{
    (void)e;
    if (!s_list_ovl || !s_list_cont) return;
    lv_obj_clean(s_list_cont);
    for (int i = 0; i < s_st_count; i++) {
        bool cur = (i == s_st_idx);
        lv_obj_t *row = lv_button_create(s_list_cont);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, 428, 52);
        lv_obj_set_style_radius(row, 10, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(cur ? RCOL_AMBER_BG : RCOL_CARD), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(cur ? RCOL_AMBER : RCOL_BORDER), 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_hor(row, 14, 0);
        lv_obj_set_style_pad_column(row, 12, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        char num[16];
        snprintf(num, sizeof(num), "%02d", i + 1);
        lv_obj_t *nl = lv_label_create(row);
        lv_obj_set_style_text_font(nl, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(nl, lv_color_hex(cur ? RCOL_AMBER : RCOL_MUTED), 0);
        lv_label_set_text(nl, num);

        char dname[RADIO_NAME_MAX];
        radio_sanitize(dname, sizeof(dname), s_stations[i].name);
        lv_obj_t *tl = lv_label_create(row);
        lv_obj_set_style_text_font(tl, radio_font(&lv_font_montserrat_16), 0);
        lv_obj_set_style_text_color(tl, lv_color_hex(RCOL_TEXT), 0);
        lv_label_set_text(tl, dname);
        lv_obj_set_width(tl, 0);
        lv_obj_set_flex_grow(tl, 1);
        lv_label_set_long_mode(tl, LV_LABEL_LONG_MODE_DOTS);

        lv_obj_t *tag = lv_label_create(row);
        lv_obj_set_style_text_font(tag, radio_font(&lv_font_montserrat_14), 0);
        lv_obj_set_style_text_color(tag, lv_color_hex(cur ? RCOL_AMBER : RCOL_DIM), 0);
        lv_label_set_text(tag, cur ? "当前" : (s_stations[i].is_tf ? "TF" : ""));

        lv_obj_add_event_cb(row, on_list_row, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    lv_obj_remove_flag(s_list_ovl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_list_ovl);
}

static void on_prev_click(lv_event_t *e) { (void)e; radio_tune(s_st_idx - 1); update_ui(); }
static void on_next_click(lv_event_t *e) { (void)e; radio_tune(s_st_idx + 1); update_ui(); }

static void on_toggle_click(lv_event_t *e)
{
    (void)e;
    if (s_state == RADIO_ST_STOPPED || s_state == RADIO_ST_ERROR) {
        radio_tune(s_st_idx);
    } else {
        s_paused = !s_paused;
        s_state = s_paused ? RADIO_ST_PAUSED : RADIO_ST_BUFFERING;
    }
    update_ui();
}

static void on_stop_click(lv_event_t *e)
{
    (void)e;
    radio_stop_internal();
    set_meta("已停止，点击播放继续收听");
    update_ui();
}

static void radio_set_vol(int v)
{
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    muse_settings_set_volume(v);
    muse_audio_set_volume(v);
    if (s_vol_slider) lv_slider_set_value(s_vol_slider, v, LV_ANIM_OFF);
    if (s_vol_lbl) {
        char buf[12];
        snprintf(buf, sizeof(buf), "%d%%", v);
        lv_label_set_text(s_vol_lbl, buf);
    }
}

static void on_vol_slider(lv_event_t *e) { radio_set_vol((int)lv_slider_get_value(lv_event_get_target(e))); }
static void on_vol_press(lv_event_t *e) { (void)e; s_vol_dragging = true; }
static void on_vol_release(lv_event_t *e) { (void)e; s_vol_dragging = false; }
static void on_vol_minus(lv_event_t *e) { (void)e; radio_set_vol(muse_settings_volume() - 10); }
static void on_vol_plus(lv_event_t *e) { (void)e; radio_set_vol(muse_settings_volume() + 10); }

/* ------------------------------------------------------------------ */
/* Helper widgets                                                      */
/* ------------------------------------------------------------------ */

static lv_obj_t *mk_box(lv_obj_t *parent, int x, int y, int w, int h,
                        int r, uint32_t bg, uint32_t border)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, r, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    if (border) {
        lv_obj_set_style_border_color(o, lv_color_hex(border), 0);
        lv_obj_set_style_border_width(o, 1, 0);
    }
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *mk_pill_badge(lv_obj_t *parent, int x, int y, int w,
                               const char *text, uint32_t fg, uint32_t bg,
                               uint32_t bd)
{
    lv_obj_t *p = mk_box(parent, x, y, w, 26, 6, bg, bd);
    lv_obj_t *l = lv_label_create(p);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(fg), 0);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return l;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void muse_radio_build(lv_obj_t *tile)
{
    s_tile = tile;
    s_ring.lock = xSemaphoreCreateMutex();
    s_meta_lock = xSemaphoreCreateMutex();
    s_ring.buf = heap_caps_malloc(RADIO_RING_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_stations = heap_caps_calloc(RADIO_MAX_ST, sizeof(radio_station_t),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_vu_px = heap_caps_malloc((size_t)VU_IMG_W * VU_IMG_H * 2,
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_st_idx = load_station_idx();
    load_tf_playlist();

    lv_obj_set_style_bg_color(tile, lv_color_hex(RCOL_BG), 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(tile, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);

    /* --- Top Station Banner (y=26..62) --- */
    lv_obj_t *idx_box = mk_box(tile, 28, 26, 48, 36, 10, RCOL_AMBER_BG, RCOL_AMBER);
    s_idx_lbl = lv_label_create(idx_box);
    lv_obj_set_style_text_font(s_idx_lbl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_idx_lbl, lv_color_hex(RCOL_AMBER), 0);
    lv_label_set_text(s_idx_lbl, "01");
    lv_obj_center(s_idx_lbl);

    s_name_lbl = lv_label_create(tile);
    lv_obj_set_style_text_font(s_name_lbl, radio_font(&lv_font_montserrat_20), 0);
    lv_obj_set_style_text_color(s_name_lbl, lv_color_hex(RCOL_TEXT), 0);
    lv_obj_set_pos(s_name_lbl, 88, 25);
    lv_obj_set_width(s_name_lbl, 266);
    lv_label_set_long_mode(s_name_lbl, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_label_set_text(s_name_lbl, "");

    s_src_lbl = lv_label_create(tile);
    lv_obj_set_style_text_font(s_src_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_src_lbl, lv_color_hex(RCOL_CYAN), 0);
    lv_obj_set_pos(s_src_lbl, 88, 49);
    lv_label_set_text(s_src_lbl, "LIVE | HTTPS MP3");
    lv_obj_remove_flag(s_src_lbl, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *list_btn = lv_button_create(tile);
    lv_obj_remove_style_all(list_btn);
    lv_obj_set_pos(list_btn, 364, 26);
    lv_obj_set_size(list_btn, 88, 36);
    lv_obj_set_style_radius(list_btn, 18, 0);
    lv_obj_set_style_bg_color(list_btn, lv_color_hex(RCOL_CARD2), 0);
    lv_obj_set_style_bg_opa(list_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(list_btn, lv_color_hex(RCOL_BORDER), 0);
    lv_obj_set_style_border_width(list_btn, 1, 0);
    lv_obj_t *list_lbl = lv_label_create(list_btn);
    lv_obj_set_style_text_font(list_lbl, radio_font(&lv_font_montserrat_16), 0);
    lv_obj_set_style_text_color(list_lbl, lv_color_hex(RCOL_TEXT), 0);
    lv_label_set_text(list_lbl, LV_SYMBOL_LIST " 列表");
    lv_obj_center(list_lbl);
    lv_obj_add_event_cb(list_btn, on_list_open, LV_EVENT_CLICKED, NULL);

    /* --- Hero Clock + Codec Badges Panel (x=24, y=74, w=432, h=110) --- */
    lv_obj_t *hero = mk_box(tile, 24, 74, 432, 110, 14, RCOL_CARD, RCOL_BORDER);

    lv_obj_t *cbox = lv_obj_create(hero);
    lv_obj_remove_style_all(cbox);
    lv_obj_set_pos(cbox, 16, 34);
    lv_obj_set_size(cbox, 178, 44);
    lv_obj_set_flex_flow(cbox, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(cbox, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(cbox, 4, 0);
    lv_obj_remove_flag(cbox, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_clock_hh = lv_label_create(cbox);
    lv_obj_set_style_text_font(s_clock_hh, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(s_clock_hh, lv_color_hex(RCOL_TEXT), 0);
    lv_label_set_text(s_clock_hh, "--");

    lv_obj_t *colon = lv_obj_create(cbox);
    lv_obj_remove_style_all(colon);
    lv_obj_set_size(colon, 6, 26);
    lv_obj_remove_flag(colon, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    mk_box(colon, 1, 4, 4, 4, LV_RADIUS_CIRCLE, RCOL_TEXT, 0);
    mk_box(colon, 1, 18, 4, 4, LV_RADIUS_CIRCLE, RCOL_TEXT, 0);

    s_clock_mm = lv_label_create(cbox);
    lv_obj_set_style_text_font(s_clock_mm, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(s_clock_mm, lv_color_hex(RCOL_TEXT), 0);
    lv_label_set_text(s_clock_mm, "--");

    s_clock_ss = lv_label_create(hero);
    lv_obj_set_style_text_font(s_clock_ss, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_clock_ss, lv_color_hex(RCOL_MUTED), 0);
    lv_obj_set_pos(s_clock_ss, 162, 54);
    lv_label_set_text(s_clock_ss, ":--");

    /* Right column: status dot + text, codec pills, buffer bar. */
    s_st_dot = mk_box(hero, 232, 22, 8, 8, LV_RADIUS_CIRCLE, RCOL_MUTED, 0);
    s_st_lbl = lv_label_create(hero);
    lv_obj_set_style_text_font(s_st_lbl, radio_font(&lv_font_montserrat_14), 0);
    lv_obj_set_style_text_color(s_st_lbl, lv_color_hex(RCOL_DIM), 0);
    lv_obj_set_pos(s_st_lbl, 246, 17);
    lv_label_set_text(s_st_lbl, "已停止 | 0%");

    (void)mk_pill_badge(hero, 232, 44, 52, "MP3", RCOL_AMBER, RCOL_AMBER_BG, 0x785624);
    s_br_lbl = mk_pill_badge(hero, 290, 44, 60, "--k", RCOL_CYAN, RCOL_CYAN_BG, RCOL_CYAN_BD);
    s_hz_lbl = mk_pill_badge(hero, 356, 44, 60, "--k", RCOL_DIM, RCOL_CARD2, RCOL_BORDER);

    s_buf_bar = lv_bar_create(hero);
    lv_obj_set_pos(s_buf_bar, 232, 82);
    lv_obj_set_size(s_buf_bar, 184, 6);
    lv_obj_set_style_radius(s_buf_bar, 3, LV_PART_MAIN);
    lv_obj_set_style_radius(s_buf_bar, 3, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_buf_bar, lv_color_hex(0x1c2c3e), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_buf_bar, lv_color_hex(RCOL_CYAN), LV_PART_INDICATOR);
    lv_bar_set_range(s_buf_bar, 0, 100);
    lv_bar_set_value(s_buf_bar, 0, LV_ANIM_OFF);

    /* --- ICY Track Metadata Ticker (x=24, y=194, w=432, h=42) --- */
    lv_obj_t *ticker = mk_box(tile, 24, 194, 432, 42, 10, RCOL_TICKER_BG, 0x1e344a);
    mk_box(ticker, 12, 13, 4, 16, 2, RCOL_AMBER, 0);
    s_meta_lbl = lv_label_create(ticker);
    lv_obj_set_style_text_font(s_meta_lbl, radio_font(&lv_font_montserrat_16), 0);
    lv_obj_set_style_text_color(s_meta_lbl, lv_color_hex(RCOL_AMBER), 0);
    lv_obj_set_pos(s_meta_lbl, 26, 11);
    lv_obj_set_width(s_meta_lbl, 392);
    lv_label_set_long_mode(s_meta_lbl, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_label_set_text(s_meta_lbl, "点击中间播放按钮开始收听");

    /* --- Signature 20-band Tricolor Segmented VU Meter (x=24, y=246, w=432, h=74) --- */
    lv_obj_t *vu_box = mk_box(tile, 24, 246, 432, 74, 12, RCOL_VU_BG, RCOL_BORDER);
    s_vu_img = lv_image_create(vu_box);
    lv_obj_remove_flag(s_vu_img, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    if (s_vu_px) {
        s_vu_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_vu_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s_vu_dsc.header.w = VU_IMG_W;
        s_vu_dsc.header.h = VU_IMG_H;
        s_vu_dsc.header.stride = VU_IMG_W * 2;
        s_vu_dsc.data_size = (size_t)VU_IMG_W * VU_IMG_H * 2;
        s_vu_dsc.data = (const uint8_t *)s_vu_px;
        lv_image_set_src(s_vu_img, &s_vu_dsc);
        lv_obj_center(s_vu_img);
        vu_render();
    }

    /* --- Transport Controls (cy=364) --- */
    lv_obj_t *prev = lv_button_create(tile);
    lv_obj_remove_style_all(prev);
    lv_obj_set_pos(prev, 104 - 28, 364 - 28);
    lv_obj_set_size(prev, 56, 56);
    lv_obj_set_style_radius(prev, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(prev, lv_color_hex(RCOL_CARD2), 0);
    lv_obj_set_style_bg_opa(prev, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(prev, lv_color_hex(RCOL_BORDER), 0);
    lv_obj_set_style_border_width(prev, 1, 0);
    lv_obj_t *pl = lv_label_create(prev);
    lv_obj_set_style_text_font(pl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(pl, lv_color_hex(RCOL_TEXT), 0);
    lv_label_set_text(pl, LV_SYMBOL_PREV);
    lv_obj_center(pl);
    lv_obj_add_event_cb(prev, on_prev_click, LV_EVENT_CLICKED, NULL);

    mk_box(tile, 204 - 36, 364 - 36, 72, 72, LV_RADIUS_CIRCLE, RCOL_AMBER_HALO, 0);
    s_toggle_btn = lv_button_create(tile);
    lv_obj_remove_style_all(s_toggle_btn);
    lv_obj_set_pos(s_toggle_btn, 204 - 31, 364 - 31);
    lv_obj_set_size(s_toggle_btn, 62, 62);
    lv_obj_set_style_radius(s_toggle_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_toggle_btn, lv_color_hex(RCOL_AMBER), 0);
    lv_obj_set_style_bg_opa(s_toggle_btn, LV_OPA_COVER, 0);
    s_toggle_lbl = lv_label_create(s_toggle_btn);
    lv_obj_set_style_text_font(s_toggle_lbl, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(s_toggle_lbl, lv_color_hex(0x0e141c), 0);
    lv_label_set_text(s_toggle_lbl, LV_SYMBOL_PLAY);
    lv_obj_center(s_toggle_lbl);
    lv_obj_add_event_cb(s_toggle_btn, on_toggle_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *next = lv_button_create(tile);
    lv_obj_remove_style_all(next);
    lv_obj_set_pos(next, 304 - 28, 364 - 28);
    lv_obj_set_size(next, 56, 56);
    lv_obj_set_style_radius(next, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(next, lv_color_hex(RCOL_CARD2), 0);
    lv_obj_set_style_bg_opa(next, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(next, lv_color_hex(RCOL_BORDER), 0);
    lv_obj_set_style_border_width(next, 1, 0);
    lv_obj_t *nl = lv_label_create(next);
    lv_obj_set_style_text_font(nl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(nl, lv_color_hex(RCOL_TEXT), 0);
    lv_label_set_text(nl, LV_SYMBOL_NEXT);
    lv_obj_center(nl);
    lv_obj_add_event_cb(next, on_next_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *stop = lv_button_create(tile);
    lv_obj_remove_style_all(stop);
    lv_obj_set_pos(stop, 388 - 26, 364 - 26);
    lv_obj_set_size(stop, 52, 52);
    lv_obj_set_style_radius(stop, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(stop, lv_color_hex(RCOL_RED_BG), 0);
    lv_obj_set_style_bg_opa(stop, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(stop, lv_color_hex(RCOL_RED_BD), 0);
    lv_obj_set_style_border_width(stop, 1, 0);
    lv_obj_t *sl = lv_label_create(stop);
    lv_obj_set_style_text_font(sl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(sl, lv_color_hex(RCOL_RED), 0);
    lv_label_set_text(sl, LV_SYMBOL_STOP);
    lv_obj_center(sl);
    lv_obj_add_event_cb(stop, on_stop_click, LV_EVENT_CLICKED, NULL);

    /* --- Volume Bar (cy=430, clears rounded corners and pagination dots) --- */
    lv_obj_t *vmin = lv_button_create(tile);
    lv_obj_remove_style_all(vmin);
    lv_obj_set_pos(vmin, 46, 414);
    lv_obj_set_size(vmin, 36, 32);
    lv_obj_set_style_radius(vmin, 16, 0);
    lv_obj_set_style_bg_color(vmin, lv_color_hex(RCOL_CARD2), 0);
    lv_obj_set_style_bg_opa(vmin, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(vmin, lv_color_hex(RCOL_BORDER), 0);
    lv_obj_set_style_border_width(vmin, 1, 0);
    lv_obj_t *vml = lv_label_create(vmin);
    lv_obj_set_style_text_font(vml, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(vml, lv_color_hex(RCOL_TEXT), 0);
    lv_label_set_text(vml, LV_SYMBOL_MINUS);
    lv_obj_center(vml);
    lv_obj_add_event_cb(vmin, on_vol_minus, LV_EVENT_CLICKED, NULL);

    s_vol_slider = lv_slider_create(tile);
    lv_obj_set_pos(s_vol_slider, 96, 426);
    lv_obj_set_size(s_vol_slider, 240, 8);
    lv_obj_set_style_bg_color(s_vol_slider, lv_color_hex(RCOL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_vol_slider, lv_color_hex(RCOL_AMBER), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_vol_slider, lv_color_hex(RCOL_TEXT), LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_vol_slider, 5, LV_PART_KNOB);
    lv_obj_set_ext_click_area(s_vol_slider, 10);
    lv_slider_set_range(s_vol_slider, 0, 100);
    lv_slider_set_value(s_vol_slider, muse_settings_volume(), LV_ANIM_OFF);
    lv_obj_add_event_cb(s_vol_slider, on_vol_slider, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_vol_slider, on_vol_press, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_vol_slider, on_vol_release, LV_EVENT_RELEASED, NULL);

    lv_obj_t *vpls = lv_button_create(tile);
    lv_obj_remove_style_all(vpls);
    lv_obj_set_pos(vpls, 350, 414);
    lv_obj_set_size(vpls, 36, 32);
    lv_obj_set_style_radius(vpls, 16, 0);
    lv_obj_set_style_bg_color(vpls, lv_color_hex(RCOL_CARD2), 0);
    lv_obj_set_style_bg_opa(vpls, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(vpls, lv_color_hex(RCOL_BORDER), 0);
    lv_obj_set_style_border_width(vpls, 1, 0);
    lv_obj_t *vpl = lv_label_create(vpls);
    lv_obj_set_style_text_font(vpl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(vpl, lv_color_hex(RCOL_TEXT), 0);
    lv_label_set_text(vpl, LV_SYMBOL_PLUS);
    lv_obj_center(vpl);
    lv_obj_add_event_cb(vpls, on_vol_plus, LV_EVENT_CLICKED, NULL);

    s_vol_lbl = lv_label_create(tile);
    lv_obj_set_style_text_font(s_vol_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_vol_lbl, lv_color_hex(RCOL_DIM), 0);
    lv_obj_set_pos(s_vol_lbl, 392, 421);
    lv_obj_set_width(s_vol_lbl, 50);
    lv_obj_set_style_text_align(s_vol_lbl, LV_TEXT_ALIGN_RIGHT, 0);

    /* --- Station List Overlay --- */
    s_list_ovl = mk_box(tile, 0, 0, 480, 480, 0, RCOL_BG, 0);
    lv_obj_add_flag(s_list_ovl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *lh = lv_label_create(s_list_ovl);
    lv_obj_set_style_text_font(lh, radio_font(&lv_font_montserrat_20), 0);
    lv_obj_set_style_text_color(lh, lv_color_hex(RCOL_TEXT), 0);
    lv_obj_set_pos(lh, 28, 30);
    lv_label_set_text(lh, "电台列表");

    lv_obj_t *cbtn = lv_button_create(s_list_ovl);
    lv_obj_remove_style_all(cbtn);
    lv_obj_set_pos(cbtn, 364, 24);
    lv_obj_set_size(cbtn, 88, 36);
    lv_obj_set_style_radius(cbtn, 18, 0);
    lv_obj_set_style_bg_color(cbtn, lv_color_hex(RCOL_CARD2), 0);
    lv_obj_set_style_bg_opa(cbtn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(cbtn, lv_color_hex(RCOL_BORDER), 0);
    lv_obj_set_style_border_width(cbtn, 1, 0);
    lv_obj_t *cl = lv_label_create(cbtn);
    lv_obj_set_style_text_font(cl, radio_font(&lv_font_montserrat_16), 0);
    lv_obj_set_style_text_color(cl, lv_color_hex(RCOL_TEXT), 0);
    lv_label_set_text(cl, LV_SYMBOL_CLOSE " 关闭");
    lv_obj_center(cl);
    lv_obj_add_event_cb(cbtn, on_list_close, LV_EVENT_CLICKED, NULL);

    s_list_cont = lv_obj_create(s_list_ovl);
    lv_obj_remove_style_all(s_list_cont);
    lv_obj_set_pos(s_list_cont, 24, 72);
    lv_obj_set_size(s_list_cont, 432, 372);
    lv_obj_set_scroll_dir(s_list_cont, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list_cont, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_flex_flow(s_list_cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list_cont, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(s_list_cont, 8, 0);
    lv_obj_add_flag(s_list_ovl, LV_OBJ_FLAG_HIDDEN);

    update_ui();
    lv_timer_create(radio_tick, 500, NULL);
    lv_timer_create(vu_timer_cb, 66, NULL);
    ESP_LOGI(TAG, "radio page built (%d stations)", s_st_count);
}

void muse_radio_set_active(bool active)
{
    s_active = active;
    if (active) {
        load_tf_playlist();
        update_ui();
    } else {
        if (s_list_ovl) lv_obj_add_flag(s_list_ovl, LV_OBJ_FLAG_HIDDEN);
        radio_stop_internal();
    }
}

bool muse_radio_is_busy(void)
{
    return s_state != RADIO_ST_STOPPED && s_state != RADIO_ST_ERROR;
}
