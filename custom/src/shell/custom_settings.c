#include "custom_settings.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "paths.h"
#include "platform.h"
#include "rt.h"
#include "settings.h"

extern const char *settings_file(void);

static pthread_mutex_t g_custom_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_custom_loaded = false;
static char g_custom_path[1200];

static CustomSettings g_custom = {
    .aspect_preset = CUST_ASPECT_UNLOCKED,
    .camera_preset = CAM_PRESET_VANILLA,
    .camera_fov = 1.00f,
    .camera_dist = 1.00f,
    .camera_shoulder = 0.00f,
    .camera_height = 0.00f,
    .camera_pitch_offset = 0.00f,
    .camera_bow_fov = CAM_BOW_VANILLA,
    .camera_dyn_fov = CAM_DYN_OFF,
    .camera_cutscene_fov = CAM_CUTSCENE_VANILLA,
    .map_pan_sens = 1.00f,
    .mods_romfs_enabled = true,
    .gfx_mods_enabled = false,
    .gfx_mods_bypass = false,
    .gfx_clarity_stack = 0,
    .gfx_ssr_stack = false,
    .gfx_ssr_intensity = 0.50f,
    .gfx_mods_preset = "Clarity_Serfrost.ini",
    .gfx_depth_reversed = true,
    .gfx_depth_upside_down = false,
    .gfx_depth_far = 1000.0f,
    .gfx_depth_debug = false,
    .fsr4_bridge_enable = false,
    .fsr4_upscaler_mode = 0,
    .fsr4_target_scale = 0,
    .fsr4_sharpness = 2,
    .fsr4_npu_power = 0,
    .fsr4_output_grid = 0,
    .fsr4_jitter_enable = false,
    .fsr4_mip_lod_bias = 0,
    .fsr4_debug_view = 0,
    .winfg_mode = 0,
    .winfg_mult = 0,
    .winfg_flow_scale = 1,
    .winfg_hud_sep = true,
};

static const CustomSettings g_custom_defaults = {
    .aspect_preset = CUST_ASPECT_UNLOCKED,
    .camera_preset = CAM_PRESET_VANILLA,
    .camera_fov = 1.00f,
    .camera_dist = 1.00f,
    .camera_shoulder = 0.00f,
    .camera_height = 0.00f,
    .camera_pitch_offset = 0.00f,
    .camera_bow_fov = CAM_BOW_VANILLA,
    .camera_dyn_fov = CAM_DYN_OFF,
    .camera_cutscene_fov = CAM_CUTSCENE_VANILLA,
    .map_pan_sens = 1.00f,
    .mods_romfs_enabled = true,
    .gfx_mods_enabled = false,
    .gfx_mods_bypass = false,
    .gfx_clarity_stack = 0,
    .gfx_ssr_stack = false,
    .gfx_ssr_intensity = 0.50f,
    .gfx_mods_preset = "Clarity_Serfrost.ini",
    .gfx_depth_reversed = true,
    .gfx_depth_upside_down = false,
    .gfx_depth_far = 1000.0f,
    .gfx_depth_debug = false,
    .fsr4_bridge_enable = false,
    .fsr4_upscaler_mode = 0,
    .fsr4_target_scale = 0,
    .fsr4_sharpness = 2,
    .fsr4_npu_power = 0,
    .fsr4_output_grid = 0,
    .fsr4_jitter_enable = false,
    .fsr4_mip_lod_bias = 0,
    .fsr4_debug_view = 0,
    .winfg_mode = 0,
    .winfg_mult = 0,
    .winfg_flow_scale = 1,
    .winfg_hud_sep = true,
};

typedef struct {
    int id;
    float fov, dist, shoulder, height, pitch;
    int bow, dyn;
} CamPresetDef;

static const CamPresetDef k_cam_presets[] = {
    {CAM_PRESET_VANILLA,         1.00f, 1.00f, 0.00f, 0.00f,  0.00f, CAM_BOW_VANILLA, CAM_DYN_OFF},
    {CAM_PRESET_OTS,             0.95f, 0.60f, 0.45f, 0.10f, -0.15f, CAM_BOW_KEEP,    CAM_DYN_OFF},
    {CAM_PRESET_CLOSE_CINEMATIC, 0.92f, 0.72f, 0.00f, 0.05f,  0.00f, CAM_BOW_VANILLA, CAM_DYN_OFF},
    {CAM_PRESET_WIDE_ACTION,     1.15f, 1.15f, 0.00f, 0.10f,  0.00f, CAM_BOW_VANILLA, CAM_DYN_SUBTLE},
    {CAM_PRESET_ULTRA_EXPLORE,   1.30f, 1.30f, 0.00f, 0.15f,  0.00f, CAM_BOW_VANILLA, CAM_DYN_STRONG},
};

static const char *const k_aspect_names[CUST_ASPECT_COUNT] = {
    "unlocked", "original", "4:3", "7:5", "3:2", "16:10", "18:9", "19.5:9", "20:9", "21:9"
};

static int parse_aspect_value(const char *val) {
    if (!val || !*val) return CUST_ASPECT_UNLOCKED;
    for (int i = 0; i < CUST_ASPECT_COUNT; i++) {
        if (!strcmp(val, k_aspect_names[i])) return i;
    }
    return CUST_ASPECT_UNLOCKED;
}

static void sync_engine_aspect_locked(void) {
    g_settings.aspect = (g_custom.aspect_preset == CUST_ASPECT_ORIGINAL) ? ASPECT_ORIGINAL : ASPECT_UNLOCKED;
}

static void camera_apply_preset_locked(int preset) {
    for (size_t i = 0; i < sizeof k_cam_presets / sizeof k_cam_presets[0]; i++) {
        if (k_cam_presets[i].id == preset) {
            g_custom.camera_preset = preset;
            g_custom.camera_fov = k_cam_presets[i].fov;
            g_custom.camera_dist = k_cam_presets[i].dist;
            g_custom.camera_shoulder = k_cam_presets[i].shoulder;
            g_custom.camera_height = k_cam_presets[i].height;
            g_custom.camera_pitch_offset = k_cam_presets[i].pitch;
            g_custom.camera_bow_fov = k_cam_presets[i].bow;
            g_custom.camera_dyn_fov = k_cam_presets[i].dyn;
            return;
        }
    }
    g_custom.camera_preset = CAM_PRESET_CUSTOM;
}

static void camera_sync_preset_locked(void) {
    for (size_t i = 0; i < sizeof k_cam_presets / sizeof k_cam_presets[0]; i++) {
        const CamPresetDef *p = &k_cam_presets[i];
        if (fabsf(g_custom.camera_fov - p->fov) < 0.003f &&
            fabsf(g_custom.camera_dist - p->dist) < 0.003f &&
            fabsf(g_custom.camera_shoulder - p->shoulder) < 0.003f &&
            fabsf(g_custom.camera_height - p->height) < 0.003f &&
            fabsf(g_custom.camera_pitch_offset - p->pitch) < 0.003f &&
            g_custom.camera_bow_fov == p->bow &&
            g_custom.camera_dyn_fov == p->dyn) {
            g_custom.camera_preset = p->id;
            return;
        }
    }
    g_custom.camera_preset = CAM_PRESET_CUSTOM;
}

static float clampf_range(float v, float lo, float hi, float def) {
    if (!isfinite(v)) return def;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void sanitize_locked(void) {
    if (g_custom.aspect_preset < 0 || g_custom.aspect_preset >= CUST_ASPECT_COUNT) {
        g_custom.aspect_preset = CUST_ASPECT_UNLOCKED;
    }
    g_custom.camera_fov = clampf_range(g_custom.camera_fov, 0.75f, 1.55f, 1.00f);
    g_custom.camera_dist = clampf_range(g_custom.camera_dist, 0.45f, 1.60f, 1.00f);
    g_custom.camera_shoulder = clampf_range(g_custom.camera_shoulder, -1.00f, 1.00f, 0.00f);
    if (fabsf(g_custom.camera_shoulder) < 0.003f) g_custom.camera_shoulder = 0.00f;
    g_custom.camera_height = clampf_range(g_custom.camera_height, -0.80f, 0.60f, 0.00f);
    if (fabsf(g_custom.camera_height) < 0.003f) g_custom.camera_height = 0.00f;
    g_custom.camera_pitch_offset = clampf_range(g_custom.camera_pitch_offset, -0.60f, 0.60f, 0.00f);
    if (fabsf(g_custom.camera_pitch_offset) < 0.003f) g_custom.camera_pitch_offset = 0.00f;
    if (g_custom.camera_bow_fov < 0 || g_custom.camera_bow_fov >= CAM_BOW_COUNT) g_custom.camera_bow_fov = CAM_BOW_VANILLA;
    if (g_custom.camera_dyn_fov < 0 || g_custom.camera_dyn_fov >= CAM_DYN_COUNT) g_custom.camera_dyn_fov = CAM_DYN_OFF;
    if (g_custom.camera_cutscene_fov < 0 || g_custom.camera_cutscene_fov >= CAM_CUTSCENE_COUNT) {
        g_custom.camera_cutscene_fov = CAM_CUTSCENE_VANILLA;
    }
    if (g_custom.camera_preset != CAM_PRESET_CUSTOM) {
        camera_sync_preset_locked();
    } else {
        camera_sync_preset_locked();
    }
    g_custom.map_pan_sens = clampf_range(g_custom.map_pan_sens, 0.25f, 4.00f, 1.00f);
    if (g_custom.gfx_clarity_stack < 0 || g_custom.gfx_clarity_stack > 32) g_custom.gfx_clarity_stack = 0;
    g_custom.gfx_ssr_intensity = clampf_range(g_custom.gfx_ssr_intensity, 0.0f, 2.0f, 0.50f);
    if (!isfinite(g_custom.gfx_depth_far) || g_custom.gfx_depth_far <= 0.0f) g_custom.gfx_depth_far = 1000.0f;
    if (!g_custom.gfx_mods_preset[0]) {
        snprintf(g_custom.gfx_mods_preset, sizeof g_custom.gfx_mods_preset, "Clarity_Serfrost.ini");
    }
    if (g_custom.fsr4_upscaler_mode < 0 || g_custom.fsr4_upscaler_mode > 2) g_custom.fsr4_upscaler_mode = 0;
    if (g_custom.fsr4_target_scale < 0 || g_custom.fsr4_target_scale > 2) g_custom.fsr4_target_scale = 0;
    if (g_custom.fsr4_sharpness < 0 || g_custom.fsr4_sharpness > 3) g_custom.fsr4_sharpness = 2;
    if (g_custom.fsr4_npu_power < 0 || g_custom.fsr4_npu_power > 3) g_custom.fsr4_npu_power = 0;
    if (g_custom.fsr4_output_grid < 0 || g_custom.fsr4_output_grid > 2) g_custom.fsr4_output_grid = 0;
    if (g_custom.fsr4_mip_lod_bias < 0 || g_custom.fsr4_mip_lod_bias > 6) g_custom.fsr4_mip_lod_bias = 0;
    if (g_custom.fsr4_debug_view < 0 || g_custom.fsr4_debug_view > 4) g_custom.fsr4_debug_view = 0;
    if (g_custom.winfg_mode < 0 || g_custom.winfg_mode > 2) g_custom.winfg_mode = 0;
    if (g_custom.winfg_mult < 0 || g_custom.winfg_mult > 1) g_custom.winfg_mult = 0;
    if (g_custom.winfg_flow_scale < 0 || g_custom.winfg_flow_scale > 2) g_custom.winfg_flow_scale = 1;
    sync_engine_aspect_locked();
}

static bool parse_ini_file_locked(const char *path, bool legacy_import) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool imported_any = false;
    char line[1200];
    while (fgets(line, sizeof line, f)) {
        char key[64];
        char val[1024] = "";
        if (sscanf(line, " %63[^= ] = %1023[^\r\n]", key, val) < 1) continue;
        val[strcspn(val, "\r\n")] = 0;
        if (!strcmp(key, "aspect_preset") || !strcmp(key, "aspect")) {
            g_custom.aspect_preset = parse_aspect_value(val);
            imported_any = true;
        } else if (!strcmp(key, "camera_preset")) {
            g_custom.camera_preset = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "camera_fov")) {
            g_custom.camera_fov = (float)atof(val);
            imported_any = true;
        } else if (!strcmp(key, "camera_dist")) {
            g_custom.camera_dist = (float)atof(val);
            imported_any = true;
        } else if (!strcmp(key, "camera_shoulder")) {
            g_custom.camera_shoulder = (float)atof(val);
            imported_any = true;
        } else if (!strcmp(key, "camera_height")) {
            g_custom.camera_height = (float)atof(val);
            imported_any = true;
        } else if (!strcmp(key, "camera_pitch_offset")) {
            g_custom.camera_pitch_offset = (float)atof(val);
            imported_any = true;
        } else if (!strcmp(key, "camera_bow_fov")) {
            g_custom.camera_bow_fov = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "camera_dyn_fov")) {
            g_custom.camera_dyn_fov = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "camera_cutscene_fov")) {
            g_custom.camera_cutscene_fov = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "map_pan_sens")) {
            g_custom.map_pan_sens = (float)atof(val);
            imported_any = true;
        } else if (!strcmp(key, "mods_romfs_enabled")) {
            g_custom.mods_romfs_enabled = atoi(val) != 0;
            imported_any = true;
        } else if (!strcmp(key, "gfx_mods_enabled")) {
            g_custom.gfx_mods_enabled = atoi(val) != 0;
            imported_any = true;
        } else if (!strcmp(key, "gfx_mods_bypass")) {
            g_custom.gfx_mods_bypass = atoi(val) != 0;
            imported_any = true;
        } else if (!strcmp(key, "gfx_clarity_stack")) {
            g_custom.gfx_clarity_stack = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "gfx_ssr_stack")) {
            g_custom.gfx_ssr_stack = atoi(val) != 0;
            imported_any = true;
        } else if (!strcmp(key, "gfx_ssr_intensity")) {
            g_custom.gfx_ssr_intensity = (float)atof(val);
            imported_any = true;
        } else if (!strcmp(key, "gfx_mods_preset")) {
            snprintf(g_custom.gfx_mods_preset, sizeof g_custom.gfx_mods_preset, "%s", val);
            imported_any = true;
        } else if (!strcmp(key, "gfx_depth_reversed")) {
            g_custom.gfx_depth_reversed = atoi(val) != 0;
            imported_any = true;
        } else if (!strcmp(key, "gfx_depth_upside_down")) {
            g_custom.gfx_depth_upside_down = atoi(val) != 0;
            imported_any = true;
        } else if (!strcmp(key, "gfx_depth_far")) {
            float v = (float)atof(val);
            if (v > 0.0f) g_custom.gfx_depth_far = v;
            imported_any = true;
        } else if (!strcmp(key, "gfx_depth_debug")) {
            g_custom.gfx_depth_debug = atoi(val) != 0;
            imported_any = true;
        } else if (!strcmp(key, "fsr4_bridge_enable")) {
            g_custom.fsr4_bridge_enable = atoi(val) != 0;
            imported_any = true;
        } else if (!strcmp(key, "fsr4_upscaler_mode")) {
            g_custom.fsr4_upscaler_mode = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "fsr4_target_scale")) {
            g_custom.fsr4_target_scale = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "fsr4_sharpness")) {
            g_custom.fsr4_sharpness = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "fsr4_npu_power")) {
            g_custom.fsr4_npu_power = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "fsr4_output_grid")) {
            g_custom.fsr4_output_grid = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "fsr4_jitter_enable")) {
            g_custom.fsr4_jitter_enable = atoi(val) != 0;
            imported_any = true;
        } else if (!strcmp(key, "fsr4_mip_lod_bias")) {
            g_custom.fsr4_mip_lod_bias = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "fsr4_debug_view")) {
            g_custom.fsr4_debug_view = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "winfg_mode")) {
            g_custom.winfg_mode = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "winfg_mult")) {
            g_custom.winfg_mult = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "winfg_flow_scale")) {
            g_custom.winfg_flow_scale = atoi(val);
            imported_any = true;
        } else if (!strcmp(key, "winfg_hud_sep")) {
            g_custom.winfg_hud_sep = atoi(val) != 0;
            imported_any = true;
        }
    }
    fclose(f);
    if (legacy_import && imported_any) {
        LOG("[custom-settings] imported legacy keys from %s\n", path);
    }
    return imported_any;
}

static void save_locked(void) {
    sanitize_locked();
    const char *path = custom_settings_file();
    FILE *f = fopen(path, "w");
    if (!f) {
        LOG("[custom-settings] cannot write %s\n", path);
        return;
    }
    int ai = (g_custom.aspect_preset >= 0 && g_custom.aspect_preset < CUST_ASPECT_COUNT) ? g_custom.aspect_preset : 0;
    fprintf(f, "# BOTWRecompAndroid modular custom settings (isolated from upstream botwrecompandroid.ini)\n");
    fprintf(f, "aspect_preset = %s\n", k_aspect_names[ai]);
    fprintf(f, "camera_preset = %d\n", g_custom.camera_preset);
    fprintf(f, "camera_fov = %.2f\n", g_custom.camera_fov);
    fprintf(f, "camera_dist = %.2f\n", g_custom.camera_dist);
    fprintf(f, "camera_shoulder = %.2f\n", g_custom.camera_shoulder);
    fprintf(f, "camera_height = %.2f\n", g_custom.camera_height);
    fprintf(f, "camera_pitch_offset = %.2f\n", g_custom.camera_pitch_offset);
    fprintf(f, "camera_bow_fov = %d\n", g_custom.camera_bow_fov);
    fprintf(f, "camera_dyn_fov = %d\n", g_custom.camera_dyn_fov);
    fprintf(f, "camera_cutscene_fov = %d\n", g_custom.camera_cutscene_fov);
    fprintf(f, "map_pan_sens = %.2f\n", g_custom.map_pan_sens);
    fprintf(f, "mods_romfs_enabled = %d\n", g_custom.mods_romfs_enabled ? 1 : 0);
    fprintf(f, "gfx_mods_enabled = %d\n", g_custom.gfx_mods_enabled ? 1 : 0);
    fprintf(f, "gfx_mods_bypass = %d\n", g_custom.gfx_mods_bypass ? 1 : 0);
    fprintf(f, "gfx_clarity_stack = %d\n", g_custom.gfx_clarity_stack);
    fprintf(f, "gfx_ssr_stack = %d\n", g_custom.gfx_ssr_stack ? 1 : 0);
    fprintf(f, "gfx_ssr_intensity = %.2f\n", g_custom.gfx_ssr_intensity);
    fprintf(f, "gfx_mods_preset = %s\n", g_custom.gfx_mods_preset);
    fprintf(f, "gfx_depth_reversed = %d\n", g_custom.gfx_depth_reversed ? 1 : 0);
    fprintf(f, "gfx_depth_upside_down = %d\n", g_custom.gfx_depth_upside_down ? 1 : 0);
    fprintf(f, "gfx_depth_far = %.1f\n", g_custom.gfx_depth_far);
    fprintf(f, "gfx_depth_debug = %d\n", g_custom.gfx_depth_debug ? 1 : 0);
    fprintf(f, "fsr4_bridge_enable = %d\n", g_custom.fsr4_bridge_enable ? 1 : 0);
    fprintf(f, "fsr4_upscaler_mode = %d\n", g_custom.fsr4_upscaler_mode);
    fprintf(f, "fsr4_target_scale = %d\n", g_custom.fsr4_target_scale);
    fprintf(f, "fsr4_sharpness = %d\n", g_custom.fsr4_sharpness);
    fprintf(f, "fsr4_npu_power = %d\n", g_custom.fsr4_npu_power);
    fprintf(f, "fsr4_output_grid = %d\n", g_custom.fsr4_output_grid);
    fprintf(f, "fsr4_jitter_enable = %d\n", g_custom.fsr4_jitter_enable ? 1 : 0);
    fprintf(f, "fsr4_mip_lod_bias = %d\n", g_custom.fsr4_mip_lod_bias);
    fprintf(f, "fsr4_debug_view = %d\n", g_custom.fsr4_debug_view);
    fprintf(f, "winfg_mode = %d\n", g_custom.winfg_mode);
    fprintf(f, "winfg_mult = %d\n", g_custom.winfg_mult);
    fprintf(f, "winfg_flow_scale = %d\n", g_custom.winfg_flow_scale);
    fprintf(f, "winfg_hud_sep = %d\n", g_custom.winfg_hud_sep ? 1 : 0);
    fclose(f);
}

const char *custom_settings_file(void) {
    const char *env = getenv("LARECOMP_CUSTOM_SETTINGS");
    if (env && *env) return env;
    const char *root = rt_data_root();
    if (root && *root) {
        snprintf(g_custom_path, sizeof g_custom_path, "%s/custom_settings.ini", root);
        return g_custom_path;
    }
    return "custom_settings.ini";
}

const CustomSettings *custom_settings_get(void) { return &g_custom; }
CustomSettings *custom_settings_get_mut(void) { return &g_custom; }

void custom_settings_load(void) {
    pthread_mutex_lock(&g_custom_lock);
    if (g_custom_loaded) {
        pthread_mutex_unlock(&g_custom_lock);
        return;
    }
    g_custom_loaded = true;
    g_custom = g_custom_defaults;
    const char *path = custom_settings_file();
    if (parse_ini_file_locked(path, false)) {
        sanitize_locked();
        LOG("[custom-settings] loaded %s (aspect %d cam_preset %d)\n", path, g_custom.aspect_preset, g_custom.camera_preset);
    } else {
        const char *legacy = settings_file();
        bool imported = legacy && *legacy ? parse_ini_file_locked(legacy, true) : false;
        if (!imported && g_settings.aspect == ASPECT_ORIGINAL) {
            g_custom.aspect_preset = CUST_ASPECT_ORIGINAL;
        }
        sanitize_locked();
        save_locked();
        LOG("[custom-settings] initialized %s (legacy_import=%d)\n", path, imported ? 1 : 0);
    }
    pthread_mutex_unlock(&g_custom_lock);
}

void custom_settings_save(void) {
    pthread_mutex_lock(&g_custom_lock);
    if (!g_custom_loaded) g_custom_loaded = true;
    save_locked();
    pthread_mutex_unlock(&g_custom_lock);
}

void custom_settings_on_engine_save(void) {
    pthread_mutex_lock(&g_custom_lock);
    if (!g_custom_loaded) g_custom_loaded = true;
    bool engine_orig = (g_settings.aspect == ASPECT_ORIGINAL);
    bool cust_orig = (g_custom.aspect_preset == CUST_ASPECT_ORIGINAL);
    if (engine_orig && !cust_orig) {
        g_custom.aspect_preset = CUST_ASPECT_ORIGINAL;
    } else if (!engine_orig && cust_orig) {
        g_custom.aspect_preset = CUST_ASPECT_UNLOCKED;
    }
    save_locked();
    pthread_mutex_unlock(&g_custom_lock);
}

void custom_settings_reset_defaults(void) {
    pthread_mutex_lock(&g_custom_lock);
    g_custom = g_custom_defaults;
    sync_engine_aspect_locked();
    save_locked();
    pthread_mutex_unlock(&g_custom_lock);
}

void custom_settings_set_aspect_preset(int preset) {
    pthread_mutex_lock(&g_custom_lock);
    g_custom.aspect_preset = (preset >= 0 && preset < CUST_ASPECT_COUNT) ? preset : CUST_ASPECT_UNLOCKED;
    sync_engine_aspect_locked();
    save_locked();
    pthread_mutex_unlock(&g_custom_lock);
}

void custom_settings_camera_apply_preset(int preset) {
    pthread_mutex_lock(&g_custom_lock);
    camera_apply_preset_locked(preset);
    sanitize_locked();
    pthread_mutex_unlock(&g_custom_lock);
}

void custom_settings_camera_sync_preset(void) {
    pthread_mutex_lock(&g_custom_lock);
    sanitize_locked();
    pthread_mutex_unlock(&g_custom_lock);
}

void custom_settings_camera_reset_defaults(void) {
    pthread_mutex_lock(&g_custom_lock);
    camera_apply_preset_locked(CAM_PRESET_VANILLA);
    g_custom.camera_cutscene_fov = CAM_CUTSCENE_VANILLA;
    sanitize_locked();
    pthread_mutex_unlock(&g_custom_lock);
}
