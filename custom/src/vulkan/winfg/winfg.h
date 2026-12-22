// SPDX-License-Identifier: MIT
// Clean-room Win-FG Native Model 3 + experimental BOTW Hybrid Link-Shield 2x frame generation.
// Optical-flow chain adapted from The412Banner/win-fg (MIT, Copyright (c) 2026 The412Banner)
// and AMD FidelityFX SDK FSR3 Optical Flow algorithm (MIT, Copyright (C) AMD, Inc.).
// ZERO Lossless.dll, ZERO proprietary binaries, ZERO global Vulkan loader / dlopen.
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    WINFG_MODE_OFF         = 0,
    WINFG_MODE_FAST_2X     = 1, // Win-FG Native Model 3 (symmetric OF + C1 GM + C2 TV-L1)
    WINFG_MODE_HYBRID_LINK = 2, // Experimental BOTW Hybrid Link-Shield 2x (depth-cliff + 2-layer anti-halo)
    WINFG_MODE_COUNT       = 3
};

// Pure math / policy helpers (host unit-testable without Vulkan headers)

static inline float winfg_linearize_depth(float raw_z, float near_z, float far_z, bool rev_z) {
    float n = near_z > 0.05f ? near_z : 0.05f;
    float f = far_z > n + 1.0f ? far_z : n + 1.0f;
    float z = raw_z < 0.0f ? 0.0f : (raw_z > 1.0f ? 1.0f : raw_z);
    if (rev_z) {
        float den = n + z * (f - n);
        return (n * f) / (den > 1e-6f ? den : 1e-6f);
    }
    float den = f - z * (f - n);
    return (n * f) / (den > 1e-6f ? den : 1e-6f);
}

// Step A: Sharp foreground Link silhouette cliff detection (rejects smooth grassy hillside slopes!).
// Returns true only on a real depth discontinuity where center is on the NEAR foreground side (< 8m).
static inline bool winfg_is_fg_cliff(float d_center, float d_min3x3, float d_max3x3) {
    float ref = d_min3x3 > 0.5f ? d_min3x3 : 0.5f;
    float rel_span = (d_max3x3 - d_min3x3) / ref;
    return rel_span > 0.35f && d_center < 8.0f && d_center <= d_min3x3 * 1.10f;
}

// Step B: Decide whether pixel uses depth-masked local optical flow (rejecting background camera MVs).
// Smooth slopes return false (keep exact analytical camera MVs!); only Link silhouette / reactive pixels return true.
static inline bool winfg_use_fg_flow(float reactive, bool on_fg_cliff, float d_center, float d_min3x3) {
    return reactive >= 0.45f || (on_fg_cliff && d_center < 8.0f && d_center <= d_min3x3 * 1.10f);
}

// Step C (background layer): Reject foreground sample landing on a much closer object to eliminate halos.
// Returns: 0 = keep both (blend), 1 = reject prev (use curr), 2 = reject curr (use prev), 3 = both invalid (snap curr).
static inline int winfg_bg_anti_halo_select(float d_center, float d_prev_sample, float d_curr_sample) {
    float thresh = d_center * 0.80f;
    bool bad_p = (d_prev_sample < thresh);
    bool bad_c = (d_curr_sample < thresh);
    if (bad_p && bad_c) return 3;
    if (bad_p) return 1;
    if (bad_c) return 2;
    return 0;
}

// Step C (foreground Link layer): Tightened anti-ghost snap to crisp curr_color on fast swing/spin.
static inline bool winfg_fg_should_snap(float photo_err, float content_diff) {
    return photo_err > 0.06f || content_diff > 0.14f;
}

// Motion-vector warp algebra check (shared by FAST_2X and HYBRID_LINK):
// Given object at prev_x (t=0) and curr_x (t=1), F01 = curr - prev (prev->curr), F10 = prev - curr (curr->prev).
// At intermediate frame position p (t=alpha):
//   prev_sample_pos = p - alpha * F01
//   curr_sample_pos = p - (1.0f - alpha) * F10
static inline void winfg_warp_sample_positions(float p, float f01, float f10, float alpha,
                                               float *out_prev_pos, float *out_curr_pos) {
    if (out_prev_pos) *out_prev_pos = p - alpha * f01;
    if (out_curr_pos) *out_curr_pos = p - (1.0f - alpha) * f10;
}

// Diff-mask HUD stamp (wfg_hud_stamp.frag): unchanged bg keeps gen_col; HUD pixels stamp crisp final_col.
static inline float winfg_hud_stamp_mix(float gen_val, float hudless_val, float final_val, float max_neighbor_diff) {
    float d0 = fabsf(final_val - hudless_val);
    float diff = d0 > max_neighbor_diff ? d0 : max_neighbor_diff;
    float t = (diff - 0.015f) / (0.055f - 0.015f);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    float m = t * t * (3.0f - 2.0f * t); // smoothstep(0.015, 0.055, diff)
    return gen_val * (1.0f - m) + final_val * m;
}

// Non-drifting SurfaceFlinger FIFO midpoint pacing schedule (never back-to-back 0, never runaway past now + 2*vs).
static inline void winfg_compute_midpoint_schedule(uint64_t now_ns, uint64_t last_real_ns,
                                                   uint64_t frame_dt_ns, uint64_t vsync_ns,
                                                   uint64_t anchor_ns,
                                                   uint64_t *out_gen_ns, uint64_t *out_real_ns) {
    uint64_t vs = (vsync_ns >= 4000000ull && vsync_ns <= 20000000ull) ? vsync_ns : 8333333ull; // default 120 Hz
    uint64_t min_gap = vs > 4000000ull ? vs : 4000000ull;
    uint64_t clamped_dt = frame_dt_ns < 12000000ull ? 12000000ull : (frame_dt_ns > 50000000ull ? 50000000ull : frame_dt_ns);
    // Round half_dt to nearest vsync multiple (NOT always ceiling!) so 45 real FPS (22.2ms) uses 1 vsync (8.33ms) on 120Hz.
    uint64_t half_dt = clamped_dt / 2ull;
    uint64_t steps = (half_dt + vs / 2ull) / vs;
    if (steps < 1ull) steps = 1ull;
    half_dt = steps * vs;
    if (half_dt < min_gap) half_dt = min_gap;

    uint64_t gen_at = now_ns + vs / 2ull;
    uint64_t max_ahead = now_ns + 2ull * vs;
    // Respect last_real_ns only within bounded window so schedule can never drift ahead and starve acquire.
    if (last_real_ns > 0 && gen_at < last_real_ns + min_gap && (last_real_ns + min_gap) <= max_ahead) {
        gen_at = last_real_ns + min_gap;
    }
    if (anchor_ns > 0 && gen_at > anchor_ns) {
        uint64_t off = gen_at - anchor_ns;
        uint64_t k = (off + vs - 1ull) / vs;
        gen_at = anchor_ns + k * vs;
    }
    if (out_gen_ns) *out_gen_ns = gen_at;
    if (out_real_ns) *out_real_ns = gen_at + half_dt;
}

#ifdef WINFG_VULKAN
#include <vulkan/vulkan.h>

struct TexBackend;

typedef struct WinFgBridgeInputs {
    struct TexBackend *mv_img;         // R16G16_SFLOAT analytical camera MVs (render-space px)
    struct TexBackend *curr_depth_img; // D32_SFLOAT / depth
    struct TexBackend *prev_depth_img; // D32_SFLOAT / depth (1-frame delayed)
    struct TexBackend *reactive_img;   // R8_UNORM 3x3 color-box reactive mask
    uint32_t render_w;
    uint32_t render_h;
    float near_z;
    float far_z;
    bool depth_reversed;
    bool valid;
} WinFgBridgeInputs;

typedef struct WinFgFrameParams {
    VkCommandBuffer cb;
    struct TexBackend *curr_scene;     // Full-res pre-HUD 3D scene (1920x1080 FSR4, 2548x1800 SGSR2, etc.)
    bool curr_scene_readonly;          // true if SHADER_READ_ONLY_OPTIMAL, false if GENERAL
    uint32_t disp_w;
    uint32_t disp_h;
    float alpha;                       // Temporal midpoint position (0.40..0.50)
    int mode;                          // WINFG_MODE_*
    bool hud_sep_active;
    bool paced;
    uint64_t frame_seq;
    const WinFgBridgeInputs *bridge;   // Optional (NULL when fsr4_bridge OFF)
} WinFgFrameParams;

bool winfg_is_enabled(void);
int  winfg_mode_now(void);
bool winfg_hud_sep_enabled(void);
bool winfg_dispatch(const WinFgFrameParams *p, struct TexBackend **out_gen, struct TexBackend **out_prev_real);
void winfg_on_reset(void);
void winfg_on_resize(void);
void winfg_note_present_fps(double real_fps, double pres_fps);

#endif // WINFG_VULKAN

#ifdef __cplusplus
}
#endif
