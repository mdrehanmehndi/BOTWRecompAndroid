// Phase 1 FSR 4 Bridge: Pre-HUD Full-Res Color/Depth Capture, Frame-Locked Camera Sync,
// Shadow-Safe 32-Phase Halton (2,3) Jitter, Camera-Reconstructed Motion Vectors (R16G16_SFLOAT),
// Reactive/Disocclusion Mask (R8_UNORM), Live Debug Views, and Safe 3D-only mipLodBias.
//
// Zero overhead when fsr4_bridge_enable == false (all settings default OFF on shell-test).
#include <atomic>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FSR4_BRIDGE_VULKAN 1

extern "C" {
#include "custom_settings.h"
#include "hle.h"
#include "rt.h"
#include "vulkan/shaders.h"
#include "vulkan/vk.h"
#include "fsr4_bridge.h"

extern uint64_t vk_scene_frame(void);
extern uint64_t renderer_present_count(void);
extern void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
extern void renderer_get_scene_scale(float *sx, float *sy);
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
    // 32-phase Halton (2, 3) strictly inside [-0.5, +0.5] px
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
    // sead::Matrix34f row-major -> column-major 4x4
    out[0] = v34[0];  out[4] = v34[1];  out[8]  = v34[2];  out[12] = v34[3];
    out[1] = v34[4];  out[5] = v34[5];  out[9]  = v34[6];  out[13] = v34[7];
    out[2] = v34[8];  out[6] = v34[9];  out[10] = v34[10]; out[14] = v34[11];
    out[3] = 0.0;     out[7] = 0.0;     out[11] = 0.0;     out[15] = 1.0;
}

void fsr4_bridge_build_proj_revz(float near_z, float far_z, float tan_half_y, float aspect,
                                 bool flip_y, double out[16]) {
    memset(out, 0, 16 * sizeof(double));
    double n = (near_z > 1e-4f) ? (double)near_z : 0.1;
    double f = (far_z > n + 1.0) ? (double)far_z : 25000.0;
    double ty = (tan_half_y > 1e-3f) ? (double)tan_half_y : 0.4663;
    double a = (aspect > 0.2f) ? (double)aspect : (16.0 / 9.0);
    double fy = 1.0 / ty;
    double fx = fy / a;
    out[0]  = fx;
    out[5]  = flip_y ? -fy : fy;
    out[10] = n / (f - n);           // reversed-Z [1..0]
    out[11] = -1.0;
    out[14] = (f * n) / (f - n);
}

bool fsr4_bridge_detect_cut(const double view_prev[16], const double view_curr[16],
                            uint32_t prev_rw, uint32_t prev_rh, uint32_t rw, uint32_t rh,
                            bool had_prev, bool menu_resumed) {
    if (!had_prev || menu_resumed) return true;
    if (prev_rw == 0u || prev_rh == 0u || rw == 0u || rh == 0u) return true;
    // Aspect jump > 5% or sudden DRS jump > 35%
    float prev_a = (float)prev_rw / (float)prev_rh;
    float curr_a = (float)rw / (float)rh;
    if (fabsf(curr_a - prev_a) / fmaxf(prev_a, 1e-3f) > 0.05f) return true;
    float rx = fabsf((float)rw - (float)prev_rw) / fmaxf((float)prev_rw, 1.0f);
    float ry = fabsf((float)rh - (float)prev_rh) / fmaxf((float)prev_rh, 1.0f);
    if (rx > 0.35f || ry > 0.35f) return true;

    // Camera translation & forward-angle deltas from world-space camera basis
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
    if (!isfinite(dist2) || dist2 > 25.0 * 25.0) return true;  // >25m teleport / cut

    // Forward vector is row 2 negated: -(view[2], view[6], view[10])
    double dot_fwd = view_prev[2] * view_curr[2] + view_prev[6] * view_curr[6] + view_prev[10] * view_curr[10];
    if (!isfinite(dot_fwd) || dot_fwd < 0.81915) return true;  // >35 deg single-frame snap
    return false;
}

void fsr4_bridge_reproject_uv(const double curr_to_prev[16], float curr_uv_x, float curr_uv_y,
                              float depth_z, uint32_t render_w, uint32_t render_h,
                              float *out_mv_px_x, float *out_mv_px_y) {
    double nx = (double)curr_uv_x * 2.0 - 1.0;
    double ny = (double)curr_uv_y * 2.0 - 1.0;
    double nz = (double)depth_z;
    double cx = curr_to_prev[0] * nx + curr_to_prev[4] * ny + curr_to_prev[8]  * nz + curr_to_prev[12];
    double cy = curr_to_prev[1] * nx + curr_to_prev[5] * ny + curr_to_prev[9]  * nz + curr_to_prev[13];
    double cw = curr_to_prev[3] * nx + curr_to_prev[7] * ny + curr_to_prev[11] * nz + curr_to_prev[15];
    if (!isfinite(cw) || fabs(cw) <= 1e-6) {
        if (out_mv_px_x) *out_mv_px_x = 0.0f;
        if (out_mv_px_y) *out_mv_px_y = 0.0f;
        return;
    }
    double puvx = (cx / cw) * 0.5 + 0.5;
    double puvy = (cy / cw) * 0.5 + 0.5;
    double vx = puvx - (double)curr_uv_x;
    double vy = puvy - (double)curr_uv_y;
    if (!isfinite(vx) || !isfinite(vy) || fabs(vx) > 4.0 || fabs(vy) > 4.0) {
        vx = vy = 0.0;
    }
    if (out_mv_px_x) *out_mv_px_x = (float)(vx * (double)render_w);
    if (out_mv_px_y) *out_mv_px_y = (float)(vy * (double)render_h);
}

// ============================================================================
// Runtime Settings Queries (cheap, zero-overhead when OFF)
// ============================================================================

bool fsr4_bridge_is_enabled(void) {
    return custom_settings_get()->fsr4_bridge_enable;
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
// Tagged CPU -> Render-Thread Camera Ring Buffer
// ============================================================================

enum { FSR4_CAM_RING = 16 };
struct CamRingEntry {
    uint64_t scene_frame;
    bool     has_view;
    bool     has_proj;
    float    view34[12];
    float    near_z, far_z, tan_half_y, aspect;
};

static pthread_mutex_t g_ring_mu = PTHREAD_MUTEX_INITIALIZER;
static CamRingEntry g_cam_ring[FSR4_CAM_RING];
static uint32_t g_cam_ring_head = 0;

void fsr4_bridge_push_cpu_view(uint64_t scene_frame, const float view_3x4[12]) {
    if (!fsr4_bridge_is_enabled() || !view_3x4) return;
    for (int i = 0; i < 12; i++) if (!isfinite(view_3x4[i])) return;
    pthread_mutex_lock(&g_ring_mu);
    CamRingEntry *e = nullptr;
    for (int i = 0; i < FSR4_CAM_RING; i++) {
        if (g_cam_ring[i].scene_frame == scene_frame && (g_cam_ring[i].has_view || g_cam_ring[i].has_proj)) {
            e = &g_cam_ring[i];
            break;
        }
    }
    if (!e) {
        e = &g_cam_ring[g_cam_ring_head++ % FSR4_CAM_RING];
        memset(e, 0, sizeof *e);
        e->scene_frame = scene_frame;
    }
    memcpy(e->view34, view_3x4, sizeof e->view34);
    e->has_view = true;
    pthread_mutex_unlock(&g_ring_mu);
}

void fsr4_bridge_push_cpu_proj(uint64_t scene_frame, float near_z, float far_z,
                               float tan_half_y, float aspect) {
    if (!fsr4_bridge_is_enabled()) return;
    if (!isfinite(near_z) || !isfinite(far_z) || !isfinite(tan_half_y) || !isfinite(aspect)) return;
    if (far_z <= 100.0f || tan_half_y <= 0.01f || aspect <= 0.2f) return;
    pthread_mutex_lock(&g_ring_mu);
    CamRingEntry *e = nullptr;
    for (int i = 0; i < FSR4_CAM_RING; i++) {
        if (g_cam_ring[i].scene_frame == scene_frame && (g_cam_ring[i].has_view || g_cam_ring[i].has_proj)) {
            e = &g_cam_ring[i];
            break;
        }
    }
    if (!e) {
        e = &g_cam_ring[g_cam_ring_head++ % FSR4_CAM_RING];
        memset(e, 0, sizeof *e);
        e->scene_frame = scene_frame;
    }
    e->near_z = near_z;
    e->far_z = far_z;
    e->tan_half_y = tan_half_y;
    e->aspect = aspect;
    e->has_proj = true;
    pthread_mutex_unlock(&g_ring_mu);
}

static bool ring_lookup_view(uint64_t scene_frame, float out_v34[12], bool *out_exact) {
    bool found = false;
    bool exact = false;
    uint64_t best_sf = 0;
    pthread_mutex_lock(&g_ring_mu);
    for (int i = 0; i < FSR4_CAM_RING; i++) {
        const CamRingEntry *e = &g_cam_ring[i];
        if (!e->has_view) continue;
        if (e->scene_frame == scene_frame) {
            memcpy(out_v34, e->view34, 12 * sizeof(float));
            found = true;
            exact = true;
            break;
        }
        if (e->scene_frame <= scene_frame && e->scene_frame >= best_sf) {
            best_sf = e->scene_frame;
            memcpy(out_v34, e->view34, 12 * sizeof(float));
            found = true;
        }
    }
    pthread_mutex_unlock(&g_ring_mu);
    if (out_exact) *out_exact = exact;
    return found;
}

static bool ring_lookup_proj(uint64_t scene_frame, float *near_z, float *far_z,
                             float *tan_half_y, float *aspect) {
    bool found = false;
    uint64_t best_sf = 0;
    pthread_mutex_lock(&g_ring_mu);
    for (int i = 0; i < FSR4_CAM_RING; i++) {
        const CamRingEntry *e = &g_cam_ring[i];
        if (!e->has_proj) continue;
        if (e->scene_frame == scene_frame) {
            *near_z = e->near_z; *far_z = e->far_z;
            *tan_half_y = e->tan_half_y; *aspect = e->aspect;
            found = true;
            break;
        }
        if (e->scene_frame <= scene_frame && e->scene_frame >= best_sf) {
            best_sf = e->scene_frame;
            *near_z = e->near_z; *far_z = e->far_z;
            *tan_half_y = e->tan_half_y; *aspect = e->aspect;
            found = true;
        }
    }
    pthread_mutex_unlock(&g_ring_mu);
    return found;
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
    float nearZ;
    float farZ;
    uint  flags;
    uint  pad0;
} p;

float sampleRawDepth(ivec2 px, ivec2 maxPx) {
    return texelFetch(uDepth, clamp(px, ivec2(0), maxPx), 0).r;
}

float linearizeDepth(float rawZ) {
    float n = max(p.nearZ, 0.01);
    float f = max(p.farZ, n + 1.0);
    if ((p.flags & 2u) != 0u) {
        return (n * f) / max(n + rawZ * (f - n), 1e-6);
    }
    return (n * f) / max(f - rawZ * (f - n), 1e-6);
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
        dPx.y = clamp(int(p.depthAllocSize.y) - 1 - dPx.y, 0, dMax.y);
    }

    float rawD = sampleRawDepth(dPx, dMax);
    bool revZ = (p.flags & 2u) != 0u;
    bool isSky = revZ ? (rawD <= 1e-6) : (rawD >= 1.0 - 1e-6);

    float linC = linearizeDepth(rawD);
    float dL = linearizeDepth(sampleRawDepth(dPx - ivec2(1, 0), dMax));
    float dR = linearizeDepth(sampleRawDepth(dPx + ivec2(1, 0), dMax));
    float dU = linearizeDepth(sampleRawDepth(dPx - ivec2(0, 1), dMax));
    float dD = linearizeDepth(sampleRawDepth(dPx + ivec2(0, 1), dMax));
    float maxDiff = max(max(abs(dL - linC), abs(dR - linC)), max(abs(dU - linC), abs(dD - linC)));
    float relGrad = maxDiff / max(linC, 0.25);
    float reactive = isSky ? 0.75 : clamp(smoothstep(0.03, 0.16, relGrad), 0.0, 1.0);

    vec2 mvPx = vec2(0.0);
    if ((p.flags & 1u) == 0u) {
        vec2 currUv = (vec2(gid) + 0.5) * p.invRenderSize;
        vec2 ndcXY = currUv * 2.0 - 1.0;
        float reprojZ = isSky ? (revZ ? 1e-5 : (1.0 - 1e-5)) : rawD;
        vec4 prevClip = p.currToPrev * vec4(ndcXY, reprojZ, 1.0);
        if (abs(prevClip.w) > 1e-6) {
            vec2 prevUv = (prevClip.xy / prevClip.w) * 0.5 + 0.5;
            vec2 velUv = prevUv - currUv;
            if (!any(isnan(velUv)) && !any(isinf(velUv)) && all(lessThan(abs(velUv), vec2(4.0)))) {
                mvPx = velUv * p.renderSize;
            }
        }
    }

    imageStore(uMotionOut, gid, vec4(mvPx, 0.0, 0.0));
    imageStore(uReactiveOut, gid, vec4(reactive, 0.0, 0.0, 0.0));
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
    float n = max(dp.nearZ, 0.01);
    float f = max(dp.farZ, n + 1.0);
    if ((dp.flags & 1u) != 0u) {
        return (n * f) / max(n + rawZ * (f - n), 1e-6);
    }
    return (n * f) / max(f - rawZ * (f - n), 1e-6);
}

void main() {
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    int rw = int(dp.renderSize.x);
    int rh = int(dp.renderSize.y);
    if (gid.x >= rw || gid.y >= rh) return;

    vec3 outCol = vec3(0.0);
    if (dp.mode == 1u) {
        // Motion Vectors: static camera = pure black; +X pan right = red; -X pan left = green; |Y| = blue
        vec2 mv = texelFetch(uMotion, gid, 0).xy;
        if ((dp.flags & 4u) != 0u) {
            outCol = vec3(0.0, 0.0, 0.0);
        } else if (length(mv) >= 0.02) {
            float gain = 1.0 / 16.0;
            outCol.r = clamp(max(mv.x, 0.0) * gain, 0.0, 1.0);
            outCol.g = clamp(max(-mv.x, 0.0) * gain, 0.0, 1.0);
            outCol.b = clamp(abs(mv.y) * gain, 0.0, 1.0);
        }
    } else if (dp.mode == 2u) {
        // Linearized full-res reversed-Z depth
        ivec2 dMax = max(ivec2(dp.depthAllocSize) - ivec2(1), ivec2(0));
        ivec2 dPx = clamp(gid, ivec2(0), dMax);
        float rawD = texelFetch(uDepth, dPx, 0).r;
        float lin = linearizeDepth(rawD);
        float v = clamp(log2(max(lin, 0.0) + 1.0) / 10.0, 0.0, 1.0);
        outCol = vec3(v);
    } else if (dp.mode == 3u) {
        // Reactive / disocclusion mask
        float m = texelFetch(uReactive, gid, 0).r;
        outCol = vec3(m);
    } else if (dp.mode == 4u) {
        // Jitter Delta overlay: dimmed scene + magnified Halton (2,3) crosshair indicator
        ivec2 cMax = max(ivec2(dp.colorAllocSize) - ivec2(1), ivec2(0));
        vec3 base = texelFetch(uColor, clamp(gid, ivec2(0), cMax), 0).rgb * 0.65;
        vec2 jNorm = clamp(dp.jitterPx * 2.0, vec2(-1.0), vec2(1.0));
        outCol = base + vec3(max(jNorm.x, 0.0), max(jNorm.y, 0.0), max(-jNorm.x, 0.0)) * 0.12;
        int box = 96;
        ivec2 origin = ivec2(24, rh - 24 - box);
        ivec2 loc = gid - origin;
        if (loc.x >= 0 && loc.x < box && loc.y >= 0 && loc.y < box) {
            outCol = vec3(0.05, 0.07, 0.10);
            if (loc.x == 0 || loc.y == 0 || loc.x == box - 1 || loc.y == box - 1) outCol = vec3(0.9);
            if (abs(loc.x - box / 2) <= 0 || abs(loc.y - box / 2) <= 0) outCol = vec3(0.35);
            ivec2 dotPos = ivec2(box / 2) + ivec2(jNorm * float(box / 2 - 8));
            if (length(vec2(loc - dotPos)) < 5.0) outCol = vec3(0.2, 1.0, 0.35);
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
    // Frame scene metadata (render thread)
    NvnTexture *active_depth = nullptr;
    uint64_t    depth_scene_frame = 0;
    uint32_t    render_w = 0, render_h = 0;
    uint32_t    alloc_w = 0, alloc_h = 0;
    uint32_t    depth_w = 0, depth_h = 0;
    VkFormat    color_fmt = VK_FORMAT_UNDEFINED;
    VkFormat    depth_fmt = VK_FORMAT_UNDEFINED;
    bool        drs_active = false;
    bool        ahb_ext_avail = false;

    // Camera sync state (render thread)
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
    double      vp_prev[16];
    float       near_z = 1.0f, far_z = 25000.0f;

    // Jitter state (render thread)
    uint32_t    jitter_phase = 0;
    uint64_t    jitter_frame = ~0ull;
    float       jitter_px_x = 0.0f, jitter_px_y = 0.0f;
    float       jitter_ndc_x = 0.0f, jitter_ndc_y = 0.0f;
    bool        jitter_applied_this_frame = false;

    // One-shot boot log counter (max 5 lines on enable)
    int         boot_log_lines = 0;
    bool        fxaa_warn_logged = false;
    bool        last_enabled = false;

    // Vulkan resources (render thread)
    TexBackend  mv_img;
    TexBackend  reactive_img;
    TexBackend  debug_img;
    uint32_t    res_w = 0, res_h = 0;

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

static const char *sync_mode_name(int m) {
    switch (m) {
    case FSR4_SYNC_GPU_UBO:      return "GPU_UBO";
    case FSR4_SYNC_GPU_P_RING_V: return "GPU_P+RING_V";
    case FSR4_SYNC_RING_TAG:     return "RING_TAG";
    default:                     return "NONE";
    }
}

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
    g_br.res_w = g_br.res_h = 0;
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
}

RT_ON_RESET(fsr4_bridge_reset) {
    drop_images();
    destroy_pipelines();
    g_br.active_depth = nullptr;
    g_br.depth_scene_frame = 0;
    g_br.render_w = g_br.render_h = 0;
    g_br.alloc_w = g_br.alloc_h = 0;
    g_br.depth_w = g_br.depth_h = 0;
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
    pthread_mutex_lock(&g_ring_mu);
    memset(g_cam_ring, 0, sizeof g_cam_ring);
    g_cam_ring_head = 0;
    pthread_mutex_unlock(&g_ring_mu);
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
    d->format = fmt;
    d->width = w;
    d->height = h;
    d->depth = 1;
    d->layers = 1;
    d->levels = 1;
    d->samples = 1;
    d->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    d->base_type = VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(cb, d->image, d->aspect);
    return true;
}

static bool ensure_images(uint32_t w, uint32_t h, VkCommandBuffer cb) {
    if (g_br.mv_img.image && g_br.reactive_img.image && g_br.debug_img.image &&
        g_br.res_w == w && g_br.res_h == h) {
        return true;
    }
    drop_images();
    if (!make_storage_tex(&g_br.mv_img, w, h, VK_FORMAT_R16G16_SFLOAT, cb) ||
        !make_storage_tex(&g_br.reactive_img, w, h, VK_FORMAT_R8_UNORM, cb) ||
        !make_storage_tex(&g_br.debug_img, w, h, VK_FORMAT_R8G8B8A8_UNORM, cb)) {
        drop_images();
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
    if (!spv || !nwords) {
        free(spv);
        return false;
    }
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

    static const VkDescriptorSetLayoutBinding mv_b[4] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,         1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    static const VkDescriptorSetLayoutBinding dbg_b[6] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,         1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    if (!make_compute_pipe(k_mv_reconstruct_glsl, "fsr4_mv_reconstruct.comp", mv_b, 4,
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

static bool is_orthonormal_3x3(const float *m, bool col_major) {
    float r0[3], r1[3], r2[3];
    if (col_major) {
        r0[0] = m[0]; r0[1] = m[4]; r0[2] = m[8];
        r1[0] = m[1]; r1[1] = m[5]; r1[2] = m[9];
        r2[0] = m[2]; r2[1] = m[6]; r2[2] = m[10];
    } else {
        r0[0] = m[0]; r0[1] = m[1]; r0[2] = m[2];
        r1[0] = m[4]; r1[1] = m[5]; r1[2] = m[6];
        r2[0] = m[8]; r2[1] = m[9]; r2[2] = m[10];
    }
    for (int i = 0; i < 3; i++) {
        if (!isfinite(r0[i]) || !isfinite(r1[i]) || !isfinite(r2[i])) return false;
    }
    float l0 = r0[0]*r0[0] + r0[1]*r0[1] + r0[2]*r0[2];
    float l1 = r1[0]*r1[0] + r1[1]*r1[1] + r1[2]*r1[2];
    float l2 = r2[0]*r2[0] + r2[1]*r2[1] + r2[2]*r2[2];
    if (fabsf(l0 - 1.0f) > 0.08f || fabsf(l1 - 1.0f) > 0.08f || fabsf(l2 - 1.0f) > 0.08f) return false;
    float d01 = r0[0]*r1[0] + r0[1]*r1[1] + r0[2]*r1[2];
    float d02 = r0[0]*r2[0] + r0[1]*r2[1] + r0[2]*r2[2];
    float d12 = r1[0]*r2[0] + r1[1]*r2[1] + r1[2]*r2[2];
    return fabsf(d01) < 0.05f && fabsf(d02) < 0.05f && fabsf(d12) < 0.05f;
}

static bool looks_like_persp(const float *m, bool *out_col_major) {
    for (int i = 0; i < 16; i++) if (!isfinite(m[i])) return false;
    float p00 = m[0], p11 = m[5];
    if (fabsf(p00) < 0.25f || fabsf(p00) > 8.0f || fabsf(p11) < 0.25f || fabsf(p11) > 8.0f) return false;
    float asp = fabsf(p11 / p00);
    if (asp < 0.45f || asp > 4.2f) return false;
    // Column-major perspective (GL/Vulkan/NVN): m[11] = +/-1, m[15] = 0, m[3] = m[7] = 0
    if (fabsf(fabsf(m[11]) - 1.0f) < 1e-3f && fabsf(m[15]) < 1e-3f &&
        fabsf(m[3]) < 1e-3f && fabsf(m[7]) < 1e-3f && fabsf(m[14]) > 0.005f && fabsf(m[14]) < 200.0f) {
        if (out_col_major) *out_col_major = true;
        return true;
    }
    // Row-major perspective: m[14] = +/-1, m[15] = 0, m[12] = m[13] = 0
    if (fabsf(fabsf(m[14]) - 1.0f) < 1e-3f && fabsf(m[15]) < 1e-3f &&
        fabsf(m[12]) < 1e-3f && fabsf(m[13]) < 1e-3f && fabsf(m[11]) > 0.005f && fabsf(m[11]) < 200.0f) {
        if (out_col_major) *out_col_major = false;
        return true;
    }
    return false;
}

static bool try_extract_view_near(const float *f, uint64_t nfloats, uint64_t proj_k, double out_v[16]) {
    // Check common offsets around BOTW's P at +0x70 (float 28): V at +0x30 (12), +0x40 (16), or +0x00 (0)
    const int64_t cands[] = {(int64_t)proj_k - 16, (int64_t)proj_k - 12, (int64_t)proj_k + 16, 0, 4, 16};
    for (size_t i = 0; i < sizeof cands / sizeof cands[0]; i++) {
        int64_t vk = cands[i];
        if (vk < 0 || (uint64_t)(vk + 12) > nfloats || (uint64_t)vk == proj_k) continue;
        // 3x4 row-major view matrix (sead::Matrix34f layout)
        if (is_orthonormal_3x3(f + vk, false) &&
            isfinite(f[vk + 3]) && isfinite(f[vk + 7]) && isfinite(f[vk + 11])) {
            fsr4_bridge_view34_to_col44(f + vk, out_v);
            return true;
        }
        // 4x4 column-major view matrix
        if ((uint64_t)(vk + 16) <= nfloats &&
            fabsf(f[vk + 3]) < 1e-3f && fabsf(f[vk + 7]) < 1e-3f &&
            fabsf(f[vk + 11]) < 1e-3f && fabsf(f[vk + 15] - 1.0f) < 1e-3f &&
            is_orthonormal_3x3(f + vk, true)) {
            for (int j = 0; j < 16; j++) out_v[j] = (double)f[vk + j];
            return true;
        }
    }
    return false;
}

void fsr4_bridge_note_scene_pass(NvnTexture *color0, NvnTexture *depth,
                                 float vp_w, float vp_h, uint64_t scene_frame) {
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
        }
        return;
    }
    g_br.last_enabled = true;
    if (!color0 || !depth) return;
    // Reject BOTW's half-res (800x450) AO/SSR depth copies: require depth dims >= 90% of color0
    if ((float)depth->width < (float)color0->width * 0.9f ||
        (float)depth->height < (float)color0->height * 0.9f) {
        return;
    }
    TexBackend *cb = (TexBackend *)color0->backend;
    TexBackend *db = (TexBackend *)depth->backend;
    if (!cb || !db || !cb->image || !db->image) return;
    if (!(db->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return;

    float sx = 1.0f, sy = 1.0f;
    renderer_texture_scale(color0, &sx, &sy);
    uint32_t rw = (vp_w > 1.0f) ? (uint32_t)lroundf(vp_w * sx) : cb->width;
    uint32_t rh = (vp_h > 1.0f) ? (uint32_t)lroundf(vp_h * sy) : cb->height;
    if (rw < 16u) rw = cb->width;
    if (rh < 16u) rh = cb->height;
    if (rw > cb->width) rw = cb->width;
    if (rh > cb->height) rh = cb->height;

    g_br.active_depth = depth;
    g_br.depth_scene_frame = scene_frame;
    g_br.render_w = rw;
    g_br.render_h = rh;
    g_br.alloc_w = cb->width;
    g_br.alloc_h = cb->height;
    g_br.depth_w = db->width;
    g_br.depth_h = db->height;
    g_br.color_fmt = cb->format;
    g_br.depth_fmt = db->format;
    g_br.drs_active = (rw + 1u < cb->width || rh + 1u < cb->height);

    // Update active render scale relative to Switch docked 900p for Auto mipLodBias
    float rs = (float)rh / 900.0f;
    g_active_render_scale.store(rs, std::memory_order_relaxed);
}

bool fsr4_bridge_maybe_patch_gbuf_ubo(const float *ubo_f, uint64_t size_bytes,
                                      uint64_t scene_frame, bool allow_jitter,
                                      float *out_patched_proj_16, uint32_t *out_byte_off) {
    if (!fsr4_bridge_is_enabled() || !ubo_f || size_bytes < 0x100) return false;

    uint64_t nfloats = (size_bytes > 0x1000 ? 0x1000 : size_bytes) / 4;
    uint64_t proj_k = ~0ull;
    bool col_major = true;

    // Fast path: BOTW main camera G-buffer cbuf has P at +0x70 (float index 28)
    if (nfloats >= 28 + 16 && looks_like_persp(ubo_f + 28, &col_major)) {
        proj_k = 28;
    } else {
        for (uint64_t k = 0; k + 16 <= nfloats && k <= 256; k += 4) {
            if (looks_like_persp(ubo_f + k, &col_major)) {
                proj_k = k;
                break;
            }
        }
    }
    if (proj_k == ~0ull) return false;

    // Lock frame camera ONCE per scene_frame directly on the Vulkan render thread
    if (g_br.cam_locked_frame != scene_frame) {
        g_br.cam_locked_frame = scene_frame;
        double pmat[16];
        if (col_major) {
            for (int i = 0; i < 16; i++) pmat[i] = (double)ubo_f[proj_k + i];
        } else {
            for (int r = 0; r < 4; r++)
                for (int c = 0; c < 4; c++)
                    pmat[c * 4 + r] = (double)ubo_f[proj_k + r * 4 + c];
        }
        // Extract near/far estimate from reversed-Z or standard-Z projection matrix
        double p22 = pmat[10], p32 = pmat[14];
        if (isfinite(p32) && fabs(p32) > 1e-4) {
            if (p22 >= 0.0) {
                g_br.near_z = (float)fabs(p32 / (1.0 + p22));
                g_br.far_z  = (p22 > 1e-6) ? (float)fabs(p32 / p22) : 25000.0f;
            } else {
                g_br.near_z = (float)fabs(p32 / (p22 - 1.0));
                g_br.far_z  = (float)fabs(p32 / p22);
            }
            if (!(g_br.near_z > 0.01f && g_br.near_z < 50.0f)) g_br.near_z = 1.0f;
            if (!(g_br.far_z > g_br.near_z + 10.0f && g_br.far_z < 200000.0f)) g_br.far_z = 25000.0f;
        }

        double vmat[16];
        if (try_extract_view_near(ubo_f, nfloats, proj_k, vmat)) {
            g_br.sync_mode = FSR4_SYNC_GPU_UBO;
            memcpy(g_br.view_curr, vmat, sizeof vmat);
            memcpy(g_br.proj_curr, pmat, sizeof pmat);
            fsr4_bridge_mat4_mul_d(pmat, vmat, g_br.vp_curr);
            g_br.has_curr_cam = true;
        } else {
            float v34[12];
            bool exact = false;
            if (ring_lookup_view(scene_frame, v34, &exact)) {
                fsr4_bridge_view34_to_col44(v34, g_br.view_curr);
                memcpy(g_br.proj_curr, pmat, sizeof pmat);
                fsr4_bridge_mat4_mul_d(pmat, g_br.view_curr, g_br.vp_curr);
                g_br.sync_mode = exact ? FSR4_SYNC_RING_TAG : FSR4_SYNC_GPU_P_RING_V;
                g_br.has_curr_cam = true;
            }
        }
    }

    // Shadow-safe GPU vertex-UBO sub-pixel jitter (guest RAM & unjittered proj stay untouched!)
    if (!allow_jitter || !fsr4_bridge_jitter_active() || !out_patched_proj_16 || !out_byte_off) {
        return false;
    }
    bool scene_ok = !framepace_on_title() && !widescreen_is_title_active() &&
                    !framepace_in_menu() && !widescreen_is_map_active() && !widescreen_in_cutscene();
    if (g_br.jitter_frame != scene_frame) {
        g_br.jitter_frame = scene_frame;
        if (scene_ok) g_br.jitter_phase = (g_br.jitter_phase + 1u) % 32u;
        fsr4_bridge_compute_jitter(g_br.jitter_phase, g_br.render_w, g_br.render_h, scene_ok,
                                   &g_br.jitter_px_x, &g_br.jitter_px_y,
                                   &g_br.jitter_ndc_x, &g_br.jitter_ndc_y);
        g_br.jitter_applied_this_frame = scene_ok && g_br.render_w > 0 && g_br.render_h > 0;
    }
    if (!g_br.jitter_applied_this_frame) return false;

    memcpy(out_patched_proj_16, ubo_f + proj_k, 16 * sizeof(float));
    if (col_major) {
        float sgn = (out_patched_proj_16[11] < 0.0f) ? -1.0f : 1.0f;
        out_patched_proj_16[8] += sgn * g_br.jitter_ndc_x;
        out_patched_proj_16[9] += sgn * g_br.jitter_ndc_y;
    } else {
        float sgn = (out_patched_proj_16[14] < 0.0f) ? -1.0f : 1.0f;
        out_patched_proj_16[2] += sgn * g_br.jitter_ndc_x;
        out_patched_proj_16[6] += sgn * g_br.jitter_ndc_y;
    }
    *out_byte_off = (uint32_t)(proj_k * 4);
    return true;
}

static void maybe_log_boot_info(void) {
    if (g_br.boot_log_lines >= 5) return;
    if (g_br.boot_log_lines == 0) {
        LOG("[fsr4-bridge] enabled: color_fmt=%d color_res=%ux%u (alloc %ux%u) depth_fmt=%d depth_res=%ux%u\n",
            (int)g_br.color_fmt, g_br.render_w, g_br.render_h, g_br.alloc_w, g_br.alloc_h,
            (int)g_br.depth_fmt, g_br.depth_w, g_br.depth_h);
        LOG("[fsr4-bridge] drs_active=%d view_sync_mode=%s revZ=1 upside_down=0 jitter=%d mip_bias=%.2f\n",
            g_br.drs_active ? 1 : 0, sync_mode_name(g_br.sync_mode),
            fsr4_bridge_jitter_active() ? 1 : 0, fsr4_bridge_active_mip_lod_bias());
        LOG("[fsr4-bridge] AHB_ext(VK_ANDROID_external_memory_android_hardware_buffer)=%s\n",
            g_br.ahb_ext_avail ? "available" : "unavailable");
        g_br.boot_log_lines = 3;
    }
    if (fsr4_bridge_bypass_fxaa() && !g_br.fxaa_warn_logged && g_br.boot_log_lines < 5) {
        LOG("[fsr4-bridge] note: runtime FXAA bypassed while jitter is active to preserve sub-pixel detail\n");
        g_br.fxaa_warn_logged = true;
        g_br.boot_log_lines++;
    }
}

static VkImageView color_view(TexBackend *b, VkImageAspectFlags aspect) {
    static const VkComponentMapping id = {};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, aspect);
}

bool fsr4_bridge_on_scene_composite(VkCommandBuffer cb, NvnTexture *color_tex,
                                    TexBackend *color_b, uint32_t out_w, uint32_t out_h,
                                    TexBackend **out_override_img,
                                    VkImageView *out_override_view, float *out_sx, float *out_sy) {
    (void)out_w; (void)out_h;
    if (!fsr4_bridge_is_enabled()) return false;
    if (!color_tex || !color_b || !color_b->image) return false;

    uint64_t sf = vk_scene_frame();
    if (sf == g_br.last_captured_frame) return false;
    g_br.last_captured_frame = sf;

    if (!g_br.active_depth || !g_br.active_depth->backend) return false;
    TexBackend *depth_b = (TexBackend *)g_br.active_depth->backend;
    if (!depth_b->image || !(depth_b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return false;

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

    // Fallback: if G-buffer cbuf didn't provide a camera this frame, try tagged ring buffer
    if (!g_br.has_curr_cam || g_br.cam_locked_frame != sf) {
        float v34[12], nz, fz, ty, asp;
        bool exact_v = false;
        if (ring_lookup_view(sf, v34, &exact_v) && ring_lookup_proj(sf, &nz, &fz, &ty, &asp)) {
            fsr4_bridge_view34_to_col44(v34, g_br.view_curr);
            fsr4_bridge_build_proj_revz(nz, fz, ty, asp, false, g_br.proj_curr);
            fsr4_bridge_mat4_mul_d(g_br.proj_curr, g_br.view_curr, g_br.vp_curr);
            g_br.near_z = nz;
            g_br.far_z = fz;
            g_br.sync_mode = FSR4_SYNC_RING_TAG;
            g_br.has_curr_cam = true;
        }
    }

    maybe_log_boot_info();

    bool in_menu = framepace_in_menu() || widescreen_is_map_active() || framepace_on_title();
    bool menu_resumed = g_br.prev_in_menu && !in_menu;
    g_br.prev_in_menu = in_menu;

    bool do_reset = true;
    double curr_to_prev[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    if (g_br.has_curr_cam) {
        do_reset = fsr4_bridge_detect_cut(g_br.view_prev, g_br.view_curr,
                                          g_br.prev_rw, g_br.prev_rh, rw, rh,
                                          g_br.has_prev_cam, menu_resumed);
        if (!do_reset) {
            double inv_curr[16];
            if (fsr4_bridge_mat4_inv_d(g_br.vp_curr, inv_curr)) {
                fsr4_bridge_mat4_mul_d(g_br.vp_prev, inv_curr, curr_to_prev);
                // Snap near-identity to exact identity so static camera stays pure black (0, 0)
                double max_err = 0.0;
                for (int i = 0; i < 16; i++) {
                    double want = (i % 5 == 0) ? 1.0 : 0.0;
                    double e = fabs(curr_to_prev[i] - want);
                    if (e > max_err) max_err = e;
                }
                if (max_err < 1e-6) {
                    memset(curr_to_prev, 0, sizeof curr_to_prev);
                    curr_to_prev[0] = curr_to_prev[5] = curr_to_prev[10] = curr_to_prev[15] = 1.0;
                }
            } else {
                do_reset = true;
            }
        }
        memcpy(g_br.view_prev, g_br.view_curr, sizeof g_br.view_prev);
        memcpy(g_br.vp_prev, g_br.vp_curr, sizeof g_br.vp_prev);
        g_br.prev_rw = rw;
        g_br.prev_rh = rh;
        g_br.has_prev_cam = true;
    }

    if (!ensure_pipelines() || !ensure_images(rw, rh, cb)) return false;

    VkImageView depth_v = color_view(depth_b, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView mv_v    = color_view(&g_br.mv_img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView react_v = color_view(&g_br.reactive_img, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!depth_v || !mv_v || !react_v) return false;

    vk_full_barrier(cb);

    // 1. Dispatch Motion Vector + Reactive Mask compute pass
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
    ubo.near_z = g_br.near_z;
    ubo.far_z = g_br.far_z;
    ubo.flags = (do_reset ? 1u : 0u) | 2u;  // bit1: reversed-Z (near=1, far=0)

    VkSpan us = vk_transient_copy(&ubo, sizeof ubo, 256);
    VkDescriptorSet mv_ds = vk_alloc_set(g_br.mv_dsl);
    VkDescriptorImageInfo ii_d = {vk_default_sampler(false), depth_v, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ii_m = {VK_NULL_HANDLE, mv_v, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ii_r = {VK_NULL_HANDLE, react_v, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo bi_u = {us.buf, us.off, sizeof ubo};
    VkWriteDescriptorSet ws[4] = {};
    ws[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mv_ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_d, nullptr, nullptr};
    ws[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mv_ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_m, nullptr, nullptr};
    ws[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mv_ds, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_r, nullptr, nullptr};
    ws[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mv_ds, 3, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bi_u, nullptr};
    vkUpdateDescriptorSets(g_vk.dev, 4, ws, 0, nullptr);

    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_br.mv_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_br.mv_pl, 0, 1, &mv_ds, 0, nullptr);
    vkCmdDispatch(cb, (rw + 7u) / 8u, (rh + 7u) / 8u, 1u);

    int dbg_mode = custom_settings_get()->fsr4_debug_view;
    if (dbg_mode <= FSR4_DBG_OFF || dbg_mode >= FSR4_DBG_COUNT) {
        vk_full_barrier(cb);
        return false;
    }

    // 2. Dispatch Debug View compute pass (rendered over RS_SCENE strictly BEFORE 2D HUD)
    vk_full_barrier(cb);
    VkImageView col_v = color_view(color_b, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView out_v = color_view(&g_br.debug_img, VK_IMAGE_ASPECT_COLOR_BIT);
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
    dubo.flags = 1u | (do_reset ? 4u : 0u);  // bit0=reversed_z, bit2=reset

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
    vk_full_barrier(cb);

    if (out_override_img) *out_override_img = &g_br.debug_img;
    if (out_override_view) *out_override_view = out_v;
    if (out_sx) *out_sx = (float)rw / fmaxf((float)color_tex->width, 1.0f);
    if (out_sy) *out_sy = (float)rh / fmaxf((float)color_tex->height, 1.0f);
    return true;
}
