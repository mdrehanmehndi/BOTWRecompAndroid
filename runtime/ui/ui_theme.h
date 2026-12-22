// BOTW Mobile UI v3 — Liquid Glass theme: tokens, Karla fonts, icons, Kawase-blurred wallpaper backdrop,
// true screen-space Liquid Glass surfaces, touch press-fade ripples, and shared controls.
#pragma once
#include <stddef.h>

#include "imgui.h"

namespace ui {

// ------------------------------------------------------------------ tokens (Liquid Glass + Meadow Gold palette)
#define UI_RGBA(r, g, b, a) ((ImU32)(((ImU32)(a) << 24) | ((ImU32)(b) << 16) | ((ImU32)(g) << 8) | (ImU32)(r)))
namespace col {
constexpr ImU32 background_start = UI_RGBA(0x0A, 0x12, 0x14, 0x7A), background_end = UI_RGBA(0x0E, 0x18, 0x1A, 0x8C);
constexpr ImU32 text_primary = UI_RGBA(0xF5, 0xF8, 0xF7, 0xFF), text_secondary = UI_RGBA(0xC8, 0xD4, 0xD2, 0xFF);
constexpr ImU32 gold = UI_RGBA(0xE2, 0xC3, 0x75, 0xFF), gold_text = UI_RGBA(0xE2, 0xC3, 0x75, 0xFF);
constexpr ImU32 icon = UI_RGBA(0xE2, 0xC3, 0x75, 0xFF), focus = UI_RGBA(0xE2, 0xC3, 0x75, 0xFF);
constexpr ImU32 panel_fill = UI_RGBA(0x0E, 0x18, 0x1A, 0x76), panel_border = UI_RGBA(0xFF, 0xFF, 0xFF, 0x36);
constexpr ImU32 row_divider = UI_RGBA(0xFF, 0xFF, 0xFF, 0x18);
constexpr ImU32 choice_fill = UI_RGBA(0xFF, 0xFF, 0xFF, 0x1C), choice_border = UI_RGBA(0xFF, 0xFF, 0xFF, 0x3C);
constexpr ImU32 choice_text = UI_RGBA(0xF5, 0xF8, 0xF7, 0xFF);
constexpr ImU32 primary_fill = UI_RGBA(0xC9, 0xA4, 0x52, 0xC8), primary_text = UI_RGBA(0xF5, 0xF8, 0xF7, 0xFF);
constexpr ImU32 secondary_fill = UI_RGBA(0xFF, 0xFF, 0xFF, 0x1C), secondary_text = UI_RGBA(0xF5, 0xF8, 0xF7, 0xFF);
constexpr ImU32 secondary_border = UI_RGBA(0xFF, 0xFF, 0xFF, 0x3D);
constexpr ImU32 danger_fill = UI_RGBA(0xB8, 0x4E, 0x46, 0x48), danger_text = UI_RGBA(0xFF, 0xC6, 0xBE, 0xFF);
constexpr ImU32 danger_border = UI_RGBA(0xE8, 0x7A, 0x70, 0x78);
constexpr ImU32 field_fill = UI_RGBA(0x0A, 0x12, 0x14, 0xA8), field_border = UI_RGBA(0xFF, 0xFF, 0xFF, 0x38);
constexpr ImU32 field_text = UI_RGBA(0xF5, 0xF8, 0xF7, 0xFF);
constexpr ImU32 notice_fill = UI_RGBA(0xF2, 0xB8, 0x4B, 0x22), notice_border = UI_RGBA(0xF2, 0xB8, 0x4B, 0x66);
constexpr ImU32 notice_text = UI_RGBA(0xF7, 0xDB, 0x99, 0xFF);
constexpr ImU32 error_fill = UI_RGBA(0xC8, 0x52, 0x4A, 0x2B), error_border = UI_RGBA(0xE8, 0x7A, 0x70, 0x72);
constexpr ImU32 error_text = UI_RGBA(0xFF, 0xC2, 0xBA, 0xFF);
constexpr ImU32 modal_fill = UI_RGBA(0x0A, 0x12, 0x14, 0xC4), modal_border = UI_RGBA(0xFF, 0xFF, 0xFF, 0x3D);
constexpr ImU32 modal_backdrop = UI_RGBA(0x04, 0x0A, 0x0C, 0xB8);
constexpr ImU32 switch_off_track = UI_RGBA(0xFF, 0xFF, 0xFF, 0x28), switch_off_thumb = UI_RGBA(0xD8, 0xE2, 0xE0, 0xFF);
constexpr ImU32 switch_on_track = UI_RGBA(0xE2, 0xC3, 0x75, 0xE0), switch_on_thumb = UI_RGBA(0x12, 0x1E, 0x1B, 0xFF);
constexpr ImU32 slider_track = UI_RGBA(0xFF, 0xFF, 0xFF, 0x28), slider_thumb = UI_RGBA(0xE2, 0xC3, 0x75, 0xFF);
constexpr ImU32 tab_idle = UI_RGBA(0xC8, 0xD4, 0xD2, 0xFF), tab_selected = UI_RGBA(0xF5, 0xF8, 0xF7, 0xFF);
constexpr ImU32 tab_underline = UI_RGBA(0xE2, 0xC3, 0x75, 0xFF);
constexpr ImU32 footer_fill = UI_RGBA(0x0A, 0x12, 0x14, 0x9E), footer_back_fill = UI_RGBA(0xFF, 0xFF, 0xFF, 0x1E);
constexpr ImU32 status_online = UI_RGBA(0x5F, 0xD3, 0x8D, 0xFF), status_connecting = UI_RGBA(0xF2, 0xB8, 0x4B, 0xFF);
constexpr ImU32 header_border = UI_RGBA(0xFF, 0xFF, 0xFF, 0x26), app_label = UI_RGBA(0xC8, 0xD4, 0xD2, 0xFF);
constexpr ImU32 crest_border = UI_RGBA(0xE2, 0xC3, 0x75, 0x72), crest_fill = UI_RGBA(0xFF, 0xFF, 0xFF, 0x0C);
constexpr ImU32 session_text = UI_RGBA(0xC8, 0xD4, 0xD2, 0xFF), page_sub = UI_RGBA(0xC8, 0xD4, 0xD2, 0xFF);
constexpr ImU32 tag_fill = UI_RGBA(0xFF, 0xFF, 0xFF, 0x1A), tag_border = UI_RGBA(0xFF, 0xFF, 0xFF, 0x3C);
constexpr ImU32 tag_text = UI_RGBA(0xF5, 0xF8, 0xF7, 0xFF), tab_glow = UI_RGBA(0xE2, 0xC3, 0x75, 0x22);
constexpr ImU32 chevron = UI_RGBA(0xC8, 0xD4, 0xD2, 0xFF), range_value = UI_RGBA(0xE2, 0xC3, 0x75, 0xFF);
constexpr ImU32 footer_back_text = UI_RGBA(0xF5, 0xF8, 0xF7, 0xFF), footer_subtle = UI_RGBA(0xE2, 0xC3, 0x75, 0xFF);
constexpr ImU32 footer_note = UI_RGBA(0xC8, 0xD4, 0xD2, 0xFF), subgroup_line = UI_RGBA(0xE2, 0xC3, 0x75, 0x66);
constexpr ImU32 room_hover = UI_RGBA(0xFF, 0xFF, 0xFF, 0x14), avatar_fill = UI_RGBA(0xFF, 0xFF, 0xFF, 0x18);
constexpr ImU32 avatar_border = UI_RGBA(0xFF, 0xFF, 0xFF, 0x3C), room_right = UI_RGBA(0xC8, 0xD4, 0xD2, 0xFF);
constexpr ImU32 empty_text = UI_RGBA(0xC8, 0xD4, 0xD2, 0xFF), modal_text = UI_RGBA(0xF5, 0xF8, 0xF7, 0xFF);
constexpr ImU32 modal_body = UI_RGBA(0xC8, 0xD4, 0xD2, 0xFF), option_selected = UI_RGBA(0xE2, 0xC3, 0x75, 0x2B);
constexpr ImU32 option_selected_text = UI_RGBA(0xF5, 0xE6, 0xB8, 0xFF), toast_fill = UI_RGBA(0x0E, 0x18, 0x1A, 0xE6);
constexpr ImU32 toast_text = UI_RGBA(0xF5, 0xF8, 0xF7, 0xFF), field_placeholder = UI_RGBA(0x98, 0xA8, 0xA6, 0xFF);
}  // namespace col

// ------------------------------------------------------------------ fonts (Karla: Regular / Text 550 / SemiBold / Bold)
enum Font {
    F_APP,           // 12, 400, tracking 1.2
    F_HEADER,        // 28, 600, tracking -0.7
    F_TITLE,         // 25, 600, tracking -0.4
    F_TAB,           // 17, 600
    F_SECTION,       // 12, 700, capitals, tracking 2
    F_OPTION,        // 19, 550, line height 1.35
    F_HELP,          // 14, 400, line height 1.5
    F_VALUE,         // 17, 400
    F_BUTTON,        // 16, 600
    F_NOTICE,        // 15, 400, line height 1.55
    F_BADGE,         // 11, 600, tracking 1
    F_MODAL_TITLE,   // 24, 700
    F_MODAL_OPTION,  // 19, 400
    F_SESSION,       // 13, 400 (the header's status, a room's details)
    // the start screen (TELA-INICIAL.md)
    F_HERO,          // 65, 500, line height 0.98, tracking -2.3: "Breath of the Wild" only (its letters are all it has)
    F_BRAND,         // 21, 700
    F_PLAY,          // 22, 700
    F_HOME_BUTTON,   // 18, 600
    F_PROMO_TITLE,   // 23, 600
    F_COUNT
};
// Draws with role f's face at another CSS size while it lives (the start screen's compact title: 48 instead of 65)
struct SizeOverride {
    explicit SizeOverride(float css);
    ~SizeOverride();
    float prev;
};
// Adds the Karla faces to the atlas of the current ImGui context (before it is built), baked for px_per_dp. False: the
// fonts are missing (the menus then use the context's default font). again: the same context's atlas built anew (new
// letters, #791): its textures (icons, background) stay.
bool add_fonts(ImFontAtlas *atlas, float px_per_dp, bool again = false);
ImFont *font(Font f);
float size(Font f);  // in pixels at ui::k
// The pixels a logical unit is for a target `target_h` pixels tall (the screen's density times the swapchain's share of
// it, times Android's font size setting); the fonts are baked for it.
float px_per_dp(float target_h);
float font_scale(void);  // Android's font size setting (1: default), clamped

extern float k;  // this frame's pixels per logical unit
// Once a frame before drawing a menu: k for a target `target_h` pixels tall
void frame_begin(float target_h);
inline float dp(float v) { return v * k; }

// The safe area (the camera cutout, the gesture bar): set by the main thread as fractions of the window's width / height
void set_insets(float l, float t, float r, float b);
ImVec4 insets(void);  // in the current ImGui context's display pixels: x left, y top, z right, w bottom

// ------------------------------------------------------------------ text
// line_height: a multiple of the size (0: the font's own); tracking in logical units; wrap 0: one line
ImVec2 text_size(Font f, const char *s, float wrap = 0, float line_height = 0, float tracking = 0, const char *end = NULL);
// Draws it; returns its height
float text(ImDrawList *dl, Font f, ImVec2 p, ImU32 c, const char *s, float wrap = 0, float line_height = 0,
           float tracking = 0, const char *end = NULL);
ImU32 alpha(ImU32 c, float a);  // c with its alpha times a

// ------------------------------------------------------------------ icons (assets/atlas/icons@3x.png)
enum Icon { I_CREST, I_CHEVRON_DOWN, I_ARROW_LEFT, I_ARROW_RIGHT, I_ARROW_OUT, I_COPY, I_CHECK, I_CLOSE, I_HOME, I_LOCK,
            I_NETWORK, I_PLAYER, I_PLUS, I_WARNING, I_NONE };
// centred on c, `size` logical units (20-24; the crest 28); tint multiplies the gold art (white: as drawn)
void icon(ImDrawList *dl, Icon i, ImVec2 c, float size, ImU32 tint = IM_COL32_WHITE);

// The approved illustrated Sheikah icons (v3: assets/icons-concept/sheikah-icons-balanced-v3.png, cut and cleaned into
// assets/artwork/ui-icons-sheikah-v3@3x.png): drawn in their own colours (no tint), `size` logical units (tabs 32-40,
// buttons 28-36, rooms 24-28); alpha dims them (disabled 0.4)
enum SheikahIcon { S_VIDEO, S_AUDIO, S_TOUCH, S_FILES, S_MODS, S_MULTIPLAYER, S_SETTINGS, S_PLAY, S_EXIT, S_HOME, S_LOCK,
                   S_COPY, S_NONE };
void sicon(ImDrawList *dl, SheikahIcon i, ImVec2 c, float size, float alpha = 1);

// ------------------------------------------------------------------ Liquid Glass background & surfaces
// Default horizontal focal point: ~63% right-of-center so Link on Epona & mossy spires stay framed on narrow screens.
constexpr float kDefaultBgFocusX = 0.63f;

// Computes aspect-fill (cover) UV bounds for a full-screen background rect a..b.
void background_uvs(ImVec2 a, ImVec2 b, float focus_x, ImVec2 *uv0, ImVec2 *uv1);
// Draws crisp wallpaper covering a..b with zero distortion / zero black bars.
void background_art(ImDrawList *dl, ImVec2 a, ImVec2 b, float focus_x = kDefaultBgFocusX);
// Draws crisp wallpaper + subtle directional left/bottom edge vignette (keeps artwork bright & open on right).
void background(ImDrawList *dl, ImVec2 a, ImVec2 b);
// Draws the pre-blurred Kawase wallpaper covering a..b with a slate-pine scrim (for Settings & full-screen overlays).
void background_blurred(ImDrawList *dl, ImVec2 a, ImVec2 b, float focus_x = kDefaultBgFocusX,
                        ImU32 scrim = UI_RGBA(0x0A, 0x12, 0x14, 0x6A));

enum GlassKind { GLASS_HERO, GLASS_PANEL, GLASS_DOCK, GLASS_MODAL, GLASS_GOLD, GLASS_MIST, GLASS_AMBER };
// Draws a true frosted Liquid Glass surface at rect a..b using screen-space UVs of the blurred wallpaper,
// layered with glass tint, top specular sheen, crisp 1px luminous border, and optional soft outer drop shadow.
void glass_rect(ImDrawList *dl, ImVec2 a, ImVec2 b, float rounding, GlassKind kind,
                ImVec2 screen_origin = ImVec2(0, 0), ImVec2 screen_size = ImVec2(0, 0),
                float focus_x = kDefaultBgFocusX, bool drop_shadow = true);
// Draws only the blurred backdrop sample mapped to screen-space UVs behind rect a..b (for custom tints/clipping).
void glass_backdrop(ImDrawList *dl, ImVec2 a, ImVec2 b, float rounding,
                    ImVec2 screen_origin = ImVec2(0, 0), ImVec2 screen_size = ImVec2(0, 0),
                    float focus_x = kDefaultBgFocusX);

// ------------------------------------------------------------------ Touch press & fade-out ripple
void press_ripple_update(ImGuiID id, bool pressed_now, bool triggered, bool cancelled, ImVec2 touch_pos);
void press_ripple_draw(ImDrawList *dl, ImGuiID id, ImVec2 a, ImVec2 b, float rounding, bool warm_tint = false);

// ------------------------------------------------------------------ shared controls
enum ButtonKind { B_PRIMARY, B_SECONDARY, B_DANGER, B_BACK, B_SUBTLE };
// A button (height 50, radius 10; footer ones 48): an icon before (or after: icon_after) the label. Its size for layout:
ImVec2 button_size(const char *label, ButtonKind kind, Icon ic = I_NONE);
bool button(const char *label, ButtonKind kind, Icon ic = I_NONE, bool icon_after = false, bool disabled = false,
            float min_w = 0);
// Buttons in a row with a gap of 12, wrapping: actions_begin, then each button with actions_next before it
void actions_begin(void);
void actions_next(const char *label, ButtonKind kind, Icon ic = I_NONE);
void actions_end(void);
// A notice (15, line height 1.55): attention (gold) or an error; full width
void notice(const char *text, bool error = false);
// A small capitals badge (11, 600, tracking 1), e.g. EXPERIMENTAL; returns its size; draw = false: measure only
ImVec2 badge(ImDrawList *dl, ImVec2 p, const char *text, bool draw = true);
// The focus ring (focus colour, 3 wide, 3 out) around a rectangle
void focus_ring(ImDrawList *dl, ImVec2 a, ImVec2 b, float rounding);
bool nav_focused(void);  // the last item has the controller's cursor (visible)

// Modals (max 500 wide, 12 from the screen's edges, padding 26, radius 22, the backdrop): between modal_begin (true:
// open) and modal_end. Open one with ImGui::OpenPopup(id).
bool modal_begin(const char *id, float max_w_dp = 520.0f);
void modal_end(void);
void modal_title(const char *t);
void modal_body(const char *t);
// A confirmation: title, body, Cancel on the left, `yes` on the right (danger: the danger look). Returns 1 confirmed,
// -1 cancelled (Cancel, B, the Android back), 0 neither (or not open).
int confirm(const char *id, const char *title, const char *body, const char *yes, bool danger = false);

// The project's Discord server (README.md's badge): a pill with the logo and "Discord" at the right of the start
// screen's and the menu's headers. discord_size: its size for layout; discord_button: drawn at p (its top left), true
// when tapped (the caller opens DISCORD_INVITE)
constexpr const char *DISCORD_INVITE = "https://discord.gg/XvfThEkx8S";
ImVec2 discord_size(float h);
bool discord_button(ImVec2 p, float h);

// A brief confirmation at the bottom (3.2 s): copied, saved
void toast(const char *text);
void toast_draw(void);  // once a frame, last

}  // namespace ui
