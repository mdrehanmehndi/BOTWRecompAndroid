#include "menu_custom_tabs.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string>
#include <vector>

#include "custom_settings.h"
#define RESHADE_UI_ONLY
#include "reshade.h"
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

void custom_menu_draw_reshade_section(void) {
#ifndef __APPLE__
    CustomSettings *cs = custom_settings_get_mut();
    opt_section("ReShade");
#ifdef __ANDROID__
    {
        void launcher_pick_graphics_mod(void);
        std::string launcher_gfx_mod_import_msg(void);
        std::string imp_msg = launcher_gfx_mod_import_msg();
        if (opt_button("Import ReShade (.zip / .fx / .ini)",
                       imp_msg.empty()
                           ? "Import a ReShade .zip pack, .fx shader, or .ini preset directly into reshade/."
                           : imp_msg.c_str(),
                       "Import"))
            launcher_pick_graphics_mod();
    }
#endif
    bool rs_changed = false;
    if (opt_toggle("Enable ReShade", &cs->gfx_mods_enabled, false,
                   "Applies the selected ReShade preset and stacked effects to the 3D scene before the HUD.")) {
        rs_changed = true;
    }
    if (cs->gfx_mods_enabled) {
        if (opt_toggle("Bypass ReShade (Before/After)", &cs->gfx_mods_bypass, false,
                       "Temporarily bypasses ReShade for instant Before/After comparison."))
            rs_changed = true;
        int np = vk_reshade_preset_count();
        if (np > 0) {
            std::vector<const char *> pnames(np);
            for (int i = 0; i < np; i++) pnames[i] = vk_reshade_preset_name(i);
            int cur_p = vk_reshade_active_preset();
            if (cur_p < 0 || cur_p >= np) cur_p = 0;
            if (opt_choice("Active preset", &cur_p, pnames.data(), np, 0,
                           "Preset .ini in reshade/Presets/.")) {
                vk_reshade_select_preset(cur_p);
                rs_changed = true;
            }
        }
        static const char *const clarity_presets[] = {
            "Off (Preset only)", "Serfrost", "Bruz", "Jamie", "Cellhunter", "Filmic"
        };
        int cl = cs->gfx_clarity_stack;
        if (cl < 0 || cl > 5) cl = 0;
        if (opt_choice("Clarity stack", &cl, clarity_presets, 6, 0,
                       "Optionally stacks a built-in BOTW Clarity color grading pass on top of the active preset.")) {
            cs->gfx_clarity_stack = cl;
            rs_changed = true;
        }
        if (opt_toggle("Screen-space reflections (SSR)", &cs->gfx_ssr_stack, false,
                       "Stacks built-in qUINT SSR reflections using the 3D scene depth snapshot.")) {
            rs_changed = true;
        }
        if (cs->gfx_ssr_stack) {
            float ssr_i = cs->gfx_ssr_intensity;
            if (ssr_i < 0.0f) ssr_i = 0.0f;
            if (ssr_i > 2.0f) ssr_i = 2.0f;
            if (opt_slider("SSR intensity", &ssr_i, 0.0f, 2.0f, 0.05f, 0.50f, "%.2fx",
                           "Strength of stacked screen-space reflections (0.50x default).")) {
                cs->gfx_ssr_intensity = ssr_i;
                rs_changed = true;
            }
        }
        if (opt_toggle("Reversed depth buffer", &cs->gfx_depth_reversed, true,
                       "BOTW uses a reversed-Z depth buffer (enabled by default). Reloads shaders when changed.")) {
            rs_changed = true;
            vk_reshade_reload();
        }
        if (opt_toggle("Flip depth vertically", &cs->gfx_depth_upside_down, false,
                       "Flips the depth buffer Y coordinate for shaders that expect top-down depth.")) {
            rs_changed = true;
            vk_reshade_reload();
        }
        float dfar = cs->gfx_depth_far;
        if (dfar < 100.0f) dfar = 100.0f;
        if (dfar > 5000.0f) dfar = 5000.0f;
        if (opt_slider("Depth far plane", &dfar, 100.0f, 5000.0f, 100.0f, 1000.0f, "%.0f",
                       "Linearization far plane distance for depth-based ReShade effects.")) {
            cs->gfx_depth_far = dfar;
            rs_changed = true;
        }
        if (opt_toggle("Depth debug view", &cs->gfx_depth_debug, false,
                       "Visualizes the linearized scene depth snapshot to verify depth alignment.")) {
            rs_changed = true;
        }
        const char *rs_err = vk_reshade_last_error();
        if (rs_err && *rs_err) opt_info("Shader error", "", rs_err);
        if (opt_button("Reset Graphics Mods",
                       "Disables ReShade overrides and restores Clarity, SSR, and depth settings to defaults.",
                       "Reset")) {
            cs->gfx_mods_enabled = false;
            cs->gfx_mods_bypass = false;
            cs->gfx_clarity_stack = 0;
            cs->gfx_ssr_stack = false;
            cs->gfx_ssr_intensity = 0.50f;
            snprintf(cs->gfx_mods_preset, sizeof cs->gfx_mods_preset, "Clarity_Serfrost.ini");
            cs->gfx_depth_reversed = true;
            cs->gfx_depth_upside_down = false;
            cs->gfx_depth_far = 1000.0f;
            cs->gfx_depth_debug = false;
            rs_changed = true;
            vk_reshade_reload();
        }
    }
    if (rs_changed) custom_settings_save();
#endif
}
