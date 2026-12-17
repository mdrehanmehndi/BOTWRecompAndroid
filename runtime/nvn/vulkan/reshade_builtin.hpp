#pragma once

namespace reshade_builtin {

static const char *const kReShadeUI_fxh = R"fxh(
#pragma once

#ifndef __RESHADE__
#define __RESHADE__ 50900
#endif
#ifndef __RESHADE_PERFORMANCE_MODE__
#define __RESHADE_PERFORMANCE_MODE__ 0
#endif

#if !defined(__VENDOR__)
#define __VENDOR__ 0
#endif
#if !defined(__DEVICE__)
#define __DEVICE__ 0
#endif
#if !defined(__RENDERER__)
#define __RENDERER__ 0x20000
#endif

#define UI_CATEGORY(name) < ui_category = name; >
)fxh";

static const char *const kReShade_fxh = R"fxh(
// BOTW_RESHADE_V3
#pragma once

#if !defined(__RESHADE__) || __RESHADE__ < 30000
#ifndef __RESHADE__
#define __RESHADE__ 50900
#endif
#endif

#ifndef BUFFER_WIDTH
#define BUFFER_WIDTH 1280
#endif
#ifndef BUFFER_HEIGHT
#define BUFFER_HEIGHT 720
#endif
#ifndef BUFFER_RCP_WIDTH
#define BUFFER_RCP_WIDTH (1.0 / BUFFER_WIDTH)
#endif
#ifndef BUFFER_RCP_HEIGHT
#define BUFFER_RCP_HEIGHT (1.0 / BUFFER_HEIGHT)
#endif

#define BUFFER_PIXEL_SIZE float2(BUFFER_RCP_WIDTH, BUFFER_RCP_HEIGHT)
#define BUFFER_SCREEN_SIZE float2(BUFFER_WIDTH, BUFFER_HEIGHT)
#define BUFFER_ASPECT_RATIO (BUFFER_WIDTH * BUFFER_RCP_HEIGHT)

#ifndef RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN
#define RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN 0
#endif
#ifndef RESHADE_DEPTH_INPUT_IS_REVERSED
#define RESHADE_DEPTH_INPUT_IS_REVERSED 1
#endif
#ifndef RESHADE_DEPTH_INPUT_IS_LOGARITHMIC
#define RESHADE_DEPTH_INPUT_IS_LOGARITHMIC 0
#endif
#ifndef RESHADE_DEPTH_LINEARIZATION_FAR_PLANE
#define RESHADE_DEPTH_LINEARIZATION_FAR_PLANE 1000.0
#endif

namespace ReShade
{
    static const float AspectRatio = BUFFER_ASPECT_RATIO;
    static const float2 PixelSize = BUFFER_PIXEL_SIZE;
    static const float2 ScreenSize = BUFFER_SCREEN_SIZE;

    texture BackBufferTex : COLOR;
    texture DepthBufferTex : DEPTH;

    sampler BackBuffer { Texture = BackBufferTex; };
    sampler DepthBuffer { Texture = DepthBufferTex; };

    float GetLinearizedDepth(float2 texcoord)
    {
#if RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN
        texcoord.y = 1.0 - texcoord.y;
#endif
        float depth = tex2Dlod(DepthBuffer, float4(texcoord, 0, 0)).x;
        const float N = 0.1;
#if RESHADE_DEPTH_INPUT_IS_LOGARITHMIC
        const float C = 0.01;
        depth = (exp(depth * log(C + 1.0)) - 1.0) / C;
#endif
#if RESHADE_DEPTH_INPUT_IS_REVERSED
        depth = 1.0 - depth;
#endif
        depth /= RESHADE_DEPTH_LINEARIZATION_FAR_PLANE - depth * (RESHADE_DEPTH_LINEARIZATION_FAR_PLANE - N);
        return saturate(depth);
    }
}

void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD)
{
    texcoord.x = (id == 2) ? 2.0 : 0.0;
    texcoord.y = (id == 1) ? 2.0 : 0.0;
    position = float4(texcoord * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
)fxh";

// Post-tonemap [0, 1] BOTW Clarity shader (ported from Cemu BOTW Clarity presets:
// Serfrost, Filmic, Contrasty, t3nka Neutral+, CellHunter).
// Designed specifically for BOTW's already tone-mapped RS_SCENE buffer so it never
// double-applies gamma or crushes shadow detail.
static const char *const kBOTW_Clarity_fx = R"fx(
#include "ReShade.fxh"
#include "ReShadeUI.fxh"

uniform float ClarityContrast <
    ui_type = "slider";
    ui_min = 0.70; ui_max = 1.40; ui_step = 0.01;
    ui_label = "Contrast";
    ui_tooltip = "Post-tonemap contrast around mid-grey with soft highlight protection.";
> = 1.08;

uniform float ClarityGamma <
    ui_type = "slider";
    ui_min = 0.75; ui_max = 1.30; ui_step = 0.01;
    ui_label = "Midtone Gamma";
    ui_tooltip = "Gentle midtone brightness curve (1.0 = neutral, no double-gamma).";
> = 1.00;

uniform float ClarityExposure <
    ui_type = "slider";
    ui_min = -0.35; ui_max = 0.35; ui_step = 0.01;
    ui_label = "Exposure Bias";
    ui_tooltip = "Soft exposure offset in post-tonemap space.";
> = 0.02;

uniform float ClarityVibrance <
    ui_type = "slider";
    ui_min = -0.50; ui_max = 0.60; ui_step = 0.01;
    ui_label = "Vibrance";
    ui_tooltip = "Boosts muted colors while protecting already-saturated hues.";
> = 0.16;

uniform float ClaritySaturation <
    ui_type = "slider";
    ui_min = 0.60; ui_max = 1.40; ui_step = 0.01;
    ui_label = "Saturation";
    ui_tooltip = "Overall color saturation.";
> = 1.04;

uniform float ClarityDehaze <
    ui_type = "slider";
    ui_min = 0.00; ui_max = 0.45; ui_step = 0.01;
    ui_label = "Dehaze / Local Clarity";
    ui_tooltip = "Reduces BOTW's milky distance haze while preserving shadow detail.";
> = 0.14;

uniform float ClarityWarmth <
    ui_type = "slider";
    ui_min = -0.25; ui_max = 0.25; ui_step = 0.01;
    ui_label = "Color Temperature";
    ui_tooltip = "Negative = cooler/crisper, Positive = warmer/golden.";
> = 0.02;

uniform float ClarityFilmicShoulder <
    ui_type = "slider";
    ui_min = 0.00; ui_max = 0.50; ui_step = 0.01;
    ui_label = "Filmic Shoulder";
    ui_tooltip = "Soft highlight roll-off to prevent sky and cloud clipping.";
> = 0.15;

uniform float3 ClarityShadowTint <
    ui_type = "color";
    ui_label = "Shadow Balance";
    ui_tooltip = "3-way lift/tint applied smoothly to shadows (0.5 = neutral).";
> = float3(0.495, 0.500, 0.510);

uniform float3 ClarityHighlightTint <
    ui_type = "color";
    ui_label = "Highlight Balance";
    ui_tooltip = "3-way gain/tint applied smoothly to highlights (0.5 = neutral).";
> = float3(0.510, 0.505, 0.490);

float3 BOTWClarityPS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    float3 c = saturate(tex2D(ReShade::BackBuffer, uv).rgb);
    const float3 lumaW = float3(0.2126, 0.7152, 0.0722);

    // 1. Subtle post-tonemap dehaze / local clarity (luma-weighted to protect deep blacks)
    if (ClarityDehaze > 0.001)
    {
        float2 px = BUFFER_PIXEL_SIZE * 1.5;
        float3 blur = (
            tex2D(ReShade::BackBuffer, uv + float2( px.x, 0.0)).rgb +
            tex2D(ReShade::BackBuffer, uv + float2(-px.x, 0.0)).rgb +
            tex2D(ReShade::BackBuffer, uv + float2(0.0,  px.y)).rgb +
            tex2D(ReShade::BackBuffer, uv + float2(0.0, -px.y)).rgb
        ) * 0.25;
        float lC = dot(c, lumaW);
        float lB = dot(blur, lumaW);
        float midMask = smoothstep(0.04, 0.25, lC) * (1.0 - smoothstep(0.75, 0.98, lC));
        float detail = (lC - lB) * (ClarityDehaze * 1.8) * midMask;
        // Gentle black-point lift reduction on hazy mids only
        float dehazeLift = ClarityDehaze * 0.06 * smoothstep(0.12, 0.45, lC) * (1.0 - lC);
        c = saturate(c + detail - dehazeLift);
    }

    // 2. Soft exposure bias & midtone gamma (only when != 1.0)
    c = saturate(c * (1.0 + ClarityExposure));
    if (abs(ClarityGamma - 1.0) > 0.001)
    {
        c = pow(max(c, 1e-5), 1.0 / max(ClarityGamma, 0.2));
    }

    // 3. Smooth 3-way shadow/highlight balance (0.5 = neutral, no shadow crush)
    float luma = dot(c, lumaW);
    float shadowW = smoothstep(0.50, 0.0, luma);
    float highW = smoothstep(0.45, 1.0, luma);
    float3 sOff = (ClarityShadowTint - 0.5) * 0.16;
    float3 hOff = (ClarityHighlightTint - 0.5) * 0.20;
    c = saturate(c + sOff * shadowW * (0.25 + 0.75 * luma) + hOff * highW);

    // 4. Color temperature (warmth)
    if (abs(ClarityWarmth) > 0.001)
    {
        float3 warm = float3(1.0 + ClarityWarmth * 0.35, 1.0 + ClarityWarmth * 0.05, 1.0 - ClarityWarmth * 0.35);
        c = saturate(c * lerp(float3(1.0, 1.0, 1.0), warm, 0.5 + 0.5 * luma));
    }

    // 5. Contrast around 0.5 + Filmic highlight shoulder
    float3 contrasted = (c - 0.5) * ClarityContrast + 0.5;
    if (ClarityFilmicShoulder > 0.001)
    {
        float3 soft = contrasted / (1.0 + max(contrasted - 0.65, 0.0) * (ClarityFilmicShoulder * 1.6));
        // Preserve deep shadow floor without lifting blacks
        c = saturate(lerp(contrasted, soft, smoothstep(0.50, 1.0, contrasted)));
    }
    else
    {
        c = saturate(contrasted);
    }

    // 6. Vibrance & Saturation
    float lum = dot(c, lumaW);
    float maxC = max(c.r, max(c.g, c.b));
    float minC = min(c.r, min(c.g, c.b));
    float sat = maxC - minC;
    float vibAmt = ClarityVibrance * (1.0 - sat);
    c = lerp(float3(lum, lum, lum), c, 1.0 + vibAmt);
    c = lerp(float3(lum, lum, lum), c, ClaritySaturation);

    return saturate(c);
}

technique BOTW_Clarity
{
    pass
    {
        VertexShader = PostProcessVS;
        PixelShader = BOTWClarityPS;
    }
}
)fx";

struct BuiltinPreset {
    const char *filename;
    const char *contents;
};

static const BuiltinPreset kBuiltinPresets[] = {
    {
        "Clarity_Serfrost.ini",
        "Techniques=BOTW_Clarity@BOTW_Clarity.fx\n"
        "\n"
        "[BOTW_Clarity.fx]\n"
        "ClarityContrast=1.10\n"
        "ClarityGamma=1.02\n"
        "ClarityExposure=0.02\n"
        "ClarityVibrance=0.18\n"
        "ClaritySaturation=1.05\n"
        "ClarityDehaze=0.16\n"
        "ClarityWarmth=0.02\n"
        "ClarityFilmicShoulder=0.16\n"
        "ClarityShadowTint=0.492,0.500,0.512\n"
        "ClarityHighlightTint=0.512,0.506,0.488\n"
    },
    {
        "Clarity_Filmic.ini",
        "Techniques=BOTW_Clarity@BOTW_Clarity.fx\n"
        "\n"
        "[BOTW_Clarity.fx]\n"
        "ClarityContrast=1.06\n"
        "ClarityGamma=0.98\n"
        "ClarityExposure=0.00\n"
        "ClarityVibrance=0.10\n"
        "ClaritySaturation=0.95\n"
        "ClarityDehaze=0.12\n"
        "ClarityWarmth=0.05\n"
        "ClarityFilmicShoulder=0.30\n"
        "ClarityShadowTint=0.495,0.498,0.508\n"
        "ClarityHighlightTint=0.520,0.508,0.482\n"
    },
    {
        "Clarity_Contrasty.ini",
        "Techniques=BOTW_Clarity@BOTW_Clarity.fx\n"
        "\n"
        "[BOTW_Clarity.fx]\n"
        "ClarityContrast=1.16\n"
        "ClarityGamma=1.00\n"
        "ClarityExposure=0.01\n"
        "ClarityVibrance=0.22\n"
        "ClaritySaturation=1.08\n"
        "ClarityDehaze=0.20\n"
        "ClarityWarmth=0.00\n"
        "ClarityFilmicShoulder=0.14\n"
        "ClarityShadowTint=0.496,0.500,0.506\n"
        "ClarityHighlightTint=0.506,0.504,0.496\n"
    },
    {
        "Clarity_t3nka_NeutralPlus.ini",
        "Techniques=BOTW_Clarity@BOTW_Clarity.fx\n"
        "\n"
        "[BOTW_Clarity.fx]\n"
        "ClarityContrast=1.04\n"
        "ClarityGamma=1.00\n"
        "ClarityExposure=0.00\n"
        "ClarityVibrance=0.08\n"
        "ClaritySaturation=1.02\n"
        "ClarityDehaze=0.12\n"
        "ClarityWarmth=0.00\n"
        "ClarityFilmicShoulder=0.08\n"
        "ClarityShadowTint=0.500,0.500,0.500\n"
        "ClarityHighlightTint=0.500,0.500,0.500\n"
    },
    {
        "Clarity_CellHunter.ini",
        "Techniques=BOTW_Clarity@BOTW_Clarity.fx\n"
        "\n"
        "[BOTW_Clarity.fx]\n"
        "ClarityContrast=1.07\n"
        "ClarityGamma=1.04\n"
        "ClarityExposure=0.04\n"
        "ClarityVibrance=0.26\n"
        "ClaritySaturation=1.08\n"
        "ClarityDehaze=0.10\n"
        "ClarityWarmth=0.03\n"
        "ClarityFilmicShoulder=0.12\n"
        "ClarityShadowTint=0.500,0.504,0.510\n"
        "ClarityHighlightTint=0.515,0.510,0.492\n"
    },
};

static const char *const kBOTW_DepthDebug_fx = R"fx(
#include "ReShade.fxh"

float3 DepthDebugPS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    float d = ReShade::GetLinearizedDepth(uv);
    return float3(d, d, d);
}

technique BOTW_DepthDebug
{
    pass
    {
        VertexShader = PostProcessVS;
        PixelShader = DepthDebugPS;
    }
}
)fx";

static const char *const kQUINT_ssr_fx = R"fx(
// BOTW_SSR_V3
#include "ReShade.fxh"

uniform float SSR_INTENSITY <
    ui_type = "slider";
    ui_min = 0.0; ui_max = 2.0; ui_step = 0.05;
    ui_label = "SSR Reflection Intensity";
> = 1.00;

uniform float SSR_FRESNEL_POWER <
    ui_type = "slider";
    ui_min = 1.0; ui_max = 6.0; ui_step = 0.1;
    ui_label = "Fresnel Falloff";
> = 2.0;

uniform float SSR_RAY_STEP <
    ui_type = "slider";
    ui_min = 0.5; ui_max = 4.0; ui_step = 0.1;
    ui_label = "Ray Step Scale";
> = 1.0;

float3 ssr_get_view_pos(float2 uv)
{
    float z = ReShade::GetLinearizedDepth(uv) * RESHADE_DEPTH_LINEARIZATION_FAR_PLANE;
    float2 ndc = uv * 2.0 - 1.0;
    float aspect = BUFFER_WIDTH * BUFFER_RCP_HEIGHT;
    float tan_half_fov = 0.52;
    return float3(ndc.x * aspect * tan_half_fov * z, -ndc.y * tan_half_fov * z, z);
}

float3 ssr_get_normal(float2 uv)
{
    float2 px = BUFFER_PIXEL_SIZE * 2.0;
    float3 p0 = ssr_get_view_pos(uv);
    float3 pr = ssr_get_view_pos(uv + float2(px.x, 0.0));
    float3 pl = ssr_get_view_pos(uv - float2(px.x, 0.0));
    float3 pu = ssr_get_view_pos(uv - float2(0.0, px.y));
    float3 pd = ssr_get_view_pos(uv + float2(0.0, px.y));
    float3 dx = (abs(pr.z - p0.z) < abs(p0.z - pl.z)) ? (pr - p0) : (p0 - pl);
    float3 dy = (abs(pd.z - p0.z) < abs(p0.z - pu.z)) ? (pd - p0) : (p0 - pu);
    float3 N = normalize(cross(dx, dy));
    if (dot(N, normalize(-p0)) < 0.0) N = -N;
    return N;
}

float2 ssr_project(float3 p, float aspect, float tan_half_fov)
{
    return float2(
        p.x / (p.z * aspect * tan_half_fov) * 0.5 + 0.5,
        -p.y / (p.z * tan_half_fov) * 0.5 + 0.5
    );
}

float3 SSR_PS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    float3 base = tex2D(ReShade::BackBuffer, uv).rgb;
    if (SSR_INTENSITY <= 0.001) return base;

    float d0 = ReShade::GetLinearizedDepth(uv);
    if (d0 >= 0.985 || d0 <= 0.0001) return base;

    float3 P = ssr_get_view_pos(uv);
    float3 N = ssr_get_normal(uv);
    float3 V = normalize(-P);

    // Restrict cleanly to horizontal/upward floor, wet stone, and water planes (rejects cliffs & flat UI overlays)
    float up_mask = smoothstep(0.30, 0.72, N.y);
    float fresnel = pow(saturate(1.0 - max(dot(N, V), 0.0)), SSR_FRESNEL_POWER);
    float refl_w = up_mask * (0.38 + 0.62 * fresnel);
    if (refl_w <= 0.01) return base;

    float3 R = normalize(reflect(-V, N));
    if (R.z < -0.85) return base;

    float aspect = BUFFER_WIDTH * BUFFER_RCP_HEIGHT;
    float tan_half_fov = 0.52;
    float max_dist = max(4.0, P.z * 1.35) * SSR_RAY_STEP;
    float3 P_end = P + R * max_dist;
    if (P_end.z < 0.15)
    {
        float t_clip = (P.z - 0.15) / max(0.001, -R.z);
        P_end = P + R * t_clip;
    }

    float2 uv_end = ssr_project(P_end, aspect, tan_half_fov);
    float2 duv = uv_end - uv;
    float uv_len = length(duv * BUFFER_SCREEN_SIZE);
    if (uv_len < 4.0) return base;

    const int STEPS = 32;
    float t = 0.0;
    float dt = 1.0 / STEPS;
    // Start strictly past adjacent 2.5px normal stencil to prevent floor self-intersection
    float t_start = max(dt, 3.0 / uv_len);
    t = t_start;
    float prev_t = t_start;
    bool hit = false;

    [loop]
    for (int i = 0; i < STEPS; i++)
    {
        if (t > 1.0) break;
        float2 ruv = lerp(uv, uv_end, t);
        if (ruv.x <= 0.005 || ruv.x >= 0.995 || ruv.y <= 0.005 || ruv.y >= 0.995) break;

        float ray_z = (P.z * P_end.z) / max(0.05, lerp(P_end.z, P.z, t));
        float scene_d = ReShade::GetLinearizedDepth(ruv);
        float scene_z = scene_d * RESHADE_DEPTH_LINEARIZATION_FAR_PLANE;
        float dz = ray_z - scene_z;
        float thickness = max(0.45, ray_z * 0.085);

        if (dz > 0.01 && dz < thickness && scene_d < 0.995)
        {
            // 4-step binary refinement for razor-sharp spires, torches, and pillars
            float lo = prev_t, hi = t;
            for (int b = 0; b < 4; b++)
            {
                float mid = 0.5 * (lo + hi);
                float2 muv = lerp(uv, uv_end, mid);
                float mz = (P.z * P_end.z) / max(0.05, lerp(P_end.z, P.z, mid));
                float sz = ReShade::GetLinearizedDepth(muv) * RESHADE_DEPTH_LINEARIZATION_FAR_PLANE;
                if (mz > sz) hi = mid; else lo = mid;
            }
            t = hi;
            hit = true;
            break;
        }
        prev_t = t;
        t += dt;
        dt *= 1.04;
    }

    if (!hit) return base;
    float2 hit_uv = lerp(uv, uv_end, t);
    float2 edge = smoothstep(0.0, 0.08, hit_uv) * (1.0 - smoothstep(0.92, 1.0, hit_uv));
    float fade = edge.x * edge.y * saturate(1.0 - t * 0.65);
    float3 refl = tex2D(ReShade::BackBuffer, hit_uv).rgb;
    float blend = saturate(refl_w * fade * SSR_INTENSITY * 0.78);
    return lerp(base, refl, blend);
}

technique SSR
{
    pass
    {
        VertexShader = PostProcessVS;
        PixelShader = SSR_PS;
    }
}
)fx";

}  // namespace reshade_builtin
