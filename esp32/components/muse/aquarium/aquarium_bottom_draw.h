#pragma once
/* Ported from 6xdax/holocubic-cyber-aquarium (GPL-3.0) to LVGL 9. */
#include "aquarium_model.h"
#include "lvgl.h"

namespace aquarium
{
void drawBottomDweller(lv_layer_t *layer, const lv_area_t &bounds, BottomSpecies species,
                       bool faces_right, bool moving, uint32_t scene_ms);
}
