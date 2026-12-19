#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

float aspect_7_5_target_ratio(int aspect_preset);
float aspect_7_5_clamp_factor(float g);
void aspect_7_5_fit_box(float disp_w, float disp_h, float target_ar, float *fx, float *fy, float *fw, float *fh);
void aspect_7_5_ui_scale(float disp_w, float disp_h, float target_ar, bool map_active, bool center_map, bool ws_allowed,
                         bool castle_minimap, float *kx, float *ky);
void aspect_7_5_ui_rect(float disp_w, float disp_h, float target_ar, bool ui_centred, float factor, bool cropped, float *rx,
                        float *ry, float *rw, float *rh);
bool aspect_7_5_is_extra_backdrop_hash(uint64_t fs_hash);
float aspect_7_5_dimmer_min_w(void);
float aspect_7_5_dimmer_min_h(void);
float aspect_7_5_dimmer_max_center_x(void);
float aspect_7_5_map_bottom_bar_y_offset(void);
float aspect_7_5_map_top_bar_y_offset(void);
bool aspect_7_5_movie_ambient_config(float *out_intensity);
void aspect_7_5_reset(void);

#ifdef __cplusplus
}
#endif
