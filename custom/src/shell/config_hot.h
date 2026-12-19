#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float ghost_alpha;
    float idle_fade_alpha;
    int idle_fade_ms;
    int fade_in_ms;
    float stroke_width;
    int right_fill_alpha;
    int cyan_fill_alpha;
    int ivory_r, ivory_g, ivory_b;
    int cyan_r, cyan_g, cyan_b;
    float map_pan_gain;
    float map_pan_deadzone_bypass;
    int map_inertia_ms;
    float header_bar_frac;
    bool show_map_pills;
    bool show_pause_pills;
    bool show_title_back_pill;
    bool show_crouch_whistle_icons;
    float pill_bottom_offset_u;
    float close_btn_radius_u;
    float crouch_whistle_radius_u;
    float btn_pos[25][2];
    float btn_radius[25];
    bool btn_visible[25];
} UiHudConfig;

typedef struct {
    float map_bottom_bar_y_offset;
    float map_top_bar_y_offset;
    float map_backdrop_min_w;
    float map_backdrop_min_h;
    float dimmer_min_w;
    float dimmer_min_h;
    float dimmer_max_center_x;
    float title_cover_min_w;
    float title_cover_min_h;
    float loading_band_y_thresh;
    float hud_suppressed_fade_alpha;
    bool movie_ambient_fill;
    float movie_ambient_intensity;
    uint64_t extra_backdrop_hashes[16];
    int n_extra_backdrop_hashes;
} WidescreenConfig;

void config_hot_init(void);
void config_hot_reload(void);
void config_hot_sync_hub(void);
void mods_clear_synced(void);
const char *config_hotfix_dir(void);
void config_hot_save_ui_hud_buttons(const float pos[25][2], const float rad[25]);
const UiHudConfig *config_ui_hud(void);
const WidescreenConfig *config_widescreen(void);

#ifdef __cplusplus
}
#endif
