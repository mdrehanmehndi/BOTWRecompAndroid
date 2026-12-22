#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- FSR 4 Bridge (Phase 1.1) settings enums (persisted in custom_settings.ini) ----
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
    FSR4_UPSCALER_OFF   = 0,  // Bridge / Debug Only (no temporal upscale)
    FSR4_UPSCALER_SGSR2 = 1,  // SGSR 2 (3-Pass YCoCg GPU Temporal)
    FSR4_UPSCALER_NPU   = 2,  // FSR 4.1.2 Lite INT8 (Hexagon HTP v75 NPU)
    FSR4_UPSCALER_COUNT = 3
};

enum {
    FSR4_SCALE_15X    = 0,  // 1.5x (Fast)
    FSR4_SCALE_20X    = 1,  // 2.0x (Sharp)
    FSR4_SCALE_WINDOW = 2,  // Match Window
    FSR4_SCALE_COUNT  = 3
};

enum {
    FSR4_SHARP_OFF    = 0,  // 0.00 (bypassed)
    FSR4_SHARP_LOW    = 1,  // 0.35
    FSR4_SHARP_MEDIUM = 2,  // 0.65 (default)
    FSR4_SHARP_HIGH   = 3,  // 0.90
    FSR4_SHARP_COUNT  = 4
};

enum {
    FSR4_NPU_PWR_AUTO  = 0, // Auto (Thermal Guard: Balanced, steps down >=84C -> Eco, recovers <=78C)
    FSR4_NPU_PWR_ECO   = 1, // Eco (POWER_SAVER / SVS)
    FSR4_NPU_PWR_BAL   = 2, // Balanced
    FSR4_NPU_PWR_PERF  = 3, // Performance
    FSR4_NPU_PWR_COUNT = 4
};

enum {
    FSR4_GRID_75_FAST     = 0, // 7:5 Fast (1600x1120)
    FSR4_GRID_75_SHARP    = 1, // 7:5 Sharp (1984x1408)
    FSR4_GRID_169_CLASSIC = 2, // 16:9 Classic (1920x1080)
    FSR4_GRID_COUNT       = 3
};

enum {
    FSR4_DBG_OFF      = 0,
    FSR4_DBG_MV       = 1,  // Motion Vectors (static = pure black, smooth soft R/G/B/C directional colors)
    FSR4_DBG_DEPTH    = 2,  // Linearized full-res depth (near = bright, far = dark, sky = pure black)
    FSR4_DBG_REACTIVE = 3,  // Disocclusion / silhouette / sky reactive mask (R8_UNORM)
    FSR4_DBG_JITTER   = 4,  // Sub-pixel Halton (2, 3) jitter delta visualization (upper-left below FPS)
    FSR4_DBG_COUNT    = 5
};

enum {
    FSR4_SYNC_NONE     = 0,
    FSR4_SYNC_CPU_RING = 1,  // Exact guest_frame_seq-locked canonical CPU (view, proj) snapshot
};

enum {
    FSR4_JITTER_MATCH_NONE = 0,
    FSR4_JITTER_MATCH_PROJ = 1,
    FSR4_JITTER_MATCH_VP   = 2,
};

// Pure math / policy helpers (host unit-testable without Vulkan headers)
float fsr4_halton(uint32_t index, uint32_t base);
void  fsr4_bridge_compute_jitter(uint32_t phase_idx, uint32_t render_w, uint32_t render_h,
                                 bool scene_active, float *out_jx_px, float *out_jy_px,
                                 float *out_jx_ndc, float *out_jy_ndc);
float fsr4_bridge_mip_lod_bias_value(int mode, float render_scale);
float fsr4_bridge_sharpness_value(int mode);
void  fsr4_cas_sharpen_5tap(const float c[3], const float n[3], const float s[3],
                            const float e[3], const float w[3], float sharpness,
                            float out_rgb[3]);

int   fsr4_depth_fmt_bits(uint32_t vk_fmt);
bool  fsr4_depth_pass_better(uint32_t cur_vw, uint32_t cur_vh, uint32_t cur_aw, uint32_t cur_ah, uint32_t cur_fmt,
                             uint32_t cand_vw, uint32_t cand_vh, uint32_t cand_aw, uint32_t cand_ah, uint32_t cand_fmt,
                             bool have_cur);

void  fsr4_bridge_mat4_mul_d(const double a[16], const double b[16], double out[16]);
bool  fsr4_bridge_mat4_inv_d(const double m[16], double inv[16]);
void  fsr4_bridge_view34_to_col44(const float v34[12], double out[16]);
void  fsr4_bridge_build_proj(float near_z, float far_z, float tan_half_y, float aspect,
                             bool flip_y, bool depth_reversed, double out[16]);
void  fsr4_bridge_build_proj_revz(float near_z, float far_z, float tan_half_y, float aspect,
                                  bool flip_y, double out[16]);
const char *fsr4_bridge_detect_cut_reason(const double view_prev[16], const double view_curr[16],
                                          uint32_t prev_rw, uint32_t prev_rh, uint32_t rw, uint32_t rh,
                                          bool had_prev, bool menu_resumed);
bool  fsr4_bridge_detect_cut(const double view_prev[16], const double view_curr[16],
                             uint32_t prev_rw, uint32_t prev_rh, uint32_t rw, uint32_t rh,
                             bool had_prev, bool menu_resumed);
// Pure helper: smooth FOV shifts (e.g. stables, bow aim, sprinting) MUST keep jitter active across frames.
// Only true hard camera cuts reset history & suppress jitter for 1 frame (frames_since_hard_cut == 0).
static inline bool fsr4_bridge_should_jitter(bool jitter_enabled, bool settled_gameplay,
                                             bool hard_camera_cut, uint32_t frames_since_hard_cut) {
    if (!jitter_enabled || !settled_gameplay) return false;
    if (hard_camera_cut || frames_since_hard_cut == 0u) return false;
    return true;
}

typedef struct Fsr4HudInfo {
    bool     enabled;
    int      upscaler_mode;   // FSR4_UPSCALER_*
    bool     used_npu;
    bool     npu_fallback;
    bool     jitter_enabled;
    bool     jitter_matching;
    uint32_t render_w, render_h;
    uint32_t upscaled_w, upscaled_h;
    uint32_t output_w, output_h;
    float    htp_ms;
} Fsr4HudInfo;
void  fsr4_bridge_get_hud_info(Fsr4HudInfo *out);
void  fsr4_bridge_reproject_uv_y(const double curr_to_prev[16], float curr_uv_x, float curr_uv_y,
                                 float depth_z, uint32_t render_w, uint32_t render_h,
                                 bool ndc_y_up, float *out_mv_px_x, float *out_mv_px_y);
void  fsr4_bridge_reproject_uv(const double curr_to_prev[16], float curr_uv_x, float curr_uv_y,
                               float depth_z, uint32_t render_w, uint32_t render_h,
                               float *out_mv_px_x, float *out_mv_px_y);
bool  fsr4_bridge_match_and_jitter_mat4(const float mat[16], const double canon_proj[16],
                                        const double canon_vp[16], float jx_ndc, float jy_ndc,
                                        bool ndc_y_up, float out_patched[16],
                                        int *out_kind, bool *out_col_major);
bool  fsr4_bridge_extract_gpu_proj_zf(const float mat[16], int kind, bool col_major,
                                      const double view_curr[16], bool depth_minus_one,
                                      bool depth_reversed, float *out_near, float *out_far);
bool  fsr4_bridge_compose_curr_to_prev(const double view_prev[16], const double proj_prev[16],
                                       const double view_curr[16], const double proj_curr[16],
                                       double out_curr_to_prev[16]);
float fsr4_bridge_color_box_reactive(const float curr_3x3[9][3], const float prev_rgb[3]);

// Runtime queries (cheap, zero-overhead when disabled)
bool  fsr4_bridge_is_enabled(void);
bool  fsr4_bridge_temporal_upscaler_active(void);
bool  fsr4_bridge_jitter_active(void);
bool  fsr4_bridge_bypass_fxaa(void);
float fsr4_bridge_active_mip_lod_bias(void);
bool  fsr4_bridge_output_is_readonly(void);
bool  fsr4_bridge_last_used_npu(void);

// Guest-side monotonic frame sequence & canonical CPU camera snapshot ring (async 1-frame-ahead safe)
uint64_t fsr4_bridge_guest_frame_seq(void);
uint64_t fsr4_bridge_guest_frame_present(void);
void     fsr4_bridge_set_render_guest_seq(uint64_t guest_seq);
uint64_t fsr4_bridge_render_guest_seq(void);

void fsr4_bridge_push_cpu_view(uint64_t scene_frame, const float view_3x4[12]);
void fsr4_bridge_push_cpu_proj(uint64_t scene_frame, float near_z, float far_z,
                               float tan_half_y, float aspect);
void fsr4_bridge_push_cpu_proj_ex(uint64_t scene_frame, uint64_t proj_ptr, float near_z,
                                  float far_z, float tan_half_y, float aspect);
// Pure helper: returns true if a candidate world projection should replace the current frame's locked proj.
bool fsr4_bridge_accept_proj(bool have_cur_in_frame, float cur_near, float cur_far, float cur_tany, float cur_asp,
                             bool have_prev_locked, float lock_near, float lock_far, float lock_tany, float lock_asp,
                             float cand_near, float cand_far, float cand_tany, float cand_asp);
// Pure helper: compute exact 1.00x UV framing scale (ov_sx, ov_sy) for an upscaled image.
void fsr4_bridge_compute_override_scale(uint32_t out_w, uint32_t out_h, uint32_t color_w, uint32_t color_h,
                                        float *out_sx, float *out_sy);

// Pure helpers: FSR 4 NPU thermal guard (hysteresis >=84C step-down, <=78C recovery) & 7:5 output grid math.
enum {
    FSR4_THERMAL_STEP_DOWN_C = 84,
    FSR4_THERMAL_RECOVER_C   = 78,
};

typedef struct Fsr4ThermalGovState {
    bool     throttled;
    int      last_temp_c;
    uint64_t last_sample_ns;
} Fsr4ThermalGovState;

const char *fsr4_npu_thermal_step(Fsr4ThermalGovState *st, int npu_power_setting, int temp_c);
void        fsr4_npu_grid_dims(int grid_mode, uint32_t *out_w, uint32_t *out_h);
bool        fsr4_npu_grid_aligned(uint32_t out_w, uint32_t out_h);
void        fsr4_npu_ahb_layout(uint32_t out_w, uint32_t out_h,
                                uint32_t *out_in_bytes, uint32_t *out_out_offset,
                                uint32_t *out_slot_stride, uint32_t *out_ahb_bytes);
int         fsr4_read_soc_temp_c(void);

// Non-blocking 2-slot ping-pong async NPU ring selector (pure C, host unit-testable).
// Eliminates the 6-7 ms render-thread stall waiting on slot_prev when HTP/GPU is still in flight:
//   - disp_slot: newest completed unconsumed slot (seq > last_disp_seq), or -1 if none ready yet
//   - write_slot: free slot for prepass(N) (never busy), or -1 only when BOTH slots are in flight
//   - wait_slot: when write_slot < 0, oldest in-flight slot to wait on so latency stays bounded
typedef struct Fsr4AsyncSlotState {
    bool     submitted[2];
    bool     done[2];
    bool     meta_valid[2];
    uint32_t seq[2];
    uint32_t last_disp_seq;
} Fsr4AsyncSlotState;

typedef struct Fsr4AsyncSlotPick {
    int disp_slot;
    int write_slot;
    int wait_slot;
} Fsr4AsyncSlotPick;

static inline Fsr4AsyncSlotPick fsr4_npu_pick_slots(const Fsr4AsyncSlotState *st) {
    Fsr4AsyncSlotPick p = { -1, -1, -1 };
    if (!st) return p;

    // 1. Pick the newest completed, valid, unconsumed slot (strictly monotonic frame order).
    for (int s = 0; s < 2; s++) {
        if (!st->submitted[s] || !st->done[s] || !st->meta_valid[s]) continue;
        if ((int32_t)(st->seq[s] - st->last_disp_seq) <= 0) continue;
        if (p.disp_slot < 0 || (int32_t)(st->seq[s] - st->seq[p.disp_slot]) > 0) {
            p.disp_slot = s;
        }
    }

    // 2. Pick a free slot for prepass(N) without blocking. Prefer a slot distinct from disp_slot
    //    so K1/K2 and prepass(N) don't even contend on the same AHB buffer when both are idle.
    for (int pass = 0; pass < 2 && p.write_slot < 0; pass++) {
        for (int s = 0; s < 2; s++) {
            bool is_free = !st->submitted[s] || st->done[s];
            if (!is_free) continue;
            if (pass == 0 && s == p.disp_slot) continue;
            p.write_slot = s;
            break;
        }
    }

    // 3. Only if BOTH slots are simultaneously in flight, wait on the oldest one.
    if (p.write_slot < 0) {
        if ((int32_t)(st->seq[0] - st->seq[1]) <= 0) p.wait_slot = 0;
        else p.wait_slot = 1;
    }
    return p;
}

// Vulkan render-thread hooks (guarded so pure-C callers without vk.h stay clean)
#ifdef FSR4_BRIDGE_VULKAN
struct NvnTexture;
struct TexBackend;

void fsr4_bridge_set_depth_mode(bool depth_minus_one);
bool fsr4_bridge_is_canonical_depth(const struct NvnTexture *depth);
void fsr4_bridge_log_jit_perf(uint64_t ubo_calls, uint64_t ubo_matches, uint64_t transient_copies,
                              uint64_t bytes_copied, uint64_t misses, uint64_t distinct_matched);
void fsr4_bridge_prof_frame_begin(VkCommandBuffer cb, uint64_t render_frame);
void fsr4_bridge_note_scene_pass(struct NvnTexture *color0, int ncolor, struct NvnTexture *depth,
                                 float vp_w, float vp_h, uint64_t render_frame, bool clearing_depth,
                                 float depth_clear_val);
void fsr4_bridge_on_depth_clear(VkCommandBuffer cb, struct NvnTexture *depth);
bool fsr4_bridge_maybe_patch_gbuf_ubo(int slot_idx, const float *ubo_f, uint64_t size_bytes,
                                      uint64_t render_frame, bool allow_jitter,
                                      float *out_patched_16, uint32_t *out_byte_off);
bool fsr4_bridge_on_scene_composite(VkCommandBuffer cb, struct NvnTexture *color_tex,
                                    struct TexBackend *color_b, uint32_t out_w, uint32_t out_h,
                                    struct TexBackend **out_override_img,
                                    VkImageView *out_override_view, float *out_sx, float *out_sy);
void fsr4_bridge_note_ahb_ext(bool available);
void fsr4_bridge_on_swapchain_resize(void);
bool fsr4_bridge_get_winfg_inputs(struct TexBackend **out_mv,
                                  struct TexBackend **out_curr_depth,
                                  struct TexBackend **out_prev_depth,
                                  struct TexBackend **out_reactive,
                                  uint32_t *out_rw, uint32_t *out_rh,
                                  float *out_near, float *out_far,
                                  bool *out_rev_z);
#endif

#ifdef __cplusplus
}
#endif
