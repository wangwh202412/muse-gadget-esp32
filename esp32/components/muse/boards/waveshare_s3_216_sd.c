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

/* Waveshare ESP32-S3-Touch-AMOLED-2.16 TF slot. Pins follow the vendor BSP:
 * SDMMC 1-bit CMD=GPIO1, CLK=GPIO2, D0=GPIO3. The vendor schematic/wiki also
 * lists SDCS=GPIO41; the BSP's SDMMC mount config leaves CS unassigned. */

#include "lichuang_sd.h"

#include "bsp/esp32_s3_touch_amoled_2_16.h"
#include "driver/sdmmc_host.h"
#include "driver/sdmmc_types.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <sys/stat.h>
#include <sys/statvfs.h>

static const char *TAG = "waveshare_216_sd";
static sdmmc_card_t *s_card;
static bool s_started;
static lichuang_sd_state_t s_state = LICHUANG_SD_NONE;
/* FatFS passes ordinary file buffers to SDMMC. They are frequently in PSRAM,
 * which this host cannot DMA from, so IDF otherwise allocates a temporary
 * internal DMA buffer for every read. Reserve a small reusable buffer while
 * internal RAM is still contiguous; this keeps MP3 streaming reliable after
 * Wi-Fi/LVGL have fragmented the DMA heap. */
static void *s_dma_buf;
static volatile bool s_format_once;
static volatile bool s_formatting;

static esp_err_t mount_card(bool fmt)
{
    if (s_card) return ESP_OK;
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = BSP_SD_CLK;
    slot.cmd = BSP_SD_CMD;
    slot.d0 = BSP_SD_D0;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    if (!s_dma_buf) {
        s_dma_buf = heap_caps_malloc(512, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (!s_dma_buf) {
            ESP_LOGE(TAG, "no DMA buffer for TF card");
            return ESP_ERR_NO_MEM;
        }
    }
    host.dma_aligned_buffer = s_dma_buf;
    const esp_vfs_fat_sdmmc_mount_config_t cfg = {
        .format_if_mount_failed = fmt,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024,
    };
    esp_err_t err = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &cfg, &s_card);
    if (err != ESP_OK) {
        s_card = NULL;
        return err;
    }
    ESP_LOGI(TAG, "using %u-byte reusable SD DMA buffer", 512U);
    ESP_LOGI(TAG, "TF card mounted at /sdcard (%llu MB)",
             (unsigned long long)(s_card->csd.capacity / (1024 * 1024)));
    return ESP_OK;
}

esp_err_t lichuang_sd_mount(void) { return mount_card(false); }
lichuang_sd_state_t lichuang_sd_state(void) { return s_state; }
bool lichuang_sd_formatting(void) { return s_formatting; }
void lichuang_sd_request_format(void) { s_format_once = true; }
bool lichuang_sd_mounted(void) { return s_card != NULL; }

bool lichuang_sd_space(uint64_t *free_bytes, uint64_t *total_bytes)
{
    struct statvfs st;
    if (!s_card || statvfs("/sdcard", &st) != 0) return false;
    if (free_bytes) *free_bytes = (uint64_t)st.f_bavail * st.f_frsize;
    if (total_bytes) *total_bytes = (uint64_t)st.f_blocks * st.f_frsize;
    return true;
}

static void sd_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (!s_card) {
            s_formatting = s_format_once;
            bool fmt = s_format_once;
            s_format_once = false;
            esp_err_t err = mount_card(fmt);
            s_formatting = false;
            s_state = err == ESP_OK ? LICHUANG_SD_MOUNTED :
                      (err == ESP_ERR_NOT_FOUND ? LICHUANG_SD_NONE : LICHUANG_SD_UNREADABLE);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        struct stat st;
        if (stat("/sdcard", &st) != 0) {
            esp_vfs_fat_sdcard_unmount("/sdcard", s_card);
            s_card = NULL;
            s_state = LICHUANG_SD_NONE;
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

void lichuang_sd_start(void)
{
    if (s_started) return;
    s_started = true;
    if (xTaskCreateWithCaps(sd_task, "waveshare_216_sd", 8192, NULL, 2, NULL,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_started = false;
        ESP_LOGE(TAG, "failed to start TF mount monitor");
    }
}
