#pragma once
/* Antigravity account usage & quota page (CONFIG_MUSE_AGY_PAGE):
 * 480x480 AMOLED dashboard placed after Komari showing Google AI Pro
 * credits balance, today's token usage, and per-model 5h/weekly quotas
 * fetched via HTTPS/HTTP JSON from a user-hosted VPS/LAN relay. */
#include <stdbool.h>
#include <stddef.h>

#include "lvgl.h"

#define MUSE_AGY_URL_MAX   192
#define MUSE_AGY_TOKEN_MAX 128

void muse_agy_build(lv_obj_t *tile);
void muse_agy_set_active(bool active);

const char *muse_agy_url(void);
void muse_agy_set_url(const char *url);

bool muse_agy_token_set(void);
void muse_agy_token(char *out, size_t cap);
void muse_agy_set_token(const char *token);

void muse_agy_refresh(void);
void muse_agy_status(char *out, size_t cap);
