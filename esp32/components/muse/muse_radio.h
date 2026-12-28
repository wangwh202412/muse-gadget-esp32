#pragma once
/* Internet radio page (CONFIG_MUSE_RADIO_PAGE): yoRadio-inspired 480x480
 * bedside radio tile supporting HTTP/HTTPS MP3 live streams (with ICY
 * StreamTitle metadata, 256 KB PSRAM ring buffer, automatic reconnect,
 * real-time 20-band tricolor VU meter, and optional TF card custom stations
 * from /sdcard/radio.txt or /sdcard/radio.m3u). */
#include <stdbool.h>

#include "lvgl.h"

void muse_radio_build(lv_obj_t *tile);

/* Called from muse_ui when the Radio tile becomes active/inactive. */
void muse_radio_set_active(bool active);

/* Stop playback cleanly (e.g. when leaving the tile). */
void muse_radio_stop(void);

/* True while connecting, buffering, playing, or paused on the Radio tile
 * so the 30 s idle close does not interrupt listening. */
bool muse_radio_is_busy(void);
