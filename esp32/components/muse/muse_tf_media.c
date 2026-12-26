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

/* On-device JPEG viewer + MP3 player for the TF page. See muse_tf_media.h. */

#include "muse_tf_media.h"

#include <ctype.h>
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "rom/tjpgd.h"

#include "minimp3.h"
#include "muse_audio.h"
#include "muse_png.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_tf.h"
#include "muse_voice.h"

static const char *TAG = "muse_tf_media";

#define COL_BG         0x0a141f
#define COL_CARD       0x13263a
#define COL_BORDER     0x233e58
#define COL_TEXT       0xffffff
#define COL_DIM        0x9db4c0
#define COL_PANEL      0x14304a
#define COL_ACCENT     0x4da6ff
#define COL_CYAN       0x2dd4bf
#define COL_LINE       0x2a4a66
#define COL_RED_BG     0x3a1a20
#define COL_RED_BORDER 0x692a32
#define COL_RED_FG     0xf87171

#define TF_REF_W 320
#define TF_REF_H 240
static int s_media_w = TF_REF_W;
static int s_media_h = TF_REF_H;
#define TF_X(v) ((v) * s_media_w / TF_REF_W)
#define TF_Y(v) ((v) * s_media_h / TF_REF_H)

static lv_obj_t *s_list;
static bool s_active;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static bool has_ext(const char *path, const char *ext)
{
    size_t pl = strlen(path), el = strlen(ext);
    if (pl <= el) return false;
    const char *e = path + pl - el;
    for (size_t i = 0; i < el; i++) {
        if (tolower((unsigned char)e[i]) != tolower((unsigned char)ext[i]))
            return false;
    }
    return true;
}

static lv_obj_t *media_label(lv_obj_t *parent, const lv_font_t *font,
                             uint32_t color, int x, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, muse_tf_font(font), 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_pos(l, TF_X(x), TF_Y(y));
    lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return l;
}

/* A button with a centered label (CJK-capable font). */
static lv_obj_t *media_button(lv_obj_t *parent, int x, int y, int w, int h,
                              const char *text, const lv_font_t *font,
                              uint32_t bg)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_pos(b, TF_X(x), TF_Y(y));
    lv_obj_set_size(b, TF_X(w), TF_Y(h));
    lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
    lv_obj_set_style_radius(b, s_media_w >= 480 ? 12 : 6, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, muse_tf_font(font), 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return b;
}

/* ------------------------------------------------------------------ */
/* JPEG viewer                                                         */
/* ------------------------------------------------------------------ */

#define JPEG_POOL_BYTES 3100   /* same work-area size main/image_fetch.c uses */

/* Decode context: streams the file through TJpgDec and maps each MCU
 * rectangle straight into the final RGB565 target buffer (native
 * little-endian, as LVGL wants it -- unlike image_fetch's draw_rect
 * path, which byte-swaps for a raw LCD write). Each source pixel
 * fills the target rectangle it covers, so both down- and up-scaling
 * land without holes. */
typedef struct {
    FILE *f;
    uint16_t *target;
    int tw, th;   /* target size */
    int sw, sh;   /* decoded (TJpgDec-scaled) size */
} jpeg_ctx_t;

static UINT jpeg_in(JDEC *jd, BYTE *buf, UINT len)
{
    jpeg_ctx_t *c = jd->device;
    if (buf) {
        return (UINT)fread(buf, 1, len, c->f);
    }
    /* Skip: read and discard through a scratch buffer. */
    uint8_t tmp[256];
    UINT skipped = 0;
    while (skipped < len) {
        UINT chunk = len - skipped;
        if (chunk > sizeof(tmp)) chunk = sizeof(tmp);
        size_t n = fread(tmp, 1, chunk, c->f);
        if (n == 0) break;
        skipped += (UINT)n;
    }
    return skipped;
}

static UINT jpeg_out(JDEC *jd, void *bitmap, JRECT *rect)
{
    jpeg_ctx_t *c = jd->device;
    int w = rect->right - rect->left + 1;
    int h = rect->bottom - rect->top + 1;
    if (w <= 0 || h <= 0 || w * h > 256) return 0;
    const uint8_t *rgb = bitmap;
    for (int y = 0; y < h; y++) {
        int sy = rect->top + y;
        int ty0 = sy * c->th / c->sh;
        int ty1 = (sy + 1) * c->th / c->sh;
        if (ty1 <= ty0) ty1 = ty0 + 1;
        if (ty1 > c->th) ty1 = c->th;
        for (int x = 0; x < w; x++) {
            int sx = rect->left + x;
            int tx0 = sx * c->tw / c->sw;
            int tx1 = (sx + 1) * c->tw / c->sw;
            if (tx1 <= tx0) tx1 = tx0 + 1;
            if (tx1 > c->tw) tx1 = c->tw;
            const uint8_t *p = rgb + (y * w + x) * 3;
            uint16_t px = (uint16_t)(((p[0] & 0xF8) << 8) |
                                     ((p[1] & 0xFC) << 3) |
                                     (p[2] >> 3));
            for (int ty = ty0; ty < ty1; ty++) {
                uint16_t *row = c->target + (size_t)ty * c->tw;
                for (int tx = tx0; tx < tx1; tx++) row[tx] = px;
            }
        }
    }
    return 1;
}

typedef struct {
    char path[512];
    uint32_t gen;
} jpeg_job_t;

typedef struct {
    uint32_t gen;
    uint16_t *target;   /* PSRAM RGB565, NULL on error */
    int tw, th;
    const char *err;
} view_done_t;

static lv_obj_t *s_view;        /* full-tile overlay */
static lv_obj_t *s_view_img;
static lv_obj_t *s_view_msg;    /* loading / error label */
static lv_image_dsc_t s_view_dsc;
static uint16_t *s_view_buf;    /* shown buffer, freed on close */
static uint32_t s_view_gen;     /* bumped on open/close: stale decodes drop */
static bool s_view_open;

static void media_center_view_image(int image_w, int image_h)
{
    lv_obj_set_pos(s_view_img, (s_media_w - image_w) / 2,
                   (s_media_h - image_h) / 2);
}

static void view_done_async(void *arg)
{
    view_done_t *done = arg;
    if (done->gen != s_view_gen || !s_view_open) {
        /* Viewer closed (or a newer image opened) while decoding. */
        heap_caps_free(done->target);
        free(done);
        return;
    }
    if (done->err || !done->target) {
        lv_label_set_text(s_view_msg, done->err ? done->err : "打不开这张图片");
        lv_obj_clear_flag(s_view_msg, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_view_img, LV_OBJ_FLAG_HIDDEN);
    } else {
        if (s_view_buf) heap_caps_free(s_view_buf);
        s_view_buf = done->target;
        s_view_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_view_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s_view_dsc.header.w = done->tw;
        s_view_dsc.header.h = done->th;
        s_view_dsc.header.stride = done->tw * 2;
        s_view_dsc.data_size = (size_t)done->tw * done->th * 2;
        s_view_dsc.data = (const uint8_t *)s_view_buf;
        lv_image_set_src(s_view_img, &s_view_dsc);
        media_center_view_image(done->tw, done->th);
        lv_obj_clear_flag(s_view_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_view_msg, LV_OBJ_FLAG_HIDDEN);
    }
    free(done);
}

static void jpeg_task(void *arg)
{
    jpeg_job_t *job = arg;
    uint32_t gen = job->gen;
    view_done_t *done = malloc(sizeof(*done));
    if (!done) {
        free(job);
        vTaskDelete(NULL);
    }
    done->gen = gen;
    done->target = NULL;
    done->tw = 0;
    done->th = 0;
    done->err = NULL;

    FILE *f = fopen(job->path, "rb");
    if (!f) {
        done->err = "打不开这个文件";
        goto out;
    }
    void *pool = heap_caps_malloc(JPEG_POOL_BYTES,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pool) {
        done->err = "内存不足";
        fclose(f);
        goto out;
    }
    {
        jpeg_ctx_t ctx = {.f = f, .target = NULL};
        JDEC jd = {0};
        JRESULT rc = jd_prepare(&jd, jpeg_in, pool, JPEG_POOL_BYTES, &ctx);
        if (rc != JDR_OK) {
            done->err = "不是 JPEG 文件";
        } else {
            /* Aspect-fit into the active TF display. */
            int tw, th;
            if (jd.width > s_media_w || jd.height > s_media_h) {
                if ((int)jd.width * s_media_h > (int)jd.height * s_media_w) {
                    tw = s_media_w;
                    th = (int)jd.height * s_media_w / (int)jd.width;
                } else {
                    th = s_media_h;
                    tw = (int)jd.width * s_media_h / (int)jd.height;
                }
            } else {
                tw = (int)jd.width;
                th = (int)jd.height;
            }
            /* Decode at the smallest TJpgDec scale (1, 1/2, 1/4, 1/8)
             * whose output is at most ~2x the target: less MCU work,
             * and the output callback downsamples the rest. */
            uint8_t scale = 0;
            while (scale < 3 &&
                   ((jd.width >> scale) > s_media_w * 2 ||
                    (jd.height >> scale) > s_media_h * 2))
                scale++;
            ctx.sw = (int)jd.width >> scale;
            ctx.sh = (int)jd.height >> scale;
            ctx.tw = tw;
            ctx.th = th;
            uint16_t *target = heap_caps_malloc((size_t)tw * th * 2,
                                                MALLOC_CAP_SPIRAM |
                                                    MALLOC_CAP_8BIT);
            if (!target) {
                done->err = "内存不足";
            } else {
                ctx.target = target;
                rc = jd_decomp(&jd, jpeg_out, scale);
                if (rc != JDR_OK) {
                    heap_caps_free(target);
                    done->err = (rc == JDR_FMT3)
                        ? "不支持渐进式 JPEG，请用标准 JPEG"
                        : "图片损坏或格式不对";
                } else {
                    done->target = target;
                    done->tw = tw;
                    done->th = th;
                }
            }
        }
        heap_caps_free(pool);
        fclose(f);
    }
out:
    free(job);
    ESP_LOGI(TAG, "jpeg done: gen=%lu err=%s", (unsigned long)gen,
             done->err ? done->err : "ok");
    lv_async_call(view_done_async, done);
    vTaskDelete(NULL);
}

static void media_close_viewer(void)
{
    if (!s_view_open) return;
    s_view_open = false;
    s_view_gen++;   /* a decode still running drops its result */
    lv_obj_add_flag(s_view, LV_OBJ_FLAG_HIDDEN);
    if (s_view_buf) {
        heap_caps_free(s_view_buf);
        s_view_buf = NULL;
    }
}

static void on_view_click(lv_event_t *e)
{
    (void)e;
    media_close_viewer();
}

static bool jpeg_open(const char *path)
{
    s_view_gen++;
    s_view_open = true;
    lv_label_set_text(s_view_msg, "正在打开...");
    lv_obj_clear_flag(s_view_msg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_view_img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_view);
    jpeg_job_t *job = malloc(sizeof(*job));
    if (!job) {
        lv_label_set_text(s_view_msg, "内存不足");
        return true;
    }
    snprintf(job->path, sizeof(job->path), "%s", path);
    job->gen = s_view_gen;
    if (xTaskCreateWithCaps(jpeg_task, "tf_jpeg", 16384, job, 5, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        free(job);
        lv_label_set_text(s_view_msg, "内存不足");
    }
    return true;
}

typedef struct {
    char path[512];
    uint32_t gen;
} png_job_t;

static void png_task(void *arg)
{
    png_job_t *job = arg;
    uint32_t gen = job->gen;
    view_done_t *done = malloc(sizeof(*done));
    if (!done) {
        free(job);
        vTaskDelete(NULL);
    }
    done->gen = gen;
    done->target = NULL;
    done->tw = 0;
    done->th = 0;
    done->err = NULL;

    FILE *f = fopen(job->path, "rb");
    if (!f) {
        done->err = "打不开这个文件";
    } else {
        const char *err = NULL;
        uint16_t *pixels = NULL;
        int tw = 0, th = 0;
        if (muse_png_decode(f, s_media_w, s_media_h, &pixels, &tw, &th,
                            &err) != 0) {
            done->err = err ? err : "图片损坏或格式不对";
        } else {
            done->target = pixels;
            done->tw = tw;
            done->th = th;
        }
        fclose(f);
    }
    free(job);
    ESP_LOGI(TAG, "png done: gen=%lu err=%s stack free %u bytes",
             (unsigned long)gen, done->err ? done->err : "ok",
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    lv_async_call(view_done_async, done);
    vTaskDelete(NULL);
}

static bool png_open(const char *path)
{
    s_view_gen++;
    s_view_open = true;
    lv_label_set_text(s_view_msg, "正在打开...");
    lv_obj_clear_flag(s_view_msg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_view_img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_view, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_view);
    png_job_t *job = malloc(sizeof(*job));
    if (!job) {
        lv_label_set_text(s_view_msg, "内存不足");
        return true;
    }
    snprintf(job->path, sizeof(job->path), "%s", path);
    job->gen = s_view_gen;
    if (xTaskCreateWithCaps(png_task, "tf_png", 16384, job, 5, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        free(job);
        lv_label_set_text(s_view_msg, "内存不足");
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* MP3 player                                                          */
/* ------------------------------------------------------------------ */

#define MP3_IN_BYTES 8192    /* compressed input buffer */
#define MP3_MONO_CAP 8192    /* mono resample input, samples */
#define MP3_NAME_MAX 128
#define MP3_LIST_MAX 64      /* playlist entries (names live in PSRAM) */

typedef struct {
    char path[512];
    uint32_t gen;
} mp3_job_t;

typedef struct {
    uint32_t gen;
    bool finished;   /* the file played to its end (not stopped) */
} mp3_done_t;

static lv_obj_t *s_play_bar;
static lv_obj_t *s_play_lbl;
static lv_obj_t *s_play_prog;
static volatile TaskHandle_t s_mp3_task;   /* read on the LVGL task, cleared by the player task */
static volatile bool s_mp3_stop;
static volatile bool s_mp3_paused;
static volatile uint32_t s_mp3_gen;
static volatile uint32_t s_mp3_bytes;  /* compressed bytes read */
static volatile uint32_t s_mp3_total;  /* file size */
static volatile uint32_t s_mp3_out;    /* 16 kHz samples written */
static volatile bool s_mp3_playing;
static volatile uint32_t s_mp3_hz;     /* first frame's sample rate */
static volatile int s_mp3_ch;          /* first frame's channel count */
static volatile uint32_t s_mp3_bitrate; /* first frame's kbps (0: unknown) */
static char s_mp3_name[MP3_NAME_MAX];

/* Playlist: the .mp3 files in the directory of the playing file,
 * strcasecmp-sorted like the TF list. Names live in PSRAM (16 KB). */
static char (*s_pl_names)[256];
static char s_pl_dir[512];
static int s_pl_count;
static int s_pl_idx;

/* Player overlay (full tile, above the list). */
static lv_obj_t *s_player;
static lv_obj_t *s_pl_pos;     /* "第 3 / 12 首" in top bar */
static lv_obj_t *s_pl_hub;     /* vinyl disc center hub (tints on pause) */
static lv_obj_t *s_pl_spin_ring; /* rotating accent arc on disc halo */
static lv_obj_t *s_pl_sheen1;  /* rotating vinyl specular arc 1 */
static lv_obj_t *s_pl_sheen2;  /* rotating vinyl specular arc 2 */
static lv_timer_t *s_pl_spin_timer;
static uint16_t s_pl_angle;
static lv_obj_t *s_pl_name;    /* song name, scrolling */
static lv_obj_t *s_pl_sub;     /* track position + format */
static lv_obj_t *s_pl_prog;    /* progress bar */
static lv_obj_t *s_pl_prog_knob; /* round indicator dot on progress bar */
static lv_obj_t *s_pl_el;      /* elapsed time */
static lv_obj_t *s_pl_tot;     /* total time (estimate) */
static lv_obj_t *s_pl_toggle;  /* play/pause button */
static lv_obj_t *s_pl_toggle_lbl;
static lv_obj_t *s_pl_vol;     /* volume slider */
static lv_obj_t *s_pl_vol_lbl; /* "70%" or "音量 70%" */
static bool s_vol_dragging;
static bool s_media_big;

static bool mp3_start(const char *path, const char *name);
static bool mp3_next(int delta);
static void player_show(void);
static void player_hide(void);

static void mp3_show_bar(void)
{
    if (!s_play_bar) return;
    lv_obj_set_size(s_list, TF_X(304), TF_Y(92));
    lv_obj_clear_flag(s_play_bar, LV_OBJ_FLAG_HIDDEN);
}

static void mp3_hide_bar(void)
{
    if (!s_play_bar) return;
    lv_obj_add_flag(s_play_bar, LV_OBJ_FLAG_HIDDEN);
    if (s_list) lv_obj_set_size(s_list, TF_X(304), TF_Y(132));
}

static void player_update_toggle(void)
{
    if (s_pl_toggle_lbl) {
        if (s_media_big) {
            lv_obj_set_style_text_font(s_pl_toggle_lbl, &lv_font_montserrat_28, 0);
            lv_label_set_text(s_pl_toggle_lbl,
                              s_mp3_paused ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE);
        } else {
            lv_obj_set_style_text_font(s_pl_toggle_lbl,
                                       muse_tf_font(&lv_font_montserrat_14), 0);
            lv_label_set_text(s_pl_toggle_lbl, s_mp3_paused ? "播放" : "暂停");
        }
    }
    if (s_pl_hub) {
        lv_obj_set_style_bg_color(
            s_pl_hub, lv_color_hex(s_mp3_paused ? 0x3a546e : COL_ACCENT), 0);
    }
    if (s_pl_spin_ring) {
        lv_obj_set_style_arc_color(
            s_pl_spin_ring, lv_color_hex(s_mp3_paused ? 0x3a546e : COL_CYAN),
            LV_PART_INDICATOR);
    }
}

static void player_spin_tick(lv_timer_t *t)
{
    (void)t;
    if (!s_active || !s_mp3_playing || s_mp3_paused || !s_player ||
        lv_obj_has_flag(s_player, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    s_pl_angle = (uint16_t)((s_pl_angle + 6) % 360);
    if (s_pl_sheen1) lv_arc_set_rotation(s_pl_sheen1, s_pl_angle);
    if (s_pl_sheen2) lv_arc_set_rotation(s_pl_sheen2, (uint16_t)((s_pl_angle + 180) % 360));
    if (s_pl_spin_ring) lv_arc_set_rotation(s_pl_spin_ring, s_pl_angle);
}

static void player_update_vol_label(int v)
{
    if (!s_pl_vol_lbl) return;
    char buf[16];
    if (s_media_big) {
        snprintf(buf, sizeof(buf), "%d%%", v);
    } else {
        snprintf(buf, sizeof(buf), "音量 %d%%", v);
    }
    lv_label_set_text(s_pl_vol_lbl, buf);
}

static void player_update_prog_knob(int pct)
{
    if (!s_pl_prog_knob) return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    lv_obj_set_pos(s_pl_prog_knob, 32 + pct * 416 / 100 - 7, 284);
}

static void player_show(void)
{
    if (!s_player) return;
    /* Show first: the name label's scroll animation only starts while
     * it is visible, so set the text after this. */
    lv_obj_clear_flag(s_player, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_player);
    char disp[MP3_NAME_MAX];
    muse_tf_sanitize_name(disp, sizeof(disp), s_mp3_name);
    lv_obj_set_style_text_font(s_pl_name, muse_tf_font(&lv_font_montserrat_20), 0);
    if (s_media_big) {
        /* 20 px scaled 1.2x (~24 px): set pre-scale width so the scaled box
         * fills x=28..452 (424 px) cleanly without clipping scroll edges. */
        lv_obj_set_width(s_pl_name, 353);
        lv_obj_set_style_transform_scale_x(s_pl_name, 307, 0);
        lv_obj_set_style_transform_scale_y(s_pl_name, 307, 0);
        lv_obj_set_style_transform_pivot_x(s_pl_name, 0, 0);
        lv_obj_set_style_transform_pivot_y(s_pl_name, 0, 0);
        lv_obj_set_style_text_align(s_pl_name, LV_TEXT_ALIGN_CENTER, 0);
    } else {
        lv_obj_set_width(s_pl_name, s_media_w - TF_X(24));
        lv_obj_set_style_transform_scale_x(s_pl_name, 256, 0);
        lv_obj_set_style_transform_scale_y(s_pl_name, 256, 0);
        lv_obj_set_style_transform_pivot_x(s_pl_name, 0, 0);
        lv_obj_set_style_transform_pivot_y(s_pl_name, 0, 0);
    }
    lv_label_set_text(s_pl_name, disp);
    if (s_media_big && s_pl_pos) {
        char buf[48];
        if (s_pl_count > 0) {
            snprintf(buf, sizeof(buf), "第 %d / %d 首", s_pl_idx + 1, s_pl_count);
        } else {
            buf[0] = '\0';
        }
        lv_label_set_text(s_pl_pos, buf);
    }
    if (s_pl_prog) {
        int pct = (s_mp3_total > 0)
                      ? (int)((uint64_t)s_mp3_bytes * 100ULL / s_mp3_total)
                      : 0;
        if (pct > 100) pct = 100;
        lv_bar_set_value(s_pl_prog, pct, LV_ANIM_OFF);
        player_update_prog_knob(pct);
    }
    player_update_toggle();
    if (s_pl_vol) {
        int v = muse_settings_volume();
        lv_slider_set_value(s_pl_vol, v, LV_ANIM_OFF);
        player_update_vol_label(v);
    }
}

static void player_hide(void)
{
    if (!s_player) return;
    lv_obj_add_flag(s_player, LV_OBJ_FLAG_HIDDEN);
}

static void mp3_done_async(void *arg)
{
    mp3_done_t *done = arg;
    bool current = (done->gen == s_mp3_gen);
    bool next_started = false;
    /* A track that played to its end advances to the next one in
     * the same directory; a stop, a Muse interruption, or leaving
     * the tile ends playback instead. */
    if (current && done->finished && s_active) {
        next_started = mp3_next(1);
    }
    if (current && !next_started) {
        s_mp3_playing = false;
        mp3_hide_bar();
        player_hide();
    }
    free(done);
}

/* Generate up to out_cap resampled samples from the mono input.
 * Consumes input up to the read position, always keeping the last
 * sample as the interpolation anchor for the next call. */
static size_t mp3_resample(int16_t *in, size_t *mono_len, uint32_t *pos,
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
    /* Drop consumed input, but keep the last sample: the next output
     * position may sit past the buffer end (large step), and the
     * anchor must stay. */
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

static void mp3_task(void *arg)
{
    mp3_job_t *job = arg;
    uint32_t gen = job->gen;
    mp3_done_t *done = malloc(sizeof(*done));
    if (!done) {
        ESP_LOGE(TAG, "mp3 stopped: no completion memory");
        free(job);
        s_mp3_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    done->gen = gen;
    done->finished = false;

    FILE *f = fopen(job->path, "rb");
    uint8_t *inbuf = heap_caps_malloc(MP3_IN_BYTES,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *pcm = heap_caps_malloc(MINIMP3_MAX_SAMPLES_PER_FRAME *
                                        sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *in = heap_caps_malloc(MP3_MONO_CAP * sizeof(int16_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *out = heap_caps_malloc(MUSE_AUDIO_CHUNK * sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* The decoder state is ~7 KB and mp3dec_decode_frame keeps a
     * ~15.5 KB scratch struct on the stack: both stay off the task
     * stack, and the task stack is sized for the scratch. */
    mp3dec_t *dec = heap_caps_malloc(sizeof(mp3dec_t),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!f || !inbuf || !pcm || !in || !out || !dec) {
        ESP_LOGE(TAG, "mp3 open/alloc failed");
        goto cleanup;
    }
    {
        mp3dec_init(dec);
        size_t in_off = 0, in_len = 0;   /* valid bytes in inbuf from in_off */
        bool eof = false;
        size_t mono_len = 0;
        uint32_t resamp_pos = 0;         /* 16.16 */
        uint32_t step = 0;               /* set from the first frame's hz */
        size_t out_len = 0;
        bool stopped = false;
        const char *stop_reason = "user stop";
        bool eof_done = false;   /* input exhausted: a natural finish */
        while (!stopped) {
            if (s_mp3_stop) break;
            if (s_mp3_paused) {
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            /* Only actual Muse audio or an active microphone must preempt
             * local playback. UI status can transiently be THINKING while
             * the idle capture loop runs, which must not stop an MP3. */
            if (muse_state_mode(NULL) == MUSE_MODE_SPEAKING ||
                muse_voice_mic_live()) {
                stop_reason = "Muse audio/mic active";
                break;
            }
            if (in_len < 4096 && !eof) {
                if (in_len > 0) memmove(inbuf, inbuf + in_off, in_len);
                in_off = 0;
                size_t got = fread(inbuf + in_len, 1, MP3_IN_BYTES - in_len, f);
                s_mp3_bytes += (uint32_t)got;
                in_len += got;
                if (got == 0) eof = true;
            }
            if (in_len == 0) {
                eof_done = true;
                break;
            }
            mp3dec_frame_info_t info;
            int samples = mp3dec_decode_frame(dec, inbuf + in_off,
                                              (int)in_len, pcm, &info);
            in_off += (size_t)info.frame_bytes;
            in_len -= (size_t)info.frame_bytes;
            if (samples <= 0) {
                if (eof) {
                    eof_done = true;
                    break;
                }
                if (info.frame_bytes == 0) {
                    /* No frame found yet: wait for more data, or drop a
                     * byte if the buffer is full of junk. */
                    if (in_len >= MP3_IN_BYTES) {
                        in_off++;
                        in_len--;
                    } else {
                        vTaskDelay(pdMS_TO_TICKS(10));
                    }
                }
                continue;
            }
            if (step == 0) {
                if (info.hz <= 0) break;
                step = (uint32_t)(((uint64_t)info.hz << 16) / MUSE_AUDIO_RATE);
                s_mp3_hz = (uint32_t)info.hz;
                s_mp3_ch = info.channels;
                s_mp3_bitrate = (uint32_t)info.bitrate_kbps;
                ESP_LOGI(TAG, "mp3: %d Hz %d ch", info.hz, info.channels);
            }
            int ch = info.channels > 0 ? info.channels : 1;
            for (int i = 0; i < samples; i++) {
                if (mono_len >= MP3_MONO_CAP) break;
                int32_t v = (ch >= 2)
                    ? ((int32_t)pcm[2 * i] + (int32_t)pcm[2 * i + 1]) / 2
                    : pcm[i];
                in[mono_len++] = (int16_t)v;
            }
            while (!stopped) {
                size_t n = mp3_resample(in, &mono_len, &resamp_pos, step,
                                        out + out_len,
                                        MUSE_AUDIO_CHUNK - out_len);
                out_len += n;
                if (out_len < MUSE_AUDIO_CHUNK) break;
                esp_err_t err = muse_audio_write(out, MUSE_AUDIO_CHUNK);
                if (err != ESP_OK) {
                    stop_reason = "audio output failure";
                    ESP_LOGW(TAG, "mp3 audio write failed: %s", esp_err_to_name(err));
                    stopped = true;
                    break;
                }
                s_mp3_out += MUSE_AUDIO_CHUNK;
                out_len = 0;
                if (s_mp3_stop) {
                    stopped = true;
                    break;
                }
            }
        }
        /* Drain the tail: a few copies of the last sample give the
         * resampler the one-sample lookahead it needs to emit what
         * is left, then write the final partial chunk. */
        if (!s_mp3_stop && !stopped && mono_len > 0) {
            int16_t last = in[mono_len - 1];
            for (int i = 0; i < 4 && mono_len < MP3_MONO_CAP; i++)
                in[mono_len++] = last;
            while (1) {
                size_t n = mp3_resample(in, &mono_len, &resamp_pos, step,
                                        out + out_len,
                                        MUSE_AUDIO_CHUNK - out_len);
                out_len += n;
                if (out_len < MUSE_AUDIO_CHUNK) break;
                if (muse_audio_write(out, MUSE_AUDIO_CHUNK) != ESP_OK) {
                    stop_reason = "audio output failure while draining";
                    stopped = true;
                    break;
                }
                s_mp3_out += MUSE_AUDIO_CHUNK;
                out_len = 0;
            }
            if (out_len > 0) {
                if (muse_audio_write(out, out_len) == ESP_OK) {
                    s_mp3_out += (uint32_t)out_len;
                } else {
                    stop_reason = "audio output failure while draining";
                    stopped = true;
                }
            }
        }
        /* Only an exhausted input counts as a natural finish: a stop
         * or a Muse interruption must not auto-advance. */
        done->finished = eof_done && !s_mp3_stop && !stopped;
        if (!done->finished) {
            if (s_mp3_stop) stop_reason = "user stop";
            ESP_LOGI(TAG, "mp3 stopped: %s (%lu/%lu input bytes, %lu output samples)",
                     stop_reason, (unsigned long)s_mp3_bytes,
                     (unsigned long)s_mp3_total, (unsigned long)s_mp3_out);
        }
    }
cleanup:
    if (f) fclose(f);
    heap_caps_free(inbuf);
    heap_caps_free(pcm);
    heap_caps_free(in);
    heap_caps_free(out);
    heap_caps_free(dec);
    free(job);
    ESP_LOGI(TAG, "mp3 done: gen=%lu, stack free %u bytes",
             (unsigned long)gen,
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    lv_async_call(mp3_done_async, done);
    s_mp3_task = NULL;
    vTaskDelete(NULL);
}

static void mp3_stop_task(void)
{
    s_mp3_stop = true;
}

static void on_play_bar_click(lv_event_t *e)
{
    /* Tap the bar itself (not the stop button) to open the player. */
    if (lv_event_get_target(e) != s_play_bar) return;
    if (!s_mp3_playing) return;
    player_show();
}

static void on_play_stop_click(lv_event_t *e)
{
    (void)e;
    mp3_stop_task();
    mp3_hide_bar();
    player_hide();
}

/* ------------------------------------------------------------------ */
/* Player overlay controls                                             */
/* ------------------------------------------------------------------ */

static void on_player_toggle_click(lv_event_t *e)
{
    (void)e;
    if (!s_mp3_playing) return;
    s_mp3_paused = !s_mp3_paused;
    player_update_toggle();
}

static void on_player_prev_click(lv_event_t *e)
{
    (void)e;
    (void)mp3_next(-1);
}

static void on_player_next_click(lv_event_t *e)
{
    (void)e;
    (void)mp3_next(1);
}

static void on_player_back_click(lv_event_t *e)
{
    (void)e;
    player_hide();   /* playback continues; the mini bar stays */
}

static void on_player_stop_click(lv_event_t *e)
{
    (void)e;
    mp3_stop_task();
    mp3_hide_bar();
    player_hide();
}

/* One volume for the whole device (same as the Settings slider):
 * persist it and apply it now. */
static void player_set_volume(int v)
{
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    muse_settings_set_volume(v);
    muse_audio_set_volume(v);
    if (s_pl_vol) lv_slider_set_value(s_pl_vol, v, LV_ANIM_OFF);
    player_update_vol_label(v);
}

static void on_vol_slider(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    player_set_volume((int)lv_slider_get_value(sl));
}

static void on_vol_slider_press(lv_event_t *e)
{
    (void)e;
    s_vol_dragging = true;
}

static void on_vol_slider_release(lv_event_t *e)
{
    (void)e;
    s_vol_dragging = false;
}

static void on_vol_minus_click(lv_event_t *e)
{
    (void)e;
    player_set_volume(muse_settings_volume() - 10);
}

static void on_vol_plus_click(lv_event_t *e)
{
    (void)e;
    player_set_volume(muse_settings_volume() + 10);
}

/* ------------------------------------------------------------------ */
/* Playlist                                                            */
/* ------------------------------------------------------------------ */

static int mp3_name_cmp(const void *a, const void *b)
{
    return strcasecmp((const char *)a, (const char *)b);
}

/* (Re)scan the directory of `path` for .mp3 files, sorted like the
 * TF list; remember where the playing file sits in it. */
static void mp3_scan_playlist(const char *path, const char *name)
{
    s_pl_count = 0;
    s_pl_idx = -1;
    if (!s_pl_names) return;
    const char *slash = strrchr(path, '/');
    size_t dlen = slash ? (size_t)(slash - path) : 0;
    if (dlen == 0 || dlen >= sizeof(s_pl_dir)) return;
    memcpy(s_pl_dir, path, dlen);
    s_pl_dir[dlen] = '\0';
    DIR *d = opendir(s_pl_dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && s_pl_count < MP3_LIST_MAX) {
        if (!has_ext(e->d_name, ".mp3")) continue;
        char full[512];
        if (snprintf(full, sizeof(full), "%s/%s", s_pl_dir, e->d_name) >=
            (int)sizeof(full))
            continue;
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        snprintf(s_pl_names[s_pl_count], 256, "%s", e->d_name);
        s_pl_count++;
    }
    closedir(d);
    qsort(s_pl_names, s_pl_count, 256, mp3_name_cmp);
    for (int i = 0; i < s_pl_count; i++) {
        if (strcmp(s_pl_names[i], name) == 0) {
            s_pl_idx = i;
            break;
        }
    }
}

/* Start the track `delta` steps away in the playlist (wraps around). */
static bool mp3_next(int delta)
{
    if (s_pl_count <= 0 || s_pl_idx < 0) return false;
    int idx = s_pl_idx + delta;
    idx %= s_pl_count;
    if (idx < 0) idx += s_pl_count;
    char full[512];
    if (snprintf(full, sizeof(full), "%s/%s", s_pl_dir,
                 s_pl_names[idx]) >= (int)sizeof(full))
        return false;
    return mp3_start(full, s_pl_names[idx]);
}

static bool mp3_start(const char *path, const char *name)
{
    /* Don't start over Muse's actual audio or microphone capture. A passive
     * UI status such as THINKING is not a competing audio stream. */
    if (muse_state_mode(NULL) == MUSE_MODE_SPEAKING || muse_voice_mic_live()) {
        ESP_LOGW(TAG, "mp3 start rejected: Muse audio/mic active");
        return false;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        ESP_LOGW(TAG, "mp3 start rejected: not a regular file: %s", path);
        return false;
    }
    /* Stop any current playback first, and wait for its task to leave
     * the codec: two writers to muse_audio_write must never overlap. */
    mp3_stop_task();
    for (int i = 0; i < 100 && s_mp3_task; i++)
        vTaskDelay(pdMS_TO_TICKS(5));
    s_mp3_stop = false;
    s_mp3_paused = false;
    s_mp3_gen++;
    s_mp3_bytes = 0;
    s_mp3_total = (uint32_t)st.st_size;
    s_mp3_out = 0;
    s_mp3_hz = 0;
    s_mp3_ch = 0;
    s_mp3_bitrate = 0;
    snprintf(s_mp3_name, sizeof(s_mp3_name), "%s", name);
    mp3_scan_playlist(path, name);
    mp3_job_t *job = malloc(sizeof(*job));
    if (!job) {
        ESP_LOGE(TAG, "mp3 start rejected: no job memory");
        return false;
    }
    snprintf(job->path, sizeof(job->path), "%s", path);
    job->gen = s_mp3_gen;
    TaskHandle_t created = NULL;
    /* 32K stack: mp3dec_decode_frame keeps a ~15.5 KB scratch struct
     * on the stack, plus ~4 KB of synthesis locals below it. */
    if (xTaskCreateWithCaps(mp3_task, "tf_mp3", 32768, job, 5, &created,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        free(job);
        s_mp3_task = NULL;
        ESP_LOGE(TAG, "mp3 start rejected: task creation failed");
        return false;
    }
    s_mp3_task = created;
    s_mp3_playing = true;
    mp3_show_bar();
    player_show();
    return true;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void muse_tf_media_init(lv_obj_t *tile, lv_obj_t *list)
{
    lv_obj_update_layout(tile);
    s_media_w = lv_obj_get_width(tile);
    s_media_h = lv_obj_get_height(tile);
    lv_display_t *display = lv_display_get_default();
    if (display) {
        int display_w = lv_display_get_horizontal_resolution(display);
        int display_h = lv_display_get_vertical_resolution(display);
        if (display_w > s_media_w) s_media_w = display_w;
        if (display_h > s_media_h) s_media_h = display_h;
    }
    if (s_media_w < 320) s_media_w = 320;
    if (s_media_h < 240) s_media_h = 240;
    s_media_big = s_media_w >= 480 && s_media_h >= 480;
    s_list = list;

    /* Now-playing bar: hidden until a file plays. It takes the bottom
     * of the tile, and the list shrinks above it. */
    s_play_bar = lv_obj_create(tile);
    lv_obj_remove_style_all(s_play_bar);
    if (s_media_big) {
        lv_obj_set_pos(s_play_bar, 20, 392);
        lv_obj_set_size(s_play_bar, 440, 56);
        lv_obj_set_style_bg_color(s_play_bar, lv_color_hex(COL_CARD), 0);
        lv_obj_set_style_bg_opa(s_play_bar, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(s_play_bar, lv_color_hex(COL_BORDER), 0);
        lv_obj_set_style_border_width(s_play_bar, 1, 0);
        lv_obj_set_style_radius(s_play_bar, 12, 0);
        s_play_lbl = lv_label_create(s_play_bar);
        lv_obj_set_style_text_font(s_play_lbl, muse_tf_font(&lv_font_montserrat_16), 0);
        lv_obj_set_style_text_color(s_play_lbl, lv_color_hex(COL_TEXT), 0);
        lv_obj_set_pos(s_play_lbl, 14, 11);
        lv_obj_set_width(s_play_lbl, 336);
        lv_label_set_long_mode(s_play_lbl, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_remove_flag(s_play_lbl, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *stop = lv_button_create(s_play_bar);
        lv_obj_remove_style_all(stop);
        lv_obj_set_pos(stop, 360, 8);
        lv_obj_set_size(stop, 66, 28);
        lv_obj_set_style_bg_color(stop, lv_color_hex(COL_RED_BG), 0);
        lv_obj_set_style_bg_opa(stop, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(stop, lv_color_hex(COL_RED_BORDER), 0);
        lv_obj_set_style_border_width(stop, 1, 0);
        lv_obj_set_style_radius(stop, 14, 0);
        lv_obj_t *stop_lbl = lv_label_create(stop);
        lv_obj_set_style_text_font(stop_lbl, muse_tf_font(&lv_font_montserrat_14), 0);
        lv_obj_set_style_text_color(stop_lbl, lv_color_hex(COL_RED_FG), 0);
        lv_label_set_text(stop_lbl, "停止");
        lv_obj_center(stop_lbl);
        lv_obj_add_event_cb(stop, on_play_stop_click, LV_EVENT_CLICKED, NULL);

        s_play_prog = lv_bar_create(s_play_bar);
        lv_obj_set_pos(s_play_prog, 14, 43);
        lv_obj_set_size(s_play_prog, 412, 5);
        lv_obj_set_style_radius(s_play_prog, 3, LV_PART_MAIN);
        lv_obj_set_style_radius(s_play_prog, 3, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(s_play_prog, lv_color_hex(COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_play_prog, lv_color_hex(COL_ACCENT), LV_PART_INDICATOR);
    } else {
        lv_obj_set_pos(s_play_bar, TF_X(8), s_media_h - TF_Y(44));
        lv_obj_set_size(s_play_bar, TF_X(304), TF_Y(36));
        lv_obj_set_style_bg_color(s_play_bar, lv_color_hex(COL_PANEL), 0);
        lv_obj_set_style_bg_opa(s_play_bar, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(s_play_bar, 6, 0);
        s_play_lbl = media_label(s_play_bar, &lv_font_montserrat_14, COL_TEXT,
                                 8, 3);
        lv_obj_set_width(s_play_lbl, TF_X(216));
        lv_label_set_long_mode(s_play_lbl, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_t *stop = lv_button_create(s_play_bar);
        lv_obj_set_pos(stop, TF_X(232), TF_Y(3));
        lv_obj_set_size(stop, TF_X(64), TF_Y(20));
        lv_obj_set_style_bg_color(stop, lv_color_hex(0x7a2e2e), 0);
        lv_obj_set_style_radius(stop, 6, 0);
        lv_obj_t *stop_lbl = lv_label_create(stop);
        lv_obj_set_style_text_font(stop_lbl, muse_tf_font(&lv_font_montserrat_14),
                                   0);
        lv_obj_set_style_text_color(stop_lbl, lv_color_hex(COL_TEXT), 0);
        lv_label_set_text(stop_lbl, "停止");
        lv_obj_center(stop_lbl);
        lv_obj_add_event_cb(stop, on_play_stop_click, LV_EVENT_CLICKED, NULL);
        s_play_prog = lv_bar_create(s_play_bar);
        lv_obj_set_pos(s_play_prog, TF_X(8), TF_Y(24));
        lv_obj_set_size(s_play_prog, TF_X(288), TF_Y(8));
        lv_obj_set_style_bg_color(s_play_prog, lv_color_hex(COL_LINE),
                                  LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_play_prog, lv_color_hex(COL_ACCENT),
                                  LV_PART_INDICATOR);
    }
    lv_bar_set_range(s_play_prog, 0, 100);
    lv_bar_set_value(s_play_prog, 0, LV_ANIM_OFF);
    lv_obj_add_event_cb(s_play_bar, on_play_bar_click, LV_EVENT_CLICKED,
                        NULL);
    lv_obj_add_flag(s_play_bar, LV_OBJ_FLAG_HIDDEN);

    /* Image viewer overlay: full tile, black, above everything else. */
    s_view = lv_obj_create(tile);
    lv_obj_remove_style_all(s_view);
    lv_obj_set_pos(s_view, TF_X(0), TF_Y(0));
    lv_obj_set_size(s_view, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_view, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_view, LV_OPA_COVER, 0);
    s_view_img = lv_image_create(s_view);
    lv_obj_remove_flag(s_view_img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_view_img, LV_OBJ_FLAG_HIDDEN);
    s_view_msg = media_label(s_view, &lv_font_montserrat_14, COL_TEXT, 0, 0);
    lv_obj_set_width(s_view_msg, TF_X(280));
    lv_obj_set_style_text_align(s_view_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_view_msg, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_event_cb(s_view, on_view_click, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_view, LV_OBJ_FLAG_HIDDEN);

    /* Player overlay: full tile, above the list and the mini bar. */
    s_player = lv_obj_create(tile);
    lv_obj_remove_style_all(s_player);
    lv_obj_set_pos(s_player, 0, 0);
    lv_obj_set_size(s_player, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_player, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_player, LV_OPA_COVER, 0);

    if (s_media_big) {
        /* Top bar (y=24..62, clears top rounded corners). */
        lv_obj_t *back = lv_button_create(s_player);
        lv_obj_remove_style_all(back);
        lv_obj_set_pos(back, 32, 24);
        lv_obj_set_size(back, 92, 38);
        lv_obj_set_style_bg_color(back, lv_color_hex(COL_CARD), 0);
        lv_obj_set_style_bg_opa(back, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(back, lv_color_hex(COL_BORDER), 0);
        lv_obj_set_style_border_width(back, 1, 0);
        lv_obj_set_style_radius(back, 19, 0);
        lv_obj_t *back_lbl = lv_label_create(back);
        lv_obj_set_style_text_font(back_lbl, muse_tf_font(&lv_font_montserrat_16), 0);
        lv_obj_set_style_text_color(back_lbl, lv_color_hex(COL_TEXT), 0);
        lv_label_set_text(back_lbl, LV_SYMBOL_LEFT " 列表");
        lv_obj_center(back_lbl);
        lv_obj_add_event_cb(back, on_player_back_click, LV_EVENT_CLICKED, NULL);

        s_pl_pos = lv_label_create(s_player);
        lv_obj_set_style_text_font(s_pl_pos, muse_tf_font(&lv_font_montserrat_16), 0);
        lv_obj_set_style_text_color(s_pl_pos, lv_color_hex(COL_DIM), 0);
        lv_obj_set_pos(s_pl_pos, 140, 34);
        lv_obj_set_width(s_pl_pos, 200);
        lv_obj_set_style_text_align(s_pl_pos, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_remove_flag(s_pl_pos, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *pstop = lv_button_create(s_player);
        lv_obj_remove_style_all(pstop);
        lv_obj_set_pos(pstop, 360, 24);
        lv_obj_set_size(pstop, 88, 38);
        lv_obj_set_style_bg_color(pstop, lv_color_hex(COL_RED_BG), 0);
        lv_obj_set_style_bg_opa(pstop, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(pstop, lv_color_hex(COL_RED_BORDER), 0);
        lv_obj_set_style_border_width(pstop, 1, 0);
        lv_obj_set_style_radius(pstop, 19, 0);
        lv_obj_t *pstop_lbl = lv_label_create(pstop);
        lv_obj_set_style_text_font(pstop_lbl, muse_tf_font(&lv_font_montserrat_16), 0);
        lv_obj_set_style_text_color(pstop_lbl, lv_color_hex(COL_RED_FG), 0);
        lv_label_set_text(pstop_lbl, LV_SYMBOL_STOP " 停止");
        lv_obj_center(pstop_lbl);
        lv_obj_add_event_cb(pstop, on_player_stop_click, LV_EVENT_CLICKED, NULL);

        /* Center vinyl disc (cx=240, cy=138). */
        lv_obj_t *halo = lv_obj_create(s_player);
        lv_obj_remove_style_all(halo);
        lv_obj_set_pos(halo, 240 - 64, 138 - 64);
        lv_obj_set_size(halo, 128, 128);
        lv_obj_set_style_radius(halo, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(halo, lv_color_hex(0x10263e), 0);
        lv_obj_set_style_bg_opa(halo, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(halo, lv_color_hex(0x2a5c91), 0);
        lv_obj_set_style_border_width(halo, 2, 0);
        lv_obj_remove_flag(halo, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *disc = lv_obj_create(halo);
        lv_obj_remove_style_all(disc);
        lv_obj_set_size(disc, 112, 112);
        lv_obj_center(disc);
        lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(disc, lv_color_hex(0x0f1722), 0);
        lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(disc, lv_color_hex(0x324860), 0);
        lv_obj_set_style_border_width(disc, 1, 0);
        lv_obj_remove_flag(disc, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        static const int groove_d[3] = {96, 80, 64};
        for (int gi = 0; gi < 3; gi++) {
            lv_obj_t *gr = lv_obj_create(disc);
            lv_obj_remove_style_all(gr);
            lv_obj_set_size(gr, groove_d[gi], groove_d[gi]);
            lv_obj_center(gr);
            lv_obj_set_style_radius(gr, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_opa(gr, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_color(gr, lv_color_hex(0x223448), 0);
            lv_obj_set_style_border_width(gr, 1, 0);
            lv_obj_remove_flag(gr, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        }

        /* Rotating vinyl sheen arcs + outer cyan tracking arc. */
        s_pl_sheen1 = lv_arc_create(disc);
        lv_obj_remove_style_all(s_pl_sheen1);
        lv_obj_set_size(s_pl_sheen1, 96, 96);
        lv_obj_center(s_pl_sheen1);
        lv_arc_set_range(s_pl_sheen1, 0, 100);
        lv_arc_set_bg_angles(s_pl_sheen1, 0, 56);
        lv_arc_set_angles(s_pl_sheen1, 0, 56);
        lv_arc_set_value(s_pl_sheen1, 100);
        lv_arc_set_rotation(s_pl_sheen1, 0);
        lv_obj_set_style_arc_opa(s_pl_sheen1, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_arc_color(s_pl_sheen1, lv_color_hex(0x2e537a), LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(s_pl_sheen1, LV_OPA_70, LV_PART_INDICATOR);
        lv_obj_set_style_arc_width(s_pl_sheen1, 18, LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(s_pl_sheen1, true, LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(s_pl_sheen1, LV_OPA_TRANSP, LV_PART_KNOB);
        lv_obj_remove_flag(s_pl_sheen1, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        s_pl_sheen2 = lv_arc_create(disc);
        lv_obj_remove_style_all(s_pl_sheen2);
        lv_obj_set_size(s_pl_sheen2, 96, 96);
        lv_obj_center(s_pl_sheen2);
        lv_arc_set_range(s_pl_sheen2, 0, 100);
        lv_arc_set_bg_angles(s_pl_sheen2, 0, 56);
        lv_arc_set_angles(s_pl_sheen2, 0, 56);
        lv_arc_set_value(s_pl_sheen2, 100);
        lv_arc_set_rotation(s_pl_sheen2, 180);
        lv_obj_set_style_arc_opa(s_pl_sheen2, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_arc_color(s_pl_sheen2, lv_color_hex(0x2e537a), LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(s_pl_sheen2, LV_OPA_70, LV_PART_INDICATOR);
        lv_obj_set_style_arc_width(s_pl_sheen2, 18, LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(s_pl_sheen2, true, LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(s_pl_sheen2, LV_OPA_TRANSP, LV_PART_KNOB);
        lv_obj_remove_flag(s_pl_sheen2, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        s_pl_spin_ring = lv_arc_create(halo);
        lv_obj_remove_style_all(s_pl_spin_ring);
        lv_obj_set_size(s_pl_spin_ring, 128, 128);
        lv_obj_center(s_pl_spin_ring);
        lv_arc_set_range(s_pl_spin_ring, 0, 100);
        lv_arc_set_bg_angles(s_pl_spin_ring, 0, 72);
        lv_arc_set_angles(s_pl_spin_ring, 0, 72);
        lv_arc_set_value(s_pl_spin_ring, 100);
        lv_arc_set_rotation(s_pl_spin_ring, 0);
        lv_obj_set_style_arc_opa(s_pl_spin_ring, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_arc_color(s_pl_spin_ring, lv_color_hex(COL_CYAN), LV_PART_INDICATOR);
        lv_obj_set_style_arc_width(s_pl_spin_ring, 3, LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(s_pl_spin_ring, true, LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(s_pl_spin_ring, LV_OPA_TRANSP, LV_PART_KNOB);
        lv_obj_remove_flag(s_pl_spin_ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        if (!s_pl_spin_timer) {
            s_pl_spin_timer = lv_timer_create(player_spin_tick, 66, NULL);
        }

        s_pl_hub = lv_obj_create(disc);
        lv_obj_remove_style_all(s_pl_hub);
        lv_obj_set_size(s_pl_hub, 44, 44);
        lv_obj_center(s_pl_hub);
        lv_obj_set_style_radius(s_pl_hub, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_pl_hub, lv_color_hex(COL_ACCENT), 0);
        lv_obj_set_style_bg_opa(s_pl_hub, LV_OPA_COVER, 0);
        lv_obj_remove_flag(s_pl_hub, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *note = lv_label_create(s_pl_hub);
        lv_obj_set_style_text_font(note, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(note, lv_color_hex(COL_TEXT), 0);
        lv_label_set_text(note, LV_SYMBOL_AUDIO);
        lv_obj_center(note);

        /* Song title + format metadata. */
        s_pl_name = lv_label_create(s_player);
        lv_obj_set_style_text_font(s_pl_name, muse_tf_font(&lv_font_montserrat_20), 0);
        lv_obj_set_style_text_color(s_pl_name, lv_color_hex(COL_TEXT), 0);
        lv_obj_set_pos(s_pl_name, 28, 211);
        lv_obj_set_width(s_pl_name, 353);
        lv_obj_set_style_text_align(s_pl_name, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_remove_flag(s_pl_name, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(s_pl_name, LV_OBJ_FLAG_SCROLLABLE);
        lv_label_set_long_mode(s_pl_name, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);

        s_pl_sub = lv_label_create(s_player);
        lv_obj_set_style_text_font(s_pl_sub, muse_tf_font(&lv_font_montserrat_16), 0);
        lv_obj_set_style_text_color(s_pl_sub, lv_color_hex(COL_CYAN), 0);
        lv_obj_set_pos(s_pl_sub, 24, 246);
        lv_obj_set_width(s_pl_sub, 432);
        lv_obj_set_style_text_align(s_pl_sub, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_remove_flag(s_pl_sub, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        /* Progress bar + knob + elapsed/total times. */
        s_pl_prog = lv_bar_create(s_player);
        lv_obj_set_pos(s_pl_prog, 32, 286);
        lv_obj_set_size(s_pl_prog, 416, 10);
        lv_obj_set_style_radius(s_pl_prog, 5, LV_PART_MAIN);
        lv_obj_set_style_radius(s_pl_prog, 5, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(s_pl_prog, lv_color_hex(COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_pl_prog, lv_color_hex(COL_ACCENT), LV_PART_INDICATOR);
        lv_bar_set_range(s_pl_prog, 0, 100);
        lv_bar_set_value(s_pl_prog, 0, LV_ANIM_OFF);

        s_pl_prog_knob = lv_obj_create(s_player);
        lv_obj_remove_style_all(s_pl_prog_knob);
        lv_obj_set_size(s_pl_prog_knob, 14, 14);
        lv_obj_set_pos(s_pl_prog_knob, 32 - 7, 284);
        lv_obj_set_style_radius(s_pl_prog_knob, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_pl_prog_knob, lv_color_hex(COL_TEXT), 0);
        lv_obj_set_style_bg_opa(s_pl_prog_knob, LV_OPA_COVER, 0);
        lv_obj_remove_flag(s_pl_prog_knob, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        s_pl_el = lv_label_create(s_player);
        lv_obj_set_style_text_font(s_pl_el, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(s_pl_el, lv_color_hex(COL_DIM), 0);
        lv_obj_set_pos(s_pl_el, 32, 302);
        lv_obj_set_width(s_pl_el, 100);
        lv_obj_remove_flag(s_pl_el, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        s_pl_tot = lv_label_create(s_player);
        lv_obj_set_style_text_font(s_pl_tot, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(s_pl_tot, lv_color_hex(COL_DIM), 0);
        lv_obj_set_pos(s_pl_tot, 348, 302);
        lv_obj_set_width(s_pl_tot, 100);
        lv_obj_set_style_text_align(s_pl_tot, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_remove_flag(s_pl_tot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        /* Transport controls (cy=362). */
        lv_obj_t *prev = lv_button_create(s_player);
        lv_obj_remove_style_all(prev);
        lv_obj_set_pos(prev, 128 - 32, 362 - 32);
        lv_obj_set_size(prev, 64, 64);
        lv_obj_set_style_radius(prev, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(prev, lv_color_hex(COL_CARD), 0);
        lv_obj_set_style_bg_opa(prev, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(prev, lv_color_hex(COL_BORDER), 0);
        lv_obj_set_style_border_width(prev, 1, 0);
        lv_obj_t *prev_lbl = lv_label_create(prev);
        lv_obj_set_style_text_font(prev_lbl, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(prev_lbl, lv_color_hex(COL_TEXT), 0);
        lv_label_set_text(prev_lbl, LV_SYMBOL_PREV);
        lv_obj_center(prev_lbl);
        lv_obj_add_event_cb(prev, on_player_prev_click, LV_EVENT_CLICKED, NULL);

        lv_obj_t *play_halo = lv_obj_create(s_player);
        lv_obj_remove_style_all(play_halo);
        lv_obj_set_pos(play_halo, 240 - 42, 362 - 42);
        lv_obj_set_size(play_halo, 84, 84);
        lv_obj_set_style_radius(play_halo, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(play_halo, lv_color_hex(0x163e66), 0);
        lv_obj_set_style_bg_opa(play_halo, LV_OPA_COVER, 0);
        lv_obj_remove_flag(play_halo, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        s_pl_toggle = lv_button_create(s_player);
        lv_obj_remove_style_all(s_pl_toggle);
        lv_obj_set_pos(s_pl_toggle, 240 - 37, 362 - 37);
        lv_obj_set_size(s_pl_toggle, 74, 74);
        lv_obj_set_style_radius(s_pl_toggle, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_pl_toggle, lv_color_hex(COL_ACCENT), 0);
        lv_obj_set_style_bg_opa(s_pl_toggle, LV_OPA_COVER, 0);
        s_pl_toggle_lbl = lv_label_create(s_pl_toggle);
        lv_obj_set_style_text_font(s_pl_toggle_lbl, &lv_font_montserrat_28, 0);
        lv_obj_set_style_text_color(s_pl_toggle_lbl, lv_color_hex(COL_TEXT), 0);
        lv_label_set_text(s_pl_toggle_lbl, LV_SYMBOL_PAUSE);
        lv_obj_center(s_pl_toggle_lbl);
        lv_obj_add_event_cb(s_pl_toggle, on_player_toggle_click, LV_EVENT_CLICKED, NULL);

        lv_obj_t *next = lv_button_create(s_player);
        lv_obj_remove_style_all(next);
        lv_obj_set_pos(next, 352 - 32, 362 - 32);
        lv_obj_set_size(next, 64, 64);
        lv_obj_set_style_radius(next, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(next, lv_color_hex(COL_CARD), 0);
        lv_obj_set_style_bg_opa(next, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(next, lv_color_hex(COL_BORDER), 0);
        lv_obj_set_style_border_width(next, 1, 0);
        lv_obj_t *next_lbl = lv_label_create(next);
        lv_obj_set_style_text_font(next_lbl, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(next_lbl, lv_color_hex(COL_TEXT), 0);
        lv_label_set_text(next_lbl, LV_SYMBOL_NEXT);
        lv_obj_center(next_lbl);
        lv_obj_add_event_cb(next, on_player_next_click, LV_EVENT_CLICKED, NULL);

        /* Volume row (cy=430, clears bottom rounded corners and dots). */
        lv_obj_t *vminus = lv_button_create(s_player);
        lv_obj_remove_style_all(vminus);
        lv_obj_set_pos(vminus, 46, 413);
        lv_obj_set_size(vminus, 38, 34);
        lv_obj_set_style_radius(vminus, 17, 0);
        lv_obj_set_style_bg_color(vminus, lv_color_hex(COL_CARD), 0);
        lv_obj_set_style_bg_opa(vminus, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(vminus, lv_color_hex(COL_BORDER), 0);
        lv_obj_set_style_border_width(vminus, 1, 0);
        lv_obj_t *vm_lbl = lv_label_create(vminus);
        lv_obj_set_style_text_font(vm_lbl, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(vm_lbl, lv_color_hex(COL_TEXT), 0);
        lv_label_set_text(vm_lbl, LV_SYMBOL_MINUS);
        lv_obj_center(vm_lbl);
        lv_obj_add_event_cb(vminus, on_vol_minus_click, LV_EVENT_CLICKED, NULL);

        s_pl_vol = lv_slider_create(s_player);
        lv_obj_set_pos(s_pl_vol, 98, 426);
        lv_obj_set_size(s_pl_vol, 238, 8);
        lv_obj_set_style_bg_color(s_pl_vol, lv_color_hex(COL_BORDER), LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_pl_vol, lv_color_hex(COL_ACCENT), LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(s_pl_vol, lv_color_hex(COL_TEXT), LV_PART_KNOB);
        lv_obj_set_style_pad_all(s_pl_vol, 6, LV_PART_KNOB);
        lv_obj_set_ext_click_area(s_pl_vol, 10);
        lv_slider_set_range(s_pl_vol, 0, 100);
        lv_slider_set_value(s_pl_vol, muse_settings_volume(), LV_ANIM_OFF);
        lv_obj_add_event_cb(s_pl_vol, on_vol_slider, LV_EVENT_VALUE_CHANGED, NULL);
        lv_obj_add_event_cb(s_pl_vol, on_vol_slider_press, LV_EVENT_PRESSED, NULL);
        lv_obj_add_event_cb(s_pl_vol, on_vol_slider_release, LV_EVENT_RELEASED, NULL);

        lv_obj_t *vplus = lv_button_create(s_player);
        lv_obj_remove_style_all(vplus);
        lv_obj_set_pos(vplus, 350, 413);
        lv_obj_set_size(vplus, 38, 34);
        lv_obj_set_style_radius(vplus, 17, 0);
        lv_obj_set_style_bg_color(vplus, lv_color_hex(COL_CARD), 0);
        lv_obj_set_style_bg_opa(vplus, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(vplus, lv_color_hex(COL_BORDER), 0);
        lv_obj_set_style_border_width(vplus, 1, 0);
        lv_obj_t *vp_lbl = lv_label_create(vplus);
        lv_obj_set_style_text_font(vp_lbl, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(vp_lbl, lv_color_hex(COL_TEXT), 0);
        lv_label_set_text(vp_lbl, LV_SYMBOL_PLUS);
        lv_obj_center(vp_lbl);
        lv_obj_add_event_cb(vplus, on_vol_plus_click, LV_EVENT_CLICKED, NULL);

        s_pl_vol_lbl = lv_label_create(s_player);
        lv_obj_set_style_text_font(s_pl_vol_lbl, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(s_pl_vol_lbl, lv_color_hex(COL_DIM), 0);
        lv_obj_set_pos(s_pl_vol_lbl, 392, 421);
        lv_obj_set_width(s_pl_vol_lbl, 52);
        lv_obj_set_style_text_align(s_pl_vol_lbl, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_remove_flag(s_pl_vol_lbl, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    } else {
        /* Compact 320x240 reference layout. */
        s_pl_name = media_label(s_player, &lv_font_montserrat_20, COL_TEXT,
                                12, 8);
        lv_obj_set_width(s_pl_name, s_media_w - TF_X(24));
        lv_obj_add_flag(s_pl_name, LV_OBJ_FLAG_SCROLLABLE);
        lv_label_set_long_mode(s_pl_name, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
        s_pl_sub = media_label(s_player, &lv_font_montserrat_14, COL_DIM,
                               12, 40);
        lv_obj_set_width(s_pl_sub, s_media_w - TF_X(24));
        s_pl_prog = lv_bar_create(s_player);
        lv_obj_set_pos(s_pl_prog, TF_X(12), TF_Y(64));
        lv_obj_set_size(s_pl_prog, TF_X(296), TF_Y(10));
        lv_obj_set_style_bg_color(s_pl_prog, lv_color_hex(COL_LINE),
                                  LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_pl_prog, lv_color_hex(COL_ACCENT),
                                  LV_PART_INDICATOR);
        lv_bar_set_range(s_pl_prog, 0, 100);
        lv_bar_set_value(s_pl_prog, 0, LV_ANIM_OFF);
        s_pl_el = media_label(s_player, &lv_font_montserrat_14, COL_DIM, 12, 80);
        lv_obj_set_width(s_pl_el, TF_X(100));
        s_pl_tot = media_label(s_player, &lv_font_montserrat_14, COL_DIM, 208, 80);
        lv_obj_set_width(s_pl_tot, TF_X(100));
        lv_obj_set_style_transform_scale_x(s_pl_tot, 256, 0);
        lv_obj_set_style_transform_scale_y(s_pl_tot, 256, 0);
        lv_obj_set_style_text_align(s_pl_tot, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_t *prev = media_button(s_player, 12, 104, 88, 40, "上一首",
                                      &lv_font_montserrat_14, COL_PANEL);
        lv_obj_add_event_cb(prev, on_player_prev_click, LV_EVENT_CLICKED, NULL);
        s_pl_toggle = media_button(s_player, 116, 104, 88, 40, "暂停",
                                   &lv_font_montserrat_14, COL_ACCENT);
        s_pl_toggle_lbl = lv_obj_get_child(s_pl_toggle, 0);
        lv_obj_add_event_cb(s_pl_toggle, on_player_toggle_click,
                            LV_EVENT_CLICKED, NULL);
        lv_obj_t *next = media_button(s_player, 220, 104, 88, 40, "下一首",
                                      &lv_font_montserrat_14, COL_PANEL);
        lv_obj_add_event_cb(next, on_player_next_click, LV_EVENT_CLICKED, NULL);
        lv_obj_t *vminus = media_button(s_player, 12, 156, 40, 28, "-",
                                        &lv_font_montserrat_14, COL_PANEL);
        lv_obj_add_event_cb(vminus, on_vol_minus_click, LV_EVENT_CLICKED, NULL);
        s_pl_vol = lv_slider_create(s_player);
        lv_obj_set_pos(s_pl_vol, TF_X(60), TF_Y(158));
        lv_obj_set_size(s_pl_vol, TF_X(200), TF_Y(24));
        lv_obj_set_style_bg_color(s_pl_vol, lv_color_hex(COL_LINE),
                                  LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_pl_vol, lv_color_hex(COL_ACCENT),
                                  LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(s_pl_vol, lv_color_hex(COL_TEXT),
                                  LV_PART_KNOB);
        lv_slider_set_range(s_pl_vol, 0, 100);
        lv_slider_set_value(s_pl_vol, muse_settings_volume(), LV_ANIM_OFF);
        lv_obj_add_event_cb(s_pl_vol, on_vol_slider, LV_EVENT_VALUE_CHANGED,
                            NULL);
        lv_obj_add_event_cb(s_pl_vol, on_vol_slider_press, LV_EVENT_PRESSED,
                            NULL);
        lv_obj_add_event_cb(s_pl_vol, on_vol_slider_release, LV_EVENT_RELEASED,
                            NULL);
        lv_obj_t *vplus = media_button(s_player, 268, 156, 40, 28, "+",
                                       &lv_font_montserrat_14, COL_PANEL);
        lv_obj_add_event_cb(vplus, on_vol_plus_click, LV_EVENT_CLICKED, NULL);
        s_pl_vol_lbl = media_label(s_player, &lv_font_montserrat_14, COL_DIM,
                                   12, 188);
        lv_obj_set_width(s_pl_vol_lbl, TF_X(296));
        lv_obj_set_style_text_align(s_pl_vol_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_t *back = media_button(s_player, 12, 212, 140, 24, "返回列表",
                                      &lv_font_montserrat_14, COL_PANEL);
        lv_obj_add_event_cb(back, on_player_back_click, LV_EVENT_CLICKED, NULL);
        lv_obj_t *pstop = media_button(s_player, 168, 212, 140, 24, "停止",
                                       &lv_font_montserrat_14, 0x7a2e2e);
        lv_obj_add_event_cb(pstop, on_player_stop_click, LV_EVENT_CLICKED, NULL);
    }
    lv_obj_add_flag(s_player, LV_OBJ_FLAG_HIDDEN);

    /* Playlist names (16 KB PSRAM); without it, prev/next just
     * does nothing. */
    s_pl_names = heap_caps_malloc(MP3_LIST_MAX * 256,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

bool muse_tf_media_open(const char *path)
{
    const char *base = strrchr(path, '/');
    const char *name = base ? base + 1 : path;
    if (has_ext(path, ".jpg") || has_ext(path, ".jpeg")) {
        return jpeg_open(path);
    }
    if (has_ext(path, ".png")) {
        return png_open(path);
    }
    if (has_ext(path, ".mp3")) {
        if (mp3_start(path, name)) return true;
        /* Already playing this file? Tapping its row stops it. */
        if (s_mp3_playing && strcmp(s_mp3_name, name) == 0) {
            mp3_stop_task();
            mp3_hide_bar();
            player_hide();
            return true;
        }
        return false;
    }
    return false;
}

void muse_tf_media_stop(void)
{
    mp3_stop_task();
    mp3_hide_bar();
    player_hide();
    media_close_viewer();
}

void muse_tf_media_tick(void)
{
    if (!s_active) return;
    if (!s_mp3_playing || !s_play_bar) return;
    char buf[192];
    char disp_name[MP3_NAME_MAX];
    muse_tf_sanitize_name(disp_name, sizeof(disp_name), s_mp3_name);
    unsigned el = s_mp3_out / MUSE_AUDIO_RATE;
    snprintf(buf, sizeof(buf), "%s %u:%02u | %s",
             s_mp3_paused ? "已暂停" : "播放中", el / 60, el % 60, disp_name);
    lv_label_set_text(s_play_lbl, buf);
    int pct = 0;
    if (s_mp3_total > 0) {
        pct = (int)((uint64_t)s_mp3_bytes * 100ULL / s_mp3_total);
        if (pct > 100) pct = 100;
        lv_bar_set_value(s_play_prog, pct, LV_ANIM_OFF);
    }
    if (!s_player || lv_obj_has_flag(s_player, LV_OBJ_FLAG_HIDDEN)) return;
    /* Player overlay: track index, format metadata, times, progress, toggle. */
    if (s_media_big) {
        if (s_pl_pos) {
            if (s_pl_count > 0) {
                snprintf(buf, sizeof(buf), "第 %d / %d 首", s_pl_idx + 1, s_pl_count);
            } else {
                buf[0] = '\0';
            }
            lv_label_set_text(s_pl_pos, buf);
        }
        if (s_mp3_hz > 0 && s_mp3_bitrate > 0) {
            if (s_mp3_hz % 1000 == 0) {
                snprintf(buf, sizeof(buf), "%lu kHz | %s | %lu kbps",
                         (unsigned long)(s_mp3_hz / 1000),
                         s_mp3_ch >= 2 ? "立体声" : "单声道",
                         (unsigned long)s_mp3_bitrate);
            } else {
                snprintf(buf, sizeof(buf), "%lu.%lu kHz | %s | %lu kbps",
                         (unsigned long)(s_mp3_hz / 1000),
                         (unsigned long)((s_mp3_hz % 1000) / 100),
                         s_mp3_ch >= 2 ? "立体声" : "单声道",
                         (unsigned long)s_mp3_bitrate);
            }
        } else if (s_mp3_hz > 0) {
            if (s_mp3_hz % 1000 == 0) {
                snprintf(buf, sizeof(buf), "%lu kHz | %s",
                         (unsigned long)(s_mp3_hz / 1000),
                         s_mp3_ch >= 2 ? "立体声" : "单声道");
            } else {
                snprintf(buf, sizeof(buf), "%lu.%lu kHz | %s",
                         (unsigned long)(s_mp3_hz / 1000),
                         (unsigned long)((s_mp3_hz % 1000) / 100),
                         s_mp3_ch >= 2 ? "立体声" : "单声道");
            }
        } else {
            snprintf(buf, sizeof(buf), s_mp3_paused ? "已暂停" : "正在加载...");
        }
    } else if (s_pl_count > 0 && s_mp3_hz > 0) {
        snprintf(buf, sizeof(buf), "第 %d/%d 首 | %lu Hz %s",
                 s_pl_idx + 1, s_pl_count, (unsigned long)s_mp3_hz,
                 s_mp3_ch >= 2 ? "立体声" : "单声道");
    } else if (s_pl_count > 0) {
        snprintf(buf, sizeof(buf), "第 %d/%d 首", s_pl_idx + 1, s_pl_count);
    } else if (s_mp3_hz > 0) {
        snprintf(buf, sizeof(buf), "%lu Hz %s", (unsigned long)s_mp3_hz,
                 s_mp3_ch >= 2 ? "立体声" : "单声道");
    } else {
        buf[0] = '\0';
    }
    lv_label_set_text(s_pl_sub, buf);
    snprintf(buf, sizeof(buf), s_media_big ? "%02u:%02u" : "%u:%02u", el / 60, el % 60);
    lv_label_set_text(s_pl_el, buf);
    /* Total time is an estimate from file size / first-frame bitrate
     * (VBR files drift); "--:--" until the first frame decodes. */
    if (s_mp3_bitrate > 0 && s_mp3_total > 0) {
        unsigned tot = (unsigned)((uint64_t)s_mp3_total * 8 /
                                  ((uint64_t)s_mp3_bitrate * 1000));
        snprintf(buf, sizeof(buf), s_media_big ? "%02u:%02u" : "%u:%02u", tot / 60, tot % 60);
    } else {
        snprintf(buf, sizeof(buf), "--:--");
    }
    lv_label_set_text(s_pl_tot, buf);
    lv_bar_set_value(s_pl_prog, pct, LV_ANIM_OFF);
    player_update_prog_knob(pct);
    player_update_toggle();
    /* Keep the slider in step with the system volume, unless the
     * user is dragging it right now. */
    if (!s_vol_dragging && s_pl_vol) {
        int v = muse_settings_volume();
        if ((int)lv_slider_get_value(s_pl_vol) != v)
            lv_slider_set_value(s_pl_vol, v, LV_ANIM_OFF);
        player_update_vol_label(v);
    }
}

/* The TF page marks itself active through muse_tf_set_active; the
 * media module follows the tile instead of tracking it separately. */
void muse_tf_media_set_active(bool active)
{
    s_active = active;
    if (!active) muse_tf_media_stop();
}

bool muse_tf_media_is_busy(void)
{
    return s_mp3_playing || s_view_open;
}
