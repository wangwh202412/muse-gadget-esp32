#pragma once
/* Cyber Aquarium page (CONFIG_MUSE_AQUARIUM_PAGE): 480x480 LVGL 9 port of
 * 6xdax/holocubic-cyber-aquarium (GPL-3.0) rendered at crisp 2x integer scale
 * with 13 pixel fish species, full ecology cycle, reef & swaying corals,
 * 3 benthic critters, tap/shake feeding, touch fish picker, and NVS saves. */
#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void muse_aquarium_build(lv_obj_t *tile);

/* Starts/pauses the 25 fps animation timer and optional QMI8658 polling. */
void muse_aquarium_set_active(bool active);

/* Optional board hook (implemented on Waveshare 2.16 using QMI8658).
 * Returns true if a fresh sample in mg (1000 = 1 g) was written. */
bool muse_board_aq_motion(bool enable, int16_t *x, int16_t *y, int16_t *z);

#ifdef __cplusplus
}
#endif
