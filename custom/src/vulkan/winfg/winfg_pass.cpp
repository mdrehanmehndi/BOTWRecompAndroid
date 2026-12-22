// SPDX-License-Identifier: MIT
// Clean-room Win-FG Native Model 3 + Experimental BOTW Hybrid Link-Shield 2x Frame Generation.
//
// Optical-flow shaders adapted from The412Banner/win-fg (MIT License, Copyright (c) 2026 The412Banner)
// and AMD FidelityFX SDK FSR3 Optical Flow algorithm (MIT License, Copyright (C) Advanced Micro Devices, Inc.).
// Zero Lossless.dll, zero proprietary binaries, zero global Vulkan loader / dlopen.
// All compute shaders use 0 bytes of shared memory (strictly under Adreno TBDR 8 KB rule).

#define WINFG_VULKAN 1
#include "winfg.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern "C" {
#include "custom_settings.h"
#include "rt.h"
#include "vulkan/shaders.h"
#include "vulkan/vk.h"
}

namespace {

enum {
    WFG_PYR_LEVELS  = 5u,   // 0=flow_base (<=1080p), 1=1/2, 2=1/4 (finest solved), 3=1/8 (GM reduce), 4=1/16 (coarsest)
    WFG_FLOW_FINEST = 2u,   // 1/4 res (~480x270 at 1080p -> fast ~2-3 ms/frame on Adreno 750)
    WFG_GM_LEVEL    = 3u,   // 1/8 res for C1 global-motion LK normal equations
    WFG_GM_NT       = 512u, // 8 groups * 64 threads (atomic-free partial sums)
    WFG_GM_STRIDE   = 32u,
    WFG_GM_SLOTS    = 4u,
    WFG_STAT_SLOTS  = 4u,
    WFG_MAX_FLOW_W  = 1920u,
    WFG_MAX_FLOW_H  = 1080u,
};

// ── Embedded GLSL 450 Shaders (MIT, subgroup-free, 0 B shared memory) ────────────────

static const char *k_of3_luma_glsl = R"GLSL(#version 450
// win-fg model 3 (MIT, adapted from AMD FidelityFX SDK PrepareLuma, Rec.709)
layout(local_size_x = 16, local_size_y = 16) in;
layout(set = 0, binding = 0) uniform sampler2D uSrc;
layout(set = 0, binding = 1, r32f) uniform writeonly image2D uDst;
void main() {
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    ivec2 dim = imageSize(uDst);
    if (gid.x >= dim.x || gid.y >= dim.y) return;
    vec2 uv = (vec2(gid) + 0.5) / vec2(dim);
    vec3 rgb = textureLod(uSrc, uv, 0.0).rgb;
    float y = dot(clamp(rgb, vec3(0.0), vec3(1.0)), vec3(0.2126, 0.7152, 0.0722));
    imageStore(uDst, gid, vec4(y, 0.0, 0.0, 0.0));
}
)GLSL";

static const char *k_wfg_copy_unorm_glsl = R"GLSL(#version 450
// UNORM-view compute copy+downsample (used only for _SRGB sources so hardware sRGB decode never runs)
layout(local_size_x = 16, local_size_y = 16) in;
layout(set = 0, binding = 0) uniform sampler2D uSrc;
layout(set = 0, binding = 1, rgba8) uniform writeonly image2D uDst;
void main() {
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    ivec2 dim = imageSize(uDst);
    if (gid.x >= dim.x || gid.y >= dim.y) return;
    vec2 uv = (vec2(gid) + 0.5) / vec2(dim);
    vec3 rgb = clamp(textureLod(uSrc, uv, 0.0).rgb, vec3(0.0), vec3(1.0));
    imageStore(uDst, gid, vec4(rgb, 1.0));
}
)GLSL";

static const char *k_wfg_luma_mean_glsl = R"GLSL(#version 450
// Tiny 1-workgroup mean luma reducer (0 B shared memory) for dark-fade & sudden-cut auto-pause
layout(local_size_x = 1, local_size_y = 1) in;
layout(set = 0, binding = 0) uniform sampler2D uCoarse;
layout(std430, set = 0, binding = 1) buffer LumaOut {
    uint st_fg; uint st_snap; uint st_halo; uint st_tot;
    float mean_luma; float pad0; float pad1; float pad2;
};
void main() {
    float acc = 0.0;
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 8; ++x) {
            vec2 uv = (vec2(float(x), float(y)) + 0.5) / 8.0;
            float v = textureLod(uCoarse, uv, 0.0).r;
            acc += (isnan(v) || isinf(v)) ? 0.0 : clamp(v, 0.0, 1.0);
        }
    }
    mean_luma = acc * (1.0 / 64.0);
}
)GLSL";

static const char *k_of3_downsample_glsl = R"GLSL(#version 450
// win-fg model 3 (MIT, adapted from AMD FidelityFX SDK 4-tap box pyramid reduce)
layout(local_size_x = 16, local_size_y = 16) in;
layout(set = 0, binding = 0) uniform sampler2D uSrc;
layout(set = 0, binding = 1, r32f) uniform writeonly image2D uDst;
void main() {
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    ivec2 dim = imageSize(uDst);
    if (gid.x >= dim.x || gid.y >= dim.y) return;
    vec2 srcDim = vec2(textureSize(uSrc, 0));
    vec2 base = (vec2(gid) * 2.0 + 1.0) / srcDim;
    vec2 h = 0.5 / srcDim;
    float a = textureLod(uSrc, base + vec2(-h.x, -h.y), 0.0).r;
    float b = textureLod(uSrc, base + vec2( h.x, -h.y), 0.0).r;
    float c = textureLod(uSrc, base + vec2(-h.x,  h.y), 0.0).r;
    float d = textureLod(uSrc, base + vec2( h.x,  h.y), 0.0).r;
    imageStore(uDst, gid, vec4((a + b + c + d) * 0.25, 0.0, 0.0, 0.0));
}
)GLSL";

static const char *k_of3_gm_reduce_glsl = R"GLSL(#version 450
// win-fg C1 (MIT, Baker & Matthews inverse-compositional LK affine normal equations, Huber M-estimator)
layout(local_size_x = 64) in;
const uint NT = 512u;
const uint STRIDE = 32u;
const float HUBER_C = 0.06;
layout(std140, set = 0, binding = 0) uniform GM {
    vec4 gmLin;
    vec4 gmLinT;
    vec4 gmApp;
    vec4 gmAppT;
};
layout(set = 0, binding = 1) uniform sampler2D uPrev;
layout(set = 0, binding = 2) uniform sampler2D uCurr;
layout(std430, set = 0, binding = 3) buffer Partials { float part[]; };
void main() {
    uint gtid = gl_GlobalInvocationID.x;
    if (gtid >= NT) return;
    ivec2 dim = textureSize(uPrev, 0);
    uint total = uint(dim.x) * uint(dim.y);
    vec2 invDim = 1.0 / vec2(dim);
    vec2 pcol0 = vec2(gmLin.x, gmLin.y);
    vec2 pcol1 = vec2(gmLin.z, gmLin.w);
    vec2 t = gmLinT.xy;
    float acc[32];
    for (uint k = 0u; k < STRIDE; ++k) acc[k] = 0.0;
    for (uint i = gtid; i < total; i += NT) {
        ivec2 px = ivec2(int(i % uint(dim.x)), int(i / uint(dim.x)));
        if (px.x < 1 || px.y < 1 || px.x >= dim.x - 1 || px.y >= dim.y - 1) continue;
        vec2 uv = (vec2(px) + 0.5) * invDim;
        vec2 q = uv - 0.5;
        vec2 uvSrc = uv + pcol0 * q.x + pcol1 * q.y + t;
        if (uvSrc.x < 0.0 || uvSrc.y < 0.0 || uvSrc.x > 1.0 || uvSrc.y > 1.0) continue;
        float T = textureLod(uPrev, uv, 0.0).r;
        float I = textureLod(uCurr, uvSrc, 0.0).r;
        float e = I - T;
        float Tx = (textureLod(uPrev, uv + vec2(invDim.x, 0.0), 0.0).r -
                    textureLod(uPrev, uv - vec2(invDim.x, 0.0), 0.0).r) * 0.5 / invDim.x;
        float Ty = (textureLod(uPrev, uv + vec2(0.0, invDim.y), 0.0).r -
                    textureLod(uPrev, uv - vec2(0.0, invDim.y), 0.0).r) * 0.5 / invDim.y;
        float ae = abs(e);
        float w = (ae <= HUBER_C) ? 1.0 : (HUBER_C / max(ae, 1e-6));
        float sd[6];
        sd[0] = Tx * q.x; sd[1] = Ty * q.x;
        sd[2] = Tx * q.y; sd[3] = Ty * q.y;
        sd[4] = Tx;       sd[5] = Ty;
        uint idx = 0u;
        for (uint r = 0u; r < 6u; ++r)
            for (uint c = r; c < 6u; ++c)
                acc[idx++] += w * sd[r] * sd[c];
        acc[21] += w * sd[0] * e;
        acc[22] += w * sd[1] * e;
        acc[23] += w * sd[2] * e;
        acc[24] += w * sd[3] * e;
        acc[25] += w * sd[4] * e;
        acc[26] += w * sd[5] * e;
        acc[27] += w;
        acc[28] += w * e * e;
    }
    uint base = gtid * STRIDE;
    for (uint k = 0u; k < STRIDE; ++k) part[base + k] = acc[k];
}
)GLSL";

static const char *k_of3_gm_prewarp_glsl = R"GLSL(#version 450
// win-fg C1 (MIT): stabilize curr luma pyramid level by inverse global affine
layout(local_size_x = 16, local_size_y = 16) in;
layout(std140, set = 0, binding = 0) uniform GM {
    vec4 gmLin;
    vec4 gmLinT;
    vec4 gmApp;
    vec4 gmAppT;
};
layout(set = 0, binding = 1) uniform sampler2D uCurr;
layout(set = 0, binding = 2, r32f) uniform writeonly image2D uDst;
void main() {
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    ivec2 dim = imageSize(uDst);
    if (gid.x >= dim.x || gid.y >= dim.y) return;
    vec2 uv = (vec2(gid) + 0.5) / vec2(dim);
    vec2 q = uv - 0.5;
    vec2 uvSrc = uv + vec2(gmApp.x, gmApp.y) * q.x + vec2(gmApp.z, gmApp.w) * q.y + gmAppT.xy;
    float v = textureLod(uCurr, uvSrc, 0.0).r;
    imageStore(uDst, gid, vec4(v, 0.0, 0.0, 0.0));
}
)GLSL";

static const char *k_of3_flow_glsl = R"GLSL(#version 450
// win-fg model 3 (MIT, adapted from AMD FidelityFX SDK Optical Flow coarse-to-fine SAD search)
layout(local_size_x = 16, local_size_y = 16) in;
layout(push_constant) uniform P { uint level; uint hasPred; uint finest; uint pad; } p;
layout(set = 0, binding = 0) uniform sampler2D uLumaPrev;
layout(set = 0, binding = 1) uniform sampler2D uLumaCurr;
layout(set = 0, binding = 2) uniform sampler2D uPredictor;
layout(set = 0, binding = 3, rgba16f) uniform writeonly image2D uFlow;
const int BR = 1;
const int SR = 3;
void main() {
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    ivec2 dim = imageSize(uFlow);
    if (gid.x >= dim.x || gid.y >= dim.y) return;
    vec2 invDim = 1.0 / vec2(dim);
    vec2 uv = (vec2(gid) + 0.5) * invDim;
    float toLevel = exp2(-float(p.level));
    vec2 predLevel = (p.hasPred != 0u) ? (textureLod(uPredictor, uv, 0.0).xy * toLevel) : vec2(0.0);
    float bestSad = 3.4e38;
    vec2 bestDisp = predLevel;
    for (int sy = -SR; sy <= SR; ++sy) {
        for (int sx = -SR; sx <= SR; ++sx) {
            vec2 cand = predLevel + vec2(float(sx), float(sy));
            float sad = 0.0;
            for (int by = -BR; by <= BR; ++by) {
                for (int bx = -BR; bx <= BR; ++bx) {
                    vec2 bo = vec2(float(bx), float(by));
                    float lp = textureLod(uLumaPrev, uv + bo * invDim, 0.0).r;
                    float lc = textureLod(uLumaCurr, uv + (bo + cand) * invDim, 0.0).r;
                    sad += abs(lp - lc);
                }
            }
            sad += 0.006 * (abs(float(sx)) + abs(float(sy)));
            if (sad < bestSad) { bestSad = sad; bestDisp = cand; }
        }
    }
    if (p.level == p.finest) {
        float sadC = bestSad;
        float sadXm = 0.0, sadXp = 0.0, sadYm = 0.0, sadYp = 0.0;
        for (int by = -BR; by <= BR; ++by) {
            for (int bx = -BR; bx <= BR; ++bx) {
                vec2 bo = vec2(float(bx), float(by));
                float lp = textureLod(uLumaPrev, uv + bo * invDim, 0.0).r;
                sadXm += abs(lp - textureLod(uLumaCurr, uv + (bo + bestDisp + vec2(-1.0, 0.0)) * invDim, 0.0).r);
                sadXp += abs(lp - textureLod(uLumaCurr, uv + (bo + bestDisp + vec2( 1.0, 0.0)) * invDim, 0.0).r);
                sadYm += abs(lp - textureLod(uLumaCurr, uv + (bo + bestDisp + vec2( 0.0,-1.0)) * invDim, 0.0).r);
                sadYp += abs(lp - textureLod(uLumaCurr, uv + (bo + bestDisp + vec2( 0.0, 1.0)) * invDim, 0.0).r);
            }
        }
        sadXm += 0.006; sadXp += 0.006; sadYm += 0.006; sadYp += 0.006;
        float dx = 0.0, dy = 0.0;
        float denomX = sadXm - 2.0 * sadC + sadXp;
        float denomY = sadYm - 2.0 * sadC + sadYp;
        if (denomX > 1e-6) dx = clamp(0.5 * (sadXm - sadXp) / denomX, -0.5, 0.5);
        if (denomY > 1e-6) dy = clamp(0.5 * (sadYm - sadYp) / denomY, -0.5, 0.5);
        bestDisp += vec2(dx, dy);
    }
    vec2 flowFull = bestDisp * exp2(float(p.level));
    imageStore(uFlow, gid, vec4(flowFull, -flowFull));
}
)GLSL";

static const char *k_of3_flowreg_glsl = R"GLSL(#version 450
// win-fg C2 (MIT, Zach-Pock-Bischof TV-L1 semi-implicit Jacobi flow regularization)
layout(local_size_x = 16, local_size_y = 16) in;
layout(push_constant) uniform P { float dt; float lambda; float edgeAlpha; float epsTV; } p;
layout(set = 0, binding = 0) uniform sampler2D uFlowIn;
layout(set = 0, binding = 1) uniform sampler2D uFlowObs;
layout(set = 0, binding = 2) uniform sampler2D uLuma;
layout(set = 0, binding = 3, rgba16f) uniform writeonly image2D uFlowOut;
vec4 fetchU(ivec2 q, ivec2 dim) { return texelFetch(uFlowIn, clamp(q, ivec2(0), dim - 1), 0); }
float fetchL(ivec2 q, ivec2 dim) { return texelFetch(uLuma, clamp(q, ivec2(0), dim - 1), 0).r; }
void main() {
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    ivec2 dim = textureSize(uFlowIn, 0);
    if (gid.x >= dim.x || gid.y >= dim.y) return;
    vec4 uC = fetchU(gid, dim);
    vec4 uL = fetchU(gid + ivec2(-1, 0), dim);
    vec4 uR = fetchU(gid + ivec2( 1, 0), dim);
    vec4 uU = fetchU(gid + ivec2( 0,-1), dim);
    vec4 uD = fetchU(gid + ivec2( 0, 1), dim);
    ivec2 ldim = textureSize(uLuma, 0);
    float gmag = 0.5 * length(vec2(fetchL(gid + ivec2(1,0), ldim) - fetchL(gid + ivec2(-1,0), ldim),
                                   fetchL(gid + ivec2(0,1), ldim) - fetchL(gid + ivec2(0,-1), ldim)));
    float g = clamp(exp(-p.edgeAlpha * gmag), 0.05, 1.0);
    vec4 dL = uL - uC, dR = uR - uC, dU = uU - uC, dD = uD - uC;
    float e2 = p.epsTV * p.epsTV;
    float wL = g * inversesqrt(dot(dL, dL) + e2);
    float wR = g * inversesqrt(dot(dR, dR) + e2);
    float wU = g * inversesqrt(dot(dU, dU) + e2);
    float wD = g * inversesqrt(dot(dD, dD) + e2);
    float sumW = wL + wR + wU + wD;
    vec4 uDiff = (uC + p.dt * (wL * uL + wR * uR + wU * uU + wD * uD)) / (1.0 + p.dt * sumW);
    vec4 f0 = texelFetch(uFlowObs, clamp(gid, ivec2(0), dim - 1), 0);
    float theta = p.dt * p.lambda;
    vec4 r = uDiff - f0;
    imageStore(uFlowOut, gid, uDiff - clamp(r, vec4(-theta), vec4(theta)));
}
)GLSL";

static const char *k_wfg_depth_cliff_glsl = R"GLSL(#version 450
// BOTW Hybrid Link-Shield Step A: 3x3 foreground depth dilation & depth-cliff map.
layout(local_size_x = 16, local_size_y = 16) in;
layout(push_constant) uniform P { float nearZ; float farZ; uint revZ; uint pad; } p;
layout(set = 0, binding = 0) uniform sampler2D uDepthCurr;
layout(set = 0, binding = 1) uniform sampler2D uDepthPrev;
layout(set = 0, binding = 2, rgba16f) uniform writeonly image2D uCliffOut; // .x=linCurr .y=min3x3 .z=cliff .w=linPrev
float linD(float rawZ) {
    float n = max(p.nearZ, 0.05);
    float f = max(p.farZ, n + 1.0);
    float z = clamp(rawZ, 0.0, 1.0);
    if (p.revZ != 0u) return (n * f) / max(n + z * (f - n), 1e-6);
    return (n * f) / max(f - z * (f - n), 1e-6);
}
void main() {
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    ivec2 dim = imageSize(uCliffOut);
    if (gid.x >= dim.x || gid.y >= dim.y) return;
    vec2 uv = (vec2(gid) + 0.5) / vec2(dim);
    vec2 inv = 1.0 / vec2(textureSize(uDepthCurr, 0));
    float dC = linD(textureLod(uDepthCurr, uv, 0.0).r);
    float dP = linD(textureLod(uDepthPrev, uv, 0.0).r);
    float dMin = dC;
    float dMax = dC;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            float d = linD(textureLod(uDepthCurr, uv + vec2(float(dx), float(dy)) * inv, 0.0).r);
            dMin = min(dMin, d);
            dMax = max(dMax, d);
        }
    }
    // Sharp foreground Link silhouette cliff only (never smooth grassy hillside slopes!)
    float relSpan = (dMax - dMin) / max(dMin, 0.5);
    float cliff = (dC < 6.5 && relSpan > 0.40 && dC <= dMin * 1.15) ? 1.0 : 0.0;
    imageStore(uCliffOut, gid, vec4(min(dC, 60000.0), min(dMin, 60000.0), cliff, min(dP, 60000.0)));
}
)GLSL";

static const char *k_of3_expand_glsl = R"GLSL(#version 450
// win-fg model 3 + BOTW Hybrid Link-Shield Step B (MIT): 5-tap median + C1 add-back + optional analytical MV fusion
layout(local_size_x = 16, local_size_y = 16) in;
layout(std140, set = 0, binding = 0) uniform GM {
    vec4 gmLin;
    vec4 gmLinT;
    vec4 gmApp;
    vec4 gmAppT;
};
layout(push_constant) uniform P { float mvScaleX; float mvScaleY; uint hybrid; uint pad; } p;
layout(set = 0, binding = 1) uniform sampler2D uFlowFine;
layout(set = 0, binding = 2) uniform sampler2D uAnaMv;     // fsr4_bridge R16G16F (prev - curr in render px)
layout(set = 0, binding = 3) uniform sampler2D uReactive;  // fsr4_bridge R8 reactive mask
layout(set = 0, binding = 4) uniform sampler2D uCliff;     // .x=linCurr .y=min3x3 .z=cliff .w=linPrev
layout(set = 0, binding = 5, rgba16f) uniform writeonly image2D uFwd; // F10 curr->prev (flow px, .w=fg_mask)
layout(set = 0, binding = 6, rgba16f) uniform writeonly image2D uBwd; // F01 prev->curr (flow px, .w=fg_mask)
float med5(float a, float b, float c, float d, float e) {
    float x, y;
    x = min(a,b); a = max(a,b); b = x;
    x = min(c,d); c = max(c,d); d = x;
    x = min(a,c); a = max(a,c); c = x;
    x = min(b,d); b = max(b,d); d = x;
    x = min(b,c); b = max(b,c); c = x;
    y = min(b, e); x = max(b, e);
    return min(max(y, c), x);
}
void main() {
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    ivec2 dim = imageSize(uFwd);
    if (gid.x >= dim.x || gid.y >= dim.y) return;
    vec2 uv = (vec2(gid) + 0.5) / vec2(dim);
    vec2 fs = 1.0 / vec2(textureSize(uFlowFine, 0));
    vec2 c  = textureLod(uFlowFine, uv, 0.0).xy;
    vec2 xm = textureLod(uFlowFine, uv - vec2(fs.x, 0.0), 0.0).xy;
    vec2 xp = textureLod(uFlowFine, uv + vec2(fs.x, 0.0), 0.0).xy;
    vec2 ym = textureLod(uFlowFine, uv - vec2(0.0, fs.y), 0.0).xy;
    vec2 yp = textureLod(uFlowFine, uv + vec2(0.0, fs.y), 0.0).xy;
    float fgMask = 0.0;
    vec2 d;
    if (p.hybrid != 0u) {
        vec4 cl = textureLod(uCliff, uv, 0.0);
        float dC = cl.x, dMin = cl.y, onCliff = cl.z;
        float react = textureLod(uReactive, uv, 0.0).r;
        // Depth-masked neighbor median: reject neighbors across a depth jump so grass never drags Link!
        float dXm = textureLod(uCliff, uv - vec2(fs.x, 0.0), 0.0).x;
        float dXp = textureLod(uCliff, uv + vec2(fs.x, 0.0), 0.0).x;
        float dYm = textureLod(uCliff, uv - vec2(0.0, fs.y), 0.0).x;
        float dYp = textureLod(uCliff, uv + vec2(0.0, fs.y), 0.0).x;
        float dLim = max(dC * 0.25, 0.6);
        if (abs(dXm - dC) > dLim) xm = c;
        if (abs(dXp - dC) > dLim) xp = c;
        if (abs(dYm - dC) > dLim) ym = c;
        if (abs(dYp - dC) > dLim) yp = c;
        d = vec2(med5(c.x, xm.x, xp.x, ym.x, yp.x), med5(c.y, xm.y, xp.y, ym.y, yp.y));
        bool inLinkBand = (abs(uv.x - 0.5) < 0.16 && uv.y > 0.25 && uv.y < 0.92);
        bool isFg = (onCliff > 0.5 && dC < 6.5 && dC <= dMin * 1.15) ||
                    (dC < 6.5 && inLinkBand && react >= 0.65);
        // Zero stale N-3 C1 global-motion affine in Hybrid mode (static world already has exact Frame N camera MV!).
        vec2 ofFull = d;
        if (isFg) {
            fgMask = 1.0;
            imageStore(uFwd, gid, vec4(-ofFull, 0.0, fgMask));
            imageStore(uBwd, gid, vec4( ofFull, 0.0, fgMask));
        } else {
            // Static world: anchor directly to exact analytical camera MV + clamped +-6 px residual
            vec2 ana = textureLod(uAnaMv, uv, 0.0).xy * vec2(p.mvScaleX, p.mvScaleY); // curr->prev in flow px
            vec2 resid = clamp(ofFull - (-ana), vec2(-6.0), vec2(6.0));
            vec2 f10 = ana - resid;
            imageStore(uFwd, gid, vec4( f10, 0.0, 0.0));
            imageStore(uBwd, gid, vec4(-f10, 0.0, 0.0));
        }
        return;
    }
    d = vec2(med5(c.x, xm.x, xp.x, ym.x, yp.x), med5(c.y, xm.y, xp.y, ym.y, yp.y));
    vec2 q = uv - 0.5;
    vec2 gpx = vec2(gmApp.x * q.x + gmApp.z * q.y + gmAppT.x,
                    gmApp.y * q.x + gmApp.w * q.y + gmAppT.y) * vec2(dim);
    mat2 A2 = mat2(1.0 + gmApp.x, gmApp.y, gmApp.z, 1.0 + gmApp.w);
    vec2 full = gpx + A2 * d; // prev->curr (F01)
    imageStore(uFwd, gid, vec4(-full, 0.0, 1.0)); // F10 curr->prev
    imageStore(uBwd, gid, vec4( full, 0.0, 1.0)); // F01 prev->curr
}
)GLSL";

static const char *k_wfg_synth_glsl = R"GLSL(#version 450
// win-fg synthesis (MIT, softmax-weighted backward warp + FB-consistency + BOTW 2-layer anti-halo Link-Shield)
layout(local_size_x = 16, local_size_y = 16) in;
layout(std140, set = 0, binding = 0) uniform U {
    float flowScale;
    float alpha;
    float beta;
    float lambda;
    float epsilon;
    float photoScale;
    uint  hybrid;
    uint  pad;
};
layout(set = 0, binding = 1) uniform sampler2D uPrev;
layout(set = 0, binding = 2) uniform sampler2D uCurr;
layout(set = 0, binding = 3) uniform sampler2D uFlowFwd; // F10 curr->prev
layout(set = 0, binding = 4) uniform sampler2D uFlowBwd; // F01 prev->curr
layout(set = 0, binding = 5) uniform sampler2D uCliff;   // .x=linCurr .y=min3x3 .z=cliff .w=linPrev
layout(set = 0, binding = 6) uniform sampler2D uReactive;
layout(set = 0, binding = 7, rgba8) uniform writeonly image2D uOut;
layout(std430, set = 0, binding = 8) buffer Stats { uint st_fg; uint st_snap; uint st_halo; uint st_tot; };
const vec3 LUMA = vec3(0.2126, 0.7152, 0.0722);
float luma(vec3 c) { return dot(c, LUMA); }
vec3 safeRgb(vec3 c) {
    vec3 s = vec3(isnan(c.r) || isinf(c.r) ? 0.0 : c.r,
                  isnan(c.g) || isinf(c.g) ? 0.0 : c.g,
                  isnan(c.b) || isinf(c.b) ? 0.0 : c.b);
    return clamp(s, vec3(0.0), vec3(1.0));
}
void main() {
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    ivec2 dim = imageSize(uOut);
    if (gid.x >= dim.x || gid.y >= dim.y) return;
    vec2 invDim = 1.0 / vec2(dim);
    vec2 uv = (vec2(gid) + 0.5) * invDim;

    vec4 sBwd = textureLod(uFlowBwd, uv, 0.0);
    vec4 sFwd = textureLod(uFlowFwd, uv, 0.0);
    vec2 F01 = sBwd.xy * flowScale * invDim;
    vec2 F10 = sFwd.xy * flowScale * invDim;
    const float kMaxFlow = 0.10;
    float m01 = length(F01); if (m01 > kMaxFlow) F01 *= kMaxFlow / m01;
    float m10 = length(F10); if (m10 > kMaxFlow) F10 *= kMaxFlow / m10;

    vec2 pA = clamp(uv - alpha * F01, vec2(0.0), vec2(1.0));
    vec2 pB = clamp(uv - (1.0 - alpha) * F10, vec2(0.0), vec2(1.0));
    vec3 C0 = textureLod(uPrev, pA, 0.0).rgb;
    vec3 C1 = textureLod(uCurr, pB, 0.0).rgb;
    vec3 prevC = textureLod(uPrev, uv, 0.0).rgb;
    vec3 currC = textureLod(uCurr, uv, 0.0).rgb;

    bool sampleStat = ((gid.x & 7) == 0 && (gid.y & 7) == 0);
    if (sampleStat) atomicAdd(st_tot, 1u);

    if (hybrid != 0u) {
        vec4 clC = textureLod(uCliff, uv, 0.0);
        float dC = clC.x, dMin = clC.y;
        float react = textureLod(uReactive, uv, 0.0).r;
        bool inLinkBand = (abs(uv.x - 0.5) < 0.16 && uv.y > 0.25 && uv.y < 0.92);
        bool isFg = (sBwd.w > 0.5) || (clC.z > 0.5 && dC < 6.5 && dC <= dMin * 1.15) ||
                    (dC < 6.5 && inLinkBand && react >= 0.65);
        float eA = abs(luma(C0) - luma(C1));
        float contentDiff = length(currC - prevC);
        if (isFg) {
            if (sampleStat) atomicAdd(st_fg, 1u);
            // Foreground Link layer: balanced snap gate eliminates double-image tear during fast camera spins!
            if (eA > 0.09 || contentDiff > 0.20) {
                if (sampleStat) atomicAdd(st_snap, 1u);
                imageStore(uOut, gid, vec4(safeRgb(currC), 1.0));
            } else {
                imageStore(uOut, gid, vec4(safeRgb(mix(C0, C1, alpha)), 1.0));
            }
            return;
        }
        // Background layer: reject any endpoint landing on a much closer foreground object (Link halo shield!)
        float dPrevSample = textureLod(uCliff, pA, 0.0).w;
        float dCurrSample = textureLod(uCliff, pB, 0.0).x;
        float thresh = dC * 0.80;
        bool badP = (dPrevSample < thresh);
        bool badC = (dCurrSample < thresh);
        if (badP && badC) {
            if (sampleStat) atomicAdd(st_halo, 1u);
            imageStore(uOut, gid, vec4(safeRgb(currC), 1.0));
        } else if (badP) {
            if (sampleStat) atomicAdd(st_halo, 1u);
            imageStore(uOut, gid, vec4(safeRgb(C1), 1.0));
        } else if (badC) {
            if (sampleStat) atomicAdd(st_halo, 1u);
            imageStore(uOut, gid, vec4(safeRgb(C0), 1.0));
        } else {
            float trust = 1.0 - smoothstep(0.05, 0.22, eA);
            vec3 outc = mix(mix(prevC, currC, alpha), mix(C0, C1, alpha), trust);
            imageStore(uOut, gid, vec4(safeRgb(outc), 1.0));
        }
        return;
    }

    // Standard Win-FG Model 3 softmax-weighted blend + photometric anti-ghost snap gate
    float eA = abs(luma(C0) - luma(textureLod(uCurr, clamp(pA + textureLod(uFlowBwd, pA, 0.0).xy * flowScale * invDim, vec2(0.0), vec2(1.0)), 0.0).rgb));
    float eB = abs(luma(C1) - luma(textureLod(uPrev, clamp(pB + textureLod(uFlowFwd, pB, 0.0).xy * flowScale * invDim, vec2(0.0), vec2(1.0)), 0.0).rgb));
    vec2 fbUv = clamp(uv + F01, vec2(0.0), vec2(1.0));
    float fbResid = length(F01 + textureLod(uFlowFwd, fbUv, 0.0).xy * flowScale * invDim);
    float consist = exp(-fbResid / (length(F01) + length(F10) + invDim.x));
    float Z0 = -(photoScale * eA + lambda * (1.0 - consist));
    float Z1 = -(photoScale * eB + lambda * (1.0 - consist));
    float zmax = max(Z0, Z1);
    float W0 = (1.0 - alpha) * exp(beta * (Z0 - zmax));
    float W1 = alpha * exp(beta * (Z1 - zmax));
    float Wsum = W0 + W1;
    vec3 warped = (Wsum > 1e-8) ? (W0 * C0 + W1 * C1) / Wsum : mix(C0, C1, alpha);
    vec3 crossfade = mix(prevC, currC, alpha);
    float photoErr = min(eA, eB);
    float trust = clamp(consist, 0.0, 1.0) * (1.0 - smoothstep(0.04, 0.18, photoErr)) * smoothstep(0.0, epsilon, Wsum);
    float contentDiff = length(currC - prevC);
    float snapToCurr = (1.0 - smoothstep(0.10, 0.25, trust)) * smoothstep(0.20, 0.40, contentDiff);
    if (sampleStat && snapToCurr > 0.5) atomicAdd(st_snap, 1u);
    crossfade = mix(crossfade, currC, snapToCurr);
    imageStore(uOut, gid, vec4(safeRgb(mix(crossfade, warped, trust)), 1.0));
}
)GLSL";

// ── State & Helper Structs ──────────────────────────────────────────────────────────

struct WfgPipe {
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
};

struct GmUbo {
    float gmLin[4];
    float gmLinT[4];
    float gmApp[4];
    float gmAppT[4];
};

struct GmSlot {
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation mem = nullptr;
    float *mapped = nullptr;
    bool written = false;
};

struct StatSlot {
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation mem = nullptr;
    uint8_t *mapped = nullptr; // 0..15: uint32_t st[4]; 16..19: float mean_luma
    bool written = false;
    bool luma_written = false;
};

struct WinFgState {
    bool pipes_ok = false;
    bool pipes_failed = false;

    VkSampler smp_lin = VK_NULL_HANDLE;
    VkSampler smp_near = VK_NULL_HANDLE;

    WfgPipe p_luma, p_copy_unorm, p_luma_mean, p_down, p_gm_red, p_gm_warp, p_flow, p_reg, p_cliff, p_expand, p_synth;

    uint32_t scene_w = 0, scene_h = 0;
    VkFormat scene_fmt = VK_FORMAT_UNDEFINED;
    int flow_scale_mode = -1;
    uint32_t flow_w = 0, flow_h = 0;
    uint32_t pyr_w[WFG_PYR_LEVELS] = {}, pyr_h[WFG_PYR_LEVELS] = {};

    TexBackend real_hist[2];        // Ping-pong flow-res real scenes (RGBA8_UNORM / BGRA8_UNORM)
    TexBackend out_gen;             // Flow-res generated midpoint frame (RGBA8_UNORM / BGRA8_UNORM)
    TexBackend luma_pyr[2][WFG_PYR_LEVELS]; // R32F luma pyramids
    TexBackend luma_warp[WFG_PYR_LEVELS];   // C1 stabilized curr luma levels
    TexBackend flow_lvl[WFG_PYR_LEVELS];    // Coarse-to-fine RGBA16F flow
    TexBackend flow_reg[2];                 // C2 TV-L1 ping-pong
    TexBackend flow_fwd, flow_bwd;          // Expanded full-flow res (F10, F01)
    TexBackend cliff_map;                   // BOTW Hybrid Link-Shield Step A
    TexBackend dummy_1x1;                   // Fallback RGBA8/R16G16F for non-hybrid bindings

    GmSlot gm_slots[WFG_GM_SLOTS];
    StatSlot stat_slots[WFG_STAT_SLOTS];
    uint32_t ring_idx = 0;
    GmUbo gm_cur = {};
    int gm_engaged = 0;

    bool have_prev = false;
    bool reset_pending = false;
    uint32_t valid_hist_frames = 0;
    uint32_t warmup_rem = 0;
    float prev_mean_luma = -1.0f;
    bool have_prev_luma = false;
    uint64_t frame_cnt = 0;
    VkImageLayout out_layout = VK_IMAGE_LAYOUT_UNDEFINED;

    // Non-blocking 2x4 GPU timestamp ring + 60-frame [winfg-prof] window
    VkQueryPool qp = VK_NULL_HANDLE;
    bool qp_tried = false;
    bool qp_used[4] = {};
    double gpu_ms_sum = 0.0;
    double last_gpu_ms = 0.0;
    uint32_t gpu_n = 0;
    uint32_t prof_gen = 0;
    uint64_t stat_fg = 0, stat_snap = 0, stat_halo = 0, stat_tot = 0;
    double real_fps = 0.0, pres_fps = 0.0;
    int last_eff_mult = WINFG_MULT_20X;
    float last_display_hz = 0.0f;
    bool hud_paused = false;
    bool hud_active = false;
    char pause_reason[20] = "idle";
};

static WinFgState g_wf;

static void free_tex(TexBackend *d) {
    if (d->image) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
    }
    memset(d, 0, sizeof *d);
}

static void drop_images(void) {
    for (int i = 0; i < 2; i++) free_tex(&g_wf.real_hist[i]);
    free_tex(&g_wf.out_gen);
    for (int h = 0; h < 2; h++)
        for (uint32_t l = 0; l < WFG_PYR_LEVELS; l++) free_tex(&g_wf.luma_pyr[h][l]);
    for (uint32_t l = 0; l < WFG_PYR_LEVELS; l++) {
        free_tex(&g_wf.luma_warp[l]);
        free_tex(&g_wf.flow_lvl[l]);
    }
    free_tex(&g_wf.flow_reg[0]);
    free_tex(&g_wf.flow_reg[1]);
    free_tex(&g_wf.flow_fwd);
    free_tex(&g_wf.flow_bwd);
    free_tex(&g_wf.cliff_map);
    free_tex(&g_wf.dummy_1x1);
    g_wf.scene_w = g_wf.scene_h = g_wf.flow_w = g_wf.flow_h = 0;
    g_wf.flow_scale_mode = -1;
    g_wf.have_prev = false;
    g_wf.valid_hist_frames = 0;
    g_wf.warmup_rem = 3u;
    g_wf.have_prev_luma = false;
    g_wf.prev_mean_luma = -1.0f;
    g_wf.out_layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

static void destroy_pipe(WfgPipe *p) {
    if (!g_vk.dev) return;
    if (p->pipe) vkDestroyPipeline(g_vk.dev, p->pipe, nullptr);
    if (p->pl)   vkDestroyPipelineLayout(g_vk.dev, p->pl, nullptr);
    if (p->dsl)  vkDestroyDescriptorSetLayout(g_vk.dev, p->dsl, nullptr);
    *p = WfgPipe{};
}

static void destroy_all(void) {
    drop_images();
    if (g_vk.dev) {
        destroy_pipe(&g_wf.p_luma);
        destroy_pipe(&g_wf.p_copy_unorm);
        destroy_pipe(&g_wf.p_luma_mean);
        destroy_pipe(&g_wf.p_down);
        destroy_pipe(&g_wf.p_gm_red);
        destroy_pipe(&g_wf.p_gm_warp);
        destroy_pipe(&g_wf.p_flow);
        destroy_pipe(&g_wf.p_reg);
        destroy_pipe(&g_wf.p_cliff);
        destroy_pipe(&g_wf.p_expand);
        destroy_pipe(&g_wf.p_synth);
        if (g_wf.smp_lin)  vkDestroySampler(g_vk.dev, g_wf.smp_lin, nullptr);
        if (g_wf.smp_near) vkDestroySampler(g_vk.dev, g_wf.smp_near, nullptr);
        if (g_wf.qp)       vkDestroyQueryPool(g_vk.dev, g_wf.qp, nullptr);
    }
    for (uint32_t i = 0; i < WFG_GM_SLOTS; i++) {
        if (g_wf.gm_slots[i].buf && g_vk.vma) vmaDestroyBuffer(g_vk.vma, g_wf.gm_slots[i].buf, g_wf.gm_slots[i].mem);
        g_wf.gm_slots[i] = GmSlot{};
    }
    for (uint32_t i = 0; i < WFG_STAT_SLOTS; i++) {
        if (g_wf.stat_slots[i].buf && g_vk.vma) vmaDestroyBuffer(g_vk.vma, g_wf.stat_slots[i].buf, g_wf.stat_slots[i].mem);
        g_wf.stat_slots[i] = StatSlot{};
    }
    g_wf = WinFgState{};
}

static bool make_tex(TexBackend *d, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkCommandBuffer cb) {
    memset(d, 0, sizeof *d);
    if (w < 1u) w = 1u;
    if (h < 1u) h = 1u;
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
    d->gpu_owned = true; d->uploaded = true;
    vk_image_init_layout(cb, d->image, d->aspect);
    return true;
}

static VkImageView view_2d_fmt(TexBackend *b, VkFormat fmt, VkImageAspectFlags asp) {
    static const VkComponentMapping id = {};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, fmt, 0, 1, 0, 1, id, asp);
}

static VkImageView view_2d(TexBackend *b, VkImageAspectFlags asp) {
    return view_2d_fmt(b, b->format, asp);
}

static VkFormat unorm_view_fmt(VkFormat f) {
    if (f == VK_FORMAT_R8G8B8A8_SRGB) return VK_FORMAT_R8G8B8A8_UNORM;
    if (f == VK_FORMAT_B8G8R8A8_SRGB) return VK_FORMAT_B8G8R8A8_UNORM;
    if (f == VK_FORMAT_A8B8G8R8_SRGB_PACK32) return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
    return f;
}

static bool make_pipe(WfgPipe *out, const char *glsl, const char *name,
                      const VkDescriptorSetLayoutBinding *binds, uint32_t nb, uint32_t pc_bytes) {
    size_t nwords = 0;
    uint32_t *spv = vk_glsl_to_spirv(glsl, STAGE_COMPUTE, name, &nwords);
    if (!spv || !nwords) { free(spv); return false; }
    VkShaderModule mod = vk_module(spv, nwords);
    free(spv);
    if (!mod) return false;
    VkDescriptorSetLayoutCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, nb, binds};
    if (vkCreateDescriptorSetLayout(g_vk.dev, &dci, nullptr, &out->dsl) != VK_SUCCESS) {
        vkDestroyShaderModule(g_vk.dev, mod, nullptr);
        return false;
    }
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, pc_bytes};
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0,
                                      1, &out->dsl, pc_bytes ? 1u : 0u, pc_bytes ? &pcr : nullptr};
    if (vkCreatePipelineLayout(g_vk.dev, &pci, nullptr, &out->pl) != VK_SUCCESS) {
        vkDestroyShaderModule(g_vk.dev, mod, nullptr);
        return false;
    }
    VkComputePipelineCreateInfo cci = {};
    cci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
    cci.layout = out->pl;
    VkResult r = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &cci, nullptr, &out->pipe);
    vkDestroyShaderModule(g_vk.dev, mod, nullptr);
    return r == VK_SUCCESS && out->pipe != VK_NULL_HANDLE;
}

static bool ensure_pipelines(void) {
    if (g_wf.pipes_ok) return true;
    if (g_wf.pipes_failed) return false;

    VkSamplerCreateInfo sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_LINEAR; sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(g_vk.dev, &sci, nullptr, &g_wf.smp_lin) != VK_SUCCESS) { g_wf.pipes_failed = true; return false; }
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    if (vkCreateSampler(g_vk.dev, &sci, nullptr, &g_wf.smp_near) != VK_SUCCESS) { g_wf.pipes_failed = true; return false; }

    auto B = [](uint32_t b, VkDescriptorType t) {
        return VkDescriptorSetLayoutBinding{b, t, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    };
    const VkDescriptorSetLayoutBinding b_luma[]   = {B(0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(1,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)};
    const VkDescriptorSetLayoutBinding b_lmean[]  = {B(0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(1,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)};
    const VkDescriptorSetLayoutBinding b_gmred[]  = {B(0,VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), B(1,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(2,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(3,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)};
    const VkDescriptorSetLayoutBinding b_gmwarp[] = {B(0,VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), B(1,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(2,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)};
    const VkDescriptorSetLayoutBinding b_flow[]   = {B(0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(1,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(2,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(3,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)};
    const VkDescriptorSetLayoutBinding b_cliff[]  = {B(0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(1,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(2,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)};
    const VkDescriptorSetLayoutBinding b_exp[]    = {B(0,VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), B(1,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(2,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(3,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(4,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(5,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE), B(6,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)};
    const VkDescriptorSetLayoutBinding b_synth[]  = {B(0,VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), B(1,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(2,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(3,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(4,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(5,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(6,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER), B(7,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE), B(8,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)};

    bool ok = make_pipe(&g_wf.p_luma,       k_of3_luma_glsl,       "of3_luma.comp",       b_luma,   2, 0) &&
              make_pipe(&g_wf.p_copy_unorm, k_wfg_copy_unorm_glsl, "wfg_copy_unorm.comp", b_luma,   2, 0) &&
              make_pipe(&g_wf.p_luma_mean,  k_wfg_luma_mean_glsl,  "wfg_luma_mean.comp",  b_lmean,  2, 0) &&
              make_pipe(&g_wf.p_down,       k_of3_downsample_glsl, "of3_downsample.comp", b_luma,   2, 0) &&
              make_pipe(&g_wf.p_gm_red,     k_of3_gm_reduce_glsl,  "of3_gm_reduce.comp",  b_gmred,  4, 0) &&
              make_pipe(&g_wf.p_gm_warp,    k_of3_gm_prewarp_glsl, "of3_gm_prewarp.comp", b_gmwarp, 3, 0) &&
              make_pipe(&g_wf.p_flow,       k_of3_flow_glsl,       "of3_flow.comp",       b_flow,   4, 16) &&
              make_pipe(&g_wf.p_reg,        k_of3_flowreg_glsl,    "of3_flowreg.comp",    b_flow,   4, 16) &&
              make_pipe(&g_wf.p_cliff,      k_wfg_depth_cliff_glsl,"wfg_depth_cliff.comp",b_cliff,  3, 16) &&
              make_pipe(&g_wf.p_expand,     k_of3_expand_glsl,     "of3_expand.comp",     b_exp,    7, 16) &&
              make_pipe(&g_wf.p_synth,      k_wfg_synth_glsl,      "wfg_synth.comp",      b_synth,  9, 0);

    // Host-visible ring buffers for C1 GM partials & [winfg-prof] stats
    VmaAllocationCreateInfo ai = {};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    for (uint32_t i = 0; i < WFG_GM_SLOTS && ok; i++) {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0,
                                  (VkDeviceSize)WFG_GM_NT * WFG_GM_STRIDE * sizeof(float),
                                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        VmaAllocationInfo info = {};
        ok = (vmaCreateBuffer(g_vk.vma, &bci, &ai, &g_wf.gm_slots[i].buf, &g_wf.gm_slots[i].mem, &info) == VK_SUCCESS);
        g_wf.gm_slots[i].mapped = (float *)info.pMappedData;
    }
    for (uint32_t i = 0; i < WFG_STAT_SLOTS && ok; i++) {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, 32u,
                                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                  VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        VmaAllocationInfo info = {};
        ok = (vmaCreateBuffer(g_vk.vma, &bci, &ai, &g_wf.stat_slots[i].buf, &g_wf.stat_slots[i].mem, &info) == VK_SUCCESS);
        g_wf.stat_slots[i].mapped = (uint8_t *)info.pMappedData;
        if (g_wf.stat_slots[i].mapped) memset(g_wf.stat_slots[i].mapped, 0, 32u);
    }
    if (!g_wf.qp_tried) {
        g_wf.qp_tried = true;
        if (g_vk.props.limits.timestampComputeAndGraphics && g_vk.props.limits.timestampPeriod > 0.0f) {
            VkQueryPoolCreateInfo qci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 8u, 0};
            if (vkCreateQueryPool(g_vk.dev, &qci, nullptr, &g_wf.qp) != VK_SUCCESS) g_wf.qp = VK_NULL_HANDLE;
        }
    }
    if (!ok) {
        g_wf.pipes_failed = true;
        LOG("[winfg] pipeline/buffer init failed\n");
        return false;
    }
    g_wf.pipes_ok = true;
    LOG("[winfg] Native Model 3 + Hybrid Link-Shield initialized (11 shaders, 0 B shared mem)\n");
    return true;
}

static VkFormat raw_unorm_fmt(VkFormat f) {
    if (f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_B8G8R8A8_UNORM) return VK_FORMAT_B8G8R8A8_UNORM;
    return VK_FORMAT_R8G8B8A8_UNORM;
}

static bool can_linear_blit_fmt(VkFormat src_fmt, VkFormat dst_fmt) {
    if (winfg_is_srgb_vk_format((uint32_t)src_fmt)) return false;
    VkFormatProperties sp = {}, dp = {};
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, src_fmt, &sp);
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, dst_fmt, &dp);
    return (sp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
           (sp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) &&
           (dp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
}

static bool ensure_images(uint32_t sw, uint32_t sh, VkFormat src_fmt, int flow_scale_mode, VkCommandBuffer cb) {
    VkFormat fmt = raw_unorm_fmt(src_fmt);
    if (g_wf.scene_w == sw && g_wf.scene_h == sh && g_wf.scene_fmt == fmt &&
        g_wf.flow_scale_mode == flow_scale_mode && g_wf.out_gen.image) return true;
    drop_images();
    // Allocate real_hist[0..1] AND out_gen at flow_w x flow_h (NOT 3000x2120!) -> cuts memory bandwidth ~3-4x!
    uint32_t fw = 0, fh = 0;
    winfg_compute_flow_dims(sw, sh, flow_scale_mode, &fw, &fh);
    const VkImageUsageFlags u_col = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const VkImageUsageFlags u_st  = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    bool ok = make_tex(&g_wf.real_hist[0], fw, fh, fmt, u_col, cb) &&
              make_tex(&g_wf.real_hist[1], fw, fh, fmt, u_col, cb) &&
              make_tex(&g_wf.out_gen,      fw, fh, fmt, u_col, cb) &&
              make_tex(&g_wf.dummy_1x1,    1u, 1u, VK_FORMAT_R16G16B16A16_SFLOAT, u_st | VK_IMAGE_USAGE_TRANSFER_DST_BIT, cb);
    for (uint32_t l = 0; l < WFG_PYR_LEVELS && ok; l++) {
        uint32_t lw = fw >> l, lh = fh >> l;
        if (lw < 4u) lw = 4u;
        if (lh < 4u) lh = 4u;
        g_wf.pyr_w[l] = lw;
        g_wf.pyr_h[l] = lh;
        ok = make_tex(&g_wf.luma_pyr[0][l], lw, lh, VK_FORMAT_R32_SFLOAT, u_st, cb) &&
             make_tex(&g_wf.luma_pyr[1][l], lw, lh, VK_FORMAT_R32_SFLOAT, u_st, cb) &&
             make_tex(&g_wf.luma_warp[l],   lw, lh, VK_FORMAT_R32_SFLOAT, u_st, cb) &&
             make_tex(&g_wf.flow_lvl[l],    lw, lh, VK_FORMAT_R16G16B16A16_SFLOAT, u_st | VK_IMAGE_USAGE_TRANSFER_DST_BIT, cb);
    }
    uint32_t rw = g_wf.pyr_w[WFG_FLOW_FINEST], rh = g_wf.pyr_h[WFG_FLOW_FINEST];
    ok = ok && make_tex(&g_wf.flow_reg[0], rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, u_st, cb) &&
               make_tex(&g_wf.flow_reg[1], rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, u_st, cb) &&
               make_tex(&g_wf.flow_fwd,    fw, fh, VK_FORMAT_R16G16B16A16_SFLOAT, u_st, cb) &&
               make_tex(&g_wf.flow_bwd,    fw, fh, VK_FORMAT_R16G16B16A16_SFLOAT, u_st, cb) &&
               make_tex(&g_wf.cliff_map,   rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, u_st, cb);
    if (!ok) { drop_images(); return false; }
    VkClearColorValue zero = {};
    VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, g_wf.real_hist[0].image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rng);
    vkCmdClearColorImage(cb, g_wf.real_hist[1].image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rng);
    vkCmdClearColorImage(cb, g_wf.out_gen.image,      VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rng);
    vkCmdClearColorImage(cb, g_wf.dummy_1x1.image,    VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rng);
    g_wf.scene_w = sw; g_wf.scene_h = sh;
    g_wf.scene_fmt = fmt;
    g_wf.flow_scale_mode = flow_scale_mode;
    g_wf.flow_w = fw; g_wf.flow_h = fh;
    g_wf.out_layout = VK_IMAGE_LAYOUT_GENERAL;
    LOG("[winfg] resized scene=%ux%u(fmt=%d) -> hist/flow=%ux%u(fmt=%d) finest=%ux%u scale_mode=%d\n",
        sw, sh, (int)src_fmt, fw, fh, (int)fmt, rw, rh, flow_scale_mode);
    return true;
}

static void mem_bar(VkCommandBuffer cb, VkPipelineStageFlags ss, VkPipelineStageFlags ds,
                    VkAccessFlags sa, VkAccessFlags da) {
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, sa, da};
    vkCmdPipelineBarrier(cb, ss, ds, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

// Double-precision 6x6 Gaussian elimination with partial pivoting for C1 LK global motion
static void solve_gm_partials(const float *part) {
    double sum[WFG_GM_STRIDE] = {};
    for (uint32_t t = 0; t < WFG_GM_NT; t++) {
        const float *p = part + t * WFG_GM_STRIDE;
        for (uint32_t k = 0; k < 29u; k++) sum[k] += (double)p[k];
    }
    double cov = sum[27];
    if (!isfinite(cov) || cov < 40.0) {
        g_wf.gm_engaged = 0;
        memset(&g_wf.gm_cur, 0, sizeof g_wf.gm_cur);
        return;
    }
    double A[6][7] = {};
    uint32_t idx = 0;
    for (int r = 0; r < 6; r++) {
        for (int c = r; c < 6; c++) {
            double v = sum[idx++];
            A[r][c] = v;
            A[c][r] = v;
        }
        A[r][r] += 1e-2; // ridge damping for numerical stability
        A[r][6] = -sum[21 + r];
    }
    for (int col = 0; col < 6; col++) {
        int piv = col;
        double best = fabs(A[col][col]);
        for (int r = col + 1; r < 6; r++) {
            if (fabs(A[r][col]) > best) { best = fabs(A[r][col]); piv = r; }
        }
        if (best < 1e-9) { g_wf.gm_engaged = 0; return; }
        if (piv != col) for (int c = col; c < 7; c++) { double tmp = A[col][c]; A[col][c] = A[piv][c]; A[piv][c] = tmp; }
        double d = A[col][col];
        for (int c = col; c < 7; c++) A[col][c] /= d;
        for (int r = 0; r < 6; r++) {
            if (r == col) continue;
            double f = A[r][col];
            for (int c = col; c < 7; c++) A[r][c] -= f * A[col][c];
        }
    }
    float p1 = (float)fmax(-0.15, fmin(0.15, A[0][6]));
    float p2 = (float)fmax(-0.15, fmin(0.15, A[1][6]));
    float p3 = (float)fmax(-0.15, fmin(0.15, A[2][6]));
    float p4 = (float)fmax(-0.15, fmin(0.15, A[3][6]));
    float tx = (float)fmax(-0.12, fmin(0.12, A[4][6]));
    float ty = (float)fmax(-0.12, fmin(0.12, A[5][6]));
    if (!isfinite(p1) || !isfinite(p2) || !isfinite(p3) || !isfinite(p4) || !isfinite(tx) || !isfinite(ty)) {
        g_wf.gm_engaged = 0;
        memset(&g_wf.gm_cur, 0, sizeof g_wf.gm_cur);
        return;
    }
    g_wf.gm_cur.gmApp[0] = g_wf.gm_cur.gmLin[0] = p1;
    g_wf.gm_cur.gmApp[1] = g_wf.gm_cur.gmLin[1] = p2;
    g_wf.gm_cur.gmApp[2] = g_wf.gm_cur.gmLin[2] = p3;
    g_wf.gm_cur.gmApp[3] = g_wf.gm_cur.gmLin[3] = p4;
    g_wf.gm_cur.gmAppT[0] = g_wf.gm_cur.gmLinT[0] = tx;
    g_wf.gm_cur.gmAppT[1] = g_wf.gm_cur.gmLinT[1] = ty;
    g_wf.gm_cur.gmLinT[2] = 1.0f;
    g_wf.gm_engaged = 1;
}

} // namespace

extern "C" bool winfg_is_enabled(void) {
    return custom_settings_get()->winfg_mode != WINFG_MODE_OFF;
}

extern "C" int winfg_mode_now(void) {
    return custom_settings_get()->winfg_mode;
}

extern "C" int winfg_mult_now(void) {
    return custom_settings_get()->winfg_mult;
}

extern "C" int winfg_flow_scale_now(void) {
    return custom_settings_get()->winfg_flow_scale;
}

extern "C" bool winfg_hud_sep_enabled(void) {
    return custom_settings_get()->winfg_hud_sep;
}

extern "C" void winfg_on_reset(void) {
    destroy_all();
}

extern "C" void winfg_on_resize(void) {
    drop_images();
    g_wf.reset_pending = true;
}

extern "C" void winfg_on_pause(const char *reason) {
    g_wf.hud_paused = true;
    g_wf.hud_active = false;
    g_wf.valid_hist_frames = 0;
    g_wf.warmup_rem = 3u;
    g_wf.have_prev = false;
    snprintf(g_wf.pause_reason, sizeof g_wf.pause_reason, "%s", (reason && *reason) ? reason : "menu/fade");
}

extern "C" void winfg_note_present_fps(double real_fps, double pres_fps, int eff_mult, float display_hz) {
    g_wf.real_fps = real_fps;
    g_wf.pres_fps = pres_fps;
    g_wf.last_eff_mult = eff_mult;
    if (display_hz > 0.0f) g_wf.last_display_hz = display_hz;
}

extern "C" void winfg_get_hud_info(WinFgHudInfo *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    const CustomSettings *cs = custom_settings_get();
    out->enabled = (cs->winfg_mode != WINFG_MODE_OFF);
    out->active = out->enabled && g_wf.hud_active && !g_wf.hud_paused;
    out->paused = out->enabled && g_wf.hud_paused;
    out->mode = cs->winfg_mode;
    out->req_mult = cs->winfg_mult;
    out->eff_mult = g_wf.last_eff_mult;
    out->flow_scale = cs->winfg_flow_scale;
    out->real_fps = (float)g_wf.real_fps;
    out->pres_fps = (float)g_wf.pres_fps;
    out->gpu_ms = (float)g_wf.last_gpu_ms;
    out->display_hz = g_wf.last_display_hz;
    snprintf(out->pause_reason, sizeof out->pause_reason, "%s", g_wf.pause_reason);
}

extern "C" void winfg_compute_midpoint_schedule_c(uint64_t now_ns, uint64_t last_real_ns,
                                                  uint64_t frame_dt_ns, uint64_t vsync_ns,
                                                  uint64_t anchor_ns,
                                                  uint64_t *out_gen_ns, uint64_t *out_real_ns) {
    winfg_compute_midpoint_schedule(now_ns, last_real_ns, frame_dt_ns, vsync_ns, anchor_ns, out_gen_ns, out_real_ns);
}

extern "C" bool winfg_dispatch(const WinFgFrameParams *p, TexBackend **out_gen, TexBackend **out_prev_real) {
    if (out_gen) *out_gen = nullptr;
    if (out_prev_real) *out_prev_real = nullptr;
    if (!p || !p->cb || !p->curr_scene || !p->curr_scene->image || p->mode == WINFG_MODE_OFF) return false;
    if (!ensure_pipelines() || !ensure_images(p->curr_scene->width, p->curr_scene->height, p->curr_scene->format, p->flow_scale, p->cb)) return false;

    VkCommandBuffer cb = p->cb;
    const uint32_t sw = g_wf.scene_w, sh = g_wf.scene_h;
    const uint32_t fw = g_wf.flow_w, fh = g_wf.flow_h;
    const int cur = (int)(g_wf.frame_cnt & 1u);
    const int prv = 1 - cur;
    const uint32_t rslot = g_wf.ring_idx;
    g_wf.ring_idx = (g_wf.ring_idx + 1u) % WFG_GM_SLOTS;

    // 1. Harvest C1 GM partials, [winfg-prof] stats, mean luma, and GPU timestamps from 3 frames ago (non-blocking!)
    if (g_wf.gm_slots[rslot].written && g_wf.gm_slots[rslot].mapped) {
        solve_gm_partials(g_wf.gm_slots[rslot].mapped);
    }
    if (g_wf.stat_slots[rslot].written && g_wf.stat_slots[rslot].mapped) {
        const uint32_t *st = (const uint32_t *)g_wf.stat_slots[rslot].mapped;
        g_wf.stat_fg   += st[0];
        g_wf.stat_snap += st[1];
        g_wf.stat_halo += st[2];
        g_wf.stat_tot  += st[3];
    }
    float sampled_luma = -1.0f;
    if (g_wf.stat_slots[rslot].luma_written && g_wf.stat_slots[rslot].mapped) {
        memcpy(&sampled_luma, g_wf.stat_slots[rslot].mapped + 16, sizeof(float));
    }
    if (g_wf.qp && g_wf.qp_used[rslot]) {
        uint64_t ts[2] = {};
        if (vkGetQueryPoolResults(g_vk.dev, g_wf.qp, rslot * 2u, 2u, sizeof ts, ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] >= ts[0]) {
            double ms = (double)(ts[1] - ts[0]) * (double)g_vk.props.limits.timestampPeriod * 1e-6;
            if (ms >= 0.0 && ms < 200.0) {
                g_wf.gpu_ms_sum += ms;
                g_wf.gpu_n++;
                g_wf.last_gpu_ms = g_wf.last_gpu_ms > 0.0 ? (g_wf.last_gpu_ms * 0.8 + ms * 0.2) : ms;
            }
        }
    }
    if (g_wf.qp) {
        vkCmdResetQueryPool(cb, g_wf.qp, rslot * 2u, 2u);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_wf.qp, rslot * 2u);
    }

    // 2. Format-converting linear downsample into real_hist[cur] (flow_w x flow_h) in ONE op!
    //    NEVER use raw vkCmdCopyImage across differing formats (e.g. A2B10G10R10 [64] -> RGBA8 [37])!
    VkImageLayout src_lay = p->curr_scene_readonly ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    bool use_blit = can_linear_blit_fmt(p->curr_scene->format, g_wf.real_hist[cur].format);
    if (use_blit) {
        mem_bar(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
        VkImageBlit bl = {};
        bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bl.srcOffsets[0] = {0, 0, 0};
        bl.srcOffsets[1] = {(int32_t)sw, (int32_t)sh, 1};
        bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bl.dstOffsets[0] = {0, 0, 0};
        bl.dstOffsets[1] = {(int32_t)fw, (int32_t)fh, 1};
        vkCmdBlitImage(cb, p->curr_scene->image, src_lay,
                       g_wf.real_hist[cur].image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        mem_bar(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    } else {
        // _SRGB source (or non-blittable): UNORM-view compute copy/downsample so hardware sRGB decode never runs!
        mem_bar(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        VkFormat uvf = unorm_view_fmt(p->curr_scene->format);
        VkDescriptorSet ds = vk_alloc_set(g_wf.p_copy_unorm.dsl);
        VkDescriptorImageInfo i0 = {g_wf.smp_lin, view_2d_fmt(p->curr_scene, uvf, VK_IMAGE_ASPECT_COLOR_BIT), src_lay};
        VkDescriptorImageInfo i1 = {VK_NULL_HANDLE, view_2d(&g_wf.real_hist[cur], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet ws[2] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &i0, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &i1, nullptr, nullptr},
        };
        vkUpdateDescriptorSets(g_vk.dev, 2, ws, 0, nullptr);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_copy_unorm.pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_copy_unorm.pl, 0, 1, &ds, 0, nullptr);
        vkCmdDispatch(cb, (fw + 15u) / 16u, (fh + 15u) / 16u, 1u);
        mem_bar(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }

    // 3. Extract luma pyramid level 0 & downsample levels 1..4 + mean luma fade/cut probe
    {
        VkDescriptorSet ds = vk_alloc_set(g_wf.p_luma.dsl);
        VkDescriptorImageInfo i0 = {g_wf.smp_lin, view_2d(&g_wf.real_hist[cur], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo i1 = {VK_NULL_HANDLE, view_2d(&g_wf.luma_pyr[cur][0], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet ws[2] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &i0, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &i1, nullptr, nullptr},
        };
        vkUpdateDescriptorSets(g_vk.dev, 2, ws, 0, nullptr);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_luma.pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_luma.pl, 0, 1, &ds, 0, nullptr);
        vkCmdDispatch(cb, (fw + 15u) / 16u, (fh + 15u) / 16u, 1u);
    }
    for (uint32_t l = 1; l < WFG_PYR_LEVELS; l++) {
        mem_bar(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        VkDescriptorSet ds = vk_alloc_set(g_wf.p_down.dsl);
        VkDescriptorImageInfo i0 = {g_wf.smp_lin, view_2d(&g_wf.luma_pyr[cur][l - 1], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo i1 = {VK_NULL_HANDLE, view_2d(&g_wf.luma_pyr[cur][l], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet ws[2] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &i0, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &i1, nullptr, nullptr},
        };
        vkUpdateDescriptorSets(g_vk.dev, 2, ws, 0, nullptr);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_down.pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_down.pl, 0, 1, &ds, 0, nullptr);
        vkCmdDispatch(cb, (g_wf.pyr_w[l] + 15u) / 16u, (g_wf.pyr_h[l] + 15u) / 16u, 1u);
    }
    // Mean luma probe into stat_slots[rslot] offset 16 (tiny 1x1 dispatch, 0 B shared mem)
    {
        mem_bar(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        VkDescriptorSet ds = vk_alloc_set(g_wf.p_luma_mean.dsl);
        VkDescriptorImageInfo i0 = {g_wf.smp_lin, view_2d(&g_wf.luma_pyr[cur][WFG_PYR_LEVELS - 1], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo b1 = {g_wf.stat_slots[rslot].buf, 0, 32u};
        VkWriteDescriptorSet ws[2] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &i0, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &b1, nullptr},
        };
        vkUpdateDescriptorSets(g_vk.dev, 2, ws, 0, nullptr);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_luma_mean.pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_luma_mean.pl, 0, 1, &ds, 0, nullptr);
        vkCmdDispatch(cb, 1u, 1u, 1u);
        g_wf.stat_slots[rslot].luma_written = true;
    }

    // Dark-fade / sudden-cut / reset warmup gate (skip 3 frames on black fade, cut, or resize!)
    bool ext_reset = g_wf.reset_pending;
    g_wf.reset_pending = false;
    bool fade_skip = winfg_update_fade_cut_gate(sampled_luma, g_wf.prev_mean_luma, g_wf.have_prev_luma,
                                                ext_reset, &g_wf.warmup_rem, &g_wf.valid_hist_frames);
    if (sampled_luma >= 0.0f && isfinite(sampled_luma)) {
        g_wf.prev_mean_luma = sampled_luma;
        g_wf.have_prev_luma = true;
    }

    if (!g_wf.have_prev || fade_skip || p->copy_only) {
        if (!g_wf.have_prev) g_wf.have_prev = true;
        if (fade_skip) {
            g_wf.hud_paused = true;
            g_wf.hud_active = false;
            snprintf(g_wf.pause_reason, sizeof g_wf.pause_reason, "%s",
                     (sampled_luma >= 0.0f && sampled_luma < 0.04f) ? "dark fade" : "warmup");
        }
        g_wf.frame_cnt++;
        if (g_wf.qp) {
            vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_wf.qp, rslot * 2u + 1u);
            g_wf.qp_used[rslot] = false;
        }
        return p->copy_only && !fade_skip;
    }

    g_wf.hud_paused = false;
    g_wf.hud_active = true;
    g_wf.pause_reason[0] = '\0';

    mem_bar(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    // 4. C1 Global-Motion normal equations reduce (at 1/8 res) + pre-warp curr levels (skipped in HYBRID_LINK: exact Frame N camera MV!)
    const bool hybrid = (p->mode == WINFG_MODE_HYBRID_LINK && p->bridge && p->bridge->valid &&
                         p->bridge->mv_img && p->bridge->mv_img->image &&
                         p->bridge->curr_depth_img && p->bridge->curr_depth_img->image &&
                         p->bridge->prev_depth_img && p->bridge->prev_depth_img->image &&
                         p->bridge->reactive_img && p->bridge->reactive_img->image);
    GmUbo gm_active = hybrid ? GmUbo{} : g_wf.gm_cur;
    if (hybrid) g_wf.gm_engaged = 0;
    VkSpan gm_span = vk_transient_copy(&gm_active, sizeof gm_active, 256);
    if (!hybrid) {
        VkDescriptorSet ds = vk_alloc_set(g_wf.p_gm_red.dsl);
        VkDescriptorBufferInfo bu = {gm_span.buf, gm_span.off, sizeof gm_active};
        VkDescriptorImageInfo ip = {g_wf.smp_lin, view_2d(&g_wf.luma_pyr[prv][WFG_GM_LEVEL], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo ic = {g_wf.smp_lin, view_2d(&g_wf.luma_pyr[cur][WFG_GM_LEVEL], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo bp = {g_wf.gm_slots[rslot].buf, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet ws[4] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bu, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ip, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ic, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bp, nullptr},
        };
        vkUpdateDescriptorSets(g_vk.dev, 4, ws, 0, nullptr);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_gm_red.pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_gm_red.pl, 0, 1, &ds, 0, nullptr);
        vkCmdDispatch(cb, WFG_GM_NT / 64u, 1u, 1u);
        g_wf.gm_slots[rslot].written = true;
        for (uint32_t l = WFG_PYR_LEVELS; l-- > WFG_FLOW_FINEST; ) {
            VkDescriptorSet ds2 = vk_alloc_set(g_wf.p_gm_warp.dsl);
            VkDescriptorBufferInfo bu2 = {gm_span.buf, gm_span.off, sizeof gm_active};
            VkDescriptorImageInfo ic2 = {g_wf.smp_lin, view_2d(&g_wf.luma_pyr[cur][l], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo iw2 = {VK_NULL_HANDLE, view_2d(&g_wf.luma_warp[l], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet ws2[3] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds2, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bu2, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds2, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ic2, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds2, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &iw2, nullptr, nullptr},
            };
            vkUpdateDescriptorSets(g_vk.dev, 3, ws2, 0, nullptr);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_gm_warp.pipe);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_gm_warp.pl, 0, 1, &ds2, 0, nullptr);
            vkCmdDispatch(cb, (g_wf.pyr_w[l] + 15u) / 16u, (g_wf.pyr_h[l] + 15u) / 16u, 1u);
        }
    }

    // 5. Coarse-to-fine SAD block search (levels 4 -> 3 -> 2)
    for (int l = (int)WFG_PYR_LEVELS - 1; l >= (int)WFG_FLOW_FINEST; l--) {
        mem_bar(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        bool has_pred = (l < (int)WFG_PYR_LEVELS - 1);
        VkDescriptorSet ds = vk_alloc_set(g_wf.p_flow.dsl);
        VkDescriptorImageInfo ip = {g_wf.smp_lin, view_2d(&g_wf.luma_pyr[prv][l], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo ic = {g_wf.smp_lin, view_2d(hybrid ? &g_wf.luma_pyr[cur][l] : &g_wf.luma_warp[l], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo ir = {g_wf.smp_lin, view_2d(has_pred ? &g_wf.flow_lvl[l + 1] : &g_wf.dummy_1x1, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo io = {VK_NULL_HANDLE, view_2d(&g_wf.flow_lvl[l], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet ws[4] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ip, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ic, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ir, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &io, nullptr, nullptr},
        };
        vkUpdateDescriptorSets(g_vk.dev, 4, ws, 0, nullptr);
        uint32_t pc[4] = {(uint32_t)l, has_pred ? 1u : 0u, WFG_FLOW_FINEST, 0u};
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_flow.pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_flow.pl, 0, 1, &ds, 0, nullptr);
        vkCmdPushConstants(cb, g_wf.p_flow.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
        vkCmdDispatch(cb, (g_wf.pyr_w[l] + 15u) / 16u, (g_wf.pyr_h[l] + 15u) / 16u, 1u);
    }

    // 6. C2 TV-L1 semi-implicit flow regularization (2 Jacobi iterations ping-ponging flow_reg[0..1])
    uint32_t rw = g_wf.pyr_w[WFG_FLOW_FINEST], rh = g_wf.pyr_h[WFG_FLOW_FINEST];
    for (int it = 0; it < 2; it++) {
        mem_bar(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        TexBackend *fin = (it == 0) ? &g_wf.flow_lvl[WFG_FLOW_FINEST] : &g_wf.flow_reg[0];
        TexBackend *fout = (it == 0) ? &g_wf.flow_reg[0] : &g_wf.flow_reg[1];
        VkDescriptorSet ds = vk_alloc_set(g_wf.p_reg.dsl);
        VkDescriptorImageInfo i0 = {g_wf.smp_near, view_2d(fin, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo i1 = {g_wf.smp_near, view_2d(&g_wf.flow_lvl[WFG_FLOW_FINEST], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo i2 = {g_wf.smp_near, view_2d(&g_wf.luma_pyr[prv][WFG_FLOW_FINEST], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo i3 = {VK_NULL_HANDLE, view_2d(fout, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet ws[4] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &i0, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &i1, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &i2, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &i3, nullptr, nullptr},
        };
        vkUpdateDescriptorSets(g_vk.dev, 4, ws, 0, nullptr);
        float rpc[4] = {0.25f, 0.35f, 12.0f, 0.5f};
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_reg.pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_reg.pl, 0, 1, &ds, 0, nullptr);
        vkCmdPushConstants(cb, g_wf.p_reg.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof rpc, rpc);
        vkCmdDispatch(cb, (rw + 15u) / 16u, (rh + 15u) / 16u, 1u);
    }

    // 7. BOTW Hybrid Link-Shield Step A: 3x3 foreground depth dilation & depth-cliff map
    if (hybrid) {
        VkDescriptorSet ds = vk_alloc_set(g_wf.p_cliff.dsl);
        VkDescriptorImageInfo idc = {g_wf.smp_near, view_2d(p->bridge->curr_depth_img, VK_IMAGE_ASPECT_DEPTH_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo idp = {g_wf.smp_near, view_2d(p->bridge->prev_depth_img, VK_IMAGE_ASPECT_DEPTH_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo io  = {VK_NULL_HANDLE, view_2d(&g_wf.cliff_map, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet ws[3] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &idc, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &idp, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &io, nullptr, nullptr},
        };
        vkUpdateDescriptorSets(g_vk.dev, 3, ws, 0, nullptr);
        struct { float nz, fz; uint32_t rev, pad; } cp = {p->bridge->near_z, p->bridge->far_z, p->bridge->depth_reversed ? 1u : 0u, 0u};
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_cliff.pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_cliff.pl, 0, 1, &ds, 0, nullptr);
        vkCmdPushConstants(cb, g_wf.p_cliff.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof cp, &cp);
        vkCmdDispatch(cb, (rw + 15u) / 16u, (rh + 15u) / 16u, 1u);
    }

    mem_bar(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    // 8. Expand + 5-tap median (depth-masked in Hybrid mode!) + C1 add-back + analytical MV fusion
    {
        VkDescriptorSet ds = vk_alloc_set(g_wf.p_expand.dsl);
        VkDescriptorBufferInfo bu = {gm_span.buf, gm_span.off, sizeof g_wf.gm_cur};
        VkDescriptorImageInfo ifl = {g_wf.smp_lin, view_2d(&g_wf.flow_reg[1], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo imv = {g_wf.smp_lin, view_2d(hybrid ? p->bridge->mv_img : &g_wf.dummy_1x1, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo ire = {g_wf.smp_lin, view_2d(hybrid ? p->bridge->reactive_img : &g_wf.dummy_1x1, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo icl = {g_wf.smp_near, view_2d(hybrid ? &g_wf.cliff_map : &g_wf.dummy_1x1, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo ofw = {VK_NULL_HANDLE, view_2d(&g_wf.flow_fwd, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo obw = {VK_NULL_HANDLE, view_2d(&g_wf.flow_bwd, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet ws[7] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bu, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ifl, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &imv, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ire, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 4, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &icl, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ofw, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 6, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &obw, nullptr, nullptr},
        };
        vkUpdateDescriptorSets(g_vk.dev, 7, ws, 0, nullptr);
        float msx = hybrid ? ((float)fw / fmaxf((float)p->bridge->render_w, 1.0f)) : 1.0f;
        float msy = hybrid ? ((float)fh / fmaxf((float)p->bridge->render_h, 1.0f)) : 1.0f;
        struct { float sx, sy; uint32_t hyb, pad; } ep = {msx, msy, hybrid ? 1u : 0u, 0u};
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_expand.pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_expand.pl, 0, 1, &ds, 0, nullptr);
        vkCmdPushConstants(cb, g_wf.p_expand.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof ep, &ep);
        vkCmdDispatch(cb, (fw + 15u) / 16u, (fh + 15u) / 16u, 1u);
    }

    // Clear stats buffer for this ring slot before synth
    vkCmdFillBuffer(cb, g_wf.stat_slots[rslot].buf, 0, 16u, 0u);
    mem_bar(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    // 9. Synthesis (softmax-weighted warp / two-layer BOTW anti-halo Link-Shield)
    {
        struct { float fs, alpha, beta, lambda, eps, photo; uint32_t hyb, pad; } su = {
            1.0f, // out_gen is fw x fh (same pixel grid as flow_fwd/flow_bwd!)
            (p->alpha >= 0.25f && p->alpha <= 0.75f) ? p->alpha : 0.48f,
            4.0f, 0.5f, 0.05f, 4.0f, hybrid ? 1u : 0u, 0u
        };
        VkSpan s_span = vk_transient_copy(&su, sizeof su, 256);
        VkDescriptorSet ds = vk_alloc_set(g_wf.p_synth.dsl);
        VkDescriptorBufferInfo bu = {s_span.buf, s_span.off, sizeof su};
        VkDescriptorImageInfo ip = {g_wf.smp_lin, view_2d(&g_wf.real_hist[prv], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo ic = {g_wf.smp_lin, view_2d(&g_wf.real_hist[cur], VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo ifw = {g_wf.smp_lin, view_2d(&g_wf.flow_fwd, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo ibw = {g_wf.smp_lin, view_2d(&g_wf.flow_bwd, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo icl = {g_wf.smp_near, view_2d(hybrid ? &g_wf.cliff_map : &g_wf.dummy_1x1, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo ire = {g_wf.smp_lin, view_2d(hybrid ? p->bridge->reactive_img : &g_wf.dummy_1x1, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo iout = {VK_NULL_HANDLE, view_2d(&g_wf.out_gen, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo bst = {g_wf.stat_slots[rslot].buf, 0, 16u};
        VkWriteDescriptorSet ws[9] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bu, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ip, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ic, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ifw, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 4, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ibw, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &icl, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 6, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ire, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 7, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &iout, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 8, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bst, nullptr},
        };
        vkUpdateDescriptorSets(g_vk.dev, 9, ws, 0, nullptr);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_synth.pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_wf.p_synth.pl, 0, 1, &ds, 0, nullptr);
        vkCmdDispatch(cb, (fw + 15u) / 16u, (fh + 15u) / 16u, 1u);
        g_wf.stat_slots[rslot].written = true;
    }

    mem_bar(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);

    if (g_wf.qp) {
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_wf.qp, rslot * 2u + 1u);
        g_wf.qp_used[rslot] = true;
    }

    // Continuous 2-second [winfg-prof] telemetry
    g_wf.prof_gen++;
    if (g_wf.prof_gen >= 60u) {
        double gpu_ms = g_wf.gpu_n ? (g_wf.gpu_ms_sum / g_wf.gpu_n) : 0.0;
        double tot = g_wf.stat_tot ? (double)g_wf.stat_tot : 1.0;
        double fg_pct   = 100.0 * (double)g_wf.stat_fg   / tot;
        double snap_pct = 100.0 * (double)g_wf.stat_snap / tot;
        double halo_pct = 100.0 * (double)g_wf.stat_halo / tot;
        LOG("[winfg-prof] mode=%s mult=%s flow=%ux%u hud_sep=%d res=%ux%u->%ux%u real_fps=%.1f pres_fps=%.1f hz=%.0f | gpu_ms=%.1f | gen=%u fg_pct=%.1f%% snap_pct=%.1f%% halo_rej=%.1f%% gm=%d paced=%d\n",
            hybrid ? "HYBRID_LINK" : "FAST_2X",
            (p->mult == WINFG_MULT_15X) ? "1.5x" : "2.0x",
            fw, fh,
            p->hud_sep_active ? 1 : 0, sw, sh, p->disp_w, p->disp_h,
            g_wf.real_fps, g_wf.pres_fps, g_wf.last_display_hz, gpu_ms,
            g_wf.prof_gen, fg_pct, snap_pct, halo_pct,
            g_wf.gm_engaged, p->paced ? 1 : 0);
        fflush(stderr);
        g_wf.prof_gen = 0;
        g_wf.gpu_ms_sum = 0.0; g_wf.gpu_n = 0;
        g_wf.stat_fg = g_wf.stat_snap = g_wf.stat_halo = g_wf.stat_tot = 0;
    }

    g_wf.frame_cnt++;
    if (out_gen) *out_gen = &g_wf.out_gen;
    if (out_prev_real) *out_prev_real = &g_wf.real_hist[prv];
    return true;
}
