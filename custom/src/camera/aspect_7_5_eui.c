#include "aspect_7_5_eui.h"

#include <math.h>
#include <stddef.h>

#include "config_hot.h"
#include "custom_settings.h"

float aspect_7_5_target_ratio(int aspect_preset) {
    switch (aspect_preset) {
    case CUST_ASPECT_ORIGINAL: return 16.0f / 9.0f;
    case CUST_ASPECT_4_3:      return 4.0f / 3.0f;
    case CUST_ASPECT_7_5:      return 7.0f / 5.0f;
    case CUST_ASPECT_3_2:      return 3.0f / 2.0f;
    case CUST_ASPECT_16_10:    return 16.0f / 10.0f;
    case CUST_ASPECT_18_9:     return 18.0f / 9.0f;
    case CUST_ASPECT_195_9:    return 19.5f / 9.0f;
    case CUST_ASPECT_20_9:     return 20.0f / 9.0f;
    case CUST_ASPECT_21_9:     return 21.0f / 9.0f;
    default:                   return 0.0f;
    }
}

float aspect_7_5_clamp_factor(float g) {
    if (!isfinite(g) || g <= 0.0f) return 1.0f;
    if (g < 0.55f) return 0.55f;
    if (g > 2.20f) return 2.20f;
    return g;
}

void aspect_7_5_fit_box(float disp_w, float disp_h, float target_ar, float *fx, float *fy, float *fw, float *fh) {
    if (!(disp_w > 0.0f && disp_h > 0.0f) || !(target_ar > 0.1f)) {
        if (fx) *fx = 0.0f;
        if (fy) *fy = 0.0f;
        if (fw) *fw = disp_w;
        if (fh) *fh = disp_h;
        return;
    }
    float disp_ar = disp_w / disp_h;
    if (disp_ar > target_ar + 0.001f) {
        float h = disp_h;
        float w = disp_h * target_ar;
        if (fx) *fx = (disp_w - w) * 0.5f;
        if (fy) *fy = 0.0f;
        if (fw) *fw = w;
        if (fh) *fh = h;
    } else if (disp_ar < target_ar - 0.001f) {
        float w = disp_w;
        float h = disp_w / target_ar;
        if (fx) *fx = 0.0f;
        if (fy) *fy = (disp_h - h) * 0.5f;
        if (fw) *fw = w;
        if (fh) *fh = h;
    } else {
        if (fx) *fx = 0.0f;
        if (fy) *fy = 0.0f;
        if (fw) *fw = disp_w;
        if (fh) *fh = disp_h;
    }
}

void aspect_7_5_ui_scale(float disp_w, float disp_h, float target_ar, bool map_active, bool center_map, bool ws_allowed,
                         bool castle_minimap, float *kx, float *ky) {
    float bx = 0.0f, by = 0.0f, bw = disp_w, bh = disp_h;
    if (target_ar > 0.1f) {
        aspect_7_5_fit_box(disp_w, disp_h, target_ar, &bx, &by, &bw, &bh);
    }
    float k0 = (bw > 0.0f && bh > 0.0f) ? fminf(bw / 1280.0f, bh / 720.0f) : 1.0f;
    if (k0 < 0.001f) k0 = 1.0f;
    if (map_active && !castle_minimap && !center_map && ws_allowed && bw > 0.0f && bh > 0.0f) {
        float g = (bw / bh) / (16.0f / 9.0f);
        if (g < 0.999f) {
            *kx = *ky = bh / 720.0f;
            return;
        } else if (g > 1.001f) {
            *kx = bw / 1280.0f;
            *ky = bh / 720.0f;
            return;
        }
    }
    *kx = *ky = k0;
}

void aspect_7_5_ui_rect(float disp_w, float disp_h, float target_ar, bool ui_centred, float factor, bool cropped, float *rx,
                        float *ry, float *rw, float *rh) {
    float bx = 0.0f, by = 0.0f, bw = disp_w, bh = disp_h;
    if (target_ar > 0.1f) {
        aspect_7_5_fit_box(disp_w, disp_h, target_ar, &bx, &by, &bw, &bh);
    }
    float g = (bw > 0.0f && bh > 0.0f) ? (bw / bh) / (16.0f / 9.0f) : 1.0f;
    bool tall_full = ui_centred && factor < 0.999f && !cropped;
    if (g < 0.999f && !tall_full) {
        *rw = bw;
        *rh = bw * (9.0f / 16.0f);
        *rx = bx;
        *ry = by + (bh - *rh) * 0.5f;
    } else if (g > 1.001f && (!ui_centred || cropped)) {
        *rh = bh;
        *rw = bh * (16.0f / 9.0f);
        *rx = bx + (bw - *rw) * 0.5f;
        *ry = by;
    } else {
        *rx = bx;
        *ry = by;
        *rw = bw;
        *rh = bh;
    }
}

bool aspect_7_5_is_extra_backdrop_hash(uint64_t fs_hash) {
    if (!fs_hash) return false;
    const WidescreenConfig *cfg = config_widescreen();
    if (!cfg) return false;
    for (int i = 0; i < cfg->n_extra_backdrop_hashes && i < 16; i++) {
        if (cfg->extra_backdrop_hashes[i] == fs_hash) return true;
    }
    return false;
}

float aspect_7_5_dimmer_min_w(void) {
    const WidescreenConfig *cfg = config_widescreen();
    return (cfg && cfg->dimmer_min_w > 100.0f) ? cfg->dimmer_min_w : 1180.0f;
}

float aspect_7_5_dimmer_min_h(void) {
    const WidescreenConfig *cfg = config_widescreen();
    return (cfg && cfg->dimmer_min_h > 100.0f) ? cfg->dimmer_min_h : 660.0f;
}

float aspect_7_5_dimmer_max_center_x(void) {
    const WidescreenConfig *cfg = config_widescreen();
    return (cfg && cfg->dimmer_max_center_x > 0.1f) ? cfg->dimmer_max_center_x : 8.0f;
}

float aspect_7_5_map_bottom_bar_y_offset(void) {
    const WidescreenConfig *cfg = config_widescreen();
    return cfg ? cfg->map_bottom_bar_y_offset : 0.0f;
}

float aspect_7_5_map_top_bar_y_offset(void) {
    const WidescreenConfig *cfg = config_widescreen();
    return cfg ? cfg->map_top_bar_y_offset : 0.0f;
}

bool aspect_7_5_movie_ambient_config(float *out_intensity) {
    const WidescreenConfig *cfg = config_widescreen();
    if (!cfg || !cfg->movie_ambient_fill) return false;
    if (out_intensity) *out_intensity = cfg->movie_ambient_intensity;
    return true;
}

void aspect_7_5_reset(void) {
    // Aspect state is driven cleanly by boot_aspect in widescreen.c + config_hot.
}
