/* Cyber Aquarium page (CONFIG_MUSE_AQUARIUM_PAGE):
 * 480x480 LVGL 9 port of 6xdax/holocubic-cyber-aquarium (GPL-3.0).
 *
 * Key adaptations for Waveshare ESP32-S3-Touch-AMOLED-2.16:
 *  - Exact 2x integer scale (240x240 logical -> 480x480 panel).
 *  - Pure LVGL 9 queued draw primitives (0 canvas RAM, exact z-order).
 *  - Lossless 2D rect-packed reef & foreground rocks (~3.9 KB Flash, 0 PSRAM).
 *  - Reuses shared muse_font_cjk_noto_16 (no duplicate picker font).
 *  - Touch feed + touch fish picker/reset + QMI8658 shake-to-feed.
 *  - Single lv_timer (~25 fps) paused whenever leaving the tile; 0 extra tasks.
 *  - Ecology state persisted in ESP-IDF NVS ("aquarium"/"fish").
 */
#include "muse_aquarium.h"

#include "aquarium/aquarium_bottom_draw.h"
#include "aquarium/aquarium_model.h"
#include "aquarium/aquarium_reef_rects.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "esp_attr.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nvs.h"

LV_FONT_DECLARE(muse_font_cjk_noto_16);
LV_FONT_DECLARE(muse_font_cjk_extra_16);

static const lv_font_t *aq_font(void)
{
    static lv_font_t s_cjk;
    static lv_font_t s_latin;
    static bool s_ready;
    if (!s_ready) {
        s_cjk = muse_font_cjk_noto_16;
        s_cjk.fallback = &muse_font_cjk_extra_16;
        s_latin = lv_font_montserrat_16;
        s_latin.fallback = &s_cjk;
        s_ready = true;
    }
    return &s_latin;
}

extern "C" __attribute__((weak)) bool muse_board_aq_motion(bool enable, int16_t *x, int16_t *y, int16_t *z)
{
    (void)enable;
    (void)x;
    (void)y;
    (void)z;
    return false;
}

namespace
{
constexpr int SC = 2; /* 240x240 logical -> 480x480 screen */
constexpr int SPRITE_W = 15;
constexpr int SPRITE_H = 9;
constexpr unsigned SPECIES_COUNT = static_cast<unsigned>(aquarium::Species::Count);
constexpr uint32_t FRAME_MS = 40;
constexpr uint32_t SAVE_INTERVAL_MS = 120000;
constexpr uint32_t FEED_TOAST_MS = 1200;

const char fish_sprites[SPECIES_COUNT][SPRITE_H][SPRITE_W + 1] = {
    {
        "       fff     ",
        "      fbddff   ",
        "f   fbddddddf  ",
        "ff fbbddddwdff ",
        "fffbdddllldeddf",
        "ff fbbdddddddf ",
        "f   fbdddddf   ",
        "      fffff    ",
        "               ",
    },
    {
        "      ffff     ",
        "    fbbdddf    ",
        "f  fbdllllbdf  ",
        "fffbdddddddwdff",
        "fffbddldddddedf",
        "fffbddlllllddbf",
        "f  fbbbbddddbf ",
        "    fffffbbf   ",
        "      f  f     ",
    },
    {
        "       ff      ",
        "      fdf      ",
        "     fddff     ",
        "f   fbbdddf    ",
        "ff fbdldddddff ",
        "fffbdlbdldwddff",
        "ff fbdlddddedf ",
        "f   fbbdddfff  ",
        "     ff  ff    ",
    },
    {
        "      fffff    ",
        "     fbllddff  ",
        "a   fddldddddf ",
        "aaafbddldddwddf",
        "aaabddddddddedf",
        "aaafbbdddddddf ",
        "a    fbbdddf   ",
        "       ffff    ",
        "               ",
    },
    {
        "      ffffff   ",
        "    fflllddff  ",
        "a  fdllddaaadd ",
        "aafdddddadaawdf",
        "aaabddddddddedf",
        "aafbbddddddddf ",
        "a  fbbddbddf   ",
        "    ffbbbff    ",
        "      fff      ",
    },
    {
        "      ffffff   ",
        "    fbbbbbddf  ",
        "a  fbbdddddddf ",
        "aafbbdddbbdddff",
        "aaabdddbbbddwed",
        "aafbbddddbdddf ",
        "a  fbbddddddf  ",
        "    ffbbdfff   ",
        "      ffff     ",
    },
    {
        "          a    ",
        "         af    ",
        "        afd    ",
        "aa   affdddfff ",
        "aaafabddlllldwf",
        "aaafabddllllled",
        "aa   fbbddddf  ",
        "      fff      ",
        "               ",
    },
    {
        "      ffff     ",
        "    ffllllff   ",
        "f   fdldddddf  ",
        "ffaaddddddwdfff",
        "fffadddddddedd ",
        "ffaabddddddddf ",
        "f   fbbdddbff  ",
        "      ffffa    ",
        "         f     ",
    },
    {
        "       faaff   ",
        "     fddbdff   ",
        "a   fdbldbddf  ",
        "aaafdbldbddwed ",
        "aaabdbddbddedf ",
        "aaafdbddbddddf ",
        "a   fbbdbbbff  ",
        "     faaff     ",
        "               ",
    },
    {
        "     ffffff    ",
        "    fllllldfff ",
        "a   fbddddddddf",
        "aafabddddddwddf",
        "aafabddddddedd ",
        "aafabbbddddddf ",
        "a    fbbbbfff  ",
        "       fff     ",
        "               ",
    },
    {
        "       fffff   ",
        "     fdbllbff  ",
        "a   fdllbdlldf ",
        "aafadlddbdwdff ",
        "afbdlldbddeddf ",
        "aafadldbdlldbf ",
        "a   fdbdllbff  ",
        "      fffbff   ",
        "               ",
    },
    {
        "   ffffff      ",
        "  fdlldddddf   ",
        "aflldldlddldfff",
        "aadlldlddldlwdd",
        "aadbbddldddedda",
        "afbbllldlldldda",
        "  fbbfffffbbf  ",
        "     ffff  fa  ",
        "               ",
    },
    {
        "       fffff   ",
        "     bfllllff  ",
        "a   fdbdldbbdf ",
        "aafdbldlddbwdf ",
        "aaabdldldddedf ",
        "aafdbdldldddff ",
        "a  fbdlddddf   ",
        "    ffbddff    ",
        "      ffff     ",
    },
};

struct FishPalette
{
    uint32_t fin;
    uint32_t shadow;
    uint32_t body;
    uint32_t light;
    uint32_t accent;
};

const FishPalette fish_palettes[SPECIES_COUNT] = {
    {0x197496, 0x147b8d, 0x1bbed3, 0x88f5e8, 0},
    {0x965025, 0xad6538, 0xf0a44f, 0xffdc93, 0},
    {0x574c9f, 0x7857aa, 0xac7ae1, 0xe5b4fa, 0},
    {0x1930a4, 0x234bbb, 0x367dfe, 0x6cc5ff, 0xffdb38},
    {0xd39b14, 0xd69a18, 0xf8d236, 0xffed80, 0xe97a1e},
    {0x153789, 0x142242, 0x3165ee, 0x89adff, 0xffdf35},
    {0xe07559, 0xf05b48, 0xefbbb0, 0xfff1e5, 0xf83943},
    {0xb82237, 0xb82a42, 0xf24048, 0xff8d79, 0xff654b},
    {0x268a58, 0x16493e, 0x4ad477, 0xb9f992, 0xe96848},
    {0xad329b, 0x871978, 0xee4cbd, 0xff9be9, 0x9b54e4},
    {0x728497, 0x23313f, 0x3c4c5b, 0xecf7f8, 0x98adbc},
    {0x65768d, 0x77869c, 0xa6b9ca, 0xe3f4f3, 0x9faab6},
    {0xa0aaa7, 0x2e3741, 0xe8eedb, 0xf9fff3, 0xf3b847},
};

struct FishAnim
{
    aquarium::FishLife life = aquarium::FishLife::Empty;
    float age = 0.0f;
    float side = 1.0f;
    float pitch = 0.0f;

    void update(const aquarium::Fish &f, uint32_t dt_ms)
    {
        if (f.life == aquarium::FishLife::Empty) {
            life = aquarium::FishLife::Empty;
            return;
        }
        bool is_new = (life == aquarium::FishLife::Empty) ||
                      (f.life == aquarium::FishLife::Alive &&
                       (life == aquarium::FishLife::Dying || f.age_seconds < age));
        float tgt_side = (f.life == aquarium::FishLife::Alive) ? (f.steering_right ? 1.0f : -1.0f)
                                                               : (side < 0.0f ? -1.0f : 1.0f);
        float tgt_pitch = 0.0f;
        if (f.life == aquarium::FishLife::Alive) {
            float horiz = std::abs(f.vx);
            float spd = horiz + std::abs(f.vy);
            if (spd > 0.01f) {
                float deg = std::atan2(f.vy, horiz) * 57.2957795f;
                tgt_pitch = std::max(-38.0f, std::min(38.0f, deg)) * std::min(1.0f, spd / 8.0f);
            }
        }
        if (is_new) {
            side = tgt_side;
            pitch = tgt_pitch;
        } else {
            float ds = dt_ms * (2.0f / 600.0f);
            side = (side < tgt_side) ? std::min(tgt_side, side + ds) : std::max(tgt_side, side - ds);
            float dp = dt_ms * 0.14f;
            pitch = (pitch < tgt_pitch) ? std::min(tgt_pitch, pitch + dp) : std::max(tgt_pitch, pitch - dp);
        }
        life = f.life;
        age = f.age_seconds;
    }

    int widthPercent() const
    {
        float s = std::abs(side);
        float e = s * s * (3.0f - 2.0f * s);
        return static_cast<int>(35.0f + 65.0f * e);
    }

    bool facingRight(bool fallback) const
    {
        return (life == aquarium::FishLife::Empty) ? fallback : (side >= 0.0f);
    }
};

EXT_RAM_BSS_ATTR static aquarium::Tank s_tank;
EXT_RAM_BSS_ATTR static FishAnim s_anim[aquarium::fish_capacity];
static aquarium::ShakeDetector s_shake;

static lv_obj_t *s_tile;
static lv_obj_t *s_viewport;
static lv_obj_t *s_badge_lbl;
static lv_obj_t *s_toast_lbl;
static lv_obj_t *s_picker;
static lv_obj_t *s_picker_name;
static lv_obj_t *s_picker_count;
static lv_obj_t *s_picker_add_lbl;
static lv_timer_t *s_timer;

static bool s_active;
static bool s_inited;
static bool s_picker_open;
static aquarium::Species s_sel = aquarium::Species::NeonTetra;
static uint32_t s_last_ms;
static uint32_t s_scene_ms;
static uint32_t s_last_save_ms;
static uint32_t s_bubble_seed;
static uint32_t s_toast_until_ms;
static int s_last_pop = -1;

static uint32_t now_ms(void)
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000LL);
}

static uint32_t fish_color(char pixel, const FishPalette &p)
{
    switch (pixel) {
    case 'f': return p.fin;
    case 'b': return p.shadow;
    case 'l': return p.light;
    case 'a': return p.accent;
    case 'e': return 0x080e17;
    case 'w': return 0xf5fffb;
    default:  return p.body;
    }
}

static inline void draw_px_rect(lv_layer_t *layer, lv_draw_rect_dsc_t &brush,
                                uint32_t color, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    const lv_area_t r = {x, y, x + w - 1, y + h - 1};
    if (r.x2 < layer->_clip_area.x1 || r.x1 > layer->_clip_area.x2 ||
        r.y2 < layer->_clip_area.y1 || r.y1 > layer->_clip_area.y2) {
        return;
    }
    brush.bg_color = lv_color_hex(color);
    lv_draw_rect(layer, &brush, &r);
}

static inline void draw_block(lv_layer_t *layer, lv_draw_rect_dsc_t &brush,
                              const lv_area_t &area, uint32_t color,
                              int lx, int ly, int lw, int lh)
{
    draw_px_rect(layer, brush, color,
                 area.x1 + lx * SC, area.y1 + ly * SC, lw * SC, lh * SC);
}

static void draw_packed_rects(lv_layer_t *layer, lv_draw_rect_dsc_t &brush,
                              const lv_area_t &area, int ox, int oy,
                              const uint32_t *pal, const aq_rect_t *rects, size_t n)
{
    brush.radius = 0;
    brush.bg_opa = LV_OPA_COVER;
    const int bx = area.x1 + ox * SC;
    const int by = area.y1 + oy * SC;
    for (size_t i = 0; i < n; ++i) {
        const aq_rect_t &q = rects[i];
        int x1 = bx + q.x * SC;
        int y1 = by + q.y * SC;
        int x2 = x1 + q.w * SC - 1;
        int y2 = y1 + q.h * SC - 1;
        if (x2 < layer->_clip_area.x1 || x1 > layer->_clip_area.x2 ||
            y2 < layer->_clip_area.y1 || y1 > layer->_clip_area.y2) {
            continue;
        }
        const lv_area_t r = {x1, y1, x2, y2};
        brush.bg_color = lv_color_hex(pal[q.c]);
        lv_draw_rect(layer, &brush, &r);
    }
}

static void draw_fish_sprite_scaled(lv_layer_t *layer, lv_draw_rect_dsc_t &brush,
                                    aquarium::Species sp, const lv_area_t &bounds,
                                    bool faces_right, float pitch_deg)
{
    const unsigned idx = static_cast<unsigned>(sp);
    const int fw = lv_area_get_width(&bounds);
    const int fh = lv_area_get_height(&bounds);
    if (fw <= 0 || fh <= 0) return;

    const int margin = (std::abs(pitch_deg) > 4.0f) ? (fw / 2) : 0;
    if (bounds.x2 < layer->_clip_area.x1 || bounds.x1 > layer->_clip_area.x2 ||
        bounds.y2 + margin < layer->_clip_area.y1 || bounds.y1 - margin > layer->_clip_area.y2) {
        return;
    }

    const float slope = (std::abs(pitch_deg) > 4.0f)
                            ? (lv_trigo_sin(static_cast<int>(faces_right ? pitch_deg : -pitch_deg)) *
                               (1.0f / LV_TRIGO_SIN_MAX))
                            : 0.0f;
    const bool use_pitch = std::abs(slope) > 0.07f;
    const int cx = (bounds.x1 + bounds.x2) / 2;

    bool eye_drawn = false;
    for (int row = 0; row < SPRITE_H; ++row) {
        int y0 = row * fh / SPRITE_H;
        int rh = (row + 1) * fh / SPRITE_H - y0;
        if (rh <= 0) continue;
        const char *pixels = fish_sprites[idx][row];
        for (int col = 0; col < SPRITE_W;) {
            char px = pixels[col];
            int end = col + 1;
            while (end < SPRITE_W && pixels[end] == px) ++end;
            if (px != ' ') {
                int sx = col * fw / SPRITE_W;
                int ex = end * fw / SPRITE_W;
                int rw = ex - sx;
                if (rw > 0) {
                    int x = bounds.x1 + (faces_right ? sx : (fw - ex));
                    int dy = use_pitch ? static_cast<int>((x + rw / 2 - cx) * slope) : 0;
                    draw_px_rect(layer, brush, fish_color(px, fish_palettes[idx]),
                                 x, bounds.y1 + y0 + dy, rw, rh);
                    if (px == 'e') eye_drawn = true;
                }
            }
            col = end;
        }
    }

    if (!eye_drawn && fw >= 4) {
        for (int row = 0; row < SPRITE_H; ++row) {
            const char *eye = std::strchr(fish_sprites[idx][row], 'e');
            if (eye) {
                int col = static_cast<int>(eye - fish_sprites[idx][row]);
                int px = std::max(2, (2 * col + 1) * fw / (2 * SPRITE_W));
                int x = bounds.x1 + (faces_right ? px : fw - 2 - px);
                int y = bounds.y1 + (2 * row + 1) * fh / (2 * SPRITE_H);
                int dy = use_pitch ? static_cast<int>((x - cx) * slope) : 0;
                draw_px_rect(layer, brush, 0xf5fffb, x + (faces_right ? -2 : 2), y + dy, 2, 2);
                draw_px_rect(layer, brush, 0x080e17, x, y + dy, 2, 2);
                break;
            }
        }
    }
}

static void reset_anims(void)
{
    for (auto &a : s_anim) a = {};
    for (unsigned i = 0; i < aquarium::fish_capacity; ++i) s_anim[i].update(s_tank.fish[i], 0);
}

static void update_anims(uint32_t dt_ms)
{
    for (unsigned i = 0; i < aquarium::fish_capacity; ++i) s_anim[i].update(s_tank.fish[i], dt_ms);
}

static void draw_fish(lv_layer_t *layer, lv_draw_rect_dsc_t &brush, const lv_area_t &area, unsigned idx)
{
    const aquarium::Fish &f = s_tank.fish[idx];
    if (f.life == aquarium::FishLife::Empty) return;

    const int full_w = f.pixelWidth() * SC;
    const int h = f.pixelHeight() * SC;
    const int wpct = s_anim[idx].widthPercent();
    const int w = std::max(SC, (full_w * wpct + 50) / 100);
    const bool dying = (f.life == aquarium::FishLife::Dying);
    const unsigned bob_ang = ((s_scene_ms + idx * 137U) % 960U) * 360U / 960U;
    const float bob = dying ? 0.0f : lv_trigo_sin(bob_ang) * (1.0f / LV_TRIGO_SIN_MAX);

    int cx = area.x1 + static_cast<int>((f.x + 0.5f) * SC);
    int cy = area.y1 + static_cast<int>((f.y + bob + 0.5f) * SC);
    int left = std::max<int>(area.x1, std::min<int>(area.x2 - w + 1, cx - w / 2));
    int top = std::max<int>(area.y1, std::min<int>(area.y2 - h + 1, cy - h / 2));
    lv_area_t bounds = {left, top, left + w - 1, top + h - 1};
    brush.radius = 0;
    brush.bg_opa = dying
                       ? static_cast<lv_opa_t>(static_cast<float>(LV_OPA_COVER) * f.dying_seconds / aquarium::death_animation_seconds)
                       : static_cast<lv_opa_t>(LV_OPA_COVER);
    draw_fish_sprite_scaled(layer, brush, f.species, bounds,
                            s_anim[idx].facingRight(f.faces_right), s_anim[idx].pitch);
}

static void draw_seaweed(lv_layer_t *layer, lv_draw_rect_dsc_t &brush, const lv_area_t &area, bool fg)
{
    brush.radius = 0;
    brush.bg_opa = LV_OPA_COVER;
    for (unsigned i = 0; i < aquarium::seaweed_count; ++i) {
        const aquarium::HabitatPatch &fr = s_tank.habitat[i];
        if (fr.foreground != fg) continue;
        if (fr.rootOnly()) {
            draw_block(layer, brush, area, fg ? 0x38795a : 0x2c5e48, fr.x, fr.base_y + 1, 3, 2);
            continue;
        }
        int segs = fr.segments();
        bool fan = fr.species == aquarium::HabitatSpecies::SeaLettuce;
        bool bead = fr.species == aquarium::HabitatSpecies::Halimeda;
        int cyc = static_cast<int>((s_scene_ms / 145 + i * 3) % 16);
        int sway = (cyc < 8) ? (cyc - 4) : (12 - cyc);
        for (int s = 0; s < segs; ++s) {
            int bend = static_cast<int>(fr.lean * fr.growth * s / segs) + sway * s * s / (segs * segs);
            int x = fr.x + bend;
            int y = fr.base_y - s * aquarium::seaweed_segment_height;
            uint32_t col = (s < segs / 2) ? (fg ? 0x21604a : 0x163a35) : (fg ? 0x3b9e63 : 0x287359);
            int sh = (segs == 1 && fr.growth < 0.12f) ? 3 : 5;
            draw_block(layer, brush, area, col, x, y, 3, sh);
            if (s % 2 != 0 || (bead && segs > 1)) {
                bool left = ((s / 2 + i) % 2 == 0);
                int lw = fan ? (6 + static_cast<int>(i % 3)) : (3 + static_cast<int>(i % 3));
                draw_block(layer, brush, area, fg ? 0x368d56 : 0x225746,
                           x + (left ? -lw : 3), y - 2, lw, bead ? 4 : 3);
            }
        }
    }
}

static void draw_soft_coral(lv_layer_t *layer, lv_draw_rect_dsc_t &brush, const lv_area_t &area, bool fg)
{
    struct Stalk { int root, tip, segments; };
    static constexpr Stalk leather[] = {{-6, -15, 5}, {-4, -9, 8}, {0, 4, 9}, {3, 16, 6}, {6, 23, 4}};
    static constexpr Stalk polyps[] = {{-3, -13, 4}, {-2, -6, 6}, {1, 4, 4}, {4, 9, 3}};
    struct Colony {
        int base_r, seg_h;
        uint32_t base, stem, polyp, hi;
        const Stalk *stalks;
        unsigned count;
    };
    static constexpr Colony high = {9, 4, 0x573846, 0xb6637e, 0xe68b98, 0xffc4b8, leather, 5};
    static constexpr Colony low  = {7, 3, 0x3e2b53, 0x805b9f, 0xb794cd, 0xe9c7f5, polyps, 4};
    static constexpr int sway[] = {0, 2, 3, 4, 4, 4, 3, 2, 0, -2, -3, -4, -4, -4, -3, -2};

    const Colony &col = fg ? low : high;
    const auto &patch = s_tank.habitat[aquarium::seaweed_count + (fg ? 1 : 0)];
    brush.radius = 0;
    brush.bg_opa = LV_OPA_COVER;
    if (patch.rootOnly()) {
        draw_block(layer, brush, area, col.base, patch.x - 2, patch.base_y, 5, 2);
        draw_block(layer, brush, area, col.stem, patch.x - 1, patch.base_y - 1, 2, 2);
        return;
    }
    unsigned phase = fg ? (s_scene_ms / 125 + 5) : (s_scene_ms / 95);
    for (unsigned i = 0; i < col.count; ++i, ++phase) {
        const Stalk &st = col.stalks[i];
        int root = static_cast<int>(st.root * patch.growth);
        int tip = static_cast<int>(st.tip * patch.growth);
        int gh = std::max(1, static_cast<int>(st.segments * col.seg_h * patch.growth + 0.5f));
        int segs = (gh + col.seg_h - 1) / col.seg_h;
        int x = patch.x + root;
        int y = patch.base_y;
        int bend = static_cast<int>(sway[phase % 16] * patch.growth);
        for (int s = 1; s <= segs; ++s) {
            int nx = patch.x + root + (tip - root) * s / segs + bend * s * s / (segs * segs);
            int ny = patch.base_y - gh * s / segs;
            int left = std::min(nx, x);
            draw_block(layer, brush, area, (s <= segs / 3) ? col.base : col.stem,
                       left - 1, ny, std::abs(nx - x) + 3, y - ny + 1);
            x = nx;
            y = ny;
        }
        int spread = (patch.growth < 0.40f) ? 1 : (((s_scene_ms / 190 + phase) % 8 < 4) ? 3 : 2);
        draw_block(layer, brush, area, col.polyp, x - spread, y - 1, spread * 2 + 1, 2);
        if (patch.growth >= 0.15f) {
            draw_block(layer, brush, area, col.polyp, x - 1, y - 3, 3, 5);
            draw_block(layer, brush, area, col.hi, x, y - 2, 2, 2);
        }
    }
    int r = std::max(2, static_cast<int>(col.base_r * patch.growth + 0.5f));
    draw_block(layer, brush, area, col.base, patch.x - r, patch.base_y, r * 2 + 1, 2);
}

static void draw_torch_coral(lv_layer_t *layer, const lv_area_t &area, const aquarium::HabitatPatch &patch)
{
    const int cx = area.x1 + patch.x * SC;
    const int base = area.y1 + patch.base_y * SC;
    const float g = patch.growth * (patch.size_percent * 0.01f);
    auto sc = [g](float v) { return static_cast<int>((v * g + (v < 0 ? -0.5f : 0.5f)) * SC); };
    if (base + 4 < layer->_clip_area.y1 || base - sc(62) - 6 > layer->_clip_area.y2) return;

    lv_draw_rect_dsc_t brush;
    lv_draw_rect_dsc_init(&brush);
    brush.radius = LV_RADIUS_CIRCLE;
    brush.bg_opa = LV_OPA_COVER;
    if (patch.rootOnly()) {
        draw_px_rect(layer, brush, 0x64545b, cx - 4, base - 2, 10, 6);
        return;
    }

    draw_px_rect(layer, brush, 0x463c45, cx - sc(8), base - sc(4), std::max(6, sc(18)), std::max(4, sc(5)));
    draw_px_rect(layer, brush, 0x756068, cx - sc(6), base - sc(12), std::max(4, sc(7)), std::max(6, sc(14)));
    draw_px_rect(layer, brush, 0x66535e, cx + sc(5), base - sc(15), std::max(4, sc(6)), std::max(6, sc(14)));
    draw_px_rect(layer, brush, 0x6f3d55, cx - sc(14), base - sc(14), std::max(6, sc(17)), std::max(4, sc(5)));
    draw_px_rect(layer, brush, 0x644055, cx + sc(3), base - sc(17), std::max(6, sc(13)), std::max(4, sc(5)));

    struct Tentacle { int8_t rx; uint8_t rh; int8_t tx; uint8_t th; int8_t bow; int8_t phase; };
    static constexpr Tentacle tents[] = {
        {5, 15, 14, 44, 5, -11}, {6, 15, 24, 38, 7, 16}, {10, 14, 33, 30, 9, 32}, {13, 13, 33, 23, 8, 46},
        {8, 15, 7, 49, 1, -28}, {11, 15, 23, 48, 5, 6}, {-12, 11, -29, 24, -6, 32}, {-11, 13, -25, 36, -8, 49},
        {-9, 13, -19, 47, -9, 25}, {-6, 14, -10, 54, -4, -6}, {-4, 13, 3, 55, 5, 4}, {-2, 12, 14, 39, 10, 20},
        {-8, 12, -14, 32, -1, -17}, {-3, 11, 5, 28, 7, 43},
    };
    static constexpr uint32_t ramp[2][5] = {
        {0x624354, 0x9c5736, 0xc77d36, 0xdb9c49, 0xe4ad5d},
        {0x754151, 0xb96838, 0xe78d38, 0xffb64d, 0xffd783},
    };
    const int cur_ph = static_cast<int>((s_scene_ms % 3950U) * 360U / 3950U);
    const int flk_ph = static_cast<int>((s_scene_ms % 1620U) * 360U / 1620U);
    const float current = lv_trigo_sin(cur_ph) * (10.5f / LV_TRIGO_SIN_MAX);
    lv_draw_line_dsc_t stroke;
    lv_draw_line_dsc_init(&stroke);
    stroke.round_end = 1;
    stroke.round_start = 1;

    unsigned stride = (g < 0.35f) ? 2 : 1;
    for (unsigned i = 0; i < sizeof(tents) / sizeof(tents[0]); i += stride) {
        const auto &t = tents[i];
        bool front = (i >= 6);
        float flk = lv_trigo_sin(flk_ph + t.phase * 2) * (2.5f / LV_TRIGO_SIN_MAX);
        float curve = t.bow + current * 0.18f;
        float drift = patch.lean + flk + lv_trigo_sin(cur_ph - 36 + t.phase / 3) * (13.0f / LV_TRIGO_SIN_MAX);
        float lift = lv_trigo_sin(cur_ph + 60 + t.phase) * (2.7f / LV_TRIGO_SIN_MAX);
        lv_point_precise_t prev = {static_cast<lv_value_precise_t>(cx + sc(t.rx)),
                                   static_cast<lv_value_precise_t>(base - sc(t.rh))};
        for (unsigned seg = 0; seg < 5; ++seg) {
            float p = (seg + 1) * 0.2f;
            float p2 = p * p;
            float x = t.rx + (t.tx - t.rx) * p + 4.0f * curve * (p - p2) + drift * p2;
            float r = t.rh + (t.th - t.rh) * p + lift * p2;
            lv_point_precise_t nxt = {static_cast<lv_value_precise_t>(cx + sc(x)),
                                      static_cast<lv_value_precise_t>(base - sc(r))};
            stroke.color = lv_color_hex(ramp[front][seg]);
            stroke.width = std::max(2, sc(seg < 2 ? 4 : 3));
            stroke.p1 = prev;
            stroke.p2 = nxt;
            lv_draw_line(layer, &stroke);
            prev = nxt;
        }
        if (g >= 0.20f) {
            int tw = std::max(4, sc(front ? 4 : 3));
            int tx = static_cast<int>(prev.x) - tw / 2;
            int ty = static_cast<int>(prev.y) - 2;
            draw_px_rect(layer, brush, front ? 0xa8edd7 : 0x75bcb9, tx, ty, tw, tw);
            if (front && tw >= 6) draw_px_rect(layer, brush, 0xe5ffe1, static_cast<int>(prev.x), ty, 2, 2);
        }
    }
}

static uint32_t bubble_hash(uint32_t v)
{
    v = (v ^ (v >> 16)) * 0x7feb352du;
    v = (v ^ (v >> 15)) * 0x846ca68bu;
    return v ^ (v >> 16);
}

static void draw_bubbles(lv_layer_t *layer, const lv_area_t &area)
{
    lv_draw_rect_dsc_t ring;
    lv_draw_rect_dsc_init(&ring);
    ring.bg_opa = LV_OPA_TRANSP;
    ring.radius = LV_RADIUS_CIRCLE;
    ring.border_width = 2;
    ring.border_color = lv_color_hex(0x64b8c4);
    lv_draw_rect_dsc_t hi;
    lv_draw_rect_dsc_init(&hi);
    hi.radius = 0;

    for (unsigned i = 0; i < 6; ++i) {
        uint32_t period = 7900 + i * 610;
        uint32_t t = s_scene_ms + i * 1730;
        uint32_t var = bubble_hash(s_bubble_seed ^ (i + 1) * 0x9e3779b9u ^ (t / period));
        uint32_t slot = t % period;
        uint32_t delay = var & 1023u;
        uint32_t rise = 5200 + ((var >> 10) & 1023u);
        if (slot < delay || slot >= delay + rise) continue;
        uint32_t age = slot - delay;
        uint32_t rem = rise - age;
        int max_d = 5 + static_cast<int>((var >> 20) & 3u);
        int d = 2 + static_cast<int>(((max_d - 2) * age + rise / 2) / rise);
        int sy = 213 + static_cast<int>((var >> 24) & 15u);
        int ph = static_cast<int>((age / 132 + i * 3) % 20);
        int sway = (ph < 10) ? (ph - 5) : (15 - ph);
        int x = 13 + static_cast<int>((var >> 16) % (aquarium::width - 26)) + sway;
        int y = sy - static_cast<int>((sy - 8) * age / rise);
        int sx = area.x1 + (x - d / 2) * SC;
        int sy_px = area.y1 + y * SC;
        int ds = d * SC;
        if (sy_px + ds < layer->_clip_area.y1 || sy_px > layer->_clip_area.y2) continue;
        lv_area_t b = {sx, sy_px, sx + ds - 1, sy_px + ds - 1};
        ring.border_opa = static_cast<lv_opa_t>(LV_OPA_70 * std::min<uint32_t>(rem, 200) / 200);
        lv_draw_rect(layer, &ring, &b);
        if (d >= 4) {
            hi.bg_opa = ring.border_opa;
            draw_px_rect(layer, hi, 0xb8f6f2, b.x1 + 2, b.y1 + 2, 2, 2);
        }
    }
}

static void draw_bottom_dwellers(lv_layer_t *layer, const lv_area_t &area, bool on_reef)
{
    lv_draw_rect_dsc_t shadow;
    lv_draw_rect_dsc_init(&shadow);
    shadow.radius = LV_RADIUS_CIRCLE;
    shadow.bg_opa = LV_OPA_40;
    for (const auto &a : s_tank.bottom_dwellers) {
        if (!a.visible() || (a.feet_y < aquarium::bottom_sand_y) != on_reef) continue;
        int w = a.pixelWidth() * SC;
        int h = a.pixelHeight() * SC;
        int left = area.x1 + static_cast<int>(a.x) * SC - w / 2;
        int feet = area.y1 + static_cast<int>(a.feet_y) * SC;
        lv_area_t b = {left, feet - h + 1, left + w - 1, feet};
        if (on_reef) draw_px_rect(layer, shadow, 0x11151b, left + w / 4, feet - 2, w / 2, 6);
        aquarium::drawBottomDweller(layer, b, a.species, a.faces_right, a.moving, s_scene_ms);
    }
}

static void draw_tank_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target_obj(e);
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    lv_layer_t *layer = lv_event_get_layer(e);

    lv_draw_rect_dsc_t brush;
    lv_draw_rect_dsc_init(&brush);
    brush.radius = 0;
    brush.bg_opa = LV_OPA_COVER;

    /* Smooth deep-ocean vertical gradient (no band seams, pure blue tone) */
    {
        lv_draw_rect_dsc_t bg;
        lv_draw_rect_dsc_init(&bg);
        bg.radius = 0;
        bg.bg_opa = LV_OPA_COVER;
        bg.bg_color = lv_color_hex(0x01040a);
        bg.bg_grad.dir = LV_GRAD_DIR_VER;
        bg.bg_grad.stops_count = 2;
        bg.bg_grad.stops[0].color = lv_color_hex(0x01040a);
        bg.bg_grad.stops[0].opa = LV_OPA_COVER;
        bg.bg_grad.stops[0].frac = 0;
        bg.bg_grad.stops[1].color = lv_color_hex(0x07162e);
        bg.bg_grad.stops[1].opa = LV_OPA_COVER;
        bg.bg_grad.stops[1].frac = 255;
        const lv_area_t water = {area.x1, area.y1, area.x2, area.y1 + 212 * SC - 1};
        lv_draw_rect(layer, &bg, &water);
    }

    /* Subtle shimmering water surface band */
    int wph = static_cast<int>((s_scene_ms / 180) % 24);
    for (int x = 0; x < 240; x += 24) {
        int wx = (x + wph) % 240;
        draw_block(layer, brush, area, 0x0c3a62, wx, 24, 14, 1);
    }

    /* Sand floor */
    draw_block(layer, brush, area, 0x1a2421, 0, 212, 240, 28);
    draw_block(layer, brush, area, 0x30332a, 0, 220, 240, 20);
    draw_block(layer, brush, area, 0x443b30, 0, 231, 240, 9);

    draw_seaweed(layer, brush, area, false);
    draw_bubbles(layer, area);

    /* Back fish (behind reef) */
    for (unsigned i = 0; i < aquarium::fish_capacity; i += 3) draw_fish(layer, brush, area, i);

    /* Main reef rock */
    draw_packed_rects(layer, brush, area, 58, 138,
                      s_reef_pal, s_reef_rects, sizeof(s_reef_rects) / sizeof(s_reef_rects[0]));

    /* Reef climbers + back coral + golden torch coral */
    draw_bottom_dwellers(layer, area, true);
    draw_soft_coral(layer, brush, area, false);
    draw_torch_coral(layer, area, s_tank.habitat[aquarium::torch_coral_index]);

    /* Front fish */
    for (unsigned i = 0; i < aquarium::fish_capacity; ++i) {
        if (i % 3 != 0) draw_fish(layer, brush, area, i);
    }

    /* Foreground rocks + sand critters + foreground seaweed & coral */
    draw_packed_rects(layer, brush, area, 32, 201,
                      s_fg_pal, s_fg_rects, sizeof(s_fg_rects) / sizeof(s_fg_rects[0]));
    draw_bottom_dwellers(layer, area, false);
    draw_seaweed(layer, brush, area, true);
    draw_soft_coral(layer, brush, area, true);

    /* Falling food pellets */
    brush.radius = 0;
    brush.bg_opa = LV_OPA_COVER;
    for (const auto &pel : s_tank.food) {
        if (pel.remaining_seconds > 0.0f) {
            draw_block(layer, brush, area, 0xffd576,
                       static_cast<int>(pel.x), static_cast<int>(pel.y), 3, 3);
        }
    }
}

static void draw_picker_preview_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target_obj(e);
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    lv_layer_t *layer = lv_event_get_layer(e);

    lv_draw_rect_dsc_t brush;
    lv_draw_rect_dsc_init(&brush);
    brush.bg_opa = LV_OPA_COVER;
    brush.radius = 0;

    const auto &info = aquarium::speciesInfo(s_sel);
    int aw = lv_area_get_width(&area) - 16;
    int ah = lv_area_get_height(&area) - 16;
    int w = std::min(aw, ah * info.adult_width / info.adult_height);
    int h = w * info.adult_height / info.adult_width;
    int x = area.x1 + (lv_area_get_width(&area) - w) / 2;
    int y = area.y1 + (lv_area_get_height(&area) - h) / 2;
    lv_area_t b = {x, y, x + w - 1, y + h - 1};
    draw_fish_sprite_scaled(layer, brush, s_sel, b, true, 0.0f);
}

static void load_tank(uint32_t seed)
{
    aquarium::Tank::Save stored = {};
    bool loaded = false;
    nvs_handle_t h;
    if (nvs_open("aquarium", NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(stored);
        if (nvs_get_blob(h, "fish", &stored, &sz) == ESP_OK) {
            loaded = s_tank.restore(stored, seed, sz);
        }
        nvs_close(h);
    }
    if (!loaded) s_tank.reset(seed);
}

static void save_tank(uint32_t t_ms)
{
    s_last_save_ms = t_ms;
    nvs_handle_t h;
    if (nvs_open("aquarium", NVS_READWRITE, &h) == ESP_OK) {
        aquarium::Tank::Save snap = s_tank.snapshot();
        nvs_set_blob(h, "fish", &snap, sizeof(snap));
        nvs_commit(h);
        nvs_close(h);
    }
}

static void show_toast(const char *msg)
{
    if (!s_toast_lbl) return;
    lv_label_set_text(s_toast_lbl, msg);
    lv_obj_clear_flag(s_toast_lbl, LV_OBJ_FLAG_HIDDEN);
    s_toast_until_ms = now_ms() + FEED_TOAST_MS;
}

static void refresh_badge(void)
{
    int pop = static_cast<int>(s_tank.population());
    if (pop != s_last_pop && s_badge_lbl) {
        s_last_pop = pop;
        lv_label_set_text_fmt(s_badge_lbl, "赛博鱼缸  %d/%u", pop, aquarium::fish_capacity);
    }
}

static void refresh_picker(void)
{
    if (!s_picker) return;
    if (!s_picker_open) {
        lv_obj_add_flag(s_picker, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    unsigned pop = s_tank.population();
    lv_label_set_text(s_picker_name, aquarium::speciesInfo(s_sel).name);
    lv_label_set_text_fmt(s_picker_count, "%u / %u", pop, aquarium::fish_capacity);
    if (s_picker_add_lbl) {
        lv_label_set_text(s_picker_add_lbl, pop >= aquarium::fish_capacity ? "已满" : "添加");
    }
    lv_obj_clear_flag(s_picker, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(s_picker);
}

static void tank_tap_cb(lv_event_t *e)
{
    (void)e;
    if (s_picker_open) {
        s_picker_open = false;
        refresh_picker();
        return;
    }
    if (s_tank.feed()) {
        show_toast("已投喂");
    }
}

static void picker_toggle_cb(lv_event_t *e)
{
    (void)e;
    s_picker_open = !s_picker_open;
    refresh_picker();
}

static void picker_step_cb(lv_event_t *e)
{
    int dir = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    unsigned idx = static_cast<unsigned>(s_sel);
    idx = (dir > 0) ? ((idx + 1) % SPECIES_COUNT) : ((idx + SPECIES_COUNT - 1) % SPECIES_COUNT);
    s_sel = static_cast<aquarium::Species>(idx);
    refresh_picker();
}

static void picker_add_cb(lv_event_t *e)
{
    (void)e;
    if (s_tank.addFish(s_sel)) {
        update_anims(0);
        save_tank(now_ms());
        refresh_badge();
        show_toast("已加入");
    } else {
        show_toast("鱼缸已满");
    }
    refresh_picker();
}

static void picker_reset_cb(lv_event_t *e)
{
    (void)e;
    s_tank.resetWithRandomFish(esp_random());
    reset_anims();
    save_tank(now_ms());
    refresh_badge();
    show_toast("已重置 4 条鱼");
    s_picker_open = false;
    refresh_picker();
}

static void aq_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_active || !s_viewport) return;
    uint32_t t_ms = now_ms();
    uint32_t dt = t_ms - s_last_ms;
    if (dt < 16) return;
    if (dt > 200) dt = 200;
    s_last_ms = t_ms;
    s_scene_ms += dt;

    bool changed = s_tank.update(dt / 1000.0f);
    update_anims(dt);
    if (changed) refresh_badge();
    if (changed || t_ms - s_last_save_ms >= SAVE_INTERVAL_MS) save_tank(t_ms);

    int16_t mx = 0, my = 0, mz = 0;
    if (muse_board_aq_motion(true, &mx, &my, &mz)) {
        /* Scale QMI8658 mg (1000=1g) to MPU6050 scale (16384=1g) for ShakeDetector. */
        int16_t sx = static_cast<int16_t>(mx * 16);
        int16_t sy = static_cast<int16_t>(my * 16);
        int16_t sz = static_cast<int16_t>(mz * 16);
        if (s_shake.sample(sx, sy, sz, t_ms) && s_tank.feed()) {
            show_toast("摇一摇投喂");
        }
    }

    if (s_toast_lbl && !lv_obj_has_flag(s_toast_lbl, LV_OBJ_FLAG_HIDDEN) &&
        static_cast<int32_t>(t_ms - s_toast_until_ms) >= 0) {
        lv_obj_add_flag(s_toast_lbl, LV_OBJ_FLAG_HIDDEN);
    }

    lv_obj_invalidate(s_viewport);
}

static lv_obj_t *make_btn(lv_obj_t *parent, const char *txt, int w, int h,
                          uint32_t bg, uint32_t border, uint32_t fg, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *b = lv_obj_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_90, 0);
    lv_obj_set_style_radius(b, 14, 0);
    lv_obj_set_style_border_color(b, lv_color_hex(border), 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x1f4f60), LV_STATE_PRESSED);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, aq_font(), 0);
    lv_obj_set_style_text_color(l, lv_color_hex(fg), 0);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    return b;
}
} /* namespace */

extern "C" void muse_aquarium_build(lv_obj_t *tile)
{
    s_tile = tile;
    lv_obj_set_style_bg_color(tile, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_clear_flag(tile, LV_OBJ_FLAG_SCROLLABLE);

    if (!s_inited) {
        s_inited = true;
        s_bubble_seed = esp_random();
        load_tank(esp_random());
        reset_anims();
        s_last_ms = s_last_save_ms = now_ms();
    }

    s_viewport = lv_obj_create(tile);
    lv_obj_remove_style_all(s_viewport);
    lv_obj_set_size(s_viewport, 480, 480);
    lv_obj_align(s_viewport, LV_ALIGN_CENTER, 0, 0);
    lv_obj_clear_flag(s_viewport, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_viewport, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_viewport, draw_tank_cb, LV_EVENT_DRAW_MAIN, nullptr);
    lv_obj_add_event_cb(s_viewport, tank_tap_cb, LV_EVENT_CLICKED, nullptr);

    /* Top-left pill badge */
    lv_obj_t *badge = lv_obj_create(tile);
    lv_obj_remove_style_all(badge);
    lv_obj_set_size(badge, LV_SIZE_CONTENT, 38);
    lv_obj_set_style_pad_hor(badge, 14, 0);
    lv_obj_set_style_bg_color(badge, lv_color_hex(0x06141e), 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_70, 0);
    lv_obj_set_style_border_color(badge, lv_color_hex(0x1f5a6e), 0);
    lv_obj_set_style_border_width(badge, 1, 0);
    lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_align(badge, LV_ALIGN_TOP_LEFT, 22, 16);
    lv_obj_clear_flag(badge, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
    s_badge_lbl = lv_label_create(badge);
    lv_obj_set_style_text_font(s_badge_lbl, aq_font(), 0);
    lv_obj_set_style_text_color(s_badge_lbl, lv_color_hex(0x88f5e8), 0);
    lv_obj_center(s_badge_lbl);
    s_last_pop = -1;
    refresh_badge();

    /* Top-right Fish Picker toggle */
    make_btn(tile, "+ 鱼种", 98, 38, 0x0a2634, 0x2f8da4, 0xd8ffff, picker_toggle_cb, nullptr);
    lv_obj_align(lv_obj_get_child(tile, -1), LV_ALIGN_TOP_RIGHT, -22, 16);

    /* Transient status toast */
    s_toast_lbl = lv_label_create(tile);
    lv_obj_set_style_text_font(s_toast_lbl, aq_font(), 0);
    lv_obj_set_style_text_color(s_toast_lbl, lv_color_hex(0xffe5b4), 0);
    lv_obj_set_style_bg_color(s_toast_lbl, lv_color_hex(0x14222c), 0);
    lv_obj_set_style_bg_opa(s_toast_lbl, LV_OPA_90, 0);
    lv_obj_set_style_radius(s_toast_lbl, 12, 0);
    lv_obj_set_style_pad_hor(s_toast_lbl, 14, 0);
    lv_obj_set_style_pad_ver(s_toast_lbl, 6, 0);
    lv_obj_align(s_toast_lbl, LV_ALIGN_TOP_MID, 0, 62);
    lv_obj_add_flag(s_toast_lbl, LV_OBJ_FLAG_HIDDEN);

    /* Touch-friendly Fish Picker popup */
    s_picker = lv_obj_create(tile);
    lv_obj_remove_style_all(s_picker);
    lv_obj_set_size(s_picker, 412, 196);
    lv_obj_align(s_picker, LV_ALIGN_BOTTOM_MID, 0, -34);
    lv_obj_set_style_bg_color(s_picker, lv_color_hex(0x0a1720), 0);
    lv_obj_set_style_bg_opa(s_picker, LV_OPA_90, 0);
    lv_obj_set_style_radius(s_picker, 18, 0);
    lv_obj_set_style_border_color(s_picker, lv_color_hex(0x2d7488), 0);
    lv_obj_set_style_border_width(s_picker, 2, 0);
    lv_obj_clear_flag(s_picker, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *preview = lv_obj_create(s_picker);
    lv_obj_remove_style_all(preview);
    lv_obj_set_size(preview, 156, 94);
    lv_obj_set_style_bg_color(preview, lv_color_hex(0x040d14), 0);
    lv_obj_set_style_bg_opa(preview, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(preview, 12, 0);
    lv_obj_set_style_border_color(preview, lv_color_hex(0x1f4958), 0);
    lv_obj_set_style_border_width(preview, 1, 0);
    lv_obj_align(preview, LV_ALIGN_TOP_LEFT, 16, 16);
    lv_obj_clear_flag(preview, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(preview, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(preview, draw_picker_preview_cb, LV_EVENT_DRAW_MAIN, nullptr);

    s_picker_name = lv_label_create(s_picker);
    lv_obj_set_style_text_font(s_picker_name, aq_font(), 0);
    lv_obj_set_style_text_color(s_picker_name, lv_color_hex(0xe8fffd), 0);
    lv_obj_align(s_picker_name, LV_ALIGN_TOP_LEFT, 188, 28);

    s_picker_count = lv_label_create(s_picker);
    lv_obj_set_style_text_font(s_picker_count, aq_font(), 0);
    lv_obj_set_style_text_color(s_picker_count, lv_color_hex(0x7fd4cf), 0);
    lv_obj_align(s_picker_count, LV_ALIGN_TOP_LEFT, 188, 62);

    /* Action buttons row */
    lv_obj_t *btn_prev = make_btn(s_picker, "<", 62, 50, 0x102836, 0x2e6f84, 0xd8ffff,
                                  picker_step_cb, reinterpret_cast<void *>(static_cast<intptr_t>(-1)));
    lv_obj_align(btn_prev, LV_ALIGN_BOTTOM_LEFT, 16, -16);
    lv_obj_t *btn_next = make_btn(s_picker, ">", 62, 50, 0x102836, 0x2e6f84, 0xd8ffff,
                                  picker_step_cb, reinterpret_cast<void *>(static_cast<intptr_t>(1)));
    lv_obj_align(btn_next, LV_ALIGN_BOTTOM_LEFT, 88, -16);

    lv_obj_t *btn_add = make_btn(s_picker, "添加", 104, 50, 0x0e4742, 0x35b89e, 0xe8fff8,
                                 picker_add_cb, nullptr);
    lv_obj_align(btn_add, LV_ALIGN_BOTTOM_LEFT, 164, -16);
    s_picker_add_lbl = lv_obj_get_child(btn_add, 0);

    lv_obj_t *btn_rst = make_btn(s_picker, "重置", 112, 50, 0x3a2024, 0x9b4652, 0xffd7dc,
                                 picker_reset_cb, nullptr);
    lv_obj_align(btn_rst, LV_ALIGN_BOTTOM_RIGHT, -16, -16);

    s_picker_open = false;
    refresh_picker();

    if (!s_timer) {
        s_timer = lv_timer_create(aq_timer_cb, FRAME_MS, nullptr);
        lv_timer_pause(s_timer);
    }
}

extern "C" void muse_aquarium_set_active(bool active)
{
    if (s_active == active) return;
    s_active = active;
    if (active) {
        s_last_ms = now_ms();
        s_shake = {};
        if (s_timer) lv_timer_resume(s_timer);
        if (s_viewport) lv_obj_invalidate(s_viewport);
    } else {
        if (s_timer) lv_timer_pause(s_timer);
        s_picker_open = false;
        refresh_picker();
        (void)muse_board_aq_motion(false, nullptr, nullptr, nullptr);
        save_tank(now_ms());
    }
}
