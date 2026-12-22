#include "menu_custom_tabs.h"

#include <math.h>
#include <stddef.h>

#include "custom_settings.h"
#include "fsr4_bridge.h"
#include "winfg/winfg.h"
extern "C" {
#include "settings.h"
}
#include "ui/option_rows.h"

void custom_menu_draw_aspect_controls(void) {
    CustomSettings *cs = custom_settings_get_mut();
    static const char *const aspects[CUST_ASPECT_COUNT] = {
        "Unlocked", "Original 16:9", "4:3", "7:5", "3:2", "16:10", "18:9", "19.5:9", "20:9", "21:9"
    };
    int cur_aspect = cs->aspect_preset;
    if (cur_aspect < 0 || cur_aspect >= CUST_ASPECT_COUNT) cur_aspect = CUST_ASPECT_UNLOCKED;
    if (opt_choice("Aspect ratio", &cur_aspect, aspects, CUST_ASPECT_COUNT, CUST_ASPECT_UNLOCKED,
                   "Unlocked fills the physical screen; Original 16:9 uses standard 16:9 with bars; fixed ratios (4:3 to 21:9) "
                   "fit a viewport of that exact aspect ratio inside the display so you can test or play in any shape. "
                   "A change applies when the game starts again (Quit -> Return to start, then Play).")) {
        custom_settings_set_aspect_preset(cur_aspect);
        settings_save();
    }
    if (cs->aspect_preset != CUST_ASPECT_ORIGINAL) {
        if (opt_toggle("Center world map at 16:9", &g_settings.center_world_map, false,
                       "Show the map with its original 16:9 proportions: bars at the sides on wide screens, above and below on narrow ones.")) {
            settings_save();
        }
    }
}

void custom_menu_draw_camera_pov_section(void) {
    CustomSettings *cs = custom_settings_get_mut();
    opt_section("Camera & POV");

    static const char *const presets[CAM_PRESET_COUNT] = {
        "Custom", "Vanilla", "Over-the-Shoulder", "Close Cinematic", "Wide Action", "Ultra Exploration"
    };
    int preset = cs->camera_preset;
    if (preset < 0 || preset >= CAM_PRESET_COUNT) preset = CAM_PRESET_VANILLA;
    if (opt_choice("Camera Preset", &preset, presets, CAM_PRESET_COUNT, CAM_PRESET_VANILLA,
                   "Quickly switch between Vanilla, Over-the-Shoulder action framing, Close Cinematic, Wide Action, "
                   "or Ultra Exploration. Changing any individual slider switches to Custom automatically. Applies live.")) {
        if (preset != CAM_PRESET_CUSTOM) {
            custom_settings_camera_apply_preset(preset);
        } else {
            cs->camera_preset = CAM_PRESET_CUSTOM;
        }
        custom_settings_save();
    }

    bool cam_changed = false;
    int fov_pct = (int)roundf(cs->camera_fov * 100.0f);
    if (fov_pct < 75) fov_pct = 75;
    if (fov_pct > 155) fov_pct = 155;
    if (opt_int("Camera FOV", &fov_pct, 75, 155, 5, 100, "%d%%",
                "Scales the 3D camera Field of View (75% to 155%; 100% is vanilla) across 16:9, tall, and ultrawide "
                "screens while leaving HUD, menus, title screens, and the 3D hologram map untouched. Applies live.")) {
        cs->camera_fov = (float)fov_pct / 100.0f;
        cam_changed = true;
    }

    float dist = cs->camera_dist;
    if (dist < 0.45f) dist = 0.45f;
    if (dist > 1.60f) dist = 1.60f;
    if (opt_slider("Camera Distance", &dist, 0.45f, 1.60f, 0.05f, 1.00f, "%.2fx",
                   "Brings the third-person camera closer (0.45x to 0.95x) or pulls it further back (1.05x to 1.60x) "
                   "along the view ray with wall/indoor clearance protection. Disabled in first-person scope, menus, and cutscenes.")) {
        cs->camera_dist = dist;
        cam_changed = true;
    }

    float shoulder = cs->camera_shoulder;
    if (shoulder < -1.00f) shoulder = -1.00f;
    if (shoulder > 1.00f) shoulder = 1.00f;
    if (fabsf(shoulder) < 0.005f) shoulder = 0.0f;
    if (opt_slider("Camera Shoulder", &shoulder, -1.00f, 1.00f, 0.05f, 0.00f, "%+.2f",
                   "Shifts third-person framing horizontally along the camera's right vector. Positive values (+0.30 to +0.60) "
                   "place Link on the left for Over-the-Shoulder gameplay; negative values frame Link on the right. "
                   "Smoothly centers on ZL lock-on and disables in scope, menus, dialogue, and cutscenes.")) {
        cs->camera_shoulder = fabsf(shoulder) < 0.005f ? 0.0f : shoulder;
        cam_changed = true;
    }

    float height = cs->camera_height;
    if (height < -0.80f) height = -0.80f;
    if (height > 0.60f) height = 0.60f;
    if (fabsf(height) < 0.005f) height = 0.0f;
    if (opt_slider("Camera Height", &height, -0.80f, 0.60f, 0.05f, 0.00f, "%+.2f",
                   "Adjusts vertical camera height (-0.80 to +0.60) during third-person gameplay with safe ground-plane "
                   "clamping so you can see more of the horizon or raise Link above bottom touch controls.")) {
        cs->camera_height = fabsf(height) < 0.005f ? 0.0f : height;
        cam_changed = true;
    }

    float pitch_off = cs->camera_pitch_offset;
    if (pitch_off < -0.60f) pitch_off = -0.60f;
    if (pitch_off > 0.60f) pitch_off = 0.60f;
    if (fabsf(pitch_off) < 0.005f) pitch_off = 0.0f;
    if (opt_slider("Camera Vertical Framing", &pitch_off, -0.60f, 0.60f, 0.05f, 0.00f, "%+.2f",
                   "Tilts framing down/up - use negative values to keep Link's feet fully visible")) {
        cs->camera_pitch_offset = fabsf(pitch_off) < 0.005f ? 0.0f : pitch_off;
        cam_changed = true;
    }

    static const char *const bow_modes[CAM_BOW_COUNT] = {"Vanilla Zoom", "Keep Custom FOV", "Tighter Zoom"};
    if (opt_choice("Bow / Aiming FOV", &cs->camera_bow_fov, bow_modes, CAM_BOW_COUNT, CAM_BOW_VANILLA,
                   "Controls Field of View while aiming a bow: Vanilla Zoom blends back to standard aim zoom, Keep Custom FOV "
                   "keeps your exploration FOV, and Tighter Zoom tightens zoom (0.85x) for precision shots.")) {
        cam_changed = true;
    }

    static const char *const dyn_modes[CAM_DYN_COUNT] = {"Off", "Subtle (+6%)", "Strong (+14%)"};
    if (opt_choice("Dynamic Motion FOV", &cs->camera_dyn_fov, dyn_modes, CAM_DYN_COUNT, CAM_DYN_OFF,
                   "Smoothly widens FOV during fast movement (sprinting, paragliding, horseback riding, shield surfing) "
                   "with damped attack and release.")) {
        cam_changed = true;
    }

    static const char *const cs_modes[CAM_CUTSCENE_COUNT] = {"Vanilla (Recommended)", "Apply Custom FOV"};
    if (opt_choice("Cutscene Camera", &cs->camera_cutscene_fov, cs_modes, CAM_CUTSCENE_COUNT, CAM_CUTSCENE_VANILLA,
                   "Vanilla preserves intended framing in cutscenes and NPC dialogue. Apply Custom FOV keeps your FOV "
                   "multiplier active during in-engine cutscenes (Shoulder, Distance, Height, and Vertical Framing always stay vanilla there).")) {
        custom_settings_save();
    }

    if (cam_changed) {
        custom_settings_camera_sync_preset();
        custom_settings_save();
    }

    if (opt_button("Reset Camera & POV to Default",
                   "Restores Preset, FOV (100%), Distance (1.00x), Shoulder (0.00), Height (0.00), Vertical Framing (0.00), "
                   "Bow Aim, Dynamic Motion FOV, and Cutscene Camera back to vanilla.",
                   "Reset")) {
        custom_settings_camera_reset_defaults();
        custom_settings_save();
    }
}

void custom_menu_draw_fsr4_section(void) {
    CustomSettings *cs = custom_settings_get_mut();
    opt_section("Temporal Upscaling (FSR 4 / SGSR 2)");

    if (opt_toggle("FSR 4 Input Bridge", &cs->fsr4_bridge_enable, false,
                   "Captures pre-HUD full-resolution 3D color & reversed-Z depth, synchronizes frame-locked camera matrices, "
                   "and reconstructs R16G16F motion vectors + R8 reactive mask for SGSR 2 (GPU) and FSR 4.1.2 Lite (NPU v75). "
                   "Default OFF (zero overhead when disabled).")) {
        custom_settings_save();
    }
    static const char *const upscaler_opts[FSR4_UPSCALER_COUNT] = {
        "Off (Bridge/Debug Only)", "SGSR 2 (GPU Temporal)", "FSR 4.1.2 Lite (NPU v75)"
    };
    if (!cs->fsr4_bridge_enable) opt_disable_next();
    if (opt_choice("Temporal Upscaler", &cs->fsr4_upscaler_mode, upscaler_opts, FSR4_UPSCALER_COUNT, FSR4_UPSCALER_OFF,
                   "Selects the live temporal upscaler rendered before the 2D HUD. "
                   "SGSR 2 runs 3-pass YCoCg temporal upscaling on the GPU at exact window aspect ratio. "
                   "FSR 4.1.2 Lite runs INT8 neural upscaling on Hexagon HTP v75 NPU with safe fallback to SGSR 2.")) {
        custom_settings_save();
    }
    static const char *const scale_opts[FSR4_SCALE_COUNT] = {
        "1.5x (Fast)", "2.0x (Sharp)", "Match Window"
    };
    if (!cs->fsr4_bridge_enable || cs->fsr4_upscaler_mode != FSR4_UPSCALER_SGSR2) opt_disable_next();
    if (opt_choice("SGSR 2 Target Scale", &cs->fsr4_target_scale, scale_opts, FSR4_SCALE_COUNT, FSR4_SCALE_15X,
                   "Output resolution multiplier for SGSR 2 (capped proportionally to window size so 7:5, 16:9, and 21:9 "
                   "aspect ratios stay exact with zero stretching).")) {
        custom_settings_save();
    }
    static const char *const sharp_opts[FSR4_SHARP_COUNT] = {
        "Off (0.0)", "Low (0.35)", "Medium (0.65)", "High (0.90)"
    };
    if (!cs->fsr4_bridge_enable || cs->fsr4_upscaler_mode != FSR4_UPSCALER_NPU) opt_disable_next();
    if (opt_choice("FSR 4 Sharpness (CAS)", &cs->fsr4_sharpness, sharp_opts, FSR4_SHARP_COUNT, FSR4_SHARP_MEDIUM,
                   "1-pass Contrast Adaptive Sharpening (CAS) applied directly to FSR 4's de-logged output grid "
                   "before scaling to display resolution (clamped to the 5-tap neighborhood to prevent halo ringing). "
                   "Off bypasses the pass with zero GPU cost.")) {
        custom_settings_save();
    }
    static const char *const grid_opts[FSR4_GRID_COUNT] = {
        "7:5 Fast (1600x1120)", "7:5 Sharp (1984x1408)", "16:9 Classic (1920x1080)"
    };
    if (!cs->fsr4_bridge_enable || cs->fsr4_upscaler_mode != FSR4_UPSCALER_NPU) opt_disable_next();
    if (opt_choice("FSR 4 Output Grid", &cs->fsr4_output_grid, grid_opts, FSR4_GRID_COUNT, FSR4_GRID_75_FAST,
                   "Native NPU output tensor grid for FSR 4.1.2 Lite. 7:5 Fast (1600x1120) renders true square 7:5 "
                   "pixels faster than 1080p; 7:5 Sharp (1984x1408) boosts clarity on high-res 7:5 displays; "
                   "16:9 Classic uses 1920x1080 baseline. Cached on-device per resolution.")) {
        custom_settings_save();
    }
    static const char *const pwr_opts[FSR4_NPU_PWR_COUNT] = {
        "Auto (Thermal Guard)", "Eco", "Balanced", "Performance"
    };
    if (!cs->fsr4_bridge_enable || cs->fsr4_upscaler_mode != FSR4_UPSCALER_NPU) opt_disable_next();
    if (opt_choice("FSR 4 NPU Power", &cs->fsr4_npu_power, pwr_opts, FSR4_NPU_PWR_COUNT, FSR4_NPU_PWR_AUTO,
                   "Hexagon HTP v75 power governor with idle sleep enabled between frames and in menus. "
                   "Auto (Thermal Guard) runs Balanced and steps down to Eco/SVS at >=84C (recovering at <=78C) "
                   "to protect CPU/GPU clocks from throttling.")) {
        custom_settings_save();
    }
    if (!cs->fsr4_bridge_enable) opt_disable_next();
    if (opt_toggle("Sub-Pixel Halton (2,3) Jitter", &cs->fsr4_jitter_enable, false,
                   "Applies shadow-safe 32-phase Halton (2,3) sub-pixel jitter ([-0.5, +0.5] px) strictly to the G-buffer "
                   "vertex UBO copy during gameplay (untouched in shadows, UI, menus, and map). Also bypasses runtime FXAA "
                   "so sub-pixel detail is preserved for temporal reconstruction.")) {
        custom_settings_save();
    }
    static const char *const mip_opts[FSR4_MIP_BIAS_COUNT] = {
        "Off (0.0)", "Auto", "-0.50", "-0.75", "-1.00", "-1.25", "-1.40"
    };
    if (!cs->fsr4_bridge_enable) opt_disable_next();
    if (opt_choice("3D Texture mipLodBias", &cs->fsr4_mip_lod_bias, mip_opts, FSR4_MIP_BIAS_COUNT, FSR4_MIP_BIAS_OFF,
                   "Negative mip LOD bias applied ONLY to mipmapped 2D 3D-asset color samplers (never shadow comparison, "
                   "UI, font, RS_OUT, or render-target samplers). Auto scales toward 2.0x via clamp(log2(scale / 2.0), -1.5, 0.0).")) {
        custom_settings_save();
    }
    static const char *const dbg_opts[FSR4_DBG_COUNT] = {
        "Off", "Motion Vectors", "Linear Depth", "Reactive Mask", "Jitter Delta"
    };
    if (!cs->fsr4_bridge_enable) opt_disable_next();
    if (opt_choice("Bridge Debug View", &cs->fsr4_debug_view, dbg_opts, FSR4_DBG_COUNT, FSR4_DBG_OFF,
                   "Visualizes Phase 1 inputs over the 3D scene BEFORE the 2D HUD (Hearts, Stamina, Minimap, and Touch "
                   "controls stay crisp on top). Motion Vectors: static = pure black, pan right = red, pan left = green.")) {
        custom_settings_save();
    }

    opt_section("Clean-Room Frame Gen (Win-FG)");
    {
        int active_fg = winfg_select_fg_backend(cs->winfg_mode, g_settings.lsfg, g_settings.fg_engine);
        const char *fg_label =
            active_fg == FG_BACKEND_WINFG ? (cs->winfg_mode == WINFG_MODE_HYBRID_LINK ? "Win-FG Hybrid" : "Win-FG Fast") :
            active_fg == FG_BACKEND_S2NFG ? "Upstream S2NFG (NPU)" :
            active_fg == FG_BACKEND_LSFG  ? "Upstream LSFG" :
                                            "Off";
        const char *fg_desc =
            (active_fg == FG_BACKEND_WINFG && g_settings.lsfg)
                ? "Mutual exclusion active: Win-FG is running and upstream LSFG/S2NFG is completely bypassed (zero conflict)."
            : (active_fg == FG_BACKEND_WINFG)
                ? "Win-FG is active. Upstream LSFG/S2NFG is bypassed."
            : (active_fg == FG_BACKEND_LSFG || active_fg == FG_BACKEND_S2NFG)
                ? "Win-FG is completely bypassed (0 passes, 0 GPU ms). FSR 4 outputs directly to post_process / upstream FG."
                : "No frame generator active (0 extra passes).";
        opt_info("Active FG Backend", fg_label, fg_desc);
        int active_npu = winfg_select_npu_upscaler(cs->fsr4_bridge_enable, g_settings.upscaler);
        const char *npu_label =
            active_npu == NPU_UP_FSR4  ? "FSR 4.1.2 Lite (NPU)" :
            active_npu == NPU_UP_S2NSR ? "Upstream S2NSR (NPU)" :
                                         "None (GPU upscaler)";
        const char *npu_desc =
            (active_npu == NPU_UP_FSR4 && g_settings.upscaler == UPSCALE_S2NSR)
                ? "Mutual exclusion active: FSR 4 NPU is running and upstream S2NSR is bypassed on HTP."
            : (active_npu == NPU_UP_S2NSR)
                ? "Upstream S2NSR is selected (isolated :npu process). FSR 4 Bridge is off."
                : "At most one NPU upscaler runs on Hexagon HTP at a time.";
        opt_info("Active NPU Upscaler", npu_label, npu_desc);
    }
    static const char *const wfg_opts[WINFG_MODE_COUNT] = {
        "Off", "Fast (Standard)", "BOTW Hybrid Link-Shield (Exp)"
    };
    if (opt_choice("Clean-Room Frame Gen (Win-FG)", &cs->winfg_mode, wfg_opts, WINFG_MODE_COUNT, WINFG_MODE_OFF,
                   "Lossless.dll-independent optical-flow frame generation (MIT Win-FG Native Model 3). "
                   "Standard works standalone on native 1x/2x or upscaled output. BOTW Hybrid Link-Shield "
                   "adds analytical camera MVs, depth-cliff isolation, and 2-layer anti-halo synthesis when FSR 4 Bridge is active.")) {
        custom_settings_save();
    }
    static const char *const wfg_mult_opts[WINFG_MULT_COUNT] = {
        "2.0x (Max Smooth, 45->90)", "1.5x (Cooler / 40->60, 45->68)"
    };
    if (cs->winfg_mode == WINFG_MODE_OFF) opt_disable_next();
    if (opt_choice("Win-FG Multiplier", &cs->winfg_mult, wfg_mult_opts, WINFG_MULT_COUNT, WINFG_MULT_20X,
                   "2.0x generates one intermediate frame per real frame (smooth on 120 Hz panels). "
                   "1.5x uses a 3:2 cadence (1 generated frame per 2 real frames), halving Win-FG GPU cost and heat; "
                   "40 base x 1.5 = 60 FPS locks cleanly on both 120 Hz and 60 Hz screens.")) {
        custom_settings_save();
    }
    static const char *const wfg_flow_opts[WINFG_FLOW_COUNT] = {
        "50% (Fastest)", "75% (Balanced)", "100% (Sharpest)"
    };
    if (cs->winfg_mode == WINFG_MODE_OFF) opt_disable_next();
    if (opt_choice("Win-FG Motion Estimation", &cs->winfg_flow_scale, wfg_flow_opts, WINFG_FLOW_COUNT, WINFG_FLOW_75,
                   "Resolution scale for Win-FG history buffers, optical flow, and synthesis. "
                   "75% cuts bandwidth ~2x vs 100%; 50% gives maximum GPU savings and lowest heat.")) {
        custom_settings_save();
    }
    if (opt_toggle("Win-FG HUD Separation", &cs->winfg_hud_sep, true,
                   "Separates BOTW's 2D UI (hearts, minimap, stamina wheel, prompts) onto a transparent overlay and scales "
                   "the full-res 3D scene directly to display resolution — eliminating the 1528x1080 downscale crush and "
                   "keeping HUD crisp on both real and generated frames.")) {
        custom_settings_save();
    }
}
