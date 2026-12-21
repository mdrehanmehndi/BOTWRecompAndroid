#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- FSR 4 Bridge (Phase 1) settings enums (persisted in custom_settings.ini) ----
enum {
    FSR4_MIP_BIAS_OFF  = 0,  //  0.00
    FSR4_MIP_BIAS_AUTO = 1,  //  clamp(log2(render_scale / 2.0f), -1.5f, 0.0f)
    FSR4_MIP_BIAS_M050 = 2,  // -0.50
    FSR4_MIP_BIAS_M075 = 3,  // -0.75
    FSR4_MIP_BIAS_M100 = 4,  // -1.00
    FSR4_MIP_BIAS_M125 = 5,  // -1.25
    FSR4_MIP_BIAS_M140 = 6,  // -1.40
    FSR4_MIP_BIAS_COUNT = 7
};

enum {
    FSR4_DBG_OFF      = 0,
    FSR4_DBG_MV       = 1,  // Motion Vectors (static = pure black, +X pan right = red, -X = green, Y = blue)
    FSR4_DBG_DEPTH    = 2,  // Linearized full-res reversed-Z depth
    FSR4_DBG_REACTIVE = 3,  // Disocclusion / silhouette / sky reactive mask (R8_UNORM)
    FSR4_DBG_JITTER   = 4,  // Sub-pixel Halton (2, 3) jitter delta visualization
    FSR4_DBG_COUNT    = 5
};

enum {
    FSR4_SYNC_NONE          = 0,
    FSR4_SYNC_GPU_UBO       = 1,  // Locked V + P extracted directly from G-buffer vertex cbuf on render thread
    FSR4_SYNC_GPU_P_RING_V  = 2,  // GPU P from cbuf + scene_frame-tagged ring V
    FSR4_SYNC_RING_TAG      = 3,  // Exact scene_frame match in CPU->render ring buffer
};

// Pure math / policy helpers (host unit-testable without Vulkan headers)
float fsr4_halton(uint32_t index, uint32_t base);
void  fsr4_bridge_compute_jitter(uint32_t phase_idx, uint32_t render_w, uint32_t render_h,
                                 bool scene_active, float *out_jx_px, float *out_jy_px,
                                 float *out_jx_ndc, float *out_jy_ndc);
float fsr4_bridge_mip_lod_bias_value(int mode, float render_scale);

// Pure C double-precision reprojection & camera-cut helpers (host unit-testable)
typedef struct {
    double m_curr_to_prev[16];  // Column-major 4x4: unjittered_VP_prev * inv(unjittered_VP_curr)
    bool   valid;
} Fsr4ReprojState;

void fsr4_bridge_mat4_mul_d(const double a[16], const double b[16], double out[16]);
bool fsr4_bridge_mat4_inv_d(const double m[16], double inv[16]);
void fsr4_bridge_view34_to_col44(const float v34[12], double out[16]);
void fsr4_bridge_build_proj_revz(float near_z, float far_z, float tan_half_y, float aspect,
                                 bool flip_y, double out[16]);
bool fsr4_bridge_detect_cut(const double view_prev[16], const double view_curr[16],
                            uint32_t prev_rw, uint32_t prev_rh, uint32_t rw, uint32_t rh,
                            bool had_prev, bool menu_resumed);
void fsr4_bridge_reproject_uv(const double curr_to_prev[16], float curr_uv_x, float curr_uv_y,
                              float depth_z, uint32_t render_w, uint32_t render_h,
                              float *out_mv_px_x, float *out_mv_px_y);

// Runtime queries (cheap, zero-overhead when disabled)
bool  fsr4_bridge_is_enabled(void);
bool  fsr4_bridge_jitter_active(void);
bool  fsr4_bridge_bypass_fxaa(void);
float fsr4_bridge_active_mip_lod_bias(void);

// Tagged CPU->render-thread camera ring buffer (safe under async command-list translation)
void fsr4_bridge_push_cpu_view(uint64_t scene_frame, const float view_3x4[12]);
void fsr4_bridge_push_cpu_proj(uint64_t scene_frame, float near_z, float far_z,
                               float tan_half_y, float aspect);

// Vulkan render-thread hooks (guarded so pure-C callers without vk.h stay clean)
#ifdef FSR4_BRIDGE_VULKAN
struct NvnTexture;
struct TexBackend;

void fsr4_bridge_note_scene_pass(struct NvnTexture *color0, struct NvnTexture *depth,
                                 float vp_w, float vp_h, uint64_t scene_frame);
bool fsr4_bridge_maybe_patch_gbuf_ubo(const float *ubo_f, uint64_t size_bytes,
                                      uint64_t scene_frame, bool allow_jitter,
                                      float *out_patched_proj_16, uint32_t *out_byte_off);
bool fsr4_bridge_on_scene_composite(VkCommandBuffer cb, struct NvnTexture *color_tex,
                                    struct TexBackend *color_b, uint32_t out_w, uint32_t out_h,
                                    struct TexBackend **out_override_img,
                                    VkImageView *out_override_view, float *out_sx, float *out_sy);
void fsr4_bridge_note_ahb_ext(bool available);
void fsr4_bridge_on_swapchain_resize(void);
#endif

#ifdef __cplusplus
}
#endif
