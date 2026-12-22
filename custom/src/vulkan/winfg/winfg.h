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

// Step A: Foreground depth-cliff detection from center linear depth and 3x3 minimum (closest) linear depth.
static inline bool winfg_is_depth_cliff(float d_center, float d_min3x3) {
    float ref = d_min3x3 > 0.5f ? d_min3x3 : 0.5f;
    return fabsf(d_center - d_min3x3) / ref > 0.18f;
}

// Step B: Decide whether pixel uses depth-masked local optical flow (rejecting background camera MVs).
static inline bool winfg_use_fg_flow(float reactive, bool on_cliff, float d_min3x3) {
    return reactive >= 0.35f || (on_cliff && d_min3x3 < 12.0f);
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

// Step C (foreground Link layer): Snap cleanly to crisp curr_color when warped photometric error is high.
static inline bool winfg_fg_should_snap(float photo_err, float content_diff) {
    return photo_err > 0.12f || content_diff > 0.28f;
}

// True SurfaceFlinger FIFO midpoint pacing schedule (never back-to-back 0, always >= 4 ms / vblank-snapped).
static inline void winfg_compute_midpoint_schedule(uint64_t now_ns, uint64_t last_real_ns,
                                                   uint64_t frame_dt_ns, uint64_t vsync_ns,
                                                   uint64_t anchor_ns,
                                                   uint64_t *out_gen_ns, uint64_t *out_real_ns) {
    uint64_t vs = (vsync_ns >= 4000000ull && vsync_ns <= 20000000ull) ? vsync_ns : 8333333ull; // default 120 Hz
    uint64_t min_gap = vs > 4000000ull ? vs : 4000000ull;
    uint64_t half_dt = frame_dt_ns / 2ull;
    if (half_dt < min_gap) half_dt = min_gap;
    // Snap half_dt up to nearest vsync multiple when close to 120 Hz cadence
    uint64_t steps = (half_dt + vs / 2ull) / vs;
    if (steps < 1ull) steps = 1ull;
    half_dt = steps * vs;

    uint64_t gen_at = now_ns + vs / 2ull;
    if (last_real_ns > 0 && gen_at < last_real_ns + min_gap) {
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
