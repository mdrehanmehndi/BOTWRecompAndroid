// Qualcomm Snapdragon Game Super Resolution 2 (SGSR 2) — 3-Pass YCoCg GPU Temporal Upscaler
// Shader algorithms adapted from quic/snapdragon-gsr (BSD-3-Clause) and Winlator-NeuralScale.
// Integrated directly onto BOTWRecompAndroid's Phase 1.1 fsr4_bridge inputs:
//   - Pre-HUD RS_SCENE color (color_fmt=64 / active format, DRS render_w x render_h)
//   - Full-res canonical depth (revZ aware)
//   - R16G16_SFLOAT camera-reconstructed MVs (pixel-space; scaled by 1/render_size -> UV velocity)
//   - R8_UNORM reactive mask + Halton (2,3) sub-pixel jitter + camera-cut reset
// Output is RGBA16F at target window-aspect resolution, transitioned to SHADER_READ_ONLY_OPTIMAL.

#include "sgsr2_pass.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
#include "rt.h"
#include "vulkan/shaders.h"
#include "vulkan/vk.h"
}

namespace {

static const char *const k_sgsr2_convert_glsl = R"GLSL(#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(std140, set = 0, binding = 0) uniform Params {
    uvec2 renderSize;
    uvec2 displaySize;
    vec2  renderSizeRcp;
    vec2  displaySizeRcp;
    vec2  jitterOffset;
    vec2  mvScale;
    vec2  jitterCancel;
    float preExposure;
    float cameraFovAngleHor;
    uint  flags;      // bit0: has_depth, 1: depth_inv, 2: disp_res_mv, 3: reset, 4: has_reactive, 5: has_expo_tex
    uint  col_base;
    uint  dep_base;
    uint  mv_base;
    uint  react_base;
    float sharpness;
    vec2  pad0;
} params;

layout(set = 0, binding = 1) uniform sampler2D InputColor;
layout(set = 0, binding = 2) uniform sampler2D InputDepth;
layout(set = 0, binding = 3) uniform sampler2D InputVelocity;
layout(set = 0, binding = 4) uniform sampler2D InputReactive;
layout(set = 0, binding = 5) uniform sampler2D InputExposure;
layout(set = 0, binding = 6, r32ui)   writeonly uniform uimage2D YCoCgColor;
layout(set = 0, binding = 7, rgba16f) writeonly uniform image2D  MotionDepthAlphaBuffer;

ivec2 unpackBase(uint b) {
    return ivec2(int(b & 0xFFFFu), int(b >> 16u));
}

float getExposure() {
    float e = params.preExposure;
    if ((params.flags & 32u) != 0u) {
        float te = texelFetch(InputExposure, ivec2(0), 0).r;
        if (!isnan(te) && !isinf(te) && te > 1e-4 && te < 1e4) e *= te;
    }
    return clamp(e, 1e-4, 1e4);
}

vec3 safeColor(vec3 c) {
    if (any(isnan(c)) || any(isinf(c))) return vec3(0.0);
    return clamp(c, vec3(0.0), vec3(64000.0));
}

vec2 fetchUVVelocity(ivec2 q, ivec2 mv_sz, ivec2 mv_base, ivec2 r_lim) {
    ivec2 mv_q;
    if ((params.flags & 4u) != 0u) {
        vec2 uv_n = (vec2(q) + vec2(0.5)) * params.renderSizeRcp;
        mv_q = clamp(mv_base + ivec2(uv_n * vec2(params.displaySize)), ivec2(0), mv_sz - ivec2(1));
    } else {
        mv_q = clamp(mv_base + clamp(q, ivec2(0), r_lim), ivec2(0), mv_sz - ivec2(1));
    }
    vec2 raw = texelFetch(InputVelocity, mv_q, 0).xy;
    vec2 vel = raw * params.mvScale + params.jitterCancel;
    if (isnan(vel.x) || isnan(vel.y) || isinf(vel.x) || isinf(vel.y) || abs(vel.x) > 4.0 || abs(vel.y) > 4.0) {
        return vec2(0.0);
    }
    return vel;
}

void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= int(params.renderSize.x) || p.y >= int(params.renderSize.y)) return;

    ivec2 r_lim   = ivec2(params.renderSize) - ivec2(1);
    ivec2 col_sz  = textureSize(InputColor, 0);
    ivec2 dep_sz  = textureSize(InputDepth, 0);
    ivec2 mv_sz   = textureSize(InputVelocity, 0);
    ivec2 c_base  = unpackBase(params.col_base);
    ivec2 d_base  = unpackBase(params.dep_base);
    ivec2 m_base  = unpackBase(params.mv_base);
    ivec2 re_base = unpackBase(params.react_base);

    bool has_depth = (params.flags & 1u) != 0u && dep_sz.x > 1 && dep_sz.y > 1;
    bool dep_inv   = (params.flags & 2u) != 0u;

    ivec2 best_q = p;
    float NearestZ = dep_inv ? 0.0 : 1.0;
    if (has_depth) {
        ivec2 d_max = dep_sz - ivec2(1);
        NearestZ = texelFetch(InputDepth, clamp(d_base + p, ivec2(0), d_max), 0).x;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                ivec2 pq = clamp(p + ivec2(dx, dy), ivec2(0), r_lim);
                float d  = texelFetch(InputDepth, clamp(d_base + pq, ivec2(0), d_max), 0).x;
                bool closer = dep_inv ? (d > NearestZ) : (d < NearestZ);
                if (closer) {
                    NearestZ = d;
                    best_q = pq;
                }
            }
        }
    }

    vec2 vel_dilated = fetchUVVelocity(best_q, mv_sz, m_base, r_lim);
    vec2 vel_center  = fetchUVVelocity(p, mv_sz, m_base, r_lim);
    vec2 motion      = -2.0 * vel_dilated;

    float eff_expo = getExposure();
    vec3 Colorrgb = safeColor(texelFetch(InputColor, clamp(c_base + p, ivec2(0), col_sz - ivec2(1)), 0).xyz) * eff_expo;
    Colorrgb /= vec3(max(max(Colorrgb.x, Colorrgb.y), Colorrgb.z) + 1.0);

    vec3 Colorycocg;
    Colorycocg.x = 0.25 * (Colorrgb.x + 2.0 * Colorrgb.y + Colorrgb.z);
    Colorycocg.y = clamp(0.5 * Colorrgb.x + 0.5 - 0.5 * Colorrgb.z, 0.0, 1.0);
    Colorycocg.z = clamp(Colorycocg.x + Colorycocg.y - Colorrgb.x, 0.0, 1.0);

    uint x11 = uint(clamp(Colorycocg.x, 0.0, 1.0) * 2047.5);
    uint y11 = uint(clamp(Colorycocg.y, 0.0, 1.0) * 2047.5);
    uint z10 = uint(clamp(Colorycocg.z, 0.0, 1.0) * 1023.5);
    imageStore(YCoCgColor, p, uvec4((x11 << 21u) | (y11 << 10u) | z10));

    float react_m = 0.0;
    if ((params.flags & 16u) != 0u) {
        ivec2 re_sz = textureSize(InputReactive, 0);
        if (re_sz.x > 1 && re_sz.y > 1) {
            react_m = clamp(texelFetch(InputReactive, clamp(re_base + p, ivec2(0), re_sz - ivec2(1)), 0).r, 0.0, 1.0);
        }
    }
    float mv_diff_px = length((vel_dilated - vel_center) * vec2(params.displaySize));
    float alpha_mask = clamp(max(react_m, clamp((mv_diff_px - 1.5) * 0.12, 0.0, 0.5)), 0.0, 1.0) * 1000.0;

    imageStore(MotionDepthAlphaBuffer, p, vec4(motion, NearestZ, alpha_mask));
}
)GLSL";

static const char *const k_sgsr2_activate_glsl = R"GLSL(#version 450
#define EPSILON 1.19e-07

float DecodeColorY(uint sample32) {
    uint x11 = sample32 >> 21u;
    return float(x11) * (1.0 / 2047.5);
}

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(std140, set = 0, binding = 0) uniform Params {
    uvec2 renderSize;
    uvec2 displaySize;
    vec2  InViewportSizeInverse;
    vec2  displaySizeRcp;
    vec2  jitterOffset;
    vec2  mvScale;
    vec2  jitterCancel;
    float preExposure;
    float cameraFovAngleHor;
    uint  flags;
    uint  col_base;
    uint  dep_base;
    uint  mv_base;
    uint  react_base;
    float sharpness;
    vec2  pad0;
} params;

layout(set = 0, binding = 1) uniform usampler2D PrevLumaHistory;
layout(set = 0, binding = 2) uniform sampler2D  MotionDepthAlphaBuffer;
layout(set = 0, binding = 3) uniform usampler2D YCoCgColor;
layout(set = 0, binding = 4, rgba16f) writeonly uniform image2D  MotionDepthClipAlphaBuffer;
layout(set = 0, binding = 5, r32ui)   writeonly uniform uimage2D LumaHistory;

void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= int(params.renderSize.x) || p.y >= int(params.renderSize.y)) return;

    const ivec2 sampleOffset[4] = ivec2[4](
        ivec2(-1, -1),
        ivec2(-1, +0),
        ivec2(+0, -1),
        ivec2(+0, +0)
    );

    bool has_depth = (params.flags & 1u) != 0u;
    bool dep_inv   = (params.flags & 2u) != 0u;
    bool is_reset  = (params.flags & 8u) != 0u;

    vec2 ViewportUV = (vec2(p) + vec2(0.5)) * params.InViewportSizeInverse;
    uint luma_reference32 = texelFetch(YCoCgColor, p, 0).x;
    float luma_reference = DecodeColorY(luma_reference32);

    vec4 mda = texelFetch(MotionDepthAlphaBuffer, p, 0);
    float depth = mda.z;
    float alphamask = mda.w;
    vec2 motion = mda.xy;

    vec2 PrevUV = vec2(-0.5 * motion.x + ViewportUV.x, -0.5 * motion.y + ViewportUV.y);
    float depthclip = 0.0;

    bool depth_valid = has_depth && (dep_inv ? (depth > 1.0e-05) : (depth < 1.0 - 1.0e-05));
    if (depth_valid) {
        vec2 Prevf_sample = PrevUV * vec2(params.renderSize) - 0.5;
        vec2 Prevfrac = Prevf_sample - floor(Prevf_sample);
        float OneMinusPrevfacx = 1.0 - Prevfrac.x;

        float Bilinweights[4] = float[4](
            OneMinusPrevfacx - OneMinusPrevfacx * Prevfrac.y,
            Prevfrac.x - Prevfrac.x * Prevfrac.y,
            OneMinusPrevfacx * Prevfrac.y,
            Prevfrac.x * Prevfrac.y
        );

        float diagonal_length = length(vec2(params.renderSize));
        float Wdepth = 0.0;
        float Ksep = 1.37e-05;
        float Kfov = max(params.cameraFovAngleHor, 0.25);
        float Ksep_Kfov_diagonal = Ksep * Kfov * diagonal_length;

        for (int index = 0; index < 4; index += 2) {
            vec4 gPrevdepth = textureGatherOffset(MotionDepthAlphaBuffer, PrevUV, sampleOffset[index], 2);
            float tdepth1 = dep_inv ? max(gPrevdepth.x, gPrevdepth.y) : min(gPrevdepth.x, gPrevdepth.y);
            float tdepth2 = dep_inv ? max(gPrevdepth.z, gPrevdepth.w) : min(gPrevdepth.z, gPrevdepth.w);
            float fPrevdepth = dep_inv ? max(tdepth1, tdepth2) : min(tdepth1, tdepth2);

            float near_ref = dep_inv ? max(fPrevdepth, depth) : (1.0 - min(fPrevdepth, depth));
            float Depthsep = Ksep_Kfov_diagonal * max(near_ref, 1e-4);
            float weight = Bilinweights[index];
            Wdepth += clamp(Depthsep / (abs(fPrevdepth - depth) + EPSILON), 0.0, 1.0) * weight;

            vec2 gPrevdepth2 = textureGatherOffset(MotionDepthAlphaBuffer, PrevUV, sampleOffset[index + 1], 2).zw;
            fPrevdepth = dep_inv ? max(max(gPrevdepth2.x, gPrevdepth2.y), tdepth2)
                                 : min(min(gPrevdepth2.x, gPrevdepth2.y), tdepth2);
            near_ref = dep_inv ? max(fPrevdepth, depth) : (1.0 - min(fPrevdepth, depth));
            Depthsep = Ksep_Kfov_diagonal * max(near_ref, 1e-4);
            weight = Bilinweights[index + 1];
            Wdepth += clamp(Depthsep / (abs(fPrevdepth - depth) + EPSILON), 0.0, 1.0) * weight;
        }
        depthclip = clamp(1.0 - Wdepth, 0.0, 1.0);
    }

    vec2 current_luma_diff;
    uint prev_luma_diff_pack = textureGather(PrevLumaHistory, clamp(PrevUV, vec2(0.0), vec2(1.0)), 0).w;
    vec2 prev_luma_diff;
    prev_luma_diff.x = unpackHalf2x16(prev_luma_diff_pack >> 16u).x;
    prev_luma_diff.y = unpackHalf2x16(prev_luma_diff_pack & 0xFFFFu).x;

    bool enable = false;
    if (depthclip + float(is_reset ? 1u : 0u) < 0.1) {
        enable = (all(greaterThanEqual(PrevUV, vec2(0.0))) && all(lessThanEqual(PrevUV, vec2(1.0))));
    }
    float luma_diff = luma_reference - prev_luma_diff.x;
    if (!enable) {
        current_luma_diff = vec2(0.0);
    } else {
        current_luma_diff.x = luma_reference;
        current_luma_diff.y = (prev_luma_diff.y != 0.0)
            ? ((sign(luma_diff) == sign(prev_luma_diff.y)) ? (sign(luma_diff) * min(abs(prev_luma_diff.y), abs(luma_diff))) : prev_luma_diff.y)
            : luma_diff;
    }

    alphamask = floor(alphamask) + 0.5 * float((current_luma_diff.x != 0.0) && (abs(current_luma_diff.y) != abs(luma_diff)));
    uint pack = (packHalf2x16(vec2(current_luma_diff.x, 0.0)) << 16u) | packHalf2x16(vec2(current_luma_diff.y, 0.0));
    imageStore(LumaHistory, p, uvec4(pack));
    imageStore(MotionDepthClipAlphaBuffer, p, vec4(motion, depthclip, alphamask));
}
)GLSL";

static const char *const k_sgsr2_upscale_glsl = R"GLSL(#version 450
float FastLanczos(float base) {
    float y = base - 1.0;
    float y2 = y * y;
    float y_temp = 0.75 * y + y2;
    return y_temp * y2;
}

vec3 DecodeColor(uint sample32) {
    uint x11 = sample32 >> 21u;
    uint y11 = sample32 & (2047u << 10u);
    uint z10 = sample32 & 1023u;
    vec3 samplecolor;
    samplecolor.x = (float(x11) * (1.0 / 2047.5));
    samplecolor.y = (float(y11) * (4.76953602e-7)) - 0.5;
    samplecolor.z = (float(z10) * (1.0 / 1023.5)) - 0.5;
    return samplecolor;
}

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(std140, set = 0, binding = 0) uniform Params {
    uvec2 renderSize;
    uvec2 displaySize;
    vec2  renderSizeRcp;
    vec2  displaySizeRcp;
    vec2  jitterOffset;
    vec2  mvScale;
    vec2  jitterCancel;
    float preExposure;
    float cameraFovAngleHor;
    uint  flags;
    uint  col_base;
    uint  dep_base;
    uint  mv_base;
    uint  react_base;
    float sharpness;
    vec2  pad0;
} params;

layout(set = 0, binding = 1) uniform sampler2D  PrevHistoryOutput;
layout(set = 0, binding = 2) uniform sampler2D  MotionDepthClipAlphaBuffer;
layout(set = 0, binding = 3) uniform usampler2D YCoCgColor;
layout(set = 0, binding = 4, rgba16f) writeonly uniform image2D HistoryOutput;
layout(set = 0, binding = 5, rgba16f) writeonly uniform image2D SceneColorOutput;
layout(set = 0, binding = 6) uniform sampler2D  InputExposure;

float getExposure() {
    float e = params.preExposure;
    if ((params.flags & 32u) != 0u) {
        float te = texelFetch(InputExposure, ivec2(0), 0).r;
        if (!isnan(te) && !isinf(te) && te > 1e-4 && te < 1e4) e *= te;
    }
    return clamp(e, 1e-4, 1e4);
}

void main() {
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    if (gid.x >= int(params.displaySize.x) || gid.y >= int(params.displaySize.y)) return;

    float resetF = ((params.flags & 8u) != 0u) ? 1.0 : 0.0;
    float Biasmax_viewportXScale = min(float(params.displaySize.x) / float(params.renderSize.x), 1.99);
    float scalefactor = min(20.0, pow((float(params.displaySize.x) / float(params.renderSize.x)) *
                                      (float(params.displaySize.y) / float(params.renderSize.y)), 3.0));
    vec2 HistoryInfoViewportSizeInverse = params.displaySizeRcp;
    vec2 HistoryInfoViewportSize = vec2(params.displaySize);
    vec2 InputJitter = params.jitterOffset;
    vec2 InputInfoViewportSize = vec2(params.renderSize);
    vec2 Hruv = (vec2(gid) + vec2(0.5)) * HistoryInfoViewportSizeInverse;

    vec2 Jitteruv;
    Jitteruv.x = clamp(Hruv.x + (InputJitter.x * params.renderSizeRcp.x), 0.0, 1.0);
    Jitteruv.y = clamp(Hruv.y + (InputJitter.y * params.renderSizeRcp.y), 0.0, 1.0);

    ivec2 r_lim = ivec2(params.renderSize) - ivec2(1);
    ivec2 InputPos = clamp(ivec2(Jitteruv * InputInfoViewportSize), ivec2(0), r_lim);

    float alphab = texelFetch(MotionDepthClipAlphaBuffer, InputPos, 0).w;
    vec3 mda = textureLod(MotionDepthClipAlphaBuffer, Jitteruv, 0.0).xyz;
    vec2 Motion = mda.xy;

    vec2 PrevUV_raw = vec2(-0.5 * Motion.x + Hruv.x, -0.5 * Motion.y + Hruv.y);
    bool offscreen = (PrevUV_raw.x < 0.0 || PrevUV_raw.x > 1.0 || PrevUV_raw.y < 0.0 || PrevUV_raw.y > 1.0);
    vec2 PrevUV = clamp(PrevUV_raw, vec2(0.0), vec2(1.0));

    float depthfactor = mda.z;
    float history_value = fract(alphab);
    float alphamask = clamp((alphab - history_value) * 0.001, 0.0, 1.0);
    history_value *= 2.0;

    vec4 History = textureLod(PrevHistoryOutput, PrevUV, 0.0);
    vec3 HistoryColor = History.xyz;
    float Historyw = History.w;
    float Wfactor = max(clamp(abs(Historyw), 0.0, 1.0), alphamask);

    vec4 Upsampledcw = vec4(0.0);
    float kernelfactor = clamp(Wfactor + resetF, 0.0, 1.0);
    float biasmax = Biasmax_viewportXScale - Biasmax_viewportXScale * kernelfactor;
    float biasmin = max(1.0, 0.3 + 0.3 * biasmax);
    float biasfactor = max(0.25 * depthfactor, kernelfactor);
    float kernelbias = mix(biasmax, biasmin, biasfactor);
    float motion_viewport_len = length(Motion * HistoryInfoViewportSize);
    float curvebias = mix(-2.0, -3.0, clamp(motion_viewport_len * 0.02, 0.0, 1.0));

    vec3 rectboxcenter = vec3(0.0);
    vec3 rectboxvar = vec3(0.0);
    float rectboxweight = 0.0;
    vec2 srcpos = vec2(InputPos) + vec2(0.5) - InputJitter;
    vec2 srcOutputPos = Hruv * InputInfoViewportSize;

    kernelbias *= 0.5;
    float kernelbias2 = kernelbias * kernelbias;
    vec2 srcpos_srcOutputPos = srcpos - srcOutputPos;

    ivec2 InputPosBtmRight = min(ivec2(1) + InputPos, r_lim);
    vec2 gatherCoord = vec2(InputPos) * params.renderSizeRcp;
    uint btmRight = texelFetch(YCoCgColor, InputPosBtmRight, 0).x;
    uvec4 topleft = textureGather(YCoCgColor, gatherCoord);
    uvec2 topRight = textureGather(YCoCgColor, gatherCoord + vec2(params.renderSizeRcp.x, 0.0)).yz;
    uvec2 bottomLeft = textureGather(YCoCgColor, gatherCoord + vec2(0.0, params.renderSizeRcp.y)).xy;

    vec3 rectboxmin;
    vec3 rectboxmax;
    {
        rectboxmin = DecodeColor(btmRight);
        vec2 baseoffset = srcpos_srcOutputPos + vec2(1.0, 1.0);
        float baseoffset_dot = dot(baseoffset, baseoffset);
        float weight = FastLanczos(clamp(baseoffset_dot * kernelbias2, 0.0, 1.0));
        Upsampledcw += vec4(rectboxmin * weight, weight);
        float boxweight = exp(baseoffset_dot * curvebias);
        rectboxmax = rectboxmin;
        vec3 wsample = rectboxmin * boxweight;
        rectboxcenter = wsample;
        rectboxvar = rectboxmin * wsample;
        rectboxweight = boxweight;
    }
    {
        vec3 samplecolor = DecodeColor(bottomLeft.x);
        vec2 baseoffset = srcpos_srcOutputPos + vec2(-1.0, 1.0);
        float baseoffset_dot = dot(baseoffset, baseoffset);
        float weight = FastLanczos(clamp(baseoffset_dot * kernelbias2, 0.0, 1.0));
        Upsampledcw += vec4(samplecolor * weight, weight);
        float boxweight = exp(baseoffset_dot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        vec3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += samplecolor * wsample;
        rectboxweight += boxweight;
    }
    {
        vec3 samplecolor = DecodeColor(bottomLeft.y);
        vec2 baseoffset = srcpos_srcOutputPos + vec2(0.0, 1.0);
        float baseoffset_dot = dot(baseoffset, baseoffset);
        float weight = FastLanczos(clamp(baseoffset_dot * kernelbias2, 0.0, 1.0));
        Upsampledcw += vec4(samplecolor * weight, weight);
        float boxweight = exp(baseoffset_dot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        vec3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += samplecolor * wsample;
        rectboxweight += boxweight;
    }
    {
        vec3 samplecolor = DecodeColor(topRight.x);
        vec2 baseoffset = srcpos_srcOutputPos + vec2(1.0, 0.0);
        float baseoffset_dot = dot(baseoffset, baseoffset);
        float weight = FastLanczos(clamp(baseoffset_dot * kernelbias2, 0.0, 1.0));
        Upsampledcw += vec4(samplecolor * weight, weight);
        float boxweight = exp(baseoffset_dot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        vec3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += samplecolor * wsample;
        rectboxweight += boxweight;
    }
    {
        vec3 samplecolor = DecodeColor(topRight.y);
        vec2 baseoffset = srcpos_srcOutputPos + vec2(1.0, -1.0);
        float baseoffset_dot = dot(baseoffset, baseoffset);
        float weight = FastLanczos(clamp(baseoffset_dot * kernelbias2, 0.0, 1.0));
        Upsampledcw += vec4(samplecolor * weight, weight);
        float boxweight = exp(baseoffset_dot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        vec3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += samplecolor * wsample;
        rectboxweight += boxweight;
    }
    {
        vec3 samplecolor = DecodeColor(topleft.x);
        vec2 baseoffset = srcpos_srcOutputPos + vec2(-1.0, 0.0);
        float baseoffset_dot = dot(baseoffset, baseoffset);
        float weight = FastLanczos(clamp(baseoffset_dot * kernelbias2, 0.0, 1.0));
        Upsampledcw += vec4(samplecolor * weight, weight);
        float boxweight = exp(baseoffset_dot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        vec3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += samplecolor * wsample;
        rectboxweight += boxweight;
    }
    {
        vec3 samplecolor = DecodeColor(topleft.y);
        vec2 baseoffset = srcpos_srcOutputPos;
        float baseoffset_dot = dot(baseoffset, baseoffset);
        float weight = FastLanczos(clamp(baseoffset_dot * kernelbias2, 0.0, 1.0));
        Upsampledcw += vec4(samplecolor * weight, weight);
        float boxweight = exp(baseoffset_dot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        vec3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += samplecolor * wsample;
        rectboxweight += boxweight;
    }
    {
        vec3 samplecolor = DecodeColor(topleft.z);
        vec2 baseoffset = srcpos_srcOutputPos + vec2(0.0, -1.0);
        float baseoffset_dot = dot(baseoffset, baseoffset);
        float weight = FastLanczos(clamp(baseoffset_dot * kernelbias2, 0.0, 1.0));
        Upsampledcw += vec4(samplecolor * weight, weight);
        float boxweight = exp(baseoffset_dot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        vec3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += samplecolor * wsample;
        rectboxweight += boxweight;
    }
    {
        vec3 samplecolor = DecodeColor(topleft.w);
        vec2 baseoffset = srcpos_srcOutputPos + vec2(-1.0, -1.0);
        float baseoffset_dot = dot(baseoffset, baseoffset);
        float weight = FastLanczos(clamp(baseoffset_dot * kernelbias2, 0.0, 1.0));
        Upsampledcw += vec4(samplecolor * weight, weight);
        float boxweight = exp(baseoffset_dot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        vec3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += samplecolor * wsample;
        rectboxweight += boxweight;
    }

    rectboxweight = 1.0 / max(rectboxweight, 1e-6);
    rectboxcenter *= rectboxweight;
    rectboxvar *= rectboxweight;
    rectboxvar = sqrt(abs(rectboxvar - rectboxcenter * rectboxcenter));

    Upsampledcw.xyz = clamp(Upsampledcw.xyz / max(Upsampledcw.w, 1e-5), rectboxmin - vec3(0.05), rectboxmax + vec3(0.05));
    Upsampledcw.w = Upsampledcw.w * (1.0 / 3.0);

    float tcontribute = history_value * clamp(rectboxvar.x * 10.0, 0.0, 1.0);
    float OneMinusWfactor = 1.0 - Wfactor;
    tcontribute = tcontribute * OneMinusWfactor;

    float baseupdate = OneMinusWfactor - OneMinusWfactor * depthfactor;
    baseupdate = min(baseupdate, mix(baseupdate, Upsampledcw.w * 10.0, clamp(10.0 * motion_viewport_len, 0.0, 1.0)));
    baseupdate = min(baseupdate, mix(baseupdate, Upsampledcw.w, clamp(motion_viewport_len * 0.05, 0.0, 1.0)));
    float basealpha = baseupdate;

    const float EPSILON = 1.192e-07;
    float react_tight = smoothstep(0.35, 0.85, alphamask);
    float boxscale = max(max(depthfactor, clamp(motion_viewport_len * 0.05, 0.0, 1.0)), react_tight);
    float boxsize = mix(scalefactor, 1.0, boxscale);
    vec3 sboxvar = rectboxvar * boxsize;
    vec3 boxmin = rectboxcenter - sboxvar;
    vec3 boxmax = rectboxcenter + sboxvar;
    rectboxmax = min(rectboxmax, boxmax);
    rectboxmin = max(rectboxmin, boxmin);

    vec3 clampedcolor = clamp(HistoryColor, rectboxmin, rectboxmax);
    float lerpcontribution = (any(greaterThan(rectboxmin, HistoryColor)) || any(greaterThan(HistoryColor, rectboxmax))) ? tcontribute : 1.0;
    lerpcontribution = lerpcontribution - lerpcontribution * sqrt(alphamask);
    HistoryColor = mix(clampedcolor, HistoryColor, clamp(lerpcontribution, 0.0, 1.0));
    float basemin = min(basealpha, 0.1);
    basealpha = mix(basemin, basealpha, clamp(lerpcontribution, 0.0, 1.0));

    float alphasum = max(EPSILON, basealpha + Upsampledcw.w);
    float dyn_reject = smoothstep(0.50, 0.90, alphamask);
    float alpha = clamp(max(Upsampledcw.w / alphasum, dyn_reject) + resetF + (offscreen ? 1.0 : 0.0), 0.0, 1.0);
    Upsampledcw.xyz = mix(HistoryColor, Upsampledcw.xyz, alpha);

    imageStore(HistoryOutput, gid, vec4(Upsampledcw.xyz, Wfactor));

    float x_z = Upsampledcw.x - Upsampledcw.z;
    vec3 rgb = max(vec3(x_z + Upsampledcw.y, Upsampledcw.x + Upsampledcw.z, x_z - Upsampledcw.y), vec3(0.0));

    float compMax = min(max(rgb.x, max(rgb.y, rgb.z)), 0.9999);
    float inv_expo = 1.0 / getExposure();
    float scale = inv_expo / ((1.0 + 1.0 / 65504.0) - compMax);
    vec3 out_lin = clamp(rgb * scale, vec3(0.0), vec3(64000.0));
    imageStore(SceneColorOutput, gid, vec4(out_lin, 1.0));
}
)GLSL";

struct S2Ubo {
    uint32_t renderSize[2];
    uint32_t displaySize[2];
    float    renderSizeRcp[2];
    float    displaySizeRcp[2];
    float    jitterOffset[2];
    float    mvScale[2];
    float    jitterCancel[2];
    float    preExposure;
    float    cameraFovAngleHor;
    uint32_t flags;
    uint32_t col_base;
    uint32_t dep_base;
    uint32_t mv_base;
    uint32_t react_base;
    float    sharpness;
    float    pad0[2];
};
static_assert(sizeof(S2Ubo) == 96, "S2Ubo must match std140 layout");

struct Sgsr2State {
    bool pipes_ok = false;
    bool pipes_failed = false;

    VkSampler smp_linear = VK_NULL_HANDLE;
    VkSampler smp_nearest = VK_NULL_HANDLE;

    VkDescriptorSetLayout dsl_conv = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_act  = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_up   = VK_NULL_HANDLE;

    VkPipelineLayout pl_conv = VK_NULL_HANDLE;
    VkPipelineLayout pl_act  = VK_NULL_HANDLE;
    VkPipelineLayout pl_up   = VK_NULL_HANDLE;

    VkPipeline pipe_conv = VK_NULL_HANDLE;
    VkPipeline pipe_act  = VK_NULL_HANDLE;
    VkPipeline pipe_up   = VK_NULL_HANDLE;

    uint32_t rw = 0, rh = 0;
    uint32_t ow = 0, oh = 0;

    TexBackend ycocg;
    TexBackend mda;
    TexBackend mdca;
    TexBackend luma_hist[2];
    TexBackend hist[2];
    TexBackend scene_out;
    TexBackend dummy_1x1;

    VkImageLayout out_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool hist_inited = false;
    bool need_reset = true;
    uint32_t frame_idx = 0;
    float prev_jx = 0.0f, prev_jy = 0.0f;
    bool have_prev_jitter = false;

    bool logged_once = false;
    uint32_t last_log_rw = 0, last_log_rh = 0, last_log_ow = 0, last_log_oh = 0;
};

static Sgsr2State g_s2;

static void img_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags asp,
                        VkImageLayout old_l, VkImageLayout new_l,
                        VkPipelineStageFlags src_s, VkPipelineStageFlags dst_s,
                        VkAccessFlags src_a, VkAccessFlags dst_a) {
    if (old_l == new_l) return;
    VkImageMemoryBarrier b = {};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = src_a;
    b.dstAccessMask = dst_a;
    b.oldLayout = old_l;
    b.newLayout = new_l;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {asp, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, src_s, dst_s, 0, 0, nullptr, 0, nullptr, 1, &b);
}

static void mem_barrier(VkCommandBuffer cb,
                        VkPipelineStageFlags src_s, VkPipelineStageFlags dst_s,
                        VkAccessFlags src_a, VkAccessFlags dst_a) {
    VkMemoryBarrier mb = {};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = src_a;
    mb.dstAccessMask = dst_a;
    vkCmdPipelineBarrier(cb, src_s, dst_s, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

static void free_tex(TexBackend *d) {
    if (d->image) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
    }
    memset(d, 0, sizeof *d);
}

static void drop_images(void) {
    free_tex(&g_s2.ycocg);
    free_tex(&g_s2.mda);
    free_tex(&g_s2.mdca);
    free_tex(&g_s2.luma_hist[0]);
    free_tex(&g_s2.luma_hist[1]);
    free_tex(&g_s2.hist[0]);
    free_tex(&g_s2.hist[1]);
    free_tex(&g_s2.scene_out);
    free_tex(&g_s2.dummy_1x1);
    g_s2.rw = g_s2.rh = g_s2.ow = g_s2.oh = 0;
    g_s2.out_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    g_s2.hist_inited = false;
    g_s2.need_reset = true;
}

static void destroy_pipelines(void) {
    if (g_vk.dev) {
        if (g_s2.pipe_conv) vkDestroyPipeline(g_vk.dev, g_s2.pipe_conv, nullptr);
        if (g_s2.pipe_act)  vkDestroyPipeline(g_vk.dev, g_s2.pipe_act, nullptr);
        if (g_s2.pipe_up)   vkDestroyPipeline(g_vk.dev, g_s2.pipe_up, nullptr);
        if (g_s2.pl_conv)   vkDestroyPipelineLayout(g_vk.dev, g_s2.pl_conv, nullptr);
        if (g_s2.pl_act)    vkDestroyPipelineLayout(g_vk.dev, g_s2.pl_act, nullptr);
        if (g_s2.pl_up)     vkDestroyPipelineLayout(g_vk.dev, g_s2.pl_up, nullptr);
        if (g_s2.dsl_conv)  vkDestroyDescriptorSetLayout(g_vk.dev, g_s2.dsl_conv, nullptr);
        if (g_s2.dsl_act)   vkDestroyDescriptorSetLayout(g_vk.dev, g_s2.dsl_act, nullptr);
        if (g_s2.dsl_up)    vkDestroyDescriptorSetLayout(g_vk.dev, g_s2.dsl_up, nullptr);
        if (g_s2.smp_linear)  vkDestroySampler(g_vk.dev, g_s2.smp_linear, nullptr);
        if (g_s2.smp_nearest) vkDestroySampler(g_vk.dev, g_s2.smp_nearest, nullptr);
    }
    g_s2.pipe_conv = g_s2.pipe_act = g_s2.pipe_up = VK_NULL_HANDLE;
    g_s2.pl_conv = g_s2.pl_act = g_s2.pl_up = VK_NULL_HANDLE;
    g_s2.dsl_conv = g_s2.dsl_act = g_s2.dsl_up = VK_NULL_HANDLE;
    g_s2.smp_linear = g_s2.smp_nearest = VK_NULL_HANDLE;
    g_s2.pipes_ok = false;
    g_s2.pipes_failed = false;
}

static bool make_tex(TexBackend *d, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkCommandBuffer cb) {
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
    ci.usage = usage;
    VmaAllocationCreateInfo ai = {};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, nullptr) != VK_SUCCESS) {
        memset(d, 0, sizeof *d);
        return false;
    }
    d->format = fmt; d->width = w; d->height = h; d->depth = 1;
    d->layers = 1; d->levels = 1; d->samples = 1;
    d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(cb, d->image, d->aspect);
    return true;
}

static VkImageView view_2d(TexBackend *b, VkImageAspectFlags aspect) {
    static const VkComponentMapping id = {};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, aspect);
}

static bool make_pipe(const char *glsl, const char *name,
                      const VkDescriptorSetLayoutBinding *binds, uint32_t nbind,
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
    dci.pBindings = binds;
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
    if (g_s2.pipes_ok) return true;
    if (g_s2.pipes_failed) return false;

    VkSamplerCreateInfo sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    if (vkCreateSampler(g_vk.dev, &sci, nullptr, &g_s2.smp_linear) != VK_SUCCESS) goto fail;
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_NEAREST;
    if (vkCreateSampler(g_vk.dev, &sci, nullptr, &g_s2.smp_nearest) != VK_SUCCESS) goto fail;

    {
        static const VkDescriptorSetLayoutBinding b_conv[8] = {
            {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,         1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {7, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        static const VkDescriptorSetLayoutBinding b_act[6] = {
            {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,         1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        static const VkDescriptorSetLayoutBinding b_up[7] = {
            {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,         1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        if (!make_pipe(k_sgsr2_convert_glsl,  "sgsr2_convert.comp",  b_conv, 8, &g_s2.dsl_conv, &g_s2.pl_conv, &g_s2.pipe_conv) ||
            !make_pipe(k_sgsr2_activate_glsl, "sgsr2_activate.comp", b_act,  6, &g_s2.dsl_act,  &g_s2.pl_act,  &g_s2.pipe_act) ||
            !make_pipe(k_sgsr2_upscale_glsl,  "sgsr2_upscale.comp",  b_up,   7, &g_s2.dsl_up,   &g_s2.pl_up,   &g_s2.pipe_up)) {
            goto fail;
        }
    }
    g_s2.pipes_ok = true;
    return true;

fail:
    destroy_pipelines();
    g_s2.pipes_failed = true;
    LOG("[sgsr2] failed to create 3-pass YCoCg compute pipelines; falling back to stock\n");
    return false;
}

static bool ensure_images(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, VkCommandBuffer cb) {
    if (g_s2.scene_out.image && g_s2.rw == rw && g_s2.rh == rh && g_s2.ow == ow && g_s2.oh == oh) {
        return true;
    }
    drop_images();
    const VkImageUsageFlags iu = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!make_tex(&g_s2.ycocg,        rw, rh, VK_FORMAT_R32_UINT,           iu, cb) ||
        !make_tex(&g_s2.mda,          rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, iu, cb) ||
        !make_tex(&g_s2.mdca,         rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, iu, cb) ||
        !make_tex(&g_s2.luma_hist[0], rw, rh, VK_FORMAT_R32_UINT,           iu, cb) ||
        !make_tex(&g_s2.luma_hist[1], rw, rh, VK_FORMAT_R32_UINT,           iu, cb) ||
        !make_tex(&g_s2.hist[0],      ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, iu, cb) ||
        !make_tex(&g_s2.hist[1],      ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, iu, cb) ||
        !make_tex(&g_s2.scene_out,    ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, iu | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, cb) ||
        !make_tex(&g_s2.dummy_1x1,    1u, 1u, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, cb)) {
        drop_images();
        LOG("[sgsr2] image allocation failed for %ux%u -> %ux%u\n", rw, rh, ow, oh);
        return false;
    }
    g_s2.rw = rw; g_s2.rh = rh;
    g_s2.ow = ow; g_s2.oh = oh;
    g_s2.out_layout = VK_IMAGE_LAYOUT_GENERAL;
    g_s2.hist_inited = false;
    g_s2.need_reset = true;
    return true;
}

} // namespace

extern "C" void sgsr2_pass_on_reset(void) {
    drop_images();
    destroy_pipelines();
    g_s2.frame_idx = 0;
    g_s2.have_prev_jitter = false;
    g_s2.logged_once = false;
    g_s2.last_log_rw = g_s2.last_log_rh = g_s2.last_log_ow = g_s2.last_log_oh = 0;
}

extern "C" void sgsr2_pass_on_resize(void) {
    g_s2.need_reset = true;
}

extern "C" bool sgsr2_pass_dispatch(const Sgsr2FrameParams *p,
                                    TexBackend **out_tex,
                                    VkImageView *out_view) {
    if (!p || !p->cb || !p->color_img || !p->color_img->image ||
        !p->depth_img || !p->depth_img->image ||
        !p->mv_img || !p->mv_img->image ||
        p->render_w < 16u || p->render_h < 16u || p->out_w < 16u || p->out_h < 16u) {
        return false;
    }
    if (!ensure_pipelines() || !ensure_images(p->render_w, p->render_h, p->out_w, p->out_h, p->cb)) {
        return false;
    }

    VkCommandBuffer cb = p->cb;
    const uint32_t rw = p->render_w, rh = p->render_h;
    const uint32_t ow = p->out_w, oh = p->out_h;

    if (!g_s2.hist_inited) {
        VkClearColorValue zero = {};
        VkClearColorValue one = {};
        one.float32[0] = one.float32[1] = one.float32[2] = one.float32[3] = 1.0f;
        VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, g_s2.luma_hist[0].image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rng);
        vkCmdClearColorImage(cb, g_s2.luma_hist[1].image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rng);
        vkCmdClearColorImage(cb, g_s2.hist[0].image,      VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rng);
        vkCmdClearColorImage(cb, g_s2.hist[1].image,      VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rng);
        vkCmdClearColorImage(cb, g_s2.dummy_1x1.image,    VK_IMAGE_LAYOUT_GENERAL, &one,  1, &rng);
        mem_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        g_s2.hist_inited = true;
    }

    // Transition scene_out back from SHADER_READ_ONLY_OPTIMAL -> GENERAL before writing
    if (g_s2.out_layout != VK_IMAGE_LAYOUT_GENERAL) {
        img_barrier(cb, g_s2.scene_out.image, VK_IMAGE_ASPECT_COLOR_BIT,
                    g_s2.out_layout, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        g_s2.out_layout = VK_IMAGE_LAYOUT_GENERAL;
    }

    const int cur = (int)(g_s2.frame_idx & 1u);
    const int prv = 1 - cur;
    const bool do_reset = p->reset || g_s2.need_reset;
    g_s2.need_reset = false;

    float jcx = 0.0f, jcy = 0.0f;
    g_s2.prev_jx = p->jitter_x;
    g_s2.prev_jy = p->jitter_y;
    g_s2.have_prev_jitter = true;

    S2Ubo ubo = {};
    ubo.renderSize[0] = rw;
    ubo.renderSize[1] = rh;
    ubo.displaySize[0] = ow;
    ubo.displaySize[1] = oh;
    ubo.renderSizeRcp[0] = 1.0f / (float)rw;
    ubo.renderSizeRcp[1] = 1.0f / (float)rh;
    ubo.displaySizeRcp[0] = 1.0f / (float)ow;
    ubo.displaySizeRcp[1] = 1.0f / (float)oh;
    ubo.jitterOffset[0] = p->jitter_x;
    ubo.jitterOffset[1] = p->jitter_y;
    // fsr4_mv_reconstruct.comp outputs render-space pixel MVs (prev_uv - curr_uv) * renderSize.
    // sgsr2_convert.comp expects UV-space velocity after multiplying by mvScale.
    ubo.mvScale[0] = 1.0f / (float)rw;
    ubo.mvScale[1] = 1.0f / (float)rh;
    ubo.jitterCancel[0] = jcx;
    ubo.jitterCancel[1] = jcy;
    ubo.preExposure = 1.0f;
    ubo.cameraFovAngleHor = (isfinite(p->fov_x_rad) && p->fov_x_rad > 0.2f && p->fov_x_rad < 2.8f) ? p->fov_x_rad : 1.05f;
    ubo.flags = 1u /* has_depth */
              | (p->depth_reversed ? 2u : 0u)
              | (do_reset ? 8u : 0u)
              | ((p->reactive_img && p->reactive_img->image) ? 16u : 0u);
    VkSpan us = vk_transient_copy(&ubo, sizeof ubo, 256);

    VkImageView v_col   = view_2d(p->color_img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_dep   = view_2d(p->depth_img, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView v_mv    = view_2d(p->mv_img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_react = (p->reactive_img && p->reactive_img->image) ? view_2d(p->reactive_img, VK_IMAGE_ASPECT_COLOR_BIT)
                                                                      : view_2d(&g_s2.dummy_1x1, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_dum   = view_2d(&g_s2.dummy_1x1, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_yc    = view_2d(&g_s2.ycocg, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_mda   = view_2d(&g_s2.mda, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_mdca  = view_2d(&g_s2.mdca, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_lh_p  = view_2d(&g_s2.luma_hist[prv], VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_lh_c  = view_2d(&g_s2.luma_hist[cur], VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_hi_p  = view_2d(&g_s2.hist[prv], VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_hi_c  = view_2d(&g_s2.hist[cur], VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_out   = view_2d(&g_s2.scene_out, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!v_col || !v_dep || !v_mv || !v_yc || !v_mda || !v_mdca || !v_lh_p || !v_lh_c || !v_hi_p || !v_hi_c || !v_out) {
        return false;
    }

    VkDescriptorBufferInfo bi = {us.buf, us.off, sizeof ubo};

    // Pass 1: Convert (color + depth + MV + reactive -> R32UI YCoCg + MotionDepthAlpha)
    VkDescriptorSet ds_c = vk_alloc_set(g_s2.dsl_conv);
    VkDescriptorImageInfo ci_col   = {g_s2.smp_nearest, v_col,   VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ci_dep   = {g_s2.smp_nearest, v_dep,   VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ci_mv    = {g_s2.smp_nearest, v_mv,    VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ci_react = {g_s2.smp_nearest, v_react, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ci_exp   = {g_s2.smp_nearest, v_dum,   VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ci_yc    = {VK_NULL_HANDLE,   v_yc,    VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ci_mda   = {VK_NULL_HANDLE,   v_mda,   VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wc[8] = {};
    wc[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_c, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,         nullptr,  &bi, nullptr};
    wc[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_c, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ci_col,  nullptr, nullptr};
    wc[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_c, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ci_dep,  nullptr, nullptr};
    wc[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_c, 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ci_mv,   nullptr, nullptr};
    wc[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_c, 4, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ci_react,nullptr, nullptr};
    wc[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_c, 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ci_exp,  nullptr, nullptr};
    wc[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_c, 6, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &ci_yc,   nullptr, nullptr};
    wc[7] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_c, 7, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &ci_mda,  nullptr, nullptr};
    vkUpdateDescriptorSets(g_vk.dev, 8, wc, 0, nullptr);

    mem_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_s2.pipe_conv);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_s2.pl_conv, 0, 1, &ds_c, 0, nullptr);
    vkCmdDispatch(cb, (rw + 7u) / 8u, (rh + 7u) / 8u, 1u);

    // Pass 2: Activate (depth clip + luma history instability tracking)
    mem_barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    VkDescriptorSet ds_a = vk_alloc_set(g_s2.dsl_act);
    VkDescriptorImageInfo ai_lhp  = {g_s2.smp_nearest, v_lh_p, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ai_mda  = {g_s2.smp_nearest, v_mda,  VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ai_yc   = {g_s2.smp_nearest, v_yc,   VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ai_mdca = {VK_NULL_HANDLE,   v_mdca, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ai_lhc  = {VK_NULL_HANDLE,   v_lh_c, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wa[6] = {};
    wa[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_a, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,         nullptr,  &bi, nullptr};
    wa[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_a, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ai_lhp,  nullptr, nullptr};
    wa[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_a, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ai_mda,  nullptr, nullptr};
    wa[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_a, 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ai_yc,   nullptr, nullptr};
    wa[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_a, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &ai_mdca, nullptr, nullptr};
    wa[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_a, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &ai_lhc,  nullptr, nullptr};
    vkUpdateDescriptorSets(g_vk.dev, 6, wa, 0, nullptr);

    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_s2.pipe_act);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_s2.pl_act, 0, 1, &ds_a, 0, nullptr);
    vkCmdDispatch(cb, (rw + 7u) / 8u, (rh + 7u) / 8u, 1u);

    // Pass 3: Upscale (9-tap FastLanczos R32UI gather + variance clamp + temporal blend)
    mem_barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    VkDescriptorSet ds_u = vk_alloc_set(g_s2.dsl_up);
    VkDescriptorImageInfo ui_hp   = {g_s2.smp_linear,  v_hi_p, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ui_mdca = {g_s2.smp_linear,  v_mdca, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ui_yc   = {g_s2.smp_nearest, v_yc,   VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ui_hc   = {VK_NULL_HANDLE,   v_hi_c, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ui_out  = {VK_NULL_HANDLE,   v_out,  VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ui_exp  = {g_s2.smp_nearest, v_dum,  VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wu[7] = {};
    wu[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_u, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,         nullptr,  &bi, nullptr};
    wu[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_u, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ui_hp,   nullptr, nullptr};
    wu[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_u, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ui_mdca, nullptr, nullptr};
    wu[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_u, 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ui_yc,   nullptr, nullptr};
    wu[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_u, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &ui_hc,   nullptr, nullptr};
    wu[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_u, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &ui_out,  nullptr, nullptr};
    wu[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_u, 6, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ui_exp,  nullptr, nullptr};
    vkUpdateDescriptorSets(g_vk.dev, 7, wu, 0, nullptr);

    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_s2.pipe_up);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_s2.pl_up, 0, 1, &ds_u, 0, nullptr);
    vkCmdDispatch(cb, (ow + 7u) / 8u, (oh + 7u) / 8u, 1u);

    // Transition output image -> SHADER_READ_ONLY_OPTIMAL for RS_OUT composite sampling
    img_barrier(cb, g_s2.scene_out.image, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    g_s2.out_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    g_s2.frame_idx++;
    if (!g_s2.logged_once || rw != g_s2.last_log_rw || rh != g_s2.last_log_rh ||
        ow != g_s2.last_log_ow || oh != g_s2.last_log_oh) {
        g_s2.logged_once = true;
        g_s2.last_log_rw = rw; g_s2.last_log_rh = rh;
        g_s2.last_log_ow = ow; g_s2.last_log_oh = oh;
        LOG("[sgsr2] active: %ux%u -> %ux%u (fmt=RGBA16F, color_fmt=%d, revZ=%d, reactive=%d, layout=SHADER_READ_ONLY_OPTIMAL)\n",
            rw, rh, ow, oh, (int)p->color_img->format, p->depth_reversed ? 1 : 0,
            (p->reactive_img && p->reactive_img->image) ? 1 : 0);
    }

    if (out_tex) *out_tex = &g_s2.scene_out;
    if (out_view) *out_view = v_out;
    return true;
}
