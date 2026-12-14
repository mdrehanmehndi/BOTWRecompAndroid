#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __ANDROID__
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

// Resets all active touches, pulses, and sprint lock (called on mode/focus changes).
void custom_hud_reset(void);

// True while a quick-select picker, bow draw, or rune wheel is actively held.
bool custom_hud_picker_held(void);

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

// Custom Action Layout Editor & persistence (custom_hud_layout.ini)
bool custom_hud_layout_is_default(void);
void custom_hud_layout_reset(void);
void custom_hud_edit_begin(void);
bool custom_hud_edit_handle_event(const SDL_Event *e, float disp_w, float disp_h, int *out_exit);
void custom_hud_edit_draw(ImDrawList *dl, ImFont *font, ImVec2 display);

#ifdef __cplusplus
extern "C" {
#endif
// True while the custom Rune Fan is open (used by native.c to hide MainShortCut_00 visual root pane).
bool custom_hud_rune_fan_open(void);
// One-shot request consumed on main game thread in native.c to pull equipped Bow into Link's hand cleanly.
bool custom_hud_take_bow_equip_req(void);
#ifdef __cplusplus
}
#endif
#endif
