#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __ANDROID__
#ifdef __cplusplus
#include <SDL3/SDL.h>
#include "imgui.h"

enum CustomHudAction {
    CHUD_ACT_NONE = 0,
    CHUD_ACT_HUB_LOG,
    CHUD_ACT_HUB_MAP,
    CHUD_ACT_HUB_ALBUM,
    CHUD_ACT_HUB_SYS,
    CHUD_ACT_INVENTORY,
    CHUD_ACT_OPTIONS,
};

// True while a quick-select picker, bow draw, or rune wheel is actively held.
bool custom_hud_picker_held(void);
void custom_hud_draw_sheikah_frame(void *dl_ptr, float rx, float ry, float rw, float rh);
bool custom_hud_draw_map_sensor_icon(void *dl_ptr, float cx, float cy, float r, int sen_st, bool pressed, float alpha, float op);

// True while any finger is currently owned by the custom gameplay HUD.
bool custom_hud_has_active_touches(void);

// Handles SDL finger events during active gameplay (ui_touch_mode == 0 && !framepace_paused()).
// Returns true if the event was consumed.
bool custom_hud_handle_event(const SDL_Event *e, float disp_w, float disp_h, int *out_action);

// Applies active button bits, sticks, rune wheel steps, and camera drag once per frame.
void custom_hud_frame_apply(float disp_w, float disp_h, uint64_t *buttons_inout,
                            int32_t *lx_inout, int32_t *ly_inout,
                            int32_t *rx_inout, int32_t *ry_inout);

// Renders the complete custom gameplay HUD (joystick, action arc, top-right menu row, Hybrid XP widget).
void custom_hud_draw(ImDrawList *dl, ImFont *font, ImVec2 display, float alpha, float op);

// Visual-only helper: renders the preprocessed cross.png icon with context-sensitive luminous gold (title/gameplay) or sky-blue (Map/Bag/menus) glow.
bool custom_hud_draw_close_icon(ImDrawList *dl, float cx, float cy, float r, ImU32 col, bool use_blue_glow);

// Visual-only helper: renders Japanese sumi-e Scope Pin (0), Camera Capture (1), Selfie (2), or Album (3) button.
bool custom_hud_draw_scope_button(ImDrawList *dl, float cx, float cy, float r, int kind, bool pressed, float vis_op);
void custom_hud_joystick_rest(float w, float h, float *cx, float *cy, float *r);
void custom_hud_draw_scope_joystick(ImDrawList *dl, ImVec2 display, bool stick_on, float scx, float scy, float skx, float sky, float vis_op);

// Shared Sheikah Cyan Glass Design System & Responsive Aspect Math (GTA Header)
enum UiAspectBreakpoint {
    UI_BP_TALL = 0,       // ar < 1.60 (4:3, 7:5, 3:2)
    UI_BP_WIDE = 1,       // 1.60 <= ar < 1.95 (16:10, 16:9)
    UI_BP_ULTRAWIDE = 2,  // ar >= 1.95 (19.5:9, 20:9, 21:9)
};

struct UiResponsiveBasis {
    float disp_w;
    float disp_h;
    float vp_x;
    float vp_y;
    float vp_w;
    float vp_h;
    float ar;
    float ui_s;
    float fit_s;
    float margin_x;
    float margin_y;
    float header_h;
    float work_x0;
    float work_y0;
    float work_x1;
    float work_y1;
    float min_hit;
    int breakpoint;
};

void ui_compute_responsive_basis(float disp_w, float disp_h, UiResponsiveBasis *out);
void custom_hud_draw_radial_bloom(ImDrawList *dl, float cx, float cy, float rx, float ry,
                                  ImU32 inner_col, ImU32 mid_col, ImU32 outer_col);
void custom_hud_draw_sheikah_emblem(ImDrawList *dl, float cx, float cy, float r, float alpha);
void custom_hud_draw_tapered_glow_bar(ImDrawList *dl, float x0, float x1, float y,
                                      float thickness, ImU32 core_col, ImU32 glow_col);
void custom_hud_draw_tab_underline_and_upglow(ImDrawList *dl, float cx, float half_w, float uy,
                                              float thickness, float glow_h, float alpha = 1.0f);

// Custom Action Layout Editor & persistence (custom_hud_layout.ini)
bool custom_hud_layout_is_default(void);
void custom_hud_layout_reset(void);
void custom_hud_edit_begin(void);
bool custom_hud_edit_handle_event(const SDL_Event *e, float disp_w, float disp_h, int *out_exit);
void custom_hud_edit_draw(ImDrawList *dl, ImFont *font, ImVec2 display);
bool custom_hud_cloud_indicator_visible(void);
void custom_hud_draw_cloud_indicator(ImDrawList *dl, ImVec2 display);
#endif  // __cplusplus

#ifdef __cplusplus
extern "C" {
#endif
// Resets all active touches, pulses, and sprint lock (called on mode/focus changes).
void custom_hud_reset(void);
// True while the custom Rune Fan is open (used by direct_touch_190.c to hide MainShortCut_00 visual root pane).
bool custom_hud_rune_fan_open(void);
// One-shot request consumed on main game thread in direct_touch_190.c to pull equipped Bow into Link's hand cleanly.
bool custom_hud_take_bow_equip_req(void);
int custom_hud_wheel_want_rune(void);
void custom_hud_wheel_mark_synced(int rune);
// Active header height as fraction of active viewport height.
float custom_hud_get_header_frac(void);
// Active in-game DoCommand Flurry Rush prompt state and 1280x720 centered layout coords.
bool native_flurry_rush_prompt(float *out_lx, float *out_ly, float *out_lsz);
#ifdef __cplusplus
}
#endif
#endif
