#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CAMERA_FOV_MAX_HALF 1.04719755f  // 60 deg half = 120 deg max vertical FOV when user Camera FOV is active

bool cam_pov_190_any_fov_feature_enabled(void);
bool cam_pov_190_any_pose_feature_enabled(void);
float cam_pov_190_effective_fov_mul(float orig_fovy, bool is_169_proj, float far_z, bool map3d_open, bool advance_tick);
void cam_pov_190_record_proj(float tan_half, float aspect);
bool cam_pov_190_lookat(uint64_t cam, uint64_t dst, float out_eye[3], float out_at[3]);
bool cam_pov_190_stamina_clearance_wanted(void);
bool cam_pov_190_stamina_clearance(float gauge_lx, float gauge_ly, float *out_dx, float *out_dy);
float cam_pov_190_fov_sens_scale(void);
void cam_pov_190_reset(void);

#ifdef __cplusplus
}
#endif
