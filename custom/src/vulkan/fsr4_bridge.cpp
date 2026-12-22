// Phase 1.1 FSR 4 Bridge:
// - Full-res main G-buffer depth selection & clear/overwrite snapshot protection (never D16 637x450)
// - Canonical guest_frame_seq-locked CPU_RING camera sync (zero GPU_UBO guessing, zero async race)
// - Surgical numerical Proj / J*VP 32-phase Halton (2,3) jitter (zero camera warp)
// - Reprojection compute pass with negative-height viewport NDC-Y polarity (ndc_y_up = true)
// - Strictly monotonic Linear Depth (near=bright, far=dark, sky=pure black) & soft MV debug view
// - Jitter Delta debug box moved to upper-left below FPS counter (clear of virtual thumbstick)
#include <atomic>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define FSR4_BRIDGE_VULKAN 1
#define WINFG_VULKAN 1

extern "C" {
#include "custom_settings.h"
#include "hle.h"
#include "rt.h"
#include "vulkan/shaders.h"
#include "vulkan/vk.h"
#include "fsr4_bridge.h"
#include "sgsr2/sgsr2_pass.h"
#include "fsr4npu/fsr4npu_runner.h"
#include "winfg/winfg.h"

extern uint64_t vk_scene_frame(void);
extern uint64_t renderer_present_count(void);
extern void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
extern bool framepace_on_title(void);
extern bool framepace_in_menu(void);
extern bool widescreen_is_map_active(void);
extern bool widescreen_is_title_active(void);
extern bool widescreen_in_cutscene(void);
}

// ============================================================================
// Pure Math & Policy Helpers (also directly unit-tested on host)
// ============================================================================

float fsr4_halton(uint32_t index, uint32_t base) {
    float f = 1.0f;
    float r = 0.0f;
    uint32_t i = index;
    while (i > 0u) {
        f /= (float)base;
        r += f * (float)(i % base);
        i /= base;
    }
    return r;
}

void fsr4_bridge_compute_jitter(uint32_t phase_idx, uint32_t render_w, uint32_t render_h,
                                bool scene_active, float *out_jx_px, float *out_jy_px,
                                float *out_jx_ndc, float *out_jy_ndc) {
    if (!scene_active || render_w == 0u || render_h == 0u) {
        if (out_jx_px) *out_jx_px = 0.0f;
        if (out_jy_px) *out_jy_px = 0.0f;
        if (out_jx_ndc) *out_jx_ndc = 0.0f;
        if (out_jy_ndc) *out_jy_ndc = 0.0f;
        return;
    }
    uint32_t idx = (phase_idx % 32u) + 1u;
    float jx = fsr4_halton(idx, 2u) - 0.5f;
    float jy = fsr4_halton(idx, 3u) - 0.5f;
    if (jx < -0.5f) jx = -0.5f;
    if (jx >  0.5f) jx =  0.5f;
    if (jy < -0.5f) jy = -0.5f;
    if (jy >  0.5f) jy =  0.5f;
    if (out_jx_px) *out_jx_px = jx;
    if (out_jy_px) *out_jy_px = jy;
    if (out_jx_ndc) *out_jx_ndc = (2.0f * jx) / (float)render_w;
    if (out_jy_ndc) *out_jy_ndc = (2.0f * jy) / (float)render_h;
}

float fsr4_bridge_mip_lod_bias_value(int mode, float render_scale) {
    switch (mode) {
    case FSR4_MIP_BIAS_AUTO: {
        float s = (isfinite(render_scale) && render_scale > 0.05f) ? render_scale : 1.0f;
        float b = log2f(s / 2.0f);
        if (b < -1.5f) b = -1.5f;
        if (b >  0.0f) b =  0.0f;
        return b;
    }
    case FSR4_MIP_BIAS_M050: return -0.50f;
    case FSR4_MIP_BIAS_M075: return -0.75f;
    case FSR4_MIP_BIAS_M100: return -1.00f;
    case FSR4_MIP_BIAS_M125: return -1.25f;
    case FSR4_MIP_BIAS_M140: return -1.40f;
    default: return 0.0f;
    }
}

float fsr4_bridge_sharpness_value(int mode) {
    switch (mode) {
    case FSR4_SHARP_OFF:    return 0.00f;
    case FSR4_SHARP_LOW:    return 0.35f;
    case FSR4_SHARP_HIGH:   return 0.90f;
    case FSR4_SHARP_MEDIUM:
    default:                return 0.65f;
    }
}

// Clean-room 5-tap AMD-style Contrast Adaptive Sharpening (CAS), clamped strictly to [min5, max5].
// Matches fsr4_cas.comp exactly so host unit tests validate the shader kernel directly.
void fsr4_cas_sharpen_5tap(const float c[3], const float n[3], const float s[3],
                           const float e[3], const float w[3], float sharpness,
                           float out_rgb[3]) {
    float sh = isfinite(sharpness) ? fmaxf(0.0f, fminf(1.0f, sharpness)) : 0.0f;
    if (sh <= 0.0f) {
        for (int ch = 0; ch < 3; ch++) out_rgb[ch] = fmaxf(0.0f, fminf(65000.0f, c[ch]));
        return;
    }
    float peak = -1.0f / (8.0f + (5.0f - 8.0f) * sh);
    for (int ch = 0; ch < 3; ch++) {
        float cc = fmaxf(0.0f, fminf(65000.0f, c[ch]));
        float nn = fmaxf(0.0f, fminf(65000.0f, n[ch]));
        float ss = fmaxf(0.0f, fminf(65000.0f, s[ch]));
        float ee = fmaxf(0.0f, fminf(65000.0f, e[ch]));
        float ww = fmaxf(0.0f, fminf(65000.0f, w[ch]));
        float mn = fminf(fminf(fminf(nn, ss), fminf(ee, ww)), cc);
        float mx = fmaxf(fmaxf(fmaxf(nn, ss), fmaxf(ee, ww)), cc);
        float d_hi = fmaxf(1.0f - mx, 0.0f);
        float r = fminf(mn, d_hi) / fmaxf(mx, 1e-4f);
        r = fmaxf(0.0f, fminf(1.0f, r));
        float amp = sqrtf(r);
        float wt = amp * peak;
        float val = (cc + (nn + ss + ee + ww) * wt) / (1.0f + 4.0f * wt);
        if (val < mn) val = mn;
        if (val > mx) val = mx;
        out_rgb[ch] = val;
    }
}

int fsr4_depth_fmt_bits(uint32_t vk_fmt) {
    switch (vk_fmt) {
    case 126: /* VK_FORMAT_D32_SFLOAT */
    case 130: /* VK_FORMAT_D32_SFLOAT_S8_UINT */
        return 32;
    case 129: /* VK_FORMAT_D24_UNORM_S8_UINT */
        return 24;
    case 124: /* VK_FORMAT_D16_UNORM */
    case 127: /* VK_FORMAT_D16_UNORM_S8_UINT */
        return 16;
    default:
        return 0;
    }
}

bool fsr4_depth_pass_better(uint32_t cur_vw, uint32_t cur_vh, uint32_t cur_aw, uint32_t cur_ah, uint32_t cur_fmt,
                            uint32_t cand_vw, uint32_t cand_vh, uint32_t cand_aw, uint32_t cand_ah, uint32_t cand_fmt,
                            bool have_cur) {
    int cand_bits = fsr4_depth_fmt_bits(cand_fmt);
    if (cand_bits == 0 || cand_vw < 16u || cand_vh < 16u) return false;
    if (!have_cur) return true;

    uint64_t cur_area  = (uint64_t)cur_vw * (uint64_t)cur_vh;
    uint64_t cand_area = (uint64_t)cand_vw * (uint64_t)cand_vh;
    uint64_t cur_aarea = (uint64_t)cur_aw * (uint64_t)cur_ah;
    uint64_t cand_aarea = (uint64_t)cand_aw * (uint64_t)cand_ah;
    int cur_bits = fsr4_depth_fmt_bits(cur_fmt);

    bool cur_full  = cur_aarea > 0 && cur_area * 100u >= cur_aarea * 85u;
    bool cand_full = cand_aarea > 0 && cand_area * 100u >= cand_aarea * 85u;
    bool cur_good  = cur_full && cur_bits >= 24;
    bool cand_good = cand_full && cand_bits >= 24;

    if (cand_good != cur_good) return cand_good;
    // Never let a clearly smaller viewport overwrite a larger one (e.g. 637x450 over 1274x900)
    if (cand_area * 100u < cur_area * 95u) return false;
    if (cand_area * 95u > cur_area * 100u) return true;
    // Comparable viewport area: prefer higher depth precision (D32F/D24S8 over D16_UNORM)
    if (cand_bits > cur_bits) return true;
    return false;
}

void fsr4_bridge_mat4_mul_d(const double a[16], const double b[16], double out[16]) {
    double r[16];
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            double s = 0.0;
            for (int k = 0; k < 4; k++) s += a[k * 4 + row] * b[col * 4 + k];
            r[col * 4 + row] = s;
        }
    }
    memcpy(out, r, sizeof r);
}

bool fsr4_bridge_mat4_inv_d(const double m[16], double inv[16]) {
    double a[4][8];
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) a[r][c] = m[c * 4 + r];
        for (int c = 0; c < 4; c++) a[r][c + 4] = (r == c) ? 1.0 : 0.0;
    }
    for (int col = 0; col < 4; col++) {
        int piv = col;
        double best = fabs(a[col][col]);
        for (int r = col + 1; r < 4; r++) {
            double v = fabs(a[r][col]);
            if (v > best) { best = v; piv = r; }
        }
        if (best < 1e-14 || !isfinite(best)) return false;
        if (piv != col) {
            for (int c = 0; c < 8; c++) {
                double t = a[col][c];
                a[col][c] = a[piv][c];
                a[piv][c] = t;
            }
        }
        double d = a[col][col];
        for (int c = 0; c < 8; c++) a[col][c] /= d;
        for (int r = 0; r < 4; r++) {
            if (r == col) continue;
            double f = a[r][col];
            for (int c = 0; c < 8; c++) a[r][c] -= f * a[col][c];
        }
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            inv[c * 4 + r] = a[r][c + 4];
    return true;
}

void fsr4_bridge_view34_to_col44(const float v34[12], double out[16]) {
    out[0] = v34[0];  out[4] = v34[1];  out[8]  = v34[2];  out[12] = v34[3];
    out[1] = v34[4];  out[5] = v34[5];  out[9]  = v34[6];  out[13] = v34[7];
    out[2] = v34[8];  out[6] = v34[9];  out[10] = v34[10]; out[14] = v34[11];
    out[3] = 0.0;     out[7] = 0.0;     out[11] = 0.0;     out[15] = 1.0;
}

void fsr4_bridge_build_proj(float near_z, float far_z, float tan_half_y, float aspect,
                            bool flip_y, bool depth_reversed, double out[16]) {
    memset(out, 0, 16 * sizeof(double));
    double n = (near_z > 1e-4f) ? (double)near_z : 0.1;
    double f = (far_z > n + 1.0) ? (double)far_z : 25000.0;
    double ty = (tan_half_y > 1e-3f) ? (double)tan_half_y : 0.4663;
    double a = (aspect > 0.2f) ? (double)aspect : (16.0 / 9.0);
    double fy = 1.0 / ty;
    double fx = fy / a;
    out[0]  = fx;
    out[5]  = flip_y ? -fy : fy;
    out[11] = -1.0;
    if (depth_reversed) {
        out[10] = n / (f - n);          // reversed-Z [1..0]: -n -> 1, -f -> 0
        out[14] = (f * n) / (f - n);
    } else {
        out[10] = -f / (f - n);         // standard-Z [0..1]: -n -> 0, -f -> 1
        out[14] = -(f * n) / (f - n);
    }
}

void fsr4_bridge_build_proj_revz(float near_z, float far_z, float tan_half_y, float aspect,
                                 bool flip_y, double out[16]) {
    fsr4_bridge_build_proj(near_z, far_z, tan_half_y, aspect, flip_y, true, out);
}

bool fsr4_bridge_accept_proj(bool have_cur_in_frame, float cur_near, float cur_far, float cur_tany, float cur_asp,
                             bool have_prev_locked, float lock_near, float lock_far, float lock_tany, float lock_asp,
                             float cand_near, float cand_far, float cand_tany, float cand_asp) {
    (void)cur_tany; (void)cur_asp;
    if (!isfinite(cand_near) || !isfinite(cand_far) || !isfinite(cand_tany) || !isfinite(cand_asp)) return false;
    if (cand_near <= 1e-4f || cand_near > 10.0f || cand_far <= 1000.0f ||
        cand_tany <= 0.05f || cand_tany >= 2.0f ||
        cand_asp <= 0.40f || cand_asp >= 4.0f) return false;
    // Within a single frame, reject much smaller far-plane secondary passes (shadow/UI/minimap)
    // and extreme near-plane outliers (> 4.0m) once a valid world camera is already present.
    if (have_cur_in_frame) {
        if (cand_far < cur_far * 0.5f) return false;
        if (cand_far >= 5000.0f && cur_far >= 5000.0f && cur_near <= 2.0f && cand_near > 4.0f) return false;
    }
    // Across frames, allow BOTW's genuine dynamic open-field near-plane range (0.05..1.50m)
    // while rejecting secondary cameras with extreme near planes (> 1.50m & > 3x locked).
    if (have_prev_locked && fabsf(cand_far - lock_far) < 2.0f &&
        fabsf(cand_tany - lock_tany) < 2e-3f && fabsf(cand_asp - lock_asp) < 2e-3f) {
        if (cand_near > 1.50f && cand_near > lock_near * 3.0f) return false;
    }
    return true;
}

static void rigid_view_inv_d(const double v[16], double out[16]) {
    memset(out, 0, 16 * sizeof(double));
    // Transpose upper-left 3x3 orthogonal rotation (col-major: col c, row r -> v[c*4 + r])
    for (int c = 0; c < 3; c++) {
        for (int r = 0; r < 3; r++) {
            out[c * 4 + r] = v[r * 4 + c];
        }
    }
    // -R^T * t
    double tx = v[12], ty = v[13], tz = v[14];
    out[12] = -(out[0] * tx + out[4] * ty + out[8]  * tz);
    out[13] = -(out[1] * tx + out[5] * ty + out[9]  * tz);
    out[14] = -(out[2] * tx + out[6] * ty + out[10] * tz);
    out[15] = 1.0;
}

bool fsr4_bridge_extract_gpu_proj_zf(const float mat[16], int kind, bool col_major,
                                     const double view_curr[16], bool depth_minus_one,
                                     bool depth_reversed, float *out_near, float *out_far) {
    if (!mat || (kind != FSR4_JITTER_MATCH_PROJ && kind != FSR4_JITTER_MATCH_VP)) return false;
    for (int i = 0; i < 16; i++) if (!isfinite(mat[i])) return false;
    double md[16];
    if (col_major) {
        for (int i = 0; i < 16; i++) md[i] = (double)mat[i];
    } else {
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++)
                md[c * 4 + r] = (double)mat[r * 4 + c];
    }
    double p_gpu[16];
    if (kind == FSR4_JITTER_MATCH_VP) {
        if (!view_curr) return false;
        double v_inv[16];
        rigid_view_inv_d(view_curr, v_inv);
        fsr4_bridge_mat4_mul_d(md, v_inv, p_gpu);
    } else {
        memcpy(p_gpu, md, sizeof p_gpu);
    }
    // Sanity check RH perspective last row (0, 0, -1, 0)
    if (fabs(p_gpu[11] + 1.0) > 0.05 || fabs(p_gpu[15]) > 0.05) return false;
    double a = p_gpu[10]; // row 2, col 2
    double b = p_gpu[14]; // row 2, col 3
    if (!isfinite(a) || !isfinite(b)) return false;

    double n = 0.0, f = 0.0;
    if (depth_reversed) {
        if (a <= 1e-6 || b <= 1e-6) return false;
        n = b / (a + 1.0);
        f = b / a;
    } else if (depth_minus_one) {
        // GL [-1..1] projection before translate.c's (z + w) * 0.5 remap:
        // a = -(f+n)/(f-n), b = -2fn/(f-n)
        if (a >= -1.0 || b >= -1e-6) return false;
        n = b / (a - 1.0);
        f = b / (a + 1.0);
    } else {
        // Vulkan [0..1] stdZ: a = -f/(f-n), b = -fn/(f-n)
        if (a >= -0.5 || b >= -1e-6 || a <= -1.5) return false;
        n = b / a;
        f = b / (a + 1.0);
    }
    if (!isfinite(n) || !isfinite(f) || n < 0.02 || n > 10.0 || f < 500.0 || f > 1e7 || f <= n * 10.0) {
        return false;
    }
    if (out_near) *out_near = (float)n;
    if (out_far)  *out_far  = (float)f;
    return true;
}

static float smoothstep_f(float e0, float e1, float x) {
    float t = (x - e0) / (e1 - e0);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return t * t * (3.0f - 2.0f * t);
}

static void compress_rgb_reinhard_max(const float in_rgb[3], float out_rgb[3]) {
    float r = fmaxf(0.0f, fminf(64000.0f, in_rgb[0]));
    float g = fmaxf(0.0f, fminf(64000.0f, in_rgb[1]));
    float b = fmaxf(0.0f, fminf(64000.0f, in_rgb[2]));
    float m = fmaxf(r, fmaxf(g, b));
    float inv = 1.0f / (1.0f + m);
    out_rgb[0] = r * inv;
    out_rgb[1] = g * inv;
    out_rgb[2] = b * inv;
}

float fsr4_bridge_color_box_reactive(const float curr_3x3[9][3], const float prev_rgb[3]) {
    float min3[3] = {1e9f, 1e9f, 1e9f};
    float max3[3] = {-1e9f, -1e9f, -1e9f};
    for (int i = 0; i < 9; i++) {
        float c[3];
        compress_rgb_reinhard_max(curr_3x3[i], c);
        for (int ch = 0; ch < 3; ch++) {
            if (c[ch] < min3[ch]) min3[ch] = c[ch];
            if (c[ch] > max3[ch]) max3[ch] = c[ch];
        }
    }
    float p[3];
    compress_rgb_reinhard_max(prev_rgb, p);
    float d2 = 0.0f;
    for (int ch = 0; ch < 3; ch++) {
        float lo = min3[ch] - p[ch];
        float hi = p[ch] - max3[ch];
        float o = fmaxf(fmaxf(lo, hi), 0.0f);
        d2 += o * o;
    }
    return smoothstep_f(0.04f, 0.16f, sqrtf(d2));
}

bool fsr4_bridge_compose_curr_to_prev(const double view_prev[16], const double proj_prev[16],
                                      const double view_curr[16], const double proj_curr[16],
                                      double out_curr_to_prev[16]) {
    if (!view_prev || !proj_prev || !view_curr || !proj_curr || !out_curr_to_prev) return false;
    // Cancel camera world translation (e.g. Hyrule Field (2000,200,2000)) via exact rigid inverse
    // before multiplying by proj_prev / inv(proj_curr), matching SavageWindRecomp's mvec_reprojection().
    double vci[16], rel[16], pinv[16], t[16];
    rigid_view_inv_d(view_curr, vci);
    if (!fsr4_bridge_mat4_inv_d(proj_curr, pinv)) return false;
    fsr4_bridge_mat4_mul_d(view_prev, vci, rel);
    fsr4_bridge_mat4_mul_d(proj_prev, rel, t);
    fsr4_bridge_mat4_mul_d(t, pinv, out_curr_to_prev);
    for (int i = 0; i < 16; i++) {
        if (!isfinite(out_curr_to_prev[i])) return false;
    }
    return true;
}

void fsr4_bridge_compute_override_scale(uint32_t out_w, uint32_t out_h, uint32_t color_w, uint32_t color_h,
                                        float *out_sx, float *out_sy) {
    if (out_sx) *out_sx = (float)out_w / fmaxf((float)color_w, 1.0f);
    if (out_sy) *out_sy = (float)out_h / fmaxf((float)color_h, 1.0f);
}

const char *fsr4_bridge_detect_cut_reason(const double view_prev[16], const double view_curr[16],
                                          uint32_t prev_rw, uint32_t prev_rh, uint32_t rw, uint32_t rh,
                                          bool had_prev, bool menu_resumed) {
    if (!had_prev) return "no_prev";
    if (menu_resumed) return "menu_resume";
    if (prev_rw == 0u || prev_rh == 0u || rw == 0u || rh == 0u) return "bad_size";
    float prev_a = (float)prev_rw / (float)prev_rh;
    float curr_a = (float)rw / (float)rh;
    if (fabsf(curr_a - prev_a) / fmaxf(prev_a, 1e-3f) > 0.05f) return "aspect";
    float rx = fabsf((float)rw - (float)prev_rw) / fmaxf((float)prev_rw, 1.0f);
    float ry = fabsf((float)rh - (float)prev_rh) / fmaxf((float)prev_rh, 1.0f);
    if (rx > 0.35f || ry > 0.35f) return "drs_jump";

    double p_pos[3] = {
        -(view_prev[0] * view_prev[12] + view_prev[1] * view_prev[13] + view_prev[2] * view_prev[14]),
        -(view_prev[4] * view_prev[12] + view_prev[5] * view_prev[13] + view_prev[6] * view_prev[14]),
        -(view_prev[8] * view_prev[12] + view_prev[9] * view_prev[13] + view_prev[10] * view_prev[14]),
    };
    double c_pos[3] = {
        -(view_curr[0] * view_curr[12] + view_curr[1] * view_curr[13] + view_curr[2] * view_curr[14]),
        -(view_curr[4] * view_curr[12] + view_curr[5] * view_curr[13] + view_curr[6] * view_curr[14]),
        -(view_curr[8] * view_curr[12] + view_curr[9] * view_curr[13] + view_curr[10] * view_curr[14]),
    };
    double dx = c_pos[0] - p_pos[0], dy = c_pos[1] - p_pos[1], dz = c_pos[2] - p_pos[2];
    double dist2 = dx * dx + dy * dy + dz * dz;
    if (!isfinite(dist2) || dist2 > 8.0 * 8.0) return "teleport";  // > 8.0 m

    double dot_fwd = view_prev[2] * view_curr[2] + view_prev[6] * view_curr[6] + view_prev[10] * view_curr[10];
    if (!isfinite(dot_fwd) || dot_fwd < 0.9063078) return "rot_snap";  // > 25 deg
    return "none";
}

bool fsr4_bridge_detect_cut(const double view_prev[16], const double view_curr[16],
                            uint32_t prev_rw, uint32_t prev_rh, uint32_t rw, uint32_t rh,
                            bool had_prev, bool menu_resumed) {
    return strcmp(fsr4_bridge_detect_cut_reason(view_prev, view_curr, prev_rw, prev_rh, rw, rh,
                                                had_prev, menu_resumed), "none") != 0;
}

void fsr4_bridge_reproject_uv_y(const double curr_to_prev[16], float curr_uv_x, float curr_uv_y,
                                float depth_z, uint32_t render_w, uint32_t render_h,
                                bool ndc_y_up, float *out_mv_px_x, float *out_mv_px_y) {
    double nx = (double)curr_uv_x * 2.0 - 1.0;
    double ny = ndc_y_up ? (1.0 - (double)curr_uv_y * 2.0) : ((double)curr_uv_y * 2.0 - 1.0);
    double nz = (double)depth_z;
    double cx = curr_to_prev[0] * nx + curr_to_prev[4] * ny + curr_to_prev[8]  * nz + curr_to_prev[12];
    double cy = curr_to_prev[1] * nx + curr_to_prev[5] * ny + curr_to_prev[9]  * nz + curr_to_prev[13];
    double cw = curr_to_prev[3] * nx + curr_to_prev[7] * ny + curr_to_prev[11] * nz + curr_to_prev[15];
    if (!isfinite(cw) || fabs(cw) <= 1e-6) {
        if (out_mv_px_x) *out_mv_px_x = 0.0f;
        if (out_mv_px_y) *out_mv_px_y = 0.0f;
        return;
    }
    double pnx = cx / cw, pny = cy / cw;
    double puvx = pnx * 0.5 + 0.5;
    double puvy = ndc_y_up ? (0.5 - pny * 0.5) : (pny * 0.5 + 0.5);
    double vx = puvx - (double)curr_uv_x;
    double vy = puvy - (double)curr_uv_y;
    if (!isfinite(vx) || !isfinite(vy) || fabs(vx) > 4.0 || fabs(vy) > 4.0) {
        vx = vy = 0.0;
    }
    if (out_mv_px_x) *out_mv_px_x = (float)(vx * (double)render_w);
    if (out_mv_px_y) *out_mv_px_y = (float)(vy * (double)render_h);
}

void fsr4_bridge_reproject_uv(const double curr_to_prev[16], float curr_uv_x, float curr_uv_y,
                              float depth_z, uint32_t render_w, uint32_t render_h,
                              float *out_mv_px_x, float *out_mv_px_y) {
    fsr4_bridge_reproject_uv_y(curr_to_prev, curr_uv_x, curr_uv_y, depth_z,
                               render_w, render_h, true, out_mv_px_x, out_mv_px_y);
}

static bool close_mat_xyw(const float m[16], const double ref[16], bool col_major, float tol) {
    // Compare X (row 0), Y (row 1, allowing uniform Y-sign flip), and W (row 3)
    for (int i = 0; i < 16; i++) if (!isfinite(m[i])) return false;
    double y_sign = 1.0;
    int probe_idx = col_major ? 5 : 5;
    double ref_y = ref[5];
    if (fabs(ref_y) > 0.05 && (double)m[probe_idx] * ref_y < 0.0) y_sign = -1.0;

    // Also probe row 1 max element for VP (where ref[5] might be near 0 during steep pitch)
    if (fabs(ref_y) <= 0.05) {
        for (int c = 0; c < 4; c++) {
            double rv = ref[c * 4 + 1];
            double mv = col_major ? (double)m[c * 4 + 1] : (double)m[1 * 4 + c];
            if (fabs(rv) > 0.1) { y_sign = (mv * rv < 0.0) ? -1.0 : 1.0; break; }
        }
    }

    static const int rows[3] = {0, 1, 3};
    for (int ri = 0; ri < 3; ri++) {
        int r = rows[ri];
        double s = (r == 1) ? y_sign : 1.0;
        for (int c = 0; c < 4; c++) {
            double mv = col_major ? (double)m[c * 4 + r] : (double)m[r * 4 + c];
            double rv = ref[c * 4 + r] * s;
            double scale = fabs(rv) > 1.0 ? fabs(rv) : 1.0;
            if (fabs(mv - rv) > (double)tol * scale) return false;
        }
    }
    return true;
}

bool fsr4_bridge_match_and_jitter_mat4(const float mat[16], const double canon_proj[16],
                                       const double canon_vp[16], float jx_ndc, float jy_ndc,
                                       bool ndc_y_up, float out_patched[16],
                                       int *out_kind, bool *out_col_major) {
    if (out_kind) *out_kind = FSR4_JITTER_MATCH_NONE;
    if (out_col_major) *out_col_major = true;
    if (!mat || !canon_proj || !canon_vp || !out_patched) return false;

    const float eff_jy = ndc_y_up ? -jy_ndc : jy_ndc;
    const float tol = 1e-3f;

    // 1. Standalone projection match (col-major or row-major)
    for (int cm = 1; cm >= 0; cm--) {
        bool is_cm = (cm != 0);
        if (close_mat_xyw(mat, canon_proj, is_cm, tol)) {
            memcpy(out_patched, mat, 16 * sizeof(float));
            if (is_cm) {
                float sgn_w = (out_patched[11] < 0.0f) ? -1.0f : 1.0f;
                out_patched[8] += jx_ndc * sgn_w;
                out_patched[9] += eff_jy * sgn_w;
            } else {
                float sgn_w = (out_patched[14] < 0.0f) ? -1.0f : 1.0f;
                out_patched[2] += jx_ndc * sgn_w;
                out_patched[6] += eff_jy * sgn_w;
            }
            if (out_kind) *out_kind = FSR4_JITTER_MATCH_PROJ;
            if (out_col_major) *out_col_major = is_cm;
            return true;
        }
    }

    // 2. Pre-multiplied VP match (J * VP left-multiplication: NEVER poke M[2][0..1] directly!)
    for (int cm = 1; cm >= 0; cm--) {
        bool is_cm = (cm != 0);
        if (close_mat_xyw(mat, canon_vp, is_cm, tol)) {
            memcpy(out_patched, mat, 16 * sizeof(float));
            if (is_cm) {
                for (int c = 0; c < 4; c++) {
                    float w = out_patched[c * 4 + 3];
                    out_patched[c * 4 + 0] += jx_ndc * w;
                    out_patched[c * 4 + 1] += eff_jy * w;
                }
            } else {
                for (int c = 0; c < 4; c++) {
                    float w = out_patched[3 * 4 + c];
                    out_patched[0 * 4 + c] += jx_ndc * w;
                    out_patched[1 * 4 + c] += eff_jy * w;
                }
            }
            if (out_kind) *out_kind = FSR4_JITTER_MATCH_VP;
            if (out_col_major) *out_col_major = is_cm;
            return true;
        }
    }
    return false;
}

const char *fsr4_npu_thermal_step(Fsr4ThermalGovState *st, int npu_power_setting, int temp_c) {
    if (!st) return "balanced";
    if (npu_power_setting == FSR4_NPU_PWR_ECO) {
        st->throttled = false;
        return "eco";
    }
    if (npu_power_setting == FSR4_NPU_PWR_BAL) {
        st->throttled = false;
        return "balanced";
    }
    if (npu_power_setting == FSR4_NPU_PWR_PERF) {
        st->throttled = false;
        return "performance";
    }
    // FSR4_NPU_PWR_AUTO (Thermal Guard): hysteresis >=84C -> eco, <=78C -> balanced
    if (temp_c >= 0) {
        st->last_temp_c = temp_c;
        if (!st->throttled && temp_c >= FSR4_THERMAL_STEP_DOWN_C) {
            st->throttled = true;
        } else if (st->throttled && temp_c <= FSR4_THERMAL_RECOVER_C) {
            st->throttled = false;
        }
    }
    return st->throttled ? "eco" : "balanced";
}

void fsr4_npu_grid_dims(int grid_mode, uint32_t *out_w, uint32_t *out_h) {
    uint32_t w = 1600u, h = 1120u;
    if (grid_mode == FSR4_GRID_75_SHARP) {
        w = 1984u; h = 1408u;
    } else if (grid_mode == FSR4_GRID_169_CLASSIC) {
        w = 1920u; h = 1080u;
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

bool fsr4_npu_grid_aligned(uint32_t out_w, uint32_t out_h) {
    return out_w >= 640u && out_h >= 480u &&
           (out_w % 32u) == 0u && (out_h % 8u) == 0u;
}

void fsr4_npu_ahb_layout(uint32_t out_w, uint32_t out_h,
                         uint32_t *out_in_bytes, uint32_t *out_out_offset,
                         uint32_t *out_slot_stride, uint32_t *out_ahb_bytes) {
    uint32_t net_w = out_w / 2u;
    uint32_t net_h = out_h / 2u;
    uint32_t in_bytes = (net_w + 2u) * (net_h + 2u) * 16u;
    uint32_t out_off  = ((2u * in_bytes + 4095u) / 4096u) * 4096u;
    uint32_t stride   = ((out_off + in_bytes + 4095u) / 4096u) * 4096u;
    uint32_t total    = 2u * stride;
    if (out_in_bytes)    *out_in_bytes    = in_bytes;
    if (out_out_offset)  *out_out_offset  = out_off;
    if (out_slot_stride) *out_slot_stride = stride;
    if (out_ahb_bytes)   *out_ahb_bytes   = total;
}

// ============================================================================
// Runtime Settings Queries (zero-overhead when OFF)
// ============================================================================

int fsr4_read_soc_temp_c(void) {
    FILE *f = fopen("/sys/class/thermal/thermal_zone10/temp", "r");
    if (!f) return -1;
    int mc = 0;
    int ok = fscanf(f, "%d", &mc);
    fclose(f);
    if (ok != 1) return -1;
    return (mc > 1000) ? (mc / 1000) : mc;
}

bool fsr4_bridge_is_enabled(void) {
    return custom_settings_get()->fsr4_bridge_enable;
}

bool fsr4_bridge_temporal_upscaler_active(void) {
    const CustomSettings *cs = custom_settings_get();
    return cs->fsr4_bridge_enable && cs->fsr4_upscaler_mode != FSR4_UPSCALER_OFF;
}

bool fsr4_bridge_jitter_active(void) {
    const CustomSettings *cs = custom_settings_get();
    return cs->fsr4_bridge_enable && cs->fsr4_jitter_enable;
}

bool fsr4_bridge_bypass_fxaa(void) {
    const CustomSettings *cs = custom_settings_get();
    return cs->fsr4_bridge_enable && cs->fsr4_jitter_enable;
}

static std::atomic<float> g_active_render_scale{1.0f};

float fsr4_bridge_active_mip_lod_bias(void) {
    const CustomSettings *cs = custom_settings_get();
    if (!cs->fsr4_bridge_enable || cs->fsr4_mip_lod_bias == FSR4_MIP_BIAS_OFF) return 0.0f;
    float rs = g_active_render_scale.load(std::memory_order_relaxed);
    return fsr4_bridge_mip_lod_bias_value(cs->fsr4_mip_lod_bias, rs);
}

// ============================================================================
// Guest-Frame-Locked Canonical CPU Camera Ring (async 1-frame-ahead safe!)
// ============================================================================

enum { FSR4_CAM_RING = 32 };
struct CamRingEntry {
    uint64_t guest_seq;
    bool     has_view;
    bool     has_proj;
    float    view34[12];
    float    near_z, far_z, tan_half_y, aspect;
};

static pthread_mutex_t g_ring_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_guest_frame_seq = 1;
static std::atomic<uint64_t> g_render_guest_seq{1};
static bool g_latest_view_valid = false;
static bool g_latest_proj_valid = false;
static float g_latest_view34[12];
static float g_latest_near = 1.0f, g_latest_far = 25000.0f, g_latest_tany = 0.4663f, g_latest_asp = 16.0f / 9.0f;
static CamRingEntry g_cam_ring[FSR4_CAM_RING];

static CamRingEntry *ring_slot_locked(uint64_t seq) {
    CamRingEntry *e = &g_cam_ring[seq % FSR4_CAM_RING];
    if (e->guest_seq != seq) {
        memset(e, 0, sizeof *e);
        e->guest_seq = seq;
        if (g_latest_view_valid) {
            memcpy(e->view34, g_latest_view34, sizeof e->view34);
            e->has_view = true;
        }
        if (g_latest_proj_valid) {
            e->near_z = g_latest_near;
            e->far_z = g_latest_far;
            e->tan_half_y = g_latest_tany;
            e->aspect = g_latest_asp;
            e->has_proj = true;
        }
    }
    return e;
}

uint64_t fsr4_bridge_guest_frame_seq(void) {
    pthread_mutex_lock(&g_ring_mu);
    uint64_t s = g_guest_frame_seq;
    pthread_mutex_unlock(&g_ring_mu);
    return s;
}

uint64_t fsr4_bridge_guest_frame_present(void) {
    pthread_mutex_lock(&g_ring_mu);
    uint64_t finished = g_guest_frame_seq;
    // Seal finished frame's slot with latest canonical view/proj if not yet stamped
    (void)ring_slot_locked(finished);
    uint64_t next = finished + 1;
    g_guest_frame_seq = next;
    // Pre-seed next frame slot so steady frames without rt_persp_update keep valid proj
    (void)ring_slot_locked(next);
    pthread_mutex_unlock(&g_ring_mu);
    return finished;
}

void fsr4_bridge_set_render_guest_seq(uint64_t guest_seq) {
    if (guest_seq > 0) g_render_guest_seq.store(guest_seq, std::memory_order_release);
}

uint64_t fsr4_bridge_render_guest_seq(void) {
    return g_render_guest_seq.load(std::memory_order_acquire);
}

void fsr4_bridge_push_cpu_view(uint64_t scene_frame, const float view_3x4[12]) {
    (void)scene_frame;
    if (!fsr4_bridge_is_enabled() || !view_3x4) return;
    for (int i = 0; i < 12; i++) if (!isfinite(view_3x4[i])) return;
    pthread_mutex_lock(&g_ring_mu);
    memcpy(g_latest_view34, view_3x4, sizeof g_latest_view34);
    g_latest_view_valid = true;
    CamRingEntry *e = ring_slot_locked(g_guest_frame_seq);
    memcpy(e->view34, view_3x4, sizeof e->view34);
    e->has_view = true;
    pthread_mutex_unlock(&g_ring_mu);
}

struct ProjCand {
    uint64_t ptr;
    float near_z, far_z;
    bool valid;
};

static bool     g_proj_in_frame = false;
static uint64_t g_proj_in_frame_seq = 0;
static uint64_t g_lock_proj_ptr = 0;
static ProjCand g_proj_cands[4];

static void note_gpu_verified_near(float gpu_near, float gpu_far) {
    if (!isfinite(gpu_near) || !isfinite(gpu_far)) return;
    pthread_mutex_lock(&g_ring_mu);
    float best_err = 1e9f;
    uint64_t best_ptr = 0;
    for (int i = 0; i < 4; i++) {
        if (!g_proj_cands[i].valid || g_proj_cands[i].ptr == 0) continue;
        float e = fabsf(g_proj_cands[i].near_z - gpu_near);
        if (e < best_err && fabsf(g_proj_cands[i].far_z - gpu_far) < 500.0f) {
            best_err = e;
            best_ptr = g_proj_cands[i].ptr;
        }
    }
    if (best_ptr != 0 && best_err < 0.05f) {
        g_lock_proj_ptr = best_ptr;
    }
    pthread_mutex_unlock(&g_ring_mu);
}

void fsr4_bridge_push_cpu_proj_ex(uint64_t scene_frame, uint64_t proj_ptr, float near_z,
                                  float far_z, float tan_half_y, float aspect) {
    (void)scene_frame;
    if (!fsr4_bridge_is_enabled()) return;
    pthread_mutex_lock(&g_ring_mu);
    if (proj_ptr != 0 && isfinite(near_z) && isfinite(far_z) && far_z > 1000.0f) {
        int slot = -1;
        for (int i = 0; i < 4; i++) {
            if (g_proj_cands[i].valid && g_proj_cands[i].ptr == proj_ptr) { slot = i; break; }
            if (slot < 0 && !g_proj_cands[i].valid) slot = i;
        }
        if (slot < 0) slot = 0;
        g_proj_cands[slot] = {proj_ptr, near_z, far_z, true};
    }
    bool same_seq = g_proj_in_frame && (g_proj_in_frame_seq == g_guest_frame_seq);
    CamRingEntry *e = ring_slot_locked(g_guest_frame_seq);
    bool have_cur = same_seq && e->has_proj;
    // Prefer the GPU-VP-verified locked proj_ptr when set; otherwise apply basic filter.
    bool ptr_match = (proj_ptr != 0 && g_lock_proj_ptr != 0 && proj_ptr == g_lock_proj_ptr);
    if (g_lock_proj_ptr != 0 && proj_ptr != 0 && !ptr_match && have_cur) {
        // Another pointer already updated this frame -> keep the GPU-verified main camera!
        pthread_mutex_unlock(&g_ring_mu);
        return;
    }
    if (!ptr_match && !fsr4_bridge_accept_proj(have_cur, e->near_z, e->far_z, e->tan_half_y, e->aspect,
                                               g_latest_proj_valid, g_latest_near, g_latest_far, g_latest_tany, g_latest_asp,
                                               near_z, far_z, tan_half_y, aspect)) {
        pthread_mutex_unlock(&g_ring_mu);
        return;
    }
    g_proj_in_frame = true;
    g_proj_in_frame_seq = g_guest_frame_seq;
    g_latest_near = near_z;
    g_latest_far = far_z;
    g_latest_tany = tan_half_y;
    g_latest_asp = aspect;
    g_latest_proj_valid = true;
    e->near_z = near_z;
    e->far_z = far_z;
    e->tan_half_y = tan_half_y;
    e->aspect = aspect;
    e->has_proj = true;
    pthread_mutex_unlock(&g_ring_mu);
}

void fsr4_bridge_push_cpu_proj(uint64_t scene_frame, float near_z, float far_z,
                               float tan_half_y, float aspect) {
    fsr4_bridge_push_cpu_proj_ex(scene_frame, 0, near_z, far_z, tan_half_y, aspect);
}

static bool ring_fetch_locked_seq(uint64_t guest_seq, float out_v34[12],
                                  float *out_near, float *out_far,
                                  float *out_tany, float *out_asp) {
    bool ok = false;
    pthread_mutex_lock(&g_ring_mu);
    const CamRingEntry *e = &g_cam_ring[guest_seq % FSR4_CAM_RING];
    if (e->guest_seq == guest_seq && e->has_view && e->has_proj) {
        memcpy(out_v34, e->view34, 12 * sizeof(float));
        *out_near = e->near_z; *out_far = e->far_z;
        *out_tany = e->tan_half_y; *out_asp = e->aspect;
        ok = true;
    } else if (g_latest_view_valid && g_latest_proj_valid) {
        // Only if the ring slot wasn't stamped (e.g. first frame after enabling mid-game)
        memcpy(out_v34, g_latest_view34, 12 * sizeof(float));
        *out_near = g_latest_near; *out_far = g_latest_far;
        *out_tany = g_latest_tany; *out_asp = g_latest_asp;
        ok = true;
    }
    pthread_mutex_unlock(&g_ring_mu);
    return ok;
}

// ============================================================================
// Embedded GLSL 450 Compute Shaders (compiled via vk_glsl_to_spirv + cached)
// ============================================================================

static const char *k_mv_reconstruct_glsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D uDepth;
layout(set = 0, binding = 1, rg16f) writeonly uniform image2D uMotionOut;
layout(set = 0, binding = 2, r8)    writeonly uniform image2D uReactiveOut;

layout(std140, set = 0, binding = 3) uniform BridgeParams {
    mat4  currToPrev;
    vec2  renderSize;
    vec2  depthAllocSize;
    vec2  uvScale;
    vec2  invRenderSize;
    vec2  colorAllocSize;
    vec2  pad1;
    float nearZ;
    float farZ;
    uint  flags;      // bit0: reset, bit1: reversed_z, bit2: upside_down, bit3: ndc_y_up, bit4: has_prev_color, bit5: skip_reactive
    uint  pad0;
} p;

layout(set = 0, binding = 4) uniform sampler2D uCurrColor;
layout(set = 0, binding = 5) uniform sampler2D uPrevColor;

vec3 compressColor(vec3 c) {
    c = clamp(c, vec3(0.0), vec3(64000.0));
    float m = max(c.r, max(c.g, c.b));
    return c / (1.0 + m);
}

float sampleRawDepth(ivec2 px, ivec2 maxPx) {
    return texelFetch(uDepth, clamp(px, ivec2(0), maxPx), 0).r;
}

float linearizeDepth(float rawZ) {
    float n = max(p.nearZ, 0.05);
    float f = max(p.farZ, n + 1.0);
    float z = clamp(rawZ, 0.0, 1.0);
    if ((p.flags & 2u) != 0u) {
        return (n * f) / max(n + z * (f - n), 1e-6);
    }
    return (n * f) / max(f - z * (f - n), 1e-6);
}

void main() {
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    int rw = int(p.renderSize.x);
    int rh = int(p.renderSize.y);
    if (gid.x >= rw || gid.y >= rh) return;

    ivec2 dAlloc = ivec2(p.depthAllocSize);
    ivec2 dMax = max(dAlloc - ivec2(1), ivec2(0));
    ivec2 dPx = clamp(ivec2((vec2(gid) + 0.5) * p.uvScale), ivec2(0), dMax);
    if ((p.flags & 4u) != 0u) {
        dPx.y = clamp(dAlloc.y - 1 - dPx.y, 0, dMax.y);
    }

    float rawD = sampleRawDepth(dPx, dMax);
    bool revZ = (p.flags & 2u) != 0u;
    bool isSky = revZ ? (rawD <= 1e-6) : (rawD >= 1.0 - 1e-6);
    bool skipReact = (p.flags & 32u) != 0u;

    float reactive = 0.0;
    if (!skipReact) {
        float linC = linearizeDepth(rawD);
        float dL = linearizeDepth(sampleRawDepth(dPx - ivec2(1, 0), dMax));
        float dR = linearizeDepth(sampleRawDepth(dPx + ivec2(1, 0), dMax));
        float dU = linearizeDepth(sampleRawDepth(dPx - ivec2(0, 1), dMax));
        float dD = linearizeDepth(sampleRawDepth(dPx + ivec2(0, 1), dMax));
        float maxDiff = max(max(abs(dL - linC), abs(dR - linC)), max(abs(dU - linC), abs(dD - linC)));
        float relGrad = maxDiff / max(linC, 0.25);
        reactive = isSky ? 0.75 : clamp(smoothstep(0.03, 0.16, relGrad), 0.0, 1.0);
    }

    vec2 mvPx = vec2(0.0);
    if ((p.flags & 1u) == 0u) {
        bool yUp = (p.flags & 8u) != 0u;
        vec2 currUv = (vec2(gid) + 0.5) * p.invRenderSize;
        vec2 ndcXY = yUp ? vec2(currUv.x * 2.0 - 1.0, 1.0 - currUv.y * 2.0) : (currUv * 2.0 - 1.0);
        float reprojZ = isSky ? (revZ ? 1e-5 : (1.0 - 1e-5)) : clamp(rawD, 0.0, 1.0);
        vec4 prevClip = p.currToPrev * vec4(ndcXY, reprojZ, 1.0);
        if (abs(prevClip.w) > 1e-6) {
            vec2 prevNdc = prevClip.xy / prevClip.w;
            vec2 prevUv = yUp ? vec2(prevNdc.x * 0.5 + 0.5, 0.5 - prevNdc.y * 0.5) : (prevNdc * 0.5 + 0.5);
            vec2 velUv = prevUv - currUv;
            if (!any(isnan(velUv)) && !any(isinf(velUv)) && all(lessThan(abs(velUv), vec2(4.0)))) {
                mvPx = velUv * p.renderSize;
            }
        }
    }

    if ((p.flags & 1u) == 0u && (p.flags & 16u) != 0u && !isSky) {
        vec2 currUv = (vec2(gid) + 0.5) * p.invRenderSize;
        vec2 prevUv = currUv + mvPx * p.invRenderSize;
        if (prevUv.x >= 0.0 && prevUv.x <= 1.0 && prevUv.y >= 0.0 && prevUv.y <= 1.0) {
            ivec2 cMax = max(ivec2(p.colorAllocSize) - ivec2(1), ivec2(0));
            ivec2 rMax = max(ivec2(rw - 1, rh - 1), ivec2(0));
            ivec2 cLim = min(cMax, rMax);
            vec3 min3 = vec3(1e9);
            vec3 max3 = vec3(-1e9);
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    ivec2 sp = clamp(gid + ivec2(dx, dy), ivec2(0), cLim);
                    vec3 cc = compressColor(texelFetch(uCurrColor, sp, 0).rgb);
                    min3 = min(min3, cc);
                    max3 = max(max3, cc);
                }
            }
            vec3 prevC = compressColor(textureLod(uPrevColor, prevUv, 0.0).rgb);
            vec3 outV = max(max(min3 - prevC, prevC - max3), vec3(0.0));
            float boxDist = length(outV);
            vec2 du = vec2(p.invRenderSize.x, 0.0);
            vec2 dv = vec2(0.0, p.invRenderSize.y);
            vec3 pL = compressColor(textureLod(uPrevColor, clamp(prevUv - du, vec2(0.0), vec2(1.0)), 0.0).rgb);
            vec3 pR = compressColor(textureLod(uPrevColor, clamp(prevUv + du, vec2(0.0), vec2(1.0)), 0.0).rgb);
            vec3 pU = compressColor(textureLod(uPrevColor, clamp(prevUv - dv, vec2(0.0), vec2(1.0)), 0.0).rgb);
            vec3 pD = compressColor(textureLod(uPrevColor, clamp(prevUv + dv, vec2(0.0), vec2(1.0)), 0.0).rgb);
            float dN = max(max(length(max(max(min3 - pL, pL - max3), vec3(0.0))),
                               length(max(max(min3 - pR, pR - max3), vec3(0.0)))),
                           max(length(max(max(min3 - pU, pU - max3), vec3(0.0))),
                               length(max(max(min3 - pD, pD - max3), vec3(0.0)))));
            float dynReact = max(smoothstep(0.04, 0.16, boxDist), 0.75 * smoothstep(0.08, 0.20, dN));
            reactive = max(reactive, dynReact);
        }
    }

    imageStore(uMotionOut, gid, vec4(mvPx, 0.0, 0.0));
    if (!skipReact) {
        imageStore(uReactiveOut, gid, vec4(reactive, 0.0, 0.0, 0.0));
    }
}
)GLSL";

static const char *k_debug_view_glsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D uColor;
layout(set = 0, binding = 1) uniform sampler2D uDepth;
layout(set = 0, binding = 2) uniform sampler2D uMotion;
layout(set = 0, binding = 3) uniform sampler2D uReactive;
layout(set = 0, binding = 4, rgba8) writeonly uniform image2D uOut;

layout(std140, set = 0, binding = 5) uniform DebugParams {
    vec2  renderSize;
    vec2  colorAllocSize;
    vec2  depthAllocSize;
    vec2  jitterPx;
    float nearZ;
    float farZ;
    uint  mode;       // 1=MV, 2=Depth, 3=Reactive, 4=Jitter Delta
    uint  flags;      // bit0=reversed_z, bit1=upside_down, bit2=reset
} dp;

float linearizeDepth(float rawZ) {
    float n = max(dp.nearZ, 0.05);
    float f = max(dp.farZ, n + 1.0);
    float z = clamp(rawZ, 0.0, 1.0);
    if ((dp.flags & 1u) != 0u) {
        return (n * f) / max(n + z * (f - n), 1e-6);
    }
    return (n * f) / max(f - z * (f - n), 1e-6);
}

void main() {
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    int rw = int(dp.renderSize.x);
    int rh = int(dp.renderSize.y);
    if (gid.x >= rw || gid.y >= rh) return;

    vec3 outCol = vec3(0.0);
    if (dp.mode == 1u) {
        // Motion Vectors: static = pure black; smooth non-neon directional gradient for 0..24 px/frame
        vec2 mv = texelFetch(uMotion, gid, 0).xy;
        float mag = length(mv);
        if ((dp.flags & 4u) == 0u && mag >= 0.05) {
            float m = clamp(mag / 24.0, 0.0, 1.0);
            vec2 dir = mv / max(mag, 1e-4);
            // Smooth pastel directional ramp (no neon clipping)
            vec3 cPos = vec3(max(dir.x, 0.0), max(-dir.x, 0.0) * 0.85, max(dir.y, 0.0));
            vec3 cNeg = vec3(0.10, 0.60, 0.65) * max(-dir.y, 0.0);
            outCol = (cPos + cNeg) * smoothstep(0.0, 0.35, m) * (0.25 + 0.60 * m);
        }
    } else if (dp.mode == 2u) {
        // Strictly monotonic Linear Depth: near = bright, far = dark, sky = pure black
        ivec2 dMax = max(ivec2(dp.depthAllocSize) - ivec2(1), ivec2(0));
        ivec2 dPx = clamp(gid, ivec2(0), dMax);
        float rawD = texelFetch(uDepth, dPx, 0).r;
        bool revZ = (dp.flags & 1u) != 0u;
        bool isSky = revZ ? (rawD <= 1e-6) : (rawD >= 1.0 - 1e-6);
        if (isSky) {
            outCol = vec3(0.0);
        } else {
            float n = max(dp.nearZ, 0.05);
            float f = max(dp.farZ, n + 1.0);
            float lin = linearizeDepth(rawD);
            float t = clamp(1.0 - log2(max(lin, n) / n) / log2(max(f / n, 2.0)), 0.0, 1.0);
            outCol = vec3(t);
        }
    } else if (dp.mode == 3u) {
        float m = texelFetch(uReactive, gid, 0).r;
        outCol = vec3(m);
    } else if (dp.mode == 4u) {
        // Jitter Delta overlay: compact upper-left box BELOW FPS counter (clear of left thumbstick!)
        ivec2 cMax = max(ivec2(dp.colorAllocSize) - ivec2(1), ivec2(0));
        vec3 base = texelFetch(uColor, clamp(gid, ivec2(0), cMax), 0).rgb * 0.78;
        vec2 jNorm = clamp(dp.jitterPx * 2.0, vec2(-1.0), vec2(1.0));
        outCol = base;
        int box = 88;
        ivec2 origin = ivec2(20, 92);
        ivec2 loc = gid - origin;
        if (loc.x >= 0 && loc.x < box && loc.y >= 0 && loc.y < box) {
            outCol = vec3(0.05, 0.07, 0.10);
            if (loc.x == 0 || loc.y == 0 || loc.x == box - 1 || loc.y == box - 1) outCol = vec3(0.88);
            if (loc.x == box / 2 || loc.y == box / 2) outCol = vec3(0.32);
            ivec2 dotPos = ivec2(box / 2) + ivec2(jNorm * float(box / 2 - 8));
            if (length(vec2(loc - dotPos)) < 4.5) outCol = vec3(0.20, 0.95, 0.40);
        }
    }
    imageStore(uOut, gid, vec4(clamp(outCol, 0.0, 1.0), 1.0));
}
)GLSL";

// ============================================================================
// Vulkan State & Render-Thread Bridge Implementation
// ============================================================================

struct BridgeUboData {
    float curr_to_prev[16];
    float render_size[2];
    float depth_alloc_size[2];
    float uv_scale[2];
    float inv_render_size[2];
    float color_alloc_size[2];
    float pad1[2];
    float near_z;
    float far_z;
    uint32_t flags;
    uint32_t pad0;
};

struct DebugUboData {
    float render_size[2];
    float color_alloc_size[2];
    float depth_alloc_size[2];
    float jitter_px[2];
    float near_z;
    float far_z;
    uint32_t mode;
    uint32_t flags;
};

struct BridgeState {
    // Frame canonical full-res scene metadata (render thread)
    uint64_t    pass_frame = ~0ull;
    bool        has_canonical_pass = false;
    NvnTexture *canonical_color0 = nullptr;
    NvnTexture *canonical_depth = nullptr;
    uint32_t    render_w = 0, render_h = 0;
    uint32_t    alloc_w = 0, alloc_h = 0;
    uint32_t    depth_w = 0, depth_h = 0;
    VkFormat    color_fmt = VK_FORMAT_UNDEFINED;
    VkFormat    depth_fmt = VK_FORMAT_UNDEFINED;
    bool        drs_active = false;
    bool        depth_reversed = false;
    bool        depth_minus_one = true;  // NVN_DEPTH_MODE_NEAR_IS_MINUS_ONE_FAR_IS_ONE (BOTW default)
    bool        depth_snap_valid = false;
    uint64_t    depth_snap_frame = ~0ull;
    bool        ahb_ext_avail = false;

    // Verified GPU Z-row state extracted directly from G-buffer slot=0 VP/Proj match
    bool        gpu_proj_valid = false;
    uint64_t    gpu_proj_frame = ~0ull;
    float       gpu_near_z = 0.0f, gpu_far_z = 0.0f;
    bool        vp_diag_done = false;

    // One-shot settled-gameplay diagnostic state
    bool        in_world_seen = false;
    bool        pass_diag_done = false;
    uint64_t    pass_diag_frame = ~0ull;
    int         pass_diag_lines = 0;
    int         cam_diag_frames = 0;
    bool        jitter_diag_done = false;
    uint64_t    jitter_diag_frame = ~0ull;
    int         jitter_diag_lines = 0;
    uint32_t    jitter_diag_seen_mask = 0;

    // Camera sync state (render thread, strictly CPU_RING)
    uint64_t    cam_locked_frame = ~0ull;
    uint64_t    last_captured_frame = ~0ull;
    int         sync_mode = FSR4_SYNC_NONE;
    bool        has_curr_cam = false;
    bool        has_prev_cam = false;
    bool        prev_in_menu = false;
    uint32_t    prev_rw = 0, prev_rh = 0;
    double      view_curr[16];
    double      proj_curr[16];
    double      vp_curr[16];
    double      view_prev[16];
    double      proj_prev[16];
    double      vp_prev[16];
    float       near_z = 1.0f, far_z = 25000.0f;
    float       tan_y = 0.4663f, aspect = 16.0f / 9.0f;

    // Jitter state (render thread)
    uint32_t    jitter_phase = 0;
    uint64_t    jitter_frame = ~0ull;
    float       jitter_px_x = 0.0f, jitter_px_y = 0.0f;
    float       jitter_ndc_x = 0.0f, jitter_ndc_y = 0.0f;
    bool        jitter_applied_this_frame = false;

    // Output read-only layout flag for exec.c descriptor update + early NPU flush trigger
    bool        out_is_readonly = false;
    bool        last_used_npu = false;
    bool        last_npu_fallback = false;
    uint32_t    last_upscaled_w = 0, last_upscaled_h = 0;
    uint32_t    last_output_w = 0, last_output_h = 0;
    float       last_htp_ms = 0.0f;
    uint32_t    frames_since_hard_cut = 16u;
    uint64_t    last_jit_match_frame = ~0ull;
    uint64_t    cur_jit_eval_frame = ~0ull;

    // 4-entry jitter fast-path table (prevents thrashing when slot=0 binds both 0x100 and 0x200)
    struct JitterHint {
        bool     valid = false;
        int      slot = -1;
        uint32_t off = 0;
        uint64_t size = 0;
        uint64_t last_hit = 0;
    };
    JitterHint  jitter_hints[4];
    uint64_t    jitter_hint_clock = 0;
    uint64_t    last_hint_match_frame = ~0ull;
    bool        jit_perf_logged = false;
    uint32_t    jit_perf_frames = 0;
    bool        prev_depth_reversed = false;
    bool        has_prev_depth_rev = false;

    // One-shot boot log counter
    int         boot_log_lines = 0;
    bool        fxaa_warn_logged = false;
    bool        last_enabled = false;

    // Vulkan resources (render thread)
    TexBackend  mv_img;
    TexBackend  reactive_img;
    TexBackend  debug_img;
    TexBackend  depth_snap_img;
    TexBackend  depth_hist[2];
    uint32_t    depth_hist_idx = 0;
    bool        depth_hist_ready = false;
    uint32_t    pdep_w = 0, pdep_h = 0;
    VkFormat    pdep_fmt = VK_FORMAT_UNDEFINED;
    bool        winfg_inputs_valid = false;
    TexBackend  prev_color_img;
    bool        prev_color_valid = false;
    uint32_t    pcol_w = 0, pcol_h = 0;
    VkFormat    pcol_fmt = VK_FORMAT_UNDEFINED;
    uint32_t    res_w = 0, res_h = 0;
    uint32_t    dsnap_w = 0, dsnap_h = 0;
    VkFormat    dsnap_fmt = VK_FORMAT_UNDEFINED;

    VkDescriptorSetLayout mv_dsl = VK_NULL_HANDLE;
    VkPipelineLayout      mv_pl  = VK_NULL_HANDLE;
    VkPipeline            mv_pipe = VK_NULL_HANDLE;

    VkDescriptorSetLayout dbg_dsl = VK_NULL_HANDLE;
    VkPipelineLayout      dbg_pl  = VK_NULL_HANDLE;
    VkPipeline            dbg_pipe = VK_NULL_HANDLE;

    bool pipes_failed = false;
};

static BridgeState g_br;
static std::atomic<bool> g_resize_pending{false};

static void drop_tex(TexBackend *t) {
    if (t->image) {
        vk_views_forget(t);
        vk_defer_image(t->image, t->mem);
        memset(t, 0, sizeof *t);
    }
}

static void drop_images(void) {
    drop_tex(&g_br.mv_img);
    drop_tex(&g_br.reactive_img);
    drop_tex(&g_br.debug_img);
    drop_tex(&g_br.depth_snap_img);
    drop_tex(&g_br.depth_hist[0]);
    drop_tex(&g_br.depth_hist[1]);
    drop_tex(&g_br.prev_color_img);
    g_br.depth_hist_ready = false;
    g_br.depth_hist_idx = 0;
    g_br.pdep_w = g_br.pdep_h = 0;
    g_br.pdep_fmt = VK_FORMAT_UNDEFINED;
    g_br.winfg_inputs_valid = false;
    g_br.prev_color_valid = false;
    g_br.pcol_w = g_br.pcol_h = 0;
    g_br.pcol_fmt = VK_FORMAT_UNDEFINED;
    g_br.res_w = g_br.res_h = 0;
    g_br.dsnap_w = g_br.dsnap_h = 0;
    g_br.dsnap_fmt = VK_FORMAT_UNDEFINED;
    g_br.depth_snap_valid = false;
}

static void destroy_pipelines(void) {
    if (!g_vk.dev) return;
    if (g_br.mv_pipe)  { vkDestroyPipeline(g_vk.dev, g_br.mv_pipe, nullptr); g_br.mv_pipe = VK_NULL_HANDLE; }
    if (g_br.mv_pl)    { vkDestroyPipelineLayout(g_vk.dev, g_br.mv_pl, nullptr); g_br.mv_pl = VK_NULL_HANDLE; }
    if (g_br.mv_dsl)   { vkDestroyDescriptorSetLayout(g_vk.dev, g_br.mv_dsl, nullptr); g_br.mv_dsl = VK_NULL_HANDLE; }
    if (g_br.dbg_pipe) { vkDestroyPipeline(g_vk.dev, g_br.dbg_pipe, nullptr); g_br.dbg_pipe = VK_NULL_HANDLE; }
    if (g_br.dbg_pl)   { vkDestroyPipelineLayout(g_vk.dev, g_br.dbg_pl, nullptr); g_br.dbg_pl = VK_NULL_HANDLE; }
    if (g_br.dbg_dsl)  { vkDestroyDescriptorSetLayout(g_vk.dev, g_br.dbg_dsl, nullptr); g_br.dbg_dsl = VK_NULL_HANDLE; }
    g_br.pipes_failed = false;
}

void fsr4_bridge_note_ahb_ext(bool available) {
    g_br.ahb_ext_avail = available;
}

void fsr4_bridge_on_swapchain_resize(void) {
    g_resize_pending.store(true, std::memory_order_release);
    sgsr2_pass_on_resize();
    fsr4npu_runner_on_resize();
    winfg_on_resize();
}

bool fsr4_bridge_output_is_readonly(void) {
    return g_br.out_is_readonly;
}

bool fsr4_bridge_last_used_npu(void) {
    return g_br.last_used_npu;
}

void fsr4_bridge_get_hud_info(Fsr4HudInfo *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    const CustomSettings *cs = custom_settings_get();
    out->enabled = cs->fsr4_bridge_enable;
    out->upscaler_mode = cs->fsr4_upscaler_mode;
    out->used_npu = g_br.last_used_npu;
    out->npu_fallback = g_br.last_npu_fallback;
    out->jitter_enabled = cs->fsr4_bridge_enable && cs->fsr4_jitter_enable;
    if (out->jitter_enabled && g_br.last_jit_match_frame != ~0ull &&
        g_br.cur_jit_eval_frame != ~0ull &&
        g_br.cur_jit_eval_frame >= g_br.last_jit_match_frame &&
        (g_br.cur_jit_eval_frame - g_br.last_jit_match_frame) <= 8u) {
        out->jitter_matching = true;
    }
    out->render_w = g_br.render_w;
    out->render_h = g_br.render_h;
    out->upscaled_w = g_br.last_upscaled_w;
    out->upscaled_h = g_br.last_upscaled_h;
    out->output_w = g_br.last_output_w;
    out->output_h = g_br.last_output_h;
    out->htp_ms = g_br.last_htp_ms;
}

// ============================================================================
// Continuous Non-Blocking Hardware Timestamp Profiler ([fsr4-prof], 16x4 ring)
// ============================================================================
namespace {

enum {
    PROF_SLOTS = 4u,
    PROF_Q_PER_SLOT = 16u,
    PQ_BOTW_S = 0u, PQ_BOTW_E = 1u,
    PQ_BR_S   = 2u, PQ_BR_E   = 3u,
    PQ_IN_S   = 4u, PQ_IN_E   = 5u,
    PQ_PRE_S  = 6u, PQ_PRE_E  = 7u,
    PQ_POST_S = 8u, PQ_POST_E = 9u,
    PQ_S2_S   = 10u, PQ_S2_E  = 11u,
    PQ_CAS_S  = 12u, PQ_CAS_E = 13u,
};

enum {
    PM_NONE      = 0,
    PM_SGSR2     = 1,
    PM_FSR4_GPU  = 2,
    PM_FSR4_NPU  = 3,
};

struct Fsr4ProfState {
    VkQueryPool qp = VK_NULL_HANDLE;
    bool init_tried = false;
    bool enabled = false;
    double ns_per_tick = 0.0;

    uint32_t slot = 0;
    uint64_t begin_frame = ~0ull;
    bool slot_q0_valid[PROF_SLOTS] = {};
    bool slot_has_comp[PROF_SLOTS] = {};
    uint32_t slot_mask[PROF_SLOTS] = {};
    int slot_mode[PROF_SLOTS] = {};

    // 60-frame window accumulators
    int cur_mode = PM_NONE;
    uint32_t n = 0;
    uint64_t t_win_ns = 0;
    uint32_t gpu_n_botw = 0, gpu_n_br = 0, gpu_n_in = 0, gpu_n_pre = 0, gpu_n_post = 0, gpu_n_cas = 0, gpu_n_s2 = 0;
    double botw_ms = 0.0, br_ms = 0.0, in_ms = 0.0, pre_ms = 0.0, post_ms = 0.0, cas_ms = 0.0, s2_ms = 0.0;
    uint64_t htp_us = 0, wait_us = 0, disp_us = 0, br_cpu_us = 0;
    uint32_t htp_max_us = 0, wait_max_us = 0, disp_max_us = 0;
    uint32_t fb_count = 0;
    int last_gear = 0;
    char last_pwr[24] = "off";
};

static Fsr4ProfState g_prof;

static uint64_t prof_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int prof_read_temp_c(void) {
    return fsr4_read_soc_temp_c();
}

static void prof_reset_window(int new_mode, uint64_t now_ns) {
    g_prof.cur_mode = new_mode;
    g_prof.n = 0;
    g_prof.t_win_ns = now_ns;
    g_prof.gpu_n_botw = g_prof.gpu_n_br = g_prof.gpu_n_in = 0;
    g_prof.gpu_n_pre = g_prof.gpu_n_post = g_prof.gpu_n_cas = g_prof.gpu_n_s2 = 0;
    g_prof.botw_ms = g_prof.br_ms = g_prof.in_ms = g_prof.pre_ms = g_prof.post_ms = g_prof.cas_ms = g_prof.s2_ms = 0.0;
    g_prof.htp_us = g_prof.wait_us = g_prof.disp_us = g_prof.br_cpu_us = 0;
    g_prof.htp_max_us = g_prof.wait_max_us = g_prof.disp_max_us = 0;
    g_prof.fb_count = 0;
}

static bool prof_ensure_init(void) {
    if (g_prof.init_tried) return g_prof.enabled;
    g_prof.init_tried = true;
    if (!g_vk.dev || !g_vk.props.limits.timestampComputeAndGraphics ||
        g_vk.props.limits.timestampPeriod <= 0.0f) {
        return false;
    }
    VkQueryPoolCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    ci.queryCount = PROF_SLOTS * PROF_Q_PER_SLOT;
    if (vkCreateQueryPool(g_vk.dev, &ci, nullptr, &g_prof.qp) != VK_SUCCESS || !g_prof.qp) {
        g_prof.qp = VK_NULL_HANDLE;
        return false;
    }
    g_prof.ns_per_tick = (double)g_vk.props.limits.timestampPeriod;
    g_prof.enabled = true;
    return true;
}

static void prof_destroy(void) {
    if (g_prof.qp && g_vk.dev) {
        vkDestroyQueryPool(g_vk.dev, g_prof.qp, nullptr);
    }
    g_prof = Fsr4ProfState{};
}

static void prof_harvest_slot(uint32_t s) {
    if (!g_prof.enabled || !g_prof.slot_has_comp[s] || g_prof.slot_mode[s] != g_prof.cur_mode) {
        return;
    }
    uint64_t res[PROF_Q_PER_SLOT * 2u] = {};
    VkResult r = vkGetQueryPoolResults(
        g_vk.dev, g_prof.qp, s * PROF_Q_PER_SLOT, PROF_Q_PER_SLOT,
        sizeof res, res, sizeof(uint64_t) * 2u,
        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    if (r != VK_SUCCESS && r != VK_NOT_READY) return;

    auto read_pair = [&](uint32_t bit, uint32_t qs, uint32_t qe, double *acc, uint32_t *cnt) {
        if ((g_prof.slot_mask[s] & (1u << bit)) == 0u) return;
        if (!res[qs * 2u + 1u] || !res[qe * 2u + 1u]) return;
        uint64_t t0 = res[qs * 2u + 0u], t1 = res[qe * 2u + 0u];
        if (t1 < t0) return;
        double ms = (double)(t1 - t0) * g_prof.ns_per_tick * 1e-6;
        if (ms >= 0.0 && ms < 500.0) {
            *acc += ms;
            (*cnt)++;
        }
    };
    read_pair(0u, PQ_BOTW_S, PQ_BOTW_E, &g_prof.botw_ms, &g_prof.gpu_n_botw);
    read_pair(1u, PQ_BR_S,   PQ_BR_E,   &g_prof.br_ms,   &g_prof.gpu_n_br);
    read_pair(2u, PQ_IN_S,   PQ_IN_E,   &g_prof.in_ms,   &g_prof.gpu_n_in);
    read_pair(3u, PQ_PRE_S,  PQ_PRE_E,  &g_prof.pre_ms,  &g_prof.gpu_n_pre);
    read_pair(4u, PQ_POST_S, PQ_POST_E, &g_prof.post_ms, &g_prof.gpu_n_post);
    read_pair(5u, PQ_S2_S,   PQ_S2_E,   &g_prof.s2_ms,   &g_prof.gpu_n_s2);
    read_pair(6u, PQ_CAS_S,  PQ_CAS_E,  &g_prof.cas_ms,  &g_prof.gpu_n_cas);
}

static void prof_record_and_maybe_log(int mode, uint32_t htp_us, uint32_t wait_us,
                                      uint32_t disp_us, uint32_t br_cpu_us,
                                      bool fell_back, int gear, const char *pwr) {
    uint64_t now = prof_now_ns();
    if (mode != g_prof.cur_mode || g_prof.t_win_ns == 0) {
        prof_reset_window(mode, now);
    }
    g_prof.n++;
    g_prof.htp_us += htp_us;
    g_prof.wait_us += wait_us;
    g_prof.disp_us += disp_us;
    g_prof.br_cpu_us += br_cpu_us;
    if (htp_us > g_prof.htp_max_us) g_prof.htp_max_us = htp_us;
    if (wait_us > g_prof.wait_max_us) g_prof.wait_max_us = wait_us;
    if (disp_us > g_prof.disp_max_us) g_prof.disp_max_us = disp_us;
    if (fell_back) g_prof.fb_count++;
    g_prof.last_gear = gear;
    if (pwr && *pwr) snprintf(g_prof.last_pwr, sizeof g_prof.last_pwr, "%s", pwr);

    if (g_prof.n < 60u) return;

    double dt_s = (now > g_prof.t_win_ns) ? (double)(now - g_prof.t_win_ns) * 1e-9 : 0.0;
    double fps = (dt_s > 1e-3) ? ((double)g_prof.n / dt_s) : 0.0;
    double botw = g_prof.gpu_n_botw ? (g_prof.botw_ms / g_prof.gpu_n_botw) : 0.0;
    double br   = g_prof.gpu_n_br   ? (g_prof.br_ms   / g_prof.gpu_n_br)   : 0.0;
    double in_m = g_prof.gpu_n_in   ? (g_prof.in_ms   / g_prof.gpu_n_in)   : 0.0;
    double pre  = g_prof.gpu_n_pre  ? (g_prof.pre_ms  / g_prof.gpu_n_pre)  : 0.0;
    double post = g_prof.gpu_n_post ? (g_prof.post_ms / g_prof.gpu_n_post) : 0.0;
    double cas  = g_prof.gpu_n_cas  ? (g_prof.cas_ms  / g_prof.gpu_n_cas)  : 0.0;
    double s2   = g_prof.gpu_n_s2   ? (g_prof.s2_ms   / g_prof.gpu_n_s2)   : 0.0;
    double htp_a  = (double)g_prof.htp_us  / ((double)g_prof.n * 1000.0);
    if (mode == PM_FSR4_NPU && htp_a > 0.0) g_br.last_htp_ms = (float)htp_a;
    double wait_a = (double)g_prof.wait_us / ((double)g_prof.n * 1000.0);
    double disp_a = (double)g_prof.disp_us / ((double)g_prof.n * 1000.0);
    double brc_a  = (double)g_prof.br_cpu_us / ((double)g_prof.n * 1000.0);
    int temp_c = prof_read_temp_c();

    if (mode == PM_SGSR2) {
        double up_tot = br + s2;
        LOG("[fsr4-prof] mode=SGSR2 pwr=off gear=0 n=%u fps=%.1f | gpu_ms: botw=%.1f br=%.1f sgsr2=%.1f up_tot=%.1f | npu_ms: htp=0.0(max=0.0) wait=0.0(max=0.0) | cpu_ms: disp=%.1f(max=%.1f) br=%.1f | fb=%u temp=%dC\n",
            g_prof.n, fps, botw, br, s2, up_tot,
            disp_a, (double)g_prof.disp_max_us * 1e-3, brc_a, g_prof.fb_count, temp_c);
    } else {
        const char *mtag = (mode == PM_FSR4_NPU) ? "FSR4_NPU_v75" : "FSR4_GPU_DP4a";
        double up_tot = br + in_m + pre + post + cas;
        LOG("[fsr4-prof] mode=%s pwr=%s gear=%d n=%u fps=%.1f | gpu_ms: botw=%.1f br=%.1f in=%.1f pre=%.1f post=%.1f cas=%.1f up_tot=%.1f | npu_ms: htp=%.1f(max=%.1f) wait=%.1f(max=%.1f) | cpu_ms: disp=%.1f(max=%.1f) br=%.1f | fb=%u temp=%dC\n",
            mtag, g_prof.last_pwr, g_prof.last_gear, g_prof.n, fps,
            botw, br, in_m, pre, post, cas, up_tot,
            htp_a, (double)g_prof.htp_max_us * 1e-3,
            wait_a, (double)g_prof.wait_max_us * 1e-3,
            disp_a, (double)g_prof.disp_max_us * 1e-3,
            brc_a, g_prof.fb_count, temp_c);
    }
    fflush(stderr);
    prof_reset_window(mode, now);
}

} // namespace

void fsr4_bridge_prof_frame_begin(VkCommandBuffer cb, uint64_t render_frame) {
    if (!fsr4_bridge_is_enabled() || custom_settings_get()->fsr4_upscaler_mode != FSR4_UPSCALER_NPU) {
        fsr4npu_runner_set_idle(true);
    }
    if (!cb || !fsr4_bridge_temporal_upscaler_active()) return;
    if (!prof_ensure_init()) return;
    if (g_prof.begin_frame == render_frame) return;
    g_prof.begin_frame = render_frame;

    uint32_t s = (g_prof.slot + 1u) % PROF_SLOTS;
    g_prof.slot = s;
    prof_harvest_slot(s);
    g_prof.slot_q0_valid[s] = true;
    g_prof.slot_has_comp[s] = false;
    g_prof.slot_mask[s] = 0u;
    g_prof.slot_mode[s] = PM_NONE;
    vkCmdResetQueryPool(cb, g_prof.qp, s * PROF_Q_PER_SLOT, PROF_Q_PER_SLOT);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_prof.qp, s * PROF_Q_PER_SLOT + PQ_BOTW_S);
}

RT_ON_RESET(fsr4_bridge_reset) {
    drop_images();
    destroy_pipelines();
    prof_destroy();
    sgsr2_pass_on_reset();
    fsr4npu_runner_on_reset();
    winfg_on_reset();
    g_br.out_is_readonly = false;
    g_br.last_used_npu = false;
    g_br.last_npu_fallback = false;
    g_br.pass_frame = ~0ull;
    g_br.has_canonical_pass = false;
    g_br.canonical_color0 = nullptr;
    g_br.canonical_depth = nullptr;
    g_br.render_w = g_br.render_h = 0;
    g_br.alloc_w = g_br.alloc_h = 0;
    g_br.depth_w = g_br.depth_h = 0;
    g_br.depth_reversed = false;
    g_br.depth_minus_one = true;
    g_br.depth_snap_valid = false;
    g_br.depth_snap_frame = ~0ull;
    g_br.gpu_proj_valid = false;
    g_br.gpu_proj_frame = ~0ull;
    g_br.gpu_near_z = g_br.gpu_far_z = 0.0f;
    g_br.vp_diag_done = false;
    g_br.in_world_seen = false;
    g_br.pass_diag_done = false;
    g_br.pass_diag_frame = ~0ull;
    g_br.pass_diag_lines = 0;
    g_br.cam_diag_frames = 0;
    g_br.jitter_diag_done = false;
    g_br.jitter_diag_frame = ~0ull;
    g_br.jitter_diag_lines = 0;
    g_br.jitter_diag_seen_mask = 0;
    g_br.cam_locked_frame = ~0ull;
    g_br.last_captured_frame = ~0ull;
    g_br.has_curr_cam = false;
    g_br.has_prev_cam = false;
    g_br.prev_in_menu = false;
    g_br.jitter_phase = 0;
    g_br.jitter_frame = ~0ull;
    g_br.jitter_applied_this_frame = false;
    g_br.boot_log_lines = 0;
    g_br.fxaa_warn_logged = false;
    g_br.last_enabled = false;
    for (int i = 0; i < 4; i++) g_br.jitter_hints[i] = {};
    g_br.jitter_hint_clock = 0;
    g_br.last_hint_match_frame = ~0ull;
    g_br.jit_perf_logged = false;
    g_br.jit_perf_frames = 0;
    g_br.has_prev_depth_rev = false;
    pthread_mutex_lock(&g_ring_mu);
    g_guest_frame_seq = 1;
    g_latest_view_valid = false;
    g_latest_proj_valid = false;
    g_proj_in_frame = false;
    g_proj_in_frame_seq = 0;
    g_lock_proj_ptr = 0;
    memset(g_proj_cands, 0, sizeof g_proj_cands);
    memset(g_cam_ring, 0, sizeof g_cam_ring);
    pthread_mutex_unlock(&g_ring_mu);
    g_render_guest_seq.store(1, std::memory_order_release);
}

static bool make_storage_tex(TexBackend *d, uint32_t w, uint32_t h, VkFormat fmt, VkCommandBuffer cb) {
    memset(d, 0, sizeof *d);
    VkImageCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo ai = {};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, nullptr) != VK_SUCCESS) {
        memset(d, 0, sizeof *d);
        return false;
    }
    d->format = fmt; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
    d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(cb, d->image, d->aspect);
    return true;
}

static bool ensure_depth_hist(uint32_t w, uint32_t h, VkFormat fmt, VkImageAspectFlags aspect, VkCommandBuffer cb) {
    if (g_br.depth_hist[0].image && g_br.depth_hist[1].image &&
        g_br.pdep_w == w && g_br.pdep_h == h && g_br.pdep_fmt == fmt) {
        return true;
    }
    drop_tex(&g_br.depth_hist[0]);
    drop_tex(&g_br.depth_hist[1]);
    g_br.depth_hist_ready = false;
    g_br.depth_hist_idx = 0;
    for (int i = 0; i < 2; i++) {
        VkImageCreateInfo ci = {};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = fmt;
        ci.extent = {w, h, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo ai = {};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &g_br.depth_hist[i].image, &g_br.depth_hist[i].mem, nullptr) != VK_SUCCESS) {
            drop_tex(&g_br.depth_hist[0]);
            drop_tex(&g_br.depth_hist[1]);
            return false;
        }
        g_br.depth_hist[i].format = fmt; g_br.depth_hist[i].width = w; g_br.depth_hist[i].height = h;
        g_br.depth_hist[i].depth = 1; g_br.depth_hist[i].layers = 1; g_br.depth_hist[i].levels = 1;
        g_br.depth_hist[i].samples = 1; g_br.depth_hist[i].aspect = aspect;
        g_br.depth_hist[i].base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(cb, g_br.depth_hist[i].image, aspect);
    }
    g_br.pdep_w = w; g_br.pdep_h = h; g_br.pdep_fmt = fmt;
    return true;
}

bool fsr4_bridge_get_winfg_inputs(TexBackend **out_mv,
                                  TexBackend **out_curr_depth,
                                  TexBackend **out_prev_depth,
                                  TexBackend **out_reactive,
                                  uint32_t *out_rw, uint32_t *out_rh,
                                  float *out_near, float *out_far,
                                  bool *out_rev_z) {
    if (!g_br.winfg_inputs_valid || !g_br.depth_hist_ready || !g_br.mv_img.image ||
        !g_br.depth_hist[0].image || !g_br.depth_hist[1].image || !g_br.reactive_img.image) {
        return false;
    }
    uint32_t cur = g_br.depth_hist_idx & 1u;
    uint32_t prv = cur ^ 1u;
    if (out_mv) *out_mv = &g_br.mv_img;
    if (out_curr_depth) *out_curr_depth = &g_br.depth_hist[cur];
    if (out_prev_depth) *out_prev_depth = &g_br.depth_hist[prv];
    if (out_reactive) *out_reactive = &g_br.reactive_img;
    if (out_rw) *out_rw = g_br.render_w;
    if (out_rh) *out_rh = g_br.render_h;
    if (out_near) *out_near = g_br.near_z;
    if (out_far) *out_far = g_br.far_z;
    if (out_rev_z) *out_rev_z = g_br.depth_reversed;
    return true;
}

static bool ensure_depth_snap(uint32_t w, uint32_t h, VkFormat fmt, VkImageAspectFlags aspect, VkCommandBuffer cb) {
    if (g_br.depth_snap_img.image && g_br.dsnap_w == w && g_br.dsnap_h == h && g_br.dsnap_fmt == fmt) {
        return true;
    }
    drop_tex(&g_br.depth_snap_img);
    VkImageCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo ai = {};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &g_br.depth_snap_img.image, &g_br.depth_snap_img.mem, nullptr) != VK_SUCCESS) {
        memset(&g_br.depth_snap_img, 0, sizeof g_br.depth_snap_img);
        return false;
    }
    g_br.depth_snap_img.format = fmt;
    g_br.depth_snap_img.width = w; g_br.depth_snap_img.height = h;
    g_br.depth_snap_img.depth = 1; g_br.depth_snap_img.layers = 1; g_br.depth_snap_img.levels = 1;
    g_br.depth_snap_img.samples = 1; g_br.depth_snap_img.aspect = aspect;
    g_br.depth_snap_img.base_type = VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(cb, g_br.depth_snap_img.image, aspect);
    g_br.dsnap_w = w; g_br.dsnap_h = h; g_br.dsnap_fmt = fmt;
    return true;
}

static bool ensure_prev_color(uint32_t w, uint32_t h, VkFormat fmt, VkCommandBuffer cb) {
    if (g_br.prev_color_img.image && g_br.pcol_w == w && g_br.pcol_h == h && g_br.pcol_fmt == fmt) {
        return true;
    }
    drop_tex(&g_br.prev_color_img);
    g_br.prev_color_valid = false;
    VkImageCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo ai = {};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &g_br.prev_color_img.image, &g_br.prev_color_img.mem, nullptr) != VK_SUCCESS) {
        memset(&g_br.prev_color_img, 0, sizeof g_br.prev_color_img);
        g_br.pcol_w = g_br.pcol_h = 0;
        g_br.pcol_fmt = VK_FORMAT_UNDEFINED;
        return false;
    }
    g_br.prev_color_img.format = fmt;
    g_br.prev_color_img.width = w; g_br.prev_color_img.height = h;
    g_br.prev_color_img.depth = 1; g_br.prev_color_img.layers = 1; g_br.prev_color_img.levels = 1;
    g_br.prev_color_img.samples = 1; g_br.prev_color_img.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    g_br.prev_color_img.base_type = VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(cb, g_br.prev_color_img.image, VK_IMAGE_ASPECT_COLOR_BIT);
    g_br.pcol_w = w; g_br.pcol_h = h; g_br.pcol_fmt = fmt;
    return true;
}

static bool ensure_images(uint32_t w, uint32_t h, VkCommandBuffer cb) {
    if (g_br.mv_img.image && g_br.reactive_img.image && g_br.debug_img.image &&
        g_br.res_w == w && g_br.res_h == h) {
        return true;
    }
    drop_tex(&g_br.mv_img);
    drop_tex(&g_br.reactive_img);
    drop_tex(&g_br.debug_img);
    if (!make_storage_tex(&g_br.mv_img, w, h, VK_FORMAT_R16G16_SFLOAT, cb) ||
        !make_storage_tex(&g_br.reactive_img, w, h, VK_FORMAT_R8_UNORM, cb) ||
        !make_storage_tex(&g_br.debug_img, w, h, VK_FORMAT_R8G8B8A8_UNORM, cb)) {
        drop_tex(&g_br.mv_img);
        drop_tex(&g_br.reactive_img);
        drop_tex(&g_br.debug_img);
        g_br.res_w = g_br.res_h = 0;
        return false;
    }
    g_br.res_w = w;
    g_br.res_h = h;
    return true;
}

static bool make_compute_pipe(const char *glsl, const char *name,
                              const VkDescriptorSetLayoutBinding *bindings, uint32_t nbind,
                              VkDescriptorSetLayout *out_dsl, VkPipelineLayout *out_pl,
                              VkPipeline *out_pipe) {
    size_t nwords = 0;
    uint32_t *spv = vk_glsl_to_spirv(glsl, STAGE_COMPUTE, name, &nwords);
    if (!spv || !nwords) { free(spv); return false; }
    VkShaderModule mod = vk_module(spv, nwords);
    free(spv);
    if (!mod) return false;

    VkDescriptorSetLayoutCreateInfo dci = {};
    dci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dci.bindingCount = nbind;
    dci.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(g_vk.dev, &dci, nullptr, out_dsl) != VK_SUCCESS) {
        vkDestroyShaderModule(g_vk.dev, mod, nullptr);
        return false;
    }
    VkPipelineLayoutCreateInfo pci = {};
    pci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pci.setLayoutCount = 1;
    pci.pSetLayouts = out_dsl;
    if (vkCreatePipelineLayout(g_vk.dev, &pci, nullptr, out_pl) != VK_SUCCESS) {
        vkDestroyShaderModule(g_vk.dev, mod, nullptr);
        return false;
    }
    VkComputePipelineCreateInfo cci = {};
    cci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cci.stage.module = mod;
    cci.stage.pName = "main";
    cci.layout = *out_pl;
    VkResult r = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &cci, nullptr, out_pipe);
    vkDestroyShaderModule(g_vk.dev, mod, nullptr);
    return r == VK_SUCCESS && *out_pipe != VK_NULL_HANDLE;
}

static bool ensure_pipelines(void) {
    if (g_br.mv_pipe && g_br.dbg_pipe) return true;
    if (g_br.pipes_failed) return false;
    static const VkDescriptorSetLayoutBinding mv_b[6] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,         1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    static const VkDescriptorSetLayoutBinding dbg_b[6] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,         1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    if (!make_compute_pipe(k_mv_reconstruct_glsl, "fsr4_mv_reconstruct.comp", mv_b, 6,
                           &g_br.mv_dsl, &g_br.mv_pl, &g_br.mv_pipe) ||
        !make_compute_pipe(k_debug_view_glsl, "fsr4_debug_view.comp", dbg_b, 6,
                           &g_br.dbg_dsl, &g_br.dbg_pl, &g_br.dbg_pipe)) {
        destroy_pipelines();
        g_br.pipes_failed = true;
        LOG("[fsr4-bridge] compute pipeline creation failed; debug/MV pass disabled\n");
        return false;
    }
    return true;
}

static bool settled_gameplay_now(void) {
    return !framepace_on_title() && !widescreen_is_title_active() &&
           !framepace_in_menu() && !widescreen_is_map_active();
}

static void lock_frame_cam_from_ring(uint64_t render_frame) {
    if (g_br.cam_locked_frame == render_frame) return;
    g_br.cam_locked_frame = render_frame;

    uint64_t gseq = g_render_guest_seq.load(std::memory_order_acquire);
    float v34[12], nz, fz, ty, asp;
    if (ring_fetch_locked_seq(gseq, v34, &nz, &fz, &ty, &asp)) {
        if (g_br.has_prev_depth_rev && g_br.prev_depth_reversed != g_br.depth_reversed) {
            g_br.has_prev_cam = false; // never mix revZ vp_prev with stdZ vp_curr
        }
        g_br.prev_depth_reversed = g_br.depth_reversed;
        g_br.has_prev_depth_rev = true;
        // Carry forward the last verified GPU near/far so frame N starts aligned with the actual GPU VP.
        if (g_br.gpu_proj_valid) {
            nz = g_br.gpu_near_z;
            fz = g_br.gpu_far_z;
        }
        fsr4_bridge_view34_to_col44(v34, g_br.view_curr);
        fsr4_bridge_build_proj(nz, fz, ty, asp, false, g_br.depth_reversed, g_br.proj_curr);
        fsr4_bridge_mat4_mul_d(g_br.proj_curr, g_br.view_curr, g_br.vp_curr);
        g_br.near_z = nz;
        g_br.far_z = fz;
        g_br.tan_y = ty;
        g_br.aspect = asp;
        g_br.sync_mode = FSR4_SYNC_CPU_RING;
        g_br.has_curr_cam = true;
    } else {
        g_br.sync_mode = FSR4_SYNC_NONE;
        g_br.has_curr_cam = false;
    }
}

static uint64_t bridge_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static void br_img_bar(VkCommandBuffer cb, VkImage img, VkImageAspectFlags asp,
                       VkPipelineStageFlags src_s, VkPipelineStageFlags dst_s,
                       VkAccessFlags src_a, VkAccessFlags dst_a) {
    VkImageMemoryBarrier b = {};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = src_a;
    b.dstAccessMask = dst_a;
    b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {asp, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, src_s, dst_s, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void fsr4_bridge_on_depth_clear(VkCommandBuffer cb, NvnTexture *depth) {
    if (!fsr4_bridge_is_enabled() || !depth || !g_br.has_canonical_pass) return;
    if (depth != g_br.canonical_depth) return;
    if (g_br.depth_snap_valid && g_br.depth_snap_frame == g_br.pass_frame) return;
    TexBackend *db = (TexBackend *)depth->backend;
    if (!db || !db->image || !(db->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return;
    if (!ensure_depth_snap(db->width, db->height, db->format, db->aspect, cb)) return;

    br_img_bar(cb, db->image, VK_IMAGE_ASPECT_DEPTH_BIT,
               VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT,
               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
               VK_ACCESS_TRANSFER_READ_BIT);
    VkImageCopy region = {};
    region.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    region.extent = {db->width, db->height, 1};
    vkCmdCopyImage(cb, db->image, VK_IMAGE_LAYOUT_GENERAL,
                   g_br.depth_snap_img.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    br_img_bar(cb, g_br.depth_snap_img.image, VK_IMAGE_ASPECT_DEPTH_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_ACCESS_SHADER_READ_BIT);
    g_br.depth_snap_valid = true;
    g_br.depth_snap_frame = g_br.pass_frame;
}

void fsr4_bridge_set_depth_mode(bool depth_minus_one) {
    g_br.depth_minus_one = depth_minus_one;
}

bool fsr4_bridge_is_canonical_depth(const NvnTexture *depth) {
    return g_br.has_canonical_pass && depth != nullptr && depth == g_br.canonical_depth;
}

void fsr4_bridge_log_jit_perf(uint64_t ubo_calls, uint64_t ubo_matches, uint64_t transient_copies,
                              uint64_t bytes_copied, uint64_t misses, uint64_t distinct_matched) {
    if (g_br.jit_perf_logged || !settled_gameplay_now() || !fsr4_bridge_jitter_active()) return;
    if (++g_br.jit_perf_frames < 60) return;
    g_br.jit_perf_logged = true;
    LOG("[fsr4-jit-perf] method=ubo_idx0_canon_dedupe ubo_calls=%llu ubo_matches=%llu transient_copies=%llu bytes_copied=%llu misses=%llu distinct_matched=%llu\n",
        (unsigned long long)ubo_calls, (unsigned long long)ubo_matches,
        (unsigned long long)transient_copies, (unsigned long long)bytes_copied,
        (unsigned long long)misses, (unsigned long long)distinct_matched);
    if (ubo_matches == 0) {
        int hv = 0;
        for (int i = 0; i < 4; i++) if (g_br.jitter_hints[i].valid) hv++;
        LOG("[fsr4-jit-diag0] has_cam=%d has_pass=%d in_cut=%d gseq=%llu hints=%d h0=(%d,0x%llx,+0x%x) last_mf=%llu tanY=%.4f asp=%.4f revZ=%d dm1=%d\n",
            g_br.has_curr_cam ? 1 : 0, g_br.has_canonical_pass ? 1 : 0, widescreen_in_cutscene() ? 1 : 0,
            (unsigned long long)g_render_guest_seq.load(std::memory_order_relaxed),
            hv, g_br.jitter_hints[0].slot, (unsigned long long)g_br.jitter_hints[0].size, g_br.jitter_hints[0].off,
            (unsigned long long)g_br.last_hint_match_frame,
            g_br.tan_y, g_br.aspect, g_br.depth_reversed ? 1 : 0, g_br.depth_minus_one ? 1 : 0);
    }
}

void fsr4_bridge_note_scene_pass(NvnTexture *color0, int ncolor, NvnTexture *depth,
                                 float vp_w, float vp_h, uint64_t render_frame,
                                 bool clearing_depth, float depth_clear_val) {
    if (g_resize_pending.exchange(false, std::memory_order_acq_rel)) {
        drop_images();
        g_br.has_prev_cam = false;
        g_br.cam_locked_frame = ~0ull;
        g_br.last_captured_frame = ~0ull;
    }
    if (!fsr4_bridge_is_enabled()) {
        if (g_br.last_enabled) {
            drop_images();
            g_br.last_enabled = false;
            g_br.boot_log_lines = 0;
            g_br.has_prev_cam = false;
            g_br.has_canonical_pass = false;
        }
        return;
    }
    g_br.last_enabled = true;
    if (!color0 || !depth) return;
    TexBackend *cb_tex = (TexBackend *)color0->backend;
    TexBackend *db_tex = (TexBackend *)depth->backend;
    if (!cb_tex || !db_tex || !cb_tex->image || !db_tex->image) return;
    if (!(db_tex->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return;

    // New frame: reset canonical pass candidate
    if (g_br.pass_frame != render_frame) {
        g_br.pass_frame = render_frame;
        g_br.has_canonical_pass = false;
        g_br.canonical_color0 = nullptr;
        g_br.canonical_depth = nullptr;
        g_br.depth_snap_valid = false;
    }

    float sx = 1.0f, sy = 1.0f;
    renderer_texture_scale(color0, &sx, &sy);
    uint32_t rw = (vp_w > 1.0f) ? (uint32_t)lroundf(vp_w * sx) : cb_tex->width;
    uint32_t rh = (vp_h > 1.0f) ? (uint32_t)lroundf(vp_h * sy) : cb_tex->height;
    if (rw < 16u) rw = cb_tex->width;
    if (rh < 16u) rh = cb_tex->height;
    if (rw > cb_tex->width) rw = cb_tex->width;
    if (rh > cb_tex->height) rh = cb_tex->height;

    bool better = fsr4_depth_pass_better(
        g_br.render_w, g_br.render_h, g_br.alloc_w, g_br.alloc_h, (uint32_t)g_br.depth_fmt,
        rw, rh, cb_tex->width, cb_tex->height, (uint32_t)db_tex->format,
        g_br.has_canonical_pass);

    if (better && (float)depth->width >= (float)color0->width * 0.9f &&
        (float)depth->height >= (float)color0->height * 0.9f) {
        g_br.has_canonical_pass = true;
        g_br.canonical_color0 = color0;
        g_br.canonical_depth = depth;
        g_br.render_w = rw;
        g_br.render_h = rh;
        g_br.alloc_w = cb_tex->width;
        g_br.alloc_h = cb_tex->height;
        g_br.depth_w = db_tex->width;
        g_br.depth_h = db_tex->height;
        g_br.color_fmt = cb_tex->format;
        g_br.depth_fmt = db_tex->format;
        g_br.drs_active = (rw + 1u < cb_tex->width || rh + 1u < cb_tex->height);
        if (clearing_depth) {
            g_br.depth_reversed = (depth_clear_val <= 0.5f);
        }
        g_active_render_scale.store((float)rh / 900.0f, std::memory_order_relaxed);
    }

    // One-shot [fsr4-pass-diag] on ONE settled gameplay frame (max 16 lines)
    if (!g_br.pass_diag_done && settled_gameplay_now() && g_br.has_curr_cam) {
        if (g_br.pass_diag_frame == ~0ull) g_br.pass_diag_frame = render_frame;
        if (g_br.pass_diag_frame == render_frame && g_br.pass_diag_lines < 15) {
            LOG("[fsr4-pass-diag] ncolor=%d c0=%ux%u d=%ux%u d_vkfmt=%d vp=%.0fx%.0f scaled=%ux%u%s\n",
                ncolor, cb_tex->width, cb_tex->height, db_tex->width, db_tex->height,
                (int)db_tex->format, vp_w, vp_h, rw, rh, better ? " [SELECTED]" : "");
            g_br.pass_diag_lines++;
        }
    }

    lock_frame_cam_from_ring(render_frame);
}

static void record_jitter_hint(int slot_idx, uint32_t off, uint64_t size_bytes) {
    g_br.jitter_hint_clock++;
    int lru = 0;
    uint64_t best_t = ~0ull;
    for (int i = 0; i < 4; i++) {
        auto &h = g_br.jitter_hints[i];
        if (h.valid && h.slot == slot_idx && h.off == off && h.size == size_bytes) {
            h.last_hit = g_br.jitter_hint_clock;
            return;
        }
        if (!h.valid) { lru = i; best_t = 0; break; }
        if (h.last_hit < best_t) { best_t = h.last_hit; lru = i; }
    }
    g_br.jitter_hints[lru] = {true, slot_idx, off, size_bytes, g_br.jitter_hint_clock};
}

static void note_matched_gpu_matrix(int slot_idx, uint32_t byte_off, uint64_t size_bytes,
                                    const float *mat16, int kind, bool col_major,
                                    uint64_t render_frame) {
    if (g_br.gpu_proj_frame == render_frame) return;
    float cpu_n = g_br.near_z, cpu_f = g_br.far_z;
    float gn = 0.0f, gf = 0.0f;
    bool ok = fsr4_bridge_extract_gpu_proj_zf(mat16, kind, col_major, g_br.view_curr,
                                              g_br.depth_minus_one, g_br.depth_reversed, &gn, &gf);
    if (ok) {
        g_br.gpu_proj_frame = render_frame;
        bool changed = !g_br.gpu_proj_valid ||
                       fabsf(gn - g_br.near_z) > 1e-4f || fabsf(gf - g_br.far_z) > 1.0f;
        g_br.gpu_near_z = gn;
        g_br.gpu_far_z = gf;
        g_br.gpu_proj_valid = true;
        if (changed) {
            g_br.near_z = gn;
            g_br.far_z = gf;
            fsr4_bridge_build_proj(gn, gf, g_br.tan_y, g_br.aspect, false,
                                   g_br.depth_reversed, g_br.proj_curr);
            fsr4_bridge_mat4_mul_d(g_br.proj_curr, g_br.view_curr, g_br.vp_curr);
        }
        note_gpu_verified_near(gn, gf);
    }
    if (!g_br.vp_diag_done && settled_gameplay_now()) {
        g_br.vp_diag_done = true;
        LOG("[fsr4-vp-diag] slot=%d size=0x%llx off=+0x%x kind=%s layout=%s depth_minus_one=%d revZ=%d cpu_nf=(%.3f,%.0f) gpu_nf=(%.4f,%.0f) ok=%d\n",
            slot_idx, (unsigned long long)size_bytes, byte_off,
            kind == FSR4_JITTER_MATCH_PROJ ? "PROJ" : "VP", col_major ? "col" : "row",
            g_br.depth_minus_one ? 1 : 0, g_br.depth_reversed ? 1 : 0,
            cpu_n, cpu_f, gn, gf, ok ? 1 : 0);
        LOG("[fsr4-vp-diag] gpu_row2=(%.5f,%.5f,%.5f,%.5f) gpu_row3=(%.5f,%.5f,%.5f,%.5f) cpu_vp_z=(%.5f,%.5f,%.5f,%.5f)\n",
            col_major ? mat16[2] : mat16[8],  col_major ? mat16[6] : mat16[9],
            col_major ? mat16[10] : mat16[10], col_major ? mat16[14] : mat16[11],
            col_major ? mat16[3] : mat16[12], col_major ? mat16[7] : mat16[13],
            col_major ? mat16[11] : mat16[14], col_major ? mat16[15] : mat16[15],
            g_br.vp_curr[2], g_br.vp_curr[6], g_br.vp_curr[10], g_br.vp_curr[14]);
    }
}

bool fsr4_bridge_maybe_patch_gbuf_ubo(int slot_idx, const float *ubo_f, uint64_t size_bytes,
                                      uint64_t render_frame, bool allow_jitter,
                                      float *out_patched_16, uint32_t *out_byte_off) {
    if (!fsr4_bridge_is_enabled() || !ubo_f || size_bytes < 64 || slot_idx < 0 || slot_idx >= 5) return false;
    g_br.cur_jit_eval_frame = render_frame;
    lock_frame_cam_from_ring(render_frame);
    if (!g_br.has_curr_cam || !g_br.has_canonical_pass) return false;

    // Smooth gameplay FOV/zoom shifts (stables, bow aim, sprinting) MUST keep jitter active across frames!
    // Only true hard camera cuts (frames_since_hard_cut == 0) pause jitter for 1 single frame.
    bool do_jitter = allow_jitter &&
                     fsr4_bridge_should_jitter(fsr4_bridge_jitter_active(), settled_gameplay_now(),
                                               false, g_br.frames_since_hard_cut) &&
                     out_patched_16 && out_byte_off;
    bool need_gpu_z = (g_br.gpu_proj_frame != render_frame);
    if (!do_jitter && !need_gpu_z) return false;

    float jx_ndc = 0.0f, jy_ndc = 0.0f;
    if (do_jitter) {
        if (g_br.jitter_frame != render_frame) {
            g_br.jitter_frame = render_frame;
            g_br.jitter_phase = (g_br.jitter_phase + 1u) % 32u;
            fsr4_bridge_compute_jitter(g_br.jitter_phase, g_br.render_w, g_br.render_h, true,
                                       &g_br.jitter_px_x, &g_br.jitter_px_y,
                                       &g_br.jitter_ndc_x, &g_br.jitter_ndc_y);
            g_br.jitter_applied_this_frame = (g_br.render_w > 0 && g_br.render_h > 0);
        }
        if (!g_br.jitter_applied_this_frame) return false;
        jx_ndc = g_br.jitter_ndc_x;
        jy_ndc = g_br.jitter_ndc_y;
    }

    float tmp_patched[16];
    float *dst_patched = do_jitter ? out_patched_16 : tmp_patched;

    // 4-entry fast-path table: slot=0 sizes 0x100 and 0x200 stay cached side-by-side without thrashing.
    // IMPORTANT: NEVER clear h.valid on a single mismatch — unrelated actor UBOs share size=0x100/0x200
    // with the camera block and previously wiped the valid camera hint immediately after matching!
    bool any_hint_valid = false;
    bool slot_matches_any = false;
    const bool hints_fresh = (g_br.last_hint_match_frame != ~0ull &&
                              render_frame >= g_br.last_hint_match_frame &&
                              (render_frame - g_br.last_hint_match_frame) <= 8u);
    for (int i = 0; i < 4; i++) {
        auto &h = g_br.jitter_hints[i];
        if (!h.valid) continue;
        if (!hints_fresh && g_br.last_hint_match_frame != ~0ull &&
            render_frame > g_br.last_hint_match_frame &&
            (render_frame - g_br.last_hint_match_frame) > 16u) {
            h.valid = false;
            continue;
        }
        any_hint_valid = true;
        if (h.slot != slot_idx) continue;
        slot_matches_any = true;
        if (h.size == size_bytes && (uint64_t)h.off + 64u <= size_bytes) {
            int kind = FSR4_JITTER_MATCH_NONE;
            bool col_major = true;
            const float *m = ubo_f + (h.off / 4u);
            if (fsr4_bridge_match_and_jitter_mat4(m, g_br.proj_curr, g_br.vp_curr,
                                                  jx_ndc, jy_ndc, true, dst_patched, &kind, &col_major) ||
                (g_br.has_prev_cam &&
                 fsr4_bridge_match_and_jitter_mat4(m, g_br.proj_prev, g_br.vp_prev,
                                                   jx_ndc, jy_ndc, true, dst_patched, &kind, &col_major))) {
                h.last_hit = ++g_br.jitter_hint_clock;
                g_br.last_hint_match_frame = render_frame;
                g_br.last_jit_match_frame = render_frame;
                note_matched_gpu_matrix(slot_idx, h.off, size_bytes, m, kind, col_major, render_frame);
                if (!do_jitter) return false;
                *out_byte_off = h.off;
                return true;
            }
        }
    }
    // Once slot=0 (or any canonical slot) is known and fresh, skip unrelated slots (idx >= 1).
    if (any_hint_valid && hints_fresh && !slot_matches_any) return false;

    uint64_t nfloats = (size_bytes > 0x1000 ? 0x1000 : size_bytes) / 4;
    // Surgical numerical match ONLY (never blind heuristic patching!)
    for (uint64_t k = 0; k + 16 <= nfloats && k <= 256; k += 4) {
        int kind = FSR4_JITTER_MATCH_NONE;
        bool col_major = true;
        const float *m = ubo_f + k;
        if (fsr4_bridge_match_and_jitter_mat4(m, g_br.proj_curr, g_br.vp_curr,
                                              jx_ndc, jy_ndc,
                                              true /* BOTWRecompAndroid negative-height viewport: NDC +Y UP */,
                                              dst_patched, &kind, &col_major) ||
            (g_br.has_prev_cam &&
             fsr4_bridge_match_and_jitter_mat4(m, g_br.proj_prev, g_br.vp_prev,
                                               jx_ndc, jy_ndc, true, dst_patched, &kind, &col_major))) {
            uint32_t byte_off = (uint32_t)(k * 4);
            record_jitter_hint(slot_idx, byte_off, size_bytes);
            g_br.last_hint_match_frame = render_frame;
            g_br.last_jit_match_frame = render_frame;
            note_matched_gpu_matrix(slot_idx, byte_off, size_bytes, m, kind, col_major, render_frame);
            if (!g_br.jitter_diag_done && settled_gameplay_now() && g_br.jitter_diag_lines < 6) {
                LOG("[fsr4-jitter-diag] MATCH slot=%d size=0x%llx off=+0x%x kind=%s layout=%s\n",
                    slot_idx, (unsigned long long)size_bytes, byte_off,
                    kind == FSR4_JITTER_MATCH_PROJ ? "PROJ" : "VP", col_major ? "col" : "row");
                g_br.jitter_diag_lines++;
                g_br.jitter_diag_done = true;
            }
            if (!do_jitter) return false;
            *out_byte_off = byte_off;
            return true;
        }
    }

    // One-shot diagnostic on settled gameplay if no matrix in slot 0..4 matched
    if (!g_br.jitter_diag_done && settled_gameplay_now()) {
        if (g_br.jitter_diag_frame == ~0ull) g_br.jitter_diag_frame = render_frame;
        if (g_br.jitter_diag_frame == render_frame &&
            !(g_br.jitter_diag_seen_mask & (1u << slot_idx)) && g_br.jitter_diag_lines < 5) {
            g_br.jitter_diag_seen_mask |= (1u << slot_idx);
            LOG("[fsr4-jitter-diag] NO_MATCH slot=%d size=0x%llx (skipping patch; camera safe)\n",
                slot_idx, (unsigned long long)size_bytes);
            g_br.jitter_diag_lines++;
        } else if (g_br.jitter_diag_frame != render_frame) {
            g_br.jitter_diag_done = true;
        }
    }
    return false;
}

static void maybe_log_boot_info(void) {
    if (g_br.boot_log_lines >= 5 || !g_br.in_world_seen) return;
    if (g_br.boot_log_lines == 0) {
        LOG("[fsr4-bridge] enabled: color_fmt=%d color_res=%ux%u (alloc %ux%u) depth_fmt=%d depth_res=%ux%u\n",
            (int)g_br.color_fmt, g_br.render_w, g_br.render_h, g_br.alloc_w, g_br.alloc_h,
            (int)g_br.depth_fmt, g_br.depth_w, g_br.depth_h);
        LOG("[fsr4-bridge] drs_active=%d view_sync_mode=CPU_RING revZ=%d upside_down=0 jitter=%d mip_bias=%.2f\n",
            g_br.drs_active ? 1 : 0, g_br.depth_reversed ? 1 : 0,
            fsr4_bridge_jitter_active() ? 1 : 0, fsr4_bridge_active_mip_lod_bias());
        LOG("[fsr4-bridge] AHB_ext(VK_ANDROID_external_memory_android_hardware_buffer)=%s\n",
            g_br.ahb_ext_avail ? "available" : "unavailable");
        g_br.boot_log_lines = 3;
    }
    if (fsr4_bridge_bypass_fxaa() && !g_br.fxaa_warn_logged && g_br.boot_log_lines < 5) {
        LOG("[fsr4-bridge] note: runtime FXAA bypassed while jitter is active\n");
        g_br.fxaa_warn_logged = true;
        g_br.boot_log_lines++;
    }
}

static VkImageView get_view_2d(TexBackend *b, VkImageAspectFlags aspect) {
    static const VkComponentMapping id = {};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, aspect);
}

bool fsr4_bridge_on_scene_composite(VkCommandBuffer cb, NvnTexture *color_tex,
                                    TexBackend *color_b, uint32_t out_w, uint32_t out_h,
                                    TexBackend **out_override_img,
                                    VkImageView *out_override_view, float *out_sx, float *out_sy) {
    (void)out_w; (void)out_h;
    if (!fsr4_bridge_is_enabled() || !color_tex || !color_b || !color_b->image) return false;

    uint64_t sf = vk_scene_frame();
    if (sf == g_br.last_captured_frame) return false;
    g_br.last_captured_frame = sf;

    if (settled_gameplay_now() && g_br.has_canonical_pass) g_br.in_world_seen = true;
    if (g_br.pass_diag_frame != ~0ull && g_br.pass_frame > g_br.pass_diag_frame) g_br.pass_diag_done = true;

    TexBackend *depth_b = nullptr;
    if (g_br.depth_snap_valid && g_br.depth_snap_frame == g_br.pass_frame && g_br.depth_snap_img.image) {
        depth_b = &g_br.depth_snap_img;
    } else if (g_br.canonical_depth && g_br.canonical_depth->backend) {
        depth_b = (TexBackend *)g_br.canonical_depth->backend;
    }
    if (!depth_b || !depth_b->image || !(depth_b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return false;

    uint32_t rw = g_br.render_w ? g_br.render_w : color_b->width;
    uint32_t rh = g_br.render_h ? g_br.render_h : color_b->height;
    if (rw > color_b->width) rw = color_b->width;
    if (rh > color_b->height) rh = color_b->height;
    if (rw < 16u || rh < 16u) return false;

    g_br.color_fmt = color_b->format;
    g_br.depth_fmt = depth_b->format;
    g_br.alloc_w = color_b->width;
    g_br.alloc_h = color_b->height;
    g_br.depth_w = depth_b->width;
    g_br.depth_h = depth_b->height;
    g_br.drs_active = (rw + 1u < color_b->width || rh + 1u < color_b->height);

    lock_frame_cam_from_ring(sf);
    maybe_log_boot_info();

    bool in_menu = framepace_in_menu() || widescreen_is_map_active() || framepace_on_title();
    bool menu_resumed = g_br.prev_in_menu && !in_menu;
    g_br.prev_in_menu = in_menu;

    const char *cut_reason = "no_cam";
    bool do_reset = true;
    double curr_to_prev[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    double vp_delta = 0.0;
    if (g_br.has_curr_cam) {
        cut_reason = fsr4_bridge_detect_cut_reason(g_br.view_prev, g_br.view_curr,
                                                   g_br.prev_rw, g_br.prev_rh, rw, rh,
                                                   g_br.has_prev_cam, menu_resumed);
        do_reset = (strcmp(cut_reason, "none") != 0);
        if (do_reset) g_br.frames_since_hard_cut = 0u;
        else if (g_br.frames_since_hard_cut < 1000u) g_br.frames_since_hard_cut++;
        if (!do_reset) {
            if (fsr4_bridge_compose_curr_to_prev(g_br.view_prev, g_br.proj_prev,
                                                 g_br.view_curr, g_br.proj_curr, curr_to_prev)) {
                for (int i = 0; i < 16; i++) {
                    double want = (i % 5 == 0) ? 1.0 : 0.0;
                    double e = fabs(curr_to_prev[i] - want);
                    if (e > vp_delta) vp_delta = e;
                }
                if (vp_delta < 1e-4) {
                    memset(curr_to_prev, 0, sizeof curr_to_prev);
                    curr_to_prev[0] = curr_to_prev[5] = curr_to_prev[10] = curr_to_prev[15] = 1.0;
                }
            } else {
                do_reset = true;
                cut_reason = "inv_fail";
            }
        }
        if (g_br.in_world_seen && g_br.cam_diag_frames < 6) {
            double cx = -(g_br.view_curr[0]*g_br.view_curr[12] + g_br.view_curr[1]*g_br.view_curr[13] + g_br.view_curr[2]*g_br.view_curr[14]);
            double cy = -(g_br.view_curr[4]*g_br.view_curr[12] + g_br.view_curr[5]*g_br.view_curr[13] + g_br.view_curr[6]*g_br.view_curr[14]);
            double cz = -(g_br.view_curr[8]*g_br.view_curr[12] + g_br.view_curr[9]*g_br.view_curr[13] + g_br.view_curr[10]*g_br.view_curr[14]);
            LOG("[fsr4-cam-diag] guest_seq=%llu sync=CPU_RING gpu_z=%d pos=(%.2f,%.2f,%.2f) n=%.3f f=%.0f tanY=%.4f asp=%.4f revZ=%d dm1=%d vp_d=%.5f reset=%s\n",
                (unsigned long long)g_render_guest_seq.load(std::memory_order_relaxed),
                g_br.gpu_proj_valid ? 1 : 0,
                cx, cy, cz, g_br.near_z, g_br.far_z, g_br.tan_y, g_br.aspect,
                g_br.depth_reversed ? 1 : 0, g_br.depth_minus_one ? 1 : 0, vp_delta, cut_reason);
            g_br.cam_diag_frames++;
        }
        memcpy(g_br.view_prev, g_br.view_curr, sizeof g_br.view_prev);
        memcpy(g_br.proj_prev, g_br.proj_curr, sizeof g_br.proj_prev);
        memcpy(g_br.vp_prev, g_br.vp_curr, sizeof g_br.vp_prev);
        g_br.prev_rw = rw;
        g_br.prev_rh = rh;
        g_br.has_prev_cam = true;
    }

    if (!ensure_pipelines() || !ensure_images(rw, rh, cb)) return false;

    const int dbg_mode = custom_settings_get()->fsr4_debug_view;
    const int req_umode = custom_settings_get()->fsr4_upscaler_mode;
    // FSR 4.1.2 Lite (NPU) does NOT read reactive_img unless BOTW Hybrid Link-Shield 2x is active:
    // skip the 1274x900 prev_color_img copy and 14-tap 3x3 reactive color-box check when unused!
    const bool hybrid_wfg = (custom_settings_get()->winfg_mode == WINFG_MODE_HYBRID_LINK);
    const bool need_reactive_box = hybrid_wfg ||
                                   (dbg_mode > FSR4_DBG_OFF && dbg_mode < FSR4_DBG_COUNT) ||
                                   (req_umode == FSR4_UPSCALER_SGSR2) ||
                                   (req_umode == FSR4_UPSCALER_NPU && g_br.last_npu_fallback);
    bool pcol_ok = need_reactive_box ? ensure_prev_color(rw, rh, color_b->format, cb) : false;

    VkImageView depth_v = get_view_2d(depth_b, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView mv_v    = get_view_2d(&g_br.mv_img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView react_v = get_view_2d(&g_br.reactive_img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView ccol_v  = get_view_2d(color_b, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView pcol_v  = (pcol_ok && g_br.prev_color_valid && g_br.prev_color_img.image)
                              ? get_view_2d(&g_br.prev_color_img, VK_IMAGE_ASPECT_COLOR_BIT)
                              : ccol_v;
    if (!depth_v || !mv_v || !react_v || !ccol_v || !pcol_v) return false;

    const uint32_t ps = g_prof.slot;
    const uint32_t qbase = ps * PROF_Q_PER_SLOT;
    const bool prof_on = g_prof.enabled && g_prof.slot_q0_valid[ps];
    uint32_t pmask = 0u;
    if (prof_on) {
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_prof.qp, qbase + PQ_BOTW_E);
        pmask |= (1u << 0);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_prof.qp, qbase + PQ_BR_S);
    }

    uint64_t t_br0_us = bridge_now_us();
    bool has_prev_col = need_reactive_box && pcol_ok && g_br.prev_color_valid && !do_reset;
    {
        VkImageMemoryBarrier bs[3] = {};
        uint32_t nb = 0;
        VkPipelineStageFlags src_stages = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        bs[nb].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bs[nb].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        bs[nb].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        bs[nb].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        bs[nb].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        bs[nb].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bs[nb].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bs[nb].image = depth_b->image;
        bs[nb].subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        nb++;
        if (need_reactive_box) {
            src_stages |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            bs[nb] = bs[0];
            bs[nb].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            bs[nb].image = color_b->image;
            bs[nb].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            nb++;
            if (pcol_ok && has_prev_col) {
                bs[nb] = bs[0];
                bs[nb].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
                bs[nb].image = g_br.prev_color_img.image;
                bs[nb].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                nb++;
            }
        }
        vkCmdPipelineBarrier(cb, src_stages,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, nb, bs);
    }

    BridgeUboData ubo = {};
    for (int i = 0; i < 16; i++) ubo.curr_to_prev[i] = (float)curr_to_prev[i];
    ubo.render_size[0] = (float)rw;
    ubo.render_size[1] = (float)rh;
    ubo.depth_alloc_size[0] = (float)depth_b->width;
    ubo.depth_alloc_size[1] = (float)depth_b->height;
    ubo.uv_scale[0] = (float)depth_b->width / fmaxf((float)color_b->width, 1.0f);
    ubo.uv_scale[1] = (float)depth_b->height / fmaxf((float)color_b->height, 1.0f);
    ubo.inv_render_size[0] = 1.0f / (float)rw;
    ubo.inv_render_size[1] = 1.0f / (float)rh;
    ubo.color_alloc_size[0] = (float)color_b->width;
    ubo.color_alloc_size[1] = (float)color_b->height;
    ubo.near_z = g_br.near_z;
    ubo.far_z = g_br.far_z;
    ubo.flags = (do_reset ? 1u : 0u) | (g_br.depth_reversed ? 2u : 0u) | 8u |
                (has_prev_col ? 16u : 0u) | (!need_reactive_box ? 32u : 0u);  // bit3: ndc_y_up, bit4: has_prev_color, bit5: skip_reactive

    VkSpan us = vk_transient_copy(&ubo, sizeof ubo, 256);
    VkDescriptorSet mv_ds = vk_alloc_set(g_br.mv_dsl);
    VkDescriptorImageInfo ii_d = {vk_default_sampler(false), depth_v, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ii_m = {VK_NULL_HANDLE, mv_v, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ii_r = {VK_NULL_HANDLE, react_v, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ii_cc = {vk_default_sampler(false), ccol_v, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ii_pc = {vk_default_sampler(true), pcol_v, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo bi_u = {us.buf, us.off, sizeof ubo};
    VkWriteDescriptorSet ws[6] = {};
    ws[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mv_ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_d, nullptr, nullptr};
    ws[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mv_ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_m, nullptr, nullptr};
    ws[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mv_ds, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_r, nullptr, nullptr};
    ws[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mv_ds, 3, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bi_u, nullptr};
    ws[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mv_ds, 4, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_cc, nullptr, nullptr};
    ws[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mv_ds, 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_pc, nullptr, nullptr};
    vkUpdateDescriptorSets(g_vk.dev, 6, ws, 0, nullptr);

    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_br.mv_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_br.mv_pl, 0, 1, &mv_ds, 0, nullptr);
    vkCmdDispatch(cb, (rw + 7u) / 8u, (rh + 7u) / 8u, 1u);

    // Snapshot active pre-HUD RS_SCENE color into prev_color_img for next frame's 3x3 color-box reactive check
    // (only when SGSR 2 or debug view needs reactive_img; skipped on FSR 4 NPU!).
    if (need_reactive_box && pcol_ok) {
        br_img_bar(cb, g_br.prev_color_img.image, VK_IMAGE_ASPECT_COLOR_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy creg = {};
        creg.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        creg.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        creg.extent = {rw, rh, 1};
        vkCmdCopyImage(cb, color_b->image, VK_IMAGE_LAYOUT_GENERAL,
                       g_br.prev_color_img.image, VK_IMAGE_LAYOUT_GENERAL, 1, &creg);
        g_br.prev_color_valid = true;
    }
    if (prof_on) {
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_prof.qp, qbase + PQ_BR_E);
        pmask |= (1u << 1);
    }

    // Ping-pong depth_hist[0..1] snapshot (~0.05 ms) so Win-FG Hybrid Link-Shield always sees exact curr & prev depth
    if (hybrid_wfg) {
        if (ensure_depth_hist(depth_b->width, depth_b->height, depth_b->format, depth_b->aspect, cb)) {
            uint32_t next_idx = g_br.depth_hist_idx ^ 1u;
            br_img_bar(cb, g_br.depth_hist[next_idx].image, VK_IMAGE_ASPECT_DEPTH_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkImageCopy dreg = {};
            dreg.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
            dreg.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
            dreg.extent = {depth_b->width, depth_b->height, 1};
            vkCmdCopyImage(cb, depth_b->image, VK_IMAGE_LAYOUT_GENERAL,
                           g_br.depth_hist[next_idx].image, VK_IMAGE_LAYOUT_GENERAL, 1, &dreg);
            br_img_bar(cb, g_br.depth_hist[next_idx].image, VK_IMAGE_ASPECT_DEPTH_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            if (g_br.depth_hist_ready) {
                g_br.winfg_inputs_valid = true;
            }
            g_br.depth_hist_idx = next_idx;
            g_br.depth_hist_ready = true;
        }
    } else {
        g_br.winfg_inputs_valid = false;
    }

    g_br.out_is_readonly = false;
    g_br.last_used_npu = false;
    if (dbg_mode <= FSR4_DBG_OFF || dbg_mode >= FSR4_DBG_COUNT) {
        int umode = req_umode;
        bool npu_fell_back = false;
        if (umode == FSR4_UPSCALER_NPU) {
            bool in_bypassed = false, used_npu = false, cas_ran = false;
            uint32_t htp_us = 0, wait_us = 0, disp_cpu_us = 0;
            int gear = 0;
            const char *pwr = "balanced";

            Fsr4NpuFrameParams np = {};
            np.cb = cb;
            np.color_img = color_b;
            np.depth_img = depth_b;
            np.mv_img = &g_br.mv_img;
            np.render_w = rw;
            np.render_h = rh;
            np.jitter_x = g_br.jitter_applied_this_frame ? g_br.jitter_px_x : 0.0f;
            np.jitter_y = g_br.jitter_applied_this_frame ? g_br.jitter_px_y : 0.0f;
            np.near_z = g_br.near_z;
            np.far_z = g_br.far_z;
            np.fov_y_rad = 2.0f * atanf(fmaxf(g_br.tan_y, 0.1f));
            np.depth_reversed = g_br.depth_reversed;
            np.reset = do_reset;
            np.sharpness = fsr4_bridge_sharpness_value(custom_settings_get()->fsr4_sharpness);
            np.frame_seq = sf;
            if (prof_on) {
                np.prof_qp = g_prof.qp;
                np.prof_q_in_s   = qbase + PQ_IN_S;
                np.prof_q_in_e   = qbase + PQ_IN_E;
                np.prof_q_pre_s  = qbase + PQ_PRE_S;
                np.prof_q_pre_e  = qbase + PQ_PRE_E;
                np.prof_q_post_s = qbase + PQ_POST_S;
                np.prof_q_post_e = qbase + PQ_POST_E;
                np.prof_q_cas_s  = qbase + PQ_CAS_S;
                np.prof_q_cas_e  = qbase + PQ_CAS_E;
            }
            np.out_in_bypassed = &in_bypassed;
            np.out_used_npu    = &used_npu;
            np.out_cas_ran     = &cas_ran;
            np.out_htp_us      = &htp_us;
            np.out_wait_us     = &wait_us;
            np.out_disp_cpu_us = &disp_cpu_us;
            np.out_gear        = &gear;
            np.out_power_mode  = &pwr;

            TexBackend *n_tex = nullptr;
            VkImageView n_view = VK_NULL_HANDLE;
            uint32_t nw = 0, nh = 0;
            if (fsr4npu_runner_dispatch(&np, &n_tex, &n_view, &nw, &nh) && n_tex && n_view && nw && nh) {
                g_br.out_is_readonly = true;
                g_br.last_used_npu = used_npu;
                g_br.last_npu_fallback = false;
                g_br.last_upscaled_w = nw;
                g_br.last_upscaled_h = nh;
                g_br.last_output_w = g_vk.sc_extent.width ? g_vk.sc_extent.width : out_w;
                g_br.last_output_h = g_vk.sc_extent.height ? g_vk.sc_extent.height : out_h;
                if (htp_us > 0u) g_br.last_htp_ms = g_br.last_htp_ms > 0.0f ? (g_br.last_htp_ms * 0.85f + (htp_us * 1e-3f) * 0.15f) : (htp_us * 1e-3f);
                if (out_override_img) *out_override_img = n_tex;
                if (out_override_view) *out_override_view = n_view;
                fsr4_bridge_compute_override_scale(nw, nh, color_tex->width, color_tex->height, out_sx, out_sy);
                int pmode = used_npu ? PM_FSR4_NPU : PM_FSR4_GPU;
                if (prof_on) {
                    if (!in_bypassed) pmask |= (1u << 2);
                    pmask |= (1u << 3) | (1u << 4);
                    if (cas_ran) pmask |= (1u << 6);
                    g_prof.slot_has_comp[ps] = true;
                    g_prof.slot_mask[ps] = pmask;
                    g_prof.slot_mode[ps] = pmode;
                    g_prof.slot_q0_valid[ps] = false;
                }
                uint32_t br_cpu_us = (uint32_t)(bridge_now_us() - t_br0_us);
                prof_record_and_maybe_log(pmode, htp_us, wait_us, disp_cpu_us, br_cpu_us, false, gear, pwr);
                return true;
            }
            // Safe fallback to SGSR 2 (GPU) if FSR 4.1.2 Lite NPU is unavailable or warming up
            g_br.last_npu_fallback = true;
            npu_fell_back = true;
            umode = FSR4_UPSCALER_SGSR2;
        } else {
            fsr4npu_runner_set_idle(true);
        }
        if (umode == FSR4_UPSCALER_SGSR2) {
            uint32_t win_w = out_w ? out_w : (g_vk.sc_extent.width ? g_vk.sc_extent.width : rw);
            uint32_t win_h = out_h ? out_h : (g_vk.sc_extent.height ? g_vk.sc_extent.height : rh);
            uint32_t tw = win_w, th = win_h;
            int smode = custom_settings_get()->fsr4_target_scale;
            if (smode == FSR4_SCALE_15X || smode == FSR4_SCALE_20X) {
                float mul = (smode == FSR4_SCALE_20X) ? 2.0f : 1.5f;
                // Clamp against the actual display swapchain (e.g. 3000x2120), NOT RS_OUT (1528x1080),
                // so SGSR 2 (2.0x Sharp) delivers true 2548x1800 even when Output resolution = Auto!
                uint32_t max_w = (g_vk.sc_extent.width > win_w) ? g_vk.sc_extent.width : win_w;
                uint32_t max_h = (g_vk.sc_extent.height > win_h) ? g_vk.sc_extent.height : win_h;
                tw = ((uint32_t)lroundf((float)rw * mul) + 1u) & ~1u;
                th = ((uint32_t)lroundf((float)rh * mul) + 1u) & ~1u;
                // Clamp proportionally to display dimensions so aspect ratio stays exact (7:5, 16:9, 21:9)
                if (tw > max_w || th > max_h) {
                    float fit = fminf((float)max_w / fmaxf((float)tw, 1.0f), (float)max_h / fmaxf((float)th, 1.0f));
                    tw = ((uint32_t)floorf((float)tw * fit) + 0u) & ~1u;
                    th = ((uint32_t)floorf((float)th * fit) + 0u) & ~1u;
                }
            }
            if (tw < rw) tw = rw;
            if (th < rh) th = rh;
            if (tw > 3840u) { float f = 3840.0f / (float)tw; tw = 3840u; th = ((uint32_t)lroundf((float)th * f)) & ~1u; }
            if (th > 2160u) { float f = 2160.0f / (float)th; th = 2160u; tw = ((uint32_t)lroundf((float)tw * f)) & ~1u; }
            if (tw < 16u) tw = rw;
            if (th < 16u) th = rh;

            {
                VkImageMemoryBarrier mvs[2] = {};
                mvs[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                mvs[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                mvs[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                mvs[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                mvs[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
                mvs[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                mvs[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                mvs[0].image = g_br.mv_img.image;
                mvs[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                mvs[1] = mvs[0];
                mvs[1].image = g_br.reactive_img.image;
                vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2, mvs);
            }
            Sgsr2FrameParams sp = {};
            sp.cb = cb;
            sp.color_img = color_b;
            sp.depth_img = depth_b;
            sp.mv_img = &g_br.mv_img;
            sp.reactive_img = &g_br.reactive_img;
            sp.render_w = rw;
            sp.render_h = rh;
            sp.out_w = tw;
            sp.out_h = th;
            sp.jitter_x = g_br.jitter_applied_this_frame ? g_br.jitter_px_x : 0.0f;
            sp.jitter_y = g_br.jitter_applied_this_frame ? g_br.jitter_px_y : 0.0f;
            sp.fov_x_rad = 2.0f * atanf(fmaxf(g_br.tan_y * g_br.aspect, 0.25f));
            sp.depth_reversed = g_br.depth_reversed;
            sp.reset = do_reset;

            TexBackend *s2_tex = nullptr;
            VkImageView s2_view = VK_NULL_HANDLE;
            uint64_t t_s2_0 = bridge_now_us();
            if (prof_on) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_prof.qp, qbase + PQ_S2_S);
            bool s2_ok = sgsr2_pass_dispatch(&sp, &s2_tex, &s2_view) && s2_tex && s2_view;
            if (prof_on && s2_ok) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_prof.qp, qbase + PQ_S2_E);
            uint32_t s2_cpu_us = (uint32_t)(bridge_now_us() - t_s2_0);
            if (s2_ok) {
                g_br.out_is_readonly = true;
                g_br.last_upscaled_w = tw;
                g_br.last_upscaled_h = th;
                g_br.last_output_w = g_vk.sc_extent.width ? g_vk.sc_extent.width : out_w;
                g_br.last_output_h = g_vk.sc_extent.height ? g_vk.sc_extent.height : out_h;
                if (out_override_img) *out_override_img = s2_tex;
                if (out_override_view) *out_override_view = s2_view;
                fsr4_bridge_compute_override_scale(tw, th, color_tex->width, color_tex->height, out_sx, out_sy);
                if (prof_on) {
                    pmask |= (1u << 5);
                    g_prof.slot_has_comp[ps] = true;
                    g_prof.slot_mask[ps] = pmask;
                    g_prof.slot_mode[ps] = PM_SGSR2;
                    g_prof.slot_q0_valid[ps] = false;
                }
                uint32_t br_cpu_us = (uint32_t)(bridge_now_us() - t_br0_us);
                prof_record_and_maybe_log(PM_SGSR2, 0u, 0u, s2_cpu_us, br_cpu_us, npu_fell_back, 0, "off");
                return true;
            }
        }
        return false;
    }

    {
        VkImageMemoryBarrier mvs[2] = {};
        mvs[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        mvs[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mvs[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        mvs[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        mvs[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        mvs[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        mvs[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        mvs[0].image = g_br.mv_img.image;
        mvs[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        mvs[1] = mvs[0];
        mvs[1].image = g_br.reactive_img.image;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2, mvs);
    }
    VkImageView col_v = get_view_2d(color_b, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView out_v = get_view_2d(&g_br.debug_img, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!col_v || !out_v) return false;

    DebugUboData dubo = {};
    dubo.render_size[0] = (float)rw;
    dubo.render_size[1] = (float)rh;
    dubo.color_alloc_size[0] = (float)color_b->width;
    dubo.color_alloc_size[1] = (float)color_b->height;
    dubo.depth_alloc_size[0] = (float)depth_b->width;
    dubo.depth_alloc_size[1] = (float)depth_b->height;
    dubo.jitter_px[0] = g_br.jitter_applied_this_frame ? g_br.jitter_px_x : 0.0f;
    dubo.jitter_px[1] = g_br.jitter_applied_this_frame ? g_br.jitter_px_y : 0.0f;
    dubo.near_z = g_br.near_z;
    dubo.far_z = g_br.far_z;
    dubo.mode = (uint32_t)dbg_mode;
    dubo.flags = (g_br.depth_reversed ? 1u : 0u) | (do_reset ? 4u : 0u);

    VkSpan dus = vk_transient_copy(&dubo, sizeof dubo, 256);
    VkDescriptorSet dbg_ds = vk_alloc_set(g_br.dbg_dsl);
    VkDescriptorImageInfo di_c = {vk_default_sampler(false), col_v, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo di_d = {vk_default_sampler(false), depth_v, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo di_m = {vk_default_sampler(false), mv_v, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo di_r = {vk_default_sampler(false), react_v, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo di_o = {VK_NULL_HANDLE, out_v, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo db_u = {dus.buf, dus.off, sizeof dubo};
    VkWriteDescriptorSet dws[6] = {};
    dws[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dbg_ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di_c, nullptr, nullptr};
    dws[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dbg_ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di_d, nullptr, nullptr};
    dws[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dbg_ds, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di_m, nullptr, nullptr};
    dws[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dbg_ds, 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di_r, nullptr, nullptr};
    dws[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dbg_ds, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di_o, nullptr, nullptr};
    dws[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dbg_ds, 5, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &db_u, nullptr};
    vkUpdateDescriptorSets(g_vk.dev, 6, dws, 0, nullptr);

    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_br.dbg_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_br.dbg_pl, 0, 1, &dbg_ds, 0, nullptr);
    vkCmdDispatch(cb, (rw + 7u) / 8u, (rh + 7u) / 8u, 1u);
    br_img_bar(cb, g_br.debug_img.image, VK_IMAGE_ASPECT_COLOR_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
               VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    if (out_override_img) *out_override_img = &g_br.debug_img;
    if (out_override_view) *out_override_view = out_v;
    if (out_sx) *out_sx = (float)rw / fmaxf((float)color_tex->width, 1.0f);
    if (out_sy) *out_sy = (float)rh / fmaxf((float)color_tex->height, 1.0f);
    return true;
}
