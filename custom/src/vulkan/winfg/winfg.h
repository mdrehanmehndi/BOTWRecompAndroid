// SPDX-License-Identifier: MIT
// Clean-room Win-FG Native Model 3 + experimental BOTW Hybrid Link-Shield (2.0x / 1.5x) frame generation.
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
    WINFG_MODE_HYBRID_LINK = 2, // Experimental BOTW Hybrid Link-Shield (depth-cliff + 2-layer anti-halo)
    WINFG_MODE_COUNT       = 3
};

enum {
    WINFG_MULT_20X   = 0, // 2.0x (1 gen per real frame)
    WINFG_MULT_15X   = 1, // 1.5x (3:2 cadence: 1 gen per 2 real frames)
    WINFG_MULT_COUNT = 2
};

enum {
    WINFG_FLOW_50    = 0, // 50% (Fastest)
    WINFG_FLOW_75    = 1, // 75% (Balanced, default)
    WINFG_FLOW_100   = 2, // 100% (Sharpest, capped <= 1920x1080)
    WINFG_FLOW_COUNT = 3
};

typedef struct WinFgHudInfo {
    bool     enabled;
    bool     active;        // generating frames (not paused)
    bool     paused;
    int      mode;          // WINFG_MODE_*
    int      req_mult;      // WINFG_MULT_*
    int      eff_mult;      // WINFG_MULT_* (may step down to 1.5x on 60 Hz!)
    int      flow_scale;    // WINFG_FLOW_*
    float    real_fps;
    float    pres_fps;
    float    gpu_ms;
    float    display_hz;
    char     pause_reason[20];
} WinFgHudInfo;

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

// Compute flow / history working resolution from scene size and Flow Scale mode (capped <= 1920x1080).
static inline void winfg_compute_flow_dims(uint32_t sw, uint32_t sh, int flow_scale_mode,
                                           uint32_t *out_fw, uint32_t *out_fh) {
    float frac = (flow_scale_mode == WINFG_FLOW_50) ? 0.50f
               : (flow_scale_mode == WINFG_FLOW_100) ? 1.00f : 0.75f;
    float base_w = (float)(sw ? sw : 1920u);
    float base_h = (float)(sh ? sh : 1080u);
    if (base_w > 1920.0f || base_h > 1080.0f) {
        float fit = fminf(1920.0f / base_w, 1080.0f / base_h);
        base_w *= fit;
        base_h *= fit;
    }
    uint32_t fw = (uint32_t)lroundf(base_w * frac);
    uint32_t fh = (uint32_t)lroundf(base_h * frac);
    fw = (fw + 1u) & ~1u;
    fh = (fh + 1u) & ~1u;
    if (fw < 16u) fw = 16u;
    if (fh < 16u) fh = 16u;
    if (out_fw) *out_fw = fw;
    if (out_fh) *out_fh = fh;
}

// Step A: Sharp foreground Link silhouette cliff detection (rejects smooth grassy hillside slopes!).
// Returns true only on a real depth discontinuity where center is on the NEAR foreground side (< 6.5m).
static inline bool winfg_is_fg_cliff(float d_center, float d_min3x3, float d_max3x3) {
    float ref = d_min3x3 > 0.5f ? d_min3x3 : 0.5f;
    float rel_span = (d_max3x3 - d_min3x3) / ref;
    return d_center < 6.5f && rel_span > 0.40f && d_center <= d_min3x3 * 1.15f;
}

// Player-capsule center screen band (keeps swaying grass outside Link's silhouette from leaking into fg_mask).
static inline bool winfg_in_link_capsule(float uv_x, float uv_y) {
    return fabsf(uv_x - 0.5f) < 0.16f && uv_y > 0.25f && uv_y < 0.92f;
}

// Step B: Decide whether pixel uses depth-masked local optical flow (rejecting background camera MVs).
// Never feeds global grass-noisy reactive >= 0.45 into fg_mask! Only:
//   - sharp near-camera silhouette cliff (d < 6.5m, rel_span > 0.40), OR
//   - player-capsule center band with strong reactive (>= 0.65).
static inline bool winfg_use_fg_flow(float reactive, bool on_fg_cliff, float d_center, float d_min3x3,
                                     float uv_x, float uv_y) {
    if (on_fg_cliff && d_center < 6.5f && d_center <= d_min3x3 * 1.15f) return true;
    return d_center < 6.5f && winfg_in_link_capsule(uv_x, uv_y) && reactive >= 0.65f;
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

// Step C (foreground Link layer): Balanced anti-ghost snap to crisp curr_color on fast swing/spin.
static inline bool winfg_fg_should_snap(float photo_err, float content_diff) {
    return photo_err > 0.09f || content_diff > 0.20f;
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

// Diff-mask HUD stamp (wfg_hud_stamp.frag): tightened smoothstep(0.004, 0.022, diff) so semi-transparent
// minimap borders/pins stamp verbatim (m = 1.0) without shimmering.
static inline float winfg_hud_stamp_mix(float gen_val, float hudless_val, float final_val, float max_neighbor_diff) {
    float d0 = fabsf(final_val - hudless_val);
    float diff = d0 > max_neighbor_diff ? d0 : max_neighbor_diff;
    float t = (diff - 0.004f) / (0.022f - 0.004f);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    float m = t * t * (3.0f - 2.0f * t); // smoothstep(0.004, 0.022, diff)
    if (m >= 0.99f) return final_val;
    return gen_val * (1.0f - m) + final_val * m;
}

// True if cadence requests generating an intermediate frame on this real-frame sequence index.
// 2.0x generates on every real frame; 1.5x (3:2 cadence) generates on odd real frames only.
static inline bool winfg_should_generate_cadence(int eff_mult, uint64_t real_seq) {
    if (eff_mult == WINFG_MULT_15X) return (real_seq & 1ull) == 1ull;
    return true;
}

// 60 Hz safety guard: if display is genuinely stuck at <= 60 Hz (vsync > 12 ms) and 2.0x is requested
// while real_fps > 22, step down to 1.5x so Win-FG never traps the game at 20 real FPS!
// Also returns -1 when no refresh slot remains (e.g. > 48 real FPS on a 60 Hz screen).
static inline int winfg_effective_mult(int req_mult, uint64_t vsync_ns, double real_fps) {
    if (vsync_ns > 12000000ull) {
        if (real_fps > 48.0) return -1;
        if (req_mult == WINFG_MULT_20X && real_fps > 22.0) return WINFG_MULT_15X;
    }
    return (req_mult == WINFG_MULT_15X) ? WINFG_MULT_15X : WINFG_MULT_20X;
}

// Dark-fade / sudden-cut / warmup skip gate (prevents warping across fades, loads, or cuts).
// Returns true if generation should be skipped (and updates *io_warmup_rem / *io_valid_hist).
static inline bool winfg_update_fade_cut_gate(float mean_luma, float prev_mean_luma, bool have_prev_luma,
                                              bool ext_reset, uint32_t *io_warmup_rem, uint32_t *io_valid_hist) {
    bool is_dark = isfinite(mean_luma) && mean_luma >= 0.0f && mean_luma < 0.04f;
    bool is_cut  = have_prev_luma && isfinite(mean_luma) && isfinite(prev_mean_luma) &&
                   fabsf(mean_luma - prev_mean_luma) > 0.20f;
    if (ext_reset || is_dark || is_cut) {
        if (io_valid_hist) *io_valid_hist = 0u;
        if (io_warmup_rem) *io_warmup_rem = 3u;
        return true;
    }
    if (io_warmup_rem && *io_warmup_rem > 0u) {
        (*io_warmup_rem)--;
        if (io_valid_hist) (*io_valid_hist)++;
        return true;
    }
    if (io_valid_hist) (*io_valid_hist)++;
    return false;
}

// True if source VkFormat is an _SRGB color format requiring UNORM-view compute copy (never hardware sRGB decode).
static inline bool winfg_is_srgb_vk_format(uint32_t vk_fmt) {
    // VK_FORMAT_R8G8B8A8_SRGB=43, B8G8R8A8_SRGB=50, A8B8G8R8_SRGB_PACK32=57
    return vk_fmt == 43u || vk_fmt == 50u || vk_fmt == 57u;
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

enum {
    FG_BACKEND_OFF   = 0,
    FG_BACKEND_WINFG = 1,
    FG_BACKEND_LSFG  = 2,
    FG_BACKEND_S2NFG = 3
};

// Mutual-exclusion policy: Win-FG takes priority if enabled; otherwise upstream LSFG or S2NFG.
// Never allows two frame generators to run simultaneously.
static inline int winfg_select_fg_backend(int winfg_mode, bool upstream_lsfg_on, int upstream_fg_engine) {
    if (winfg_mode != WINFG_MODE_OFF) return FG_BACKEND_WINFG;
    if (upstream_lsfg_on) return (upstream_fg_engine == 1) ? FG_BACKEND_S2NFG : FG_BACKEND_LSFG;
    return FG_BACKEND_OFF;
}

// When Win-FG is OFF (FG Off or Upstream LSFG/S2NFG ON), Win-FG runs 0 passes / 0 GPU ms and FSR 4's
// CAS-sharpened 1920x1080 SHADER_READ_ONLY_OPTIMAL output routes directly through exec.c's standard
// post_process() / present path (cleanly feeding upstream LSFG/S2NFG when enabled).
static inline bool fsr4_routes_direct_present(bool fsr4_active, int active_fg_backend, bool out_readonly) {
    return fsr4_active && out_readonly && active_fg_backend != FG_BACKEND_WINFG;
}

enum {
    NPU_UP_NONE  = 0,
    NPU_UP_FSR4  = 1,
    NPU_UP_S2NSR = 2
};

// Mutual-exclusion policy for Hexagon HTP upscalers: FSR 4.1.2 Lite NPU and upstream S2NSR
// must never be active simultaneously on HTP. (6 == UPSCALE_S2NSR in runtime/settings.h.)
static inline int winfg_select_npu_upscaler(bool fsr4_enabled, int upstream_upscaler) {
    if (fsr4_enabled) return NPU_UP_FSR4;
    if (upstream_upscaler == 6) return NPU_UP_S2NSR;
    return NPU_UP_NONE;
}

void winfg_get_hud_info(WinFgHudInfo *out);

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
    int mult;                          // WINFG_MULT_* (effective multiplier after 60 Hz guard)
    int flow_scale;                    // WINFG_FLOW_*
    bool copy_only;                    // true on even real frames of 1.5x cadence (updates history, skips OF & synth)
    bool hud_sep_active;
    bool paced;
    uint64_t frame_seq;
    const WinFgBridgeInputs *bridge;   // Optional (NULL when fsr4_bridge OFF)
} WinFgFrameParams;

bool winfg_is_enabled(void);
int  winfg_mode_now(void);
int  winfg_mult_now(void);
int  winfg_flow_scale_now(void);
bool winfg_hud_sep_enabled(void);
bool winfg_dispatch(const WinFgFrameParams *p, struct TexBackend **out_gen, struct TexBackend **out_prev_real);
void winfg_on_reset(void);
void winfg_on_resize(void);
void winfg_on_pause(const char *reason);
void winfg_note_present_fps(double real_fps, double pres_fps, int eff_mult, float display_hz);

#endif // WINFG_VULKAN

#ifdef __cplusplus
}
#endif
