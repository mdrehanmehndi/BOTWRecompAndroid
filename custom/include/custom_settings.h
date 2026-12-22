#pragma once

#include <stdbool.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    CUST_ASPECT_UNLOCKED = 0,
    CUST_ASPECT_ORIGINAL = 1,
    CUST_ASPECT_4_3 = 2,
    CUST_ASPECT_7_5 = 3,
    CUST_ASPECT_3_2 = 4,
    CUST_ASPECT_16_10 = 5,
    CUST_ASPECT_18_9 = 6,
    CUST_ASPECT_195_9 = 7,
    CUST_ASPECT_20_9 = 8,
    CUST_ASPECT_21_9 = 9,
    CUST_ASPECT_COUNT = 10
};

enum {
    CAM_PRESET_CUSTOM = 0,
    CAM_PRESET_VANILLA = 1,
    CAM_PRESET_OTS = 2,
    CAM_PRESET_CLOSE_CINEMATIC = 3,
    CAM_PRESET_WIDE_ACTION = 4,
    CAM_PRESET_ULTRA_EXPLORE = 5,
    CAM_PRESET_COUNT = 6
};

enum { CAM_BOW_VANILLA = 0, CAM_BOW_KEEP = 1, CAM_BOW_TIGHTER = 2, CAM_BOW_COUNT = 3 };
enum { CAM_DYN_OFF = 0, CAM_DYN_SUBTLE = 1, CAM_DYN_STRONG = 2, CAM_DYN_COUNT = 3 };
enum { CAM_CUTSCENE_VANILLA = 0, CAM_CUTSCENE_CUSTOM = 1, CAM_CUTSCENE_COUNT = 2 };

typedef struct {
    int aspect_preset;

    // Pro Camera & POV Suite (9 keys)
    int camera_preset;
    float camera_fov;
    float camera_dist;
    float camera_shoulder;
    float camera_height;
    float camera_pitch_offset;
    int camera_bow_fov;
    int camera_dyn_fov;
    int camera_cutscene_fov;

    // Touch & Bundled UI Patches
    float map_pan_sens;
    bool mods_romfs_enabled;

    // Reserved fields for Runs 3-4 (ReShade / Graphics Mods)
    bool gfx_mods_enabled;
    bool gfx_mods_bypass;
    int gfx_clarity_stack;
    bool gfx_ssr_stack;
    float gfx_ssr_intensity;
    char gfx_mods_preset[128];
    bool gfx_depth_reversed;
    bool gfx_depth_upside_down;
    float gfx_depth_far;
    bool gfx_depth_debug;

    // FSR 4 Bridge (Phase 1 & Phase 2) — ALL defaults OFF
    bool fsr4_bridge_enable;
    int  fsr4_upscaler_mode;   // 0=Off, 1=SGSR 2 (GPU Temporal), 2=FSR 4.1.2 Lite (NPU v75)
    int  fsr4_target_scale;    // 0=1.5x (Fast), 1=2.0x (Sharp), 2=Match Window
    int  fsr4_sharpness;       // 0=Off (0.0), 1=Low (0.35), 2=Medium (0.65), 3=High (0.90)
    int  fsr4_npu_power;       // 0=Auto (Thermal Guard), 1=Eco, 2=Balanced, 3=Performance
    int  fsr4_output_grid;     // 0=7:5 Fast (1600x1120), 1=7:5 Sharp (1984x1408), 2=16:9 Classic (1920x1080)
    bool fsr4_jitter_enable;
    int  fsr4_mip_lod_bias;
    int  fsr4_debug_view;

    // Clean-Room Frame Gen (Win-FG Native Model 3 + BOTW Hybrid Link-Shield 2x) — default OFF
    int  winfg_mode;           // 0=Off, 1=Fast 2x (Standard), 2=BOTW Hybrid Link-Shield 2x (Exp)
    int  winfg_mult;           // 0=2.0x (Max Smooth), 1=1.5x (Cooler / 3:2 cadence)
    int  winfg_flow_scale;     // 0=50% (Fastest), 1=75% (Balanced), 2=100% (Sharpest)
    bool winfg_hud_sep;        // default true (On)
} CustomSettings;

const CustomSettings *custom_settings_get(void);
CustomSettings *custom_settings_get_mut(void);
const char *custom_settings_file(void);

void custom_settings_load(void);
void custom_settings_save(void);
void custom_settings_reset_defaults(void);
void custom_settings_on_engine_save(void);
void custom_settings_set_aspect_preset(int preset);

void custom_settings_camera_apply_preset(int preset);
void custom_settings_camera_sync_preset(void);
void custom_settings_camera_reset_defaults(void);


// True when BOTW's live EventMgr is running an interactive Hold-A event (Master Sword pull)
// with no dialogue box, choice cursor, pause, or menu open.
static inline bool custom_touch_is_hold_a_event(bool in_event, const char *ev_name,
                                                bool paused, bool in_menu, bool on_title,
                                                bool talk_ui, bool choice_cursor) {
    if (!in_event || !ev_name || !ev_name[0]) return false;
    if (paused || in_menu || on_title || talk_ui || choice_cursor) return false;
    return (strncmp(ev_name, "Get_MasterSword", 15) == 0) ||
           (strncmp(ev_name, "Demo300_0", 9) == 0);
}

#ifdef __cplusplus
}
#endif
