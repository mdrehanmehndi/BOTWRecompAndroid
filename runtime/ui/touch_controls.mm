// On-screen controls on Android (docs/las/ANDROID-PORT.md, Fase 4): both sticks, A / B / X / Y, L / R / ZL / ZR,
// L3 / R3 (the sticks' clicks), the d-pad, Minus / Plus and a button for the in-game menu, drawn over the game with
// ImGui (ui/menu.mm menu_render) while no controller is connected. Fingers come from SDL's touch events (ui_run,
// runtime/nvn/vulkan/device.c); what they hold joins the controller's buttons and sticks in runtime/hle/input.c
// (g_touch_buttons, g_touch_lx / ly, g_touch_rx / ry). Both sticks float: the left one starts where a finger lands in
// the left part of the screen, the right one (BOTW's camera) where it lands on the right, off the buttons. With the
// menu or the name entry up, touches stay mouse clicks for the menu. The Android back button opens the menu too.
// FPS-style options (Controls tab): the camera by dragging - by the finger's travel where the game version has the hooks
// (hle/touch_cam.c, cam_drag), else its speed as the stick's tilt (drag_frame) -, the sticks drawn only while touched,
// and each stick's area a whole half of the screen.
// The layout is the player's (the Controls tab, ui/controls_ui.mm): each control's place (g_settings.touch_pos, a
// share of the screen; negative: the default), their size and opacity. Editing it (touch_edit_begin) closes the menu
// and lets the controls be dragged; a bar on the screen saves, resets or cancels.
// The icon layout (g_settings.touch_scheme 1; design/touch-controls-concept/IMPLEMENTACAO-TOUCH-V1.md): while playing in
// the world (hle/widescreen.c widescreen_world_play), buttons drawn as what they do - the game's own item icons, read
// from its RomFS (services/fs.c fs_romfs_read), and assets/artwork/touch-actions-v1.png - at places of their own
// (g_settings.touch_pos2). Some are gestures: the bow, weapon and shield hold their button while the same finger's
// drag tilts the right stick (aiming, the game's pickers); the power taps L, or held opens the rune wheel (d-pad up).
// The game's menus keep the classic layout.
// Options asked for by players (settings.h touch_lock_toggle and on): a tap that keeps the shield or the sprint held, running
// by the stick's edge, the d-pad in the icon layout, nothing drawn during a cutscene, A in the attack's place while riding:
// hold_frame, event_frame, shown2, pos_of2.
#ifdef __ANDROID__
#include <SDL3/SDL.h>
#include "direct_touch.h"
#include "custom_hud.h"
#include "botw_font.h"
#include <float.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

#include "coop_menu.h"
#include "i18n.h"
#include "imgui.h"
#include "hle.h"

extern "C" {
#include "config_hot.h"
#include "custom_settings.h"
#include "settings.h"
#include "paths.h"
#include "touch_cam.h"
uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);
uint64_t vk_imgui_texture_rgba_dyn(const void *rgba, int w, int h);
void vk_imgui_texture_drop(uint64_t id);
void vk_imgui_textures_collect(void);
void vk_imgui_textures_stats(uint32_t *live, uint64_t *live_bytes, uint32_t *dying, uint64_t *dying_bytes);
bool menu_input_captured(void);  // ui/menu.mm
void menu_test_open(void);       // ui/menu.mm: opens the in-game menu
int nfp_reader_state(void);      // services/nfp.c: 1 while the game looks for an amiibo
void menu_request_close(void);   // ui/menu.mm
bool input_pad_present(void);    // hle/input.c: a controller with axes (not a fingerprint sensor, #477)
bool input_pad_usable(uint32_t id);
_Atomic uint64_t g_touch_buttons;  // (runtime/hle/input.c) Switch button bits held on the screen
_Atomic int32_t g_touch_lx, g_touch_ly;  // left stick, -32767..32767, y up
_Atomic int32_t g_touch_rx, g_touch_ry;  // right stick
bool widescreen_world_play(void);                       // hle/widescreen.c
bool widescreen_is_map_active(void);                     // hle/widescreen.c
bool widescreen_is_title_active(void);                   // hle/widescreen.c
bool widescreen_is_title_subscreen_active(void);         // hle/widescreen.c
bool widescreen_is_loading_tip_active(void);             // hle/widescreen.c
bool widescreen_is_pause_menu_active(void);              // hle/widescreen.c
bool widescreen_is_inventory_tab(void);                  // hle/widescreen.c
bool widescreen_is_scope_active(void);                   // hle/widescreen.c
bool widescreen_hud_suppressed(void);                    // hle/widescreen.c
bool widescreen_in_cutscene(void);                       // hle/widescreen.c
void widescreen_set_map3d_zoom(float z);                 // hle/widescreen.c
float widescreen_get_map3d_zoom(void);                   // hle/widescreen.c
int widescreen_get_map_sensor_state(void);               // hle/widescreen.c
void widescreen_ui_rect(float w, float h, float *rx, float *ry, float *rw, float *rh);
bool widescreen_minimap_at(float w, float h, float *x, float *y, float *r);
bool widescreen_talk(void);
float widescreen_fov_sens_scale(void);
bool widescreen_minimap_up(void);
bool framepace_in_event(void);  // hle/framepace.c: a cutscene, a talk, an item's fanfare
bool framepace_in_menu(void), framepace_on_title(void);
int rt_ride_state(void);        // coop.c: 0, 1 riding an animal, 2 the Master Cycle
uint8_t *fs_romfs_read_ex(const char *path, size_t *size, int *why);  // services/fs.c
uint32_t fs_romfs_generation(void);
}
#include "icon_cache.h"
enum { FS_ROMFS_OK, FS_ROMFS_NOT_READY, FS_ROMFS_ABSENT, FS_ROMFS_IO };  // (services/fs.c fs_romfs_read_ex)

// the Switch button bits (runtime/hle/input.c)
enum { TB_A = 0, TB_B, TB_X, TB_Y, TB_LSTICK, TB_RSTICK, TB_L, TB_R, TB_ZL, TB_ZR, TB_PLUS, TB_MINUS,
       TB_LEFT, TB_UP, TB_RIGHT, TB_DOWN };
enum { C_NONE = -1, C_STICK = 100, C_MENU = 101, C_DONE = 102, C_RESET = 103, C_CANCEL = 104, C_RSTICK = 105, C_VOICE = 108, C_CAM_ZOOM = 109,
       C_MAP_PAN = 109, C_MAP_EDGE = 110, C_PAD_FALLBACK = 111, C_UI_AREA = 112, C_HUB_BTN = 113, C_MAP3D_ZIN = 114, C_MAP3D_ZOUT = 115, C_HUB_TAB0 = 120 };
// the controls, in g_settings.touch_pos order (TOUCH_NCTL entries; LAS's first twelve keep their places in saved layouts)
enum { K_A, K_B, K_X, K_Y, K_L, K_ZL, K_R, K_ZR, K_MINUS, K_PLUS, K_MENU, K_STICK,
       K_RSTICK, K_LS, K_RS, K_UP, K_DOWN, K_LEFT, K_RIGHT, K_N };
_Static_assert(K_N == TOUCH_NCTL, "settings.h TOUCH_NCTL");

// The icon layout's controls, in g_settings.touch_pos2 order (TOUCH_NCTL2 entries): what each holds (a Switch button
// bit, -1 none), its default place (a share of the screen) and radius (a share of its height)
enum { I_MOVE, I_CROUCH, I_WEAPON, I_SHIELD, I_WHISTLE, I_SLATE, I_SCOPE, I_INVENTORY, I_ATTACK, I_POWER, I_BLOCK, I_BOW,
       I_JUMP, I_SPRINT, I_A, I_R, I_MENU, I_PUSH, I_PULL, I_MLEFT, I_MRIGHT, I_CANCEL, I_ARROWS, I_ALBUM, I_MAP, I_N };
_Static_assert(I_N == TOUCH_NCTL2, "settings.h TOUCH_NCTL2");
static const struct { int bit; float x, y, r; } IC[I_N] = {
    {-1, 0.11f, 0.75f, 0},               // the left stick's resting place
    {TB_LSTICK, 0.07f, 0.92f, 0.040f},   // crouch (minimal borderless text pill, bottom-left)
    {TB_RIGHT, 0.0544f, 0.5638f, 0.048f},// weapon: held, the right stick picks one in the game's bar
    {TB_LEFT, 0.125f, 0.565f, 0.048f},   // shield: the same
    {TB_DOWN, 0.175f, 0.92f, 0.040f},    // whistle (minimal borderless text pill, bottom-left)
    {TB_RSTICK, 0.54f, 0.90f, 0.040f},   // the Sheikah Slate: its scope (R3) - the map opens from the minimap
    {-1, 0.62f, 0.90f, 0},               // (was the scope: kept for saved layouts, not shown)
    {TB_PLUS, 0.935f, 0.35f, 0.042f},    // inventory
    {TB_Y, 0.840f, 0.720f, 0.088f},      // attack: ergonomic thumb arc anchor
    {TB_L, 0.840f, 0.510f, 0.056f},      // power (outer arc): L on a tap; held, the rune fan
    {TB_ZL, 0.940f, 0.650f, 0.052f},     // shield up / lock on (inner arc)
    {TB_ZR, 0.735f, 0.640f, 0.056f},     // bow (outer arc): held, the same finger's drag aims
    {TB_X, 0.735f, 0.800f, 0.050f},      // jump (inner arc)
    {TB_B, 0.835f, 0.880f, 0.050f},      // sprint (inner arc)
    {TB_A, 0.935f, 0.790f, 0.052f},      // interact (anchor)
    {TB_R, 0.940f, 0.500f, 0.044f},      // throw (outer arc): held, the same finger's drag aims
    {C_MENU, 0.5f, 0.055f, 0.040f},      // the app's menu (the Sheikah eye)
    {TB_UP, 0.735f, 0.375f, 0.04f},      // Magnesis: the d-pad, a cross (only with Magnesis selected: shown2) - up
    {TB_DOWN, 0.735f, 0.505f, 0.04f},    //   pushes the object away, down pulls it closer
    {TB_LEFT, 0.695f, 0.44f, 0.04f},     //   left
    {TB_RIGHT, 0.775f, 0.44f, 0.04f},    //   right
    {TB_B, 0.085f, 0.40f, 0.05f},        // cancel (B): only while the bow or a throw is held - the left thumb's (shown2)
    {TB_LEFT, 0.19f, 0.40f, 0.05f},      // arrows: only while the bow is held - held, the game's arrow picker
    {TB_MINUS, 0.735f, 0.44f, 0.045f},   // the album (Minus): only with the camera rune selected
    {TB_MINUS, 0.62f, 0.90f, 0.043f},    // the map (Minus): while there is no minimap up top
};
enum { C_ICON = 300, C_EDIT2 = 400 };  // (a finger's ctl: an icon control, C_ICON + I_*; dragged while editing, C_EDIT2 + I_*)
#define POWER_HOLD_MS 280  // (the power held this long: the rune wheel, and no L)
#define PULSE_MS 100       // (a button tapped shorter stays held this long: the game reads it at least once)

typedef struct { float x, y, r; int bit; const char *label; bool rect; float w, h; int k; } Ctl;

static pthread_mutex_t t_lock = PTHREAD_MUTEX_INITIALIZER;
// (icon gestures: sx / sy where the finger landed, t0 when, wheel: the power held into the rune wheel)
// (cam: a finger that turns the camera by its travel, latched as it lands: touch_cam_live. slid: on the shield, it parried;
// on the bow or a throw with motion controls on, it has moved enough to aim as well)
static struct { SDL_FingerID id; int ctl; float x, y, dx, dy, sx, sy; uint64_t t0; bool wheel, cam, minimap_cand, slid; } fingers[10];
static uint64_t pulse_until[16];  // (icon layout) button bits still held after a short tap, until then (ms)
static uint64_t keep_icons_until;  // (icon layout) kept through a game menu until then (ms): mode_check
// Shield surfing (the game's: shield up, jump, then A in the air): the shield button tapped twice and held - the
// second touch jumps (X) and presses A a moment later, the shield up while it's held
#define SURF_TAP_MS 300  // (the second touch this soon after the first let go)
#define SURF_A_MS 150    // (A this long after the jump: in the air)
#define PARRY_MS 600     // (a parry, a slide on the held shield: the next no sooner - a controller's A mashed: 0.45-0.63 s)
static uint64_t block_up_ms, surf_a_at;
static bool icons_on;  // the icon layout is the one in use (as of the last event or frame)
static bool map_touch_on;  // full-touch Map mode active
static bool scope_touch_on;  // full-touch Scope mode active
static int ui_touch_mode;  // 0 = none, 1 = Title Screen, 2 = Pause/Backpack/Menus
static bool pad_fallback_on;  // user toggled Classic pad fallback on a full-touch screen
static int ui_sel_col, ui_sel_row, title_sel_row;
static struct { int bit; uint64_t at, until; } ui_step_q[32];
static int ui_step_n;
static float map_pan_dx, map_pan_dy, map_pinch_delta;
static float map_pan_vx, map_pan_vy;
static uint64_t map_inertia_until, map_snap_until;
static bool map_popup_open;
static float map_pop_acc_x, map_pop_acc_y;
static float ui_acc_x, ui_acc_y;
static bool ui_two_tap, ui_dragged;
static float map_prev_pinch_d, map_two_avg_x0;
static bool map_two_active;
static float map3d_zoom = 1.0f;
extern "C" {
extern volatile int g_inject_plus;
bool framepace_paused(void);
bool framepace_is_movie_state(void);
bool framepace_screen_active_190(int sid);
bool framepace_screen_visible_190(int sid);
int framepace_slate_tab_190(void);
void dt_native_eui_input(float ux, float uy, bool down, bool move, bool up);
void dt_native_eui_cancel(void);
void dt_native_set_slate_target(int tab);
void dt_native_set_pause_target(int eng_tab);
int dt_native_peek_slate_target(void);
int dt_native_peek_pause_target(void);
int dt_native_get_pause_tab(void);
int dt_native_get_inv_cat(void);
int dt_native_get_inv_page(void);
int dt_native_hit_inv_cat(float ux, float uy);
bool dt_native_get_map_nearest_icon(float *out_x, float *out_y, float *out_dist);
bool dt_native_had_down_hit(void);
int dt_native_take_opt_step(void);
uint64_t dt_native_last_eui_hit_ms(void);
bool widescreen_is_modal_eui_active(void);
bool widescreen_is_closable_menu_active(void);
void custom_hud_draw_system_controls(void *dl_ptr, float rx, float ry, float rw, float rh);
bool native_pause_tab_settled(void);
bool framepace_fade_active_190(void);
void dt_native_add_link_rot(float ddeg);
void dt_native_reset_link_rot(void);
extern uint64_t renderer_present_count(void);
extern "C" ImFont *menu_hub_font(void);
void dt_screen_cap_request(void);
bool dt_screen_cap_toast(char *out, size_t n);
bool widescreen_ui_centred(void);
float widescreen_factor(void);
bool widescreen_cropped(void);
}
static int hub_live_group_190(void);
static int hub_live_tab_190(int grp);

// ---- Unified GTA V / TOTK Hub & Direct-Touch Inventory state
enum { HUB_MODE_NONE = 0, HUB_MODE_BAG = 1, HUB_MODE_UNIFIED = 2 };
enum { HUB_TAB_LOG = 0, HUB_TAB_MAP = 1, HUB_TAB_ALBUM = 2, HUB_TAB_COMP = 3, HUB_TAB_RUNES = 4, HUB_TAB_SYS = 5, HUB_TAB_COUNT = 6 };
enum { HUB_TR_IDLE = 0, HUB_TR_CLOSE_WAIT = 1, HUB_TR_OPEN_SEND = 2, HUB_TR_OPEN_WAIT = 3, HUB_TR_STEP = 4 };
static int g_hub_mode = HUB_MODE_NONE;
static int g_hub_cur_tab = HUB_TAB_MAP;
static int g_hub_tr_state = HUB_TR_IDLE;
static int g_hub_tr_target_group = 0;   // 1 = Plus (+), 2 = Minus (-)
static int g_hub_tr_target_idx = 1;     // Plus: 0=Log,1=Inv,2=Sys | Minus: 0=Runes,1=Map,2=Album,3=Comp
static int g_hub_tr_cur_plus = 1;       // tracks last Plus tab (default Inventory)
static int g_hub_tr_cur_minus = 1;      // tracks last Minus tab (default Map)
static uint64_t g_hub_tr_wait_until = 0;
static int g_hub_tr_pulse_bit = -1;
static uint64_t g_hub_tr_pulse_until = 0;
static float g_dt_rstick_x = 0.0f;
static uint64_t g_dt_rstick_until = 0;
static int g_dt_rstick_rem = 0;
static int g_dt_rstick_dir = 0;
static uint64_t g_dt_rstick_next = 0;
static int g_dt_cat_idx = 0;
static int g_dt_log_target = -1, g_dt_log_steps = 0;
static int g_dt_comp_target = -1, g_dt_comp_steps = 0;
static int nfingers;

// the sticks (0 left, 1 right): where each started and where its knob is (pixels)
static struct { bool on; float cx, cy, kx, ky; } stick[2];
static float disp_w = 1, disp_h = 1;  // the window in pixels (as last drawn)
static atomic_bool used;  // a touch since the last controller: show the controls
static atomic_bool hide_auto;  // a controller is connected (as of the last event or check)
static atomic_bool editing;
static float edit_pos[K_N][2];  // (editing) the layout being edited
static bool edit_icons;          // (editing) the icon layout, in edit_pos2
static float edit_pos2[I_N][2];
static float edit_size[K_N], edit_size2[I_N];  // (editing) each control's own size (g_settings.touch_size / _size2)
static int edit_sel = -1;  // (editing) the control the bar's - / + resize: its entry in the layout edited
static _Atomic uint64_t last_draw_ms;
static _Atomic uint64_t last_touch_ms;

static ImVec2 voice_button_center() { return ImVec2(disp_w * 0.24f, disp_h * 0.72f); }
static float voice_button_radius() { return disp_h * 0.048f; }
static bool voice_button_hit(float x, float y) {
    ImVec2 center = voice_button_center();
    float dx = x - center.x, dy = y - center.y;
    return dx * dx + dy * dy <= voice_button_radius() * voice_button_radius();
}

// The icon layout is in use: its setting on, playing in the world (or editing it), hidden during in-engine cutscenes
static bool icons_wanted(void) {
    if (editing) return true;
    return !widescreen_in_cutscene() && (widescreen_world_play() || custom_hud_picker_held());
}

static bool custom_hud_active(void) {
    bool active = icons_on && !editing && ui_touch_mode == 0 && !scope_touch_on && !map_touch_on &&
           !widescreen_is_loading_tip_active() && !framepace_is_movie_state() &&
           !widescreen_in_cutscene() &&
           g_hub_tr_state == HUB_TR_IDLE &&
           (!framepace_paused() || custom_hud_picker_held());
    static bool prev_active = false;
    if (prev_active && !active && framepace_screen_active_190(42) && !framepace_paused()) {
        fprintf(stderr, "[hud-drop] icons=%d ui=%d scope=%d map=%d cut=%d talk=%d mod=%d(sid=%u) cls=%d wp=%d sup=%d\n",
                icons_on, ui_touch_mode, scope_touch_on, map_touch_on,
                widescreen_in_cutscene(), widescreen_talk(),
                widescreen_is_modal_eui_active(), widescreen_modal_eui_sid(),
                widescreen_is_closable_menu_active(), widescreen_world_play(), widescreen_hud_suppressed());
    }
    prev_active = active;
    return active;
}

static void default_pos(int k, float *x, float *y) {  // in pixels
    float w = disp_w, h = disp_h, u = h / 100.0f, gap = 13.0f * u, fx = w - 20 * u, fy = h - 27 * u, sw = 15 * u;
    float dx = 15 * u, dy = h - 58 * u, dg = 7.5f * u;  // the d-pad: above the left stick
    switch (k) {
    case K_A: *x = fx + gap, *y = fy; break;  // face buttons: a diamond, Switch layout (A east)
    case K_B: *x = fx, *y = fy + gap; break;
    case K_X: *x = fx, *y = fy - gap; break;
    case K_Y: *x = fx - gap, *y = fy; break;
    case K_L: *x = 4 * u + sw / 2, *y = 20 * u; break;  // shoulders: L / ZL top left, R / ZR top right
    case K_ZL: *x = 4 * u + sw / 2, *y = 10 * u; break;
    case K_R: *x = w - 4 * u - sw / 2, *y = 20 * u; break;
    case K_ZR: *x = w - 4 * u - sw / 2, *y = 10 * u; break;
    case K_MINUS: *x = w / 2 - 9 * u, *y = h - 7 * u; break;
    case K_PLUS: *x = w / 2 + 9 * u, *y = h - 7 * u; break;
    case K_MENU: *x = w / 2, *y = 6 * u; break;
    case K_RSTICK: *x = w - 62 * u, *y = h - 27 * u; break;  // the right stick's resting place
    case K_LS: *x = 40 * u, *y = h - 8 * u; break;  // the sticks' clicks, under each stick's resting place
    case K_RS: *x = w - 50 * u, *y = h - 8 * u; break;
    case K_UP: *x = dx, *y = dy - dg; break;
    case K_DOWN: *x = dx, *y = dy + dg; break;
    case K_LEFT: *x = dx - dg, *y = dy; break;
    case K_RIGHT: *x = dx + dg, *y = dy; break;
    default: *x = 20 * u, *y = h - 27 * u; break;  // the left stick's resting place
    }
}

static void pos_of(int k, float *x, float *y) {
    const float *p = editing ? edit_pos[k] : g_settings.touch_pos[k];
    if (p[0] >= 0 && p[1] >= 0) *x = p[0] * disp_w, *y = p[1] * disp_h;
    else default_pos(k, x, y);
}

static float size_scale(void) { return g_settings.touch_scale > 0.2f ? g_settings.touch_scale : 1.0f; }
// each control's own size, times size_scale (a classic layout entry / an icon layout entry)
static float size_of(int k) { float s = editing ? edit_size[k] : g_settings.touch_size[k]; return s > 0.1f ? s : 1.0f; }
static float size_of2(int k) { float s = editing ? edit_size2[k] : g_settings.touch_size2[k]; return s > 0.1f ? s : 1.0f; }
static float stick_radius(void) { return disp_h * 0.13f * size_scale(); }
static float stick_r(int s) {  // (a stick's own: the left one's size in either layout, the classic right one's)
    return stick_radius() * (icons_on ? (s ? 1.0f : size_of2(I_MOVE)) : size_of(s ? K_RSTICK : K_STICK));
}

// While riding, A (spur, the Master Cycle's throttle) and the attack trade places and sizes: A is the one held then
static int place2(int k) {
    if (editing || !g_settings.touch_ride || !rt_ride_state()) return k;
    return k == I_A ? I_ATTACK : k == I_ATTACK ? I_A : k;
}
static void pos_of2(int k, float *x, float *y) {  // (icon layout) in pixels
    k = place2(k);
    const float *p = editing ? edit_pos2[k] : g_settings.touch_pos2[k];
    if (p[0] >= 0 && p[1] >= 0) *x = p[0] * disp_w, *y = p[1] * disp_h;
    else *x = IC[k].x * disp_w, *y = IC[k].y * disp_h;
}
static float radius2(int k) { k = place2(k); return IC[k].r * disp_h * size_scale() * size_of2(k); }
static bool shown2(int k);
static bool talk_on(void);

enum { C_SMALLER = 106, C_BIGGER = 107 };
static bool is_bar(int bit) { return (bit >= C_DONE && bit <= C_CANCEL) || bit == C_SMALLER || bit == C_BIGGER; }
static int edit_bar(Ctl *c) {  // (editing) the bar: save, defaults, cancel - and with a control selected, - / + its size
    float u = disp_h / 100.0f, bw = 16 * u, bh = 8 * u, y = 30 * u;
    c[0] = (Ctl){disp_w / 2 - 18 * u, y, 0, C_DONE, "Done", true, bw, bh, -1};
    c[1] = (Ctl){disp_w / 2, y, 0, C_RESET, "Default", true, bw, bh, -1};
    c[2] = (Ctl){disp_w / 2 + 18 * u, y, 0, C_CANCEL, "Cancel", true, bw, bh, -1};
    if (edit_sel < 0) return 3;
    c[3] = (Ctl){disp_w / 2 - 6 * u, y + 11 * u, 0, C_SMALLER, "-", true, 10 * u, bh, -1};
    c[4] = (Ctl){disp_w / 2 + 6 * u, y + 11 * u, 0, C_BIGGER, "+", true, 10 * u, bh, -1};
    return 5;
}

static int layout(Ctl *c) {  // in pixels of the window (landscape)
    float u = disp_h / 100.0f, z0 = size_scale();
    static const struct { int k, bit; const char *label; int shape; } T[] = {
        {K_A, TB_A, "A", 0}, {K_B, TB_B, "B", 0}, {K_X, TB_X, "X", 0}, {K_Y, TB_Y, "Y", 0},
        {K_L, TB_L, "L", 1}, {K_ZL, TB_ZL, "ZL", 1}, {K_R, TB_R, "R", 1}, {K_ZR, TB_ZR, "ZR", 1},
        {K_MINUS, TB_MINUS, "-", 2}, {K_PLUS, TB_PLUS, "+", 2}, {K_MENU, C_MENU, "=", 2},
        {K_LS, TB_LSTICK, "L3", 2}, {K_RS, TB_RSTICK, "R3", 2},
        {K_UP, TB_UP, "^", 3}, {K_DOWN, TB_DOWN, "v", 3}, {K_LEFT, TB_LEFT, "<", 3}, {K_RIGHT, TB_RIGHT, ">", 3}};
    int n = 0;
    for (const auto &t : T) {
        float x, y, z = z0 * size_of(t.k);
        float br = 7.5f * u * z, sw = 15 * u * z, sh = 7 * u * z, sr = 4.5f * u * z, dr = 3.8f * u * z;
        pos_of(t.k, &x, &y);
        c[n++] = t.shape == 1 ? (Ctl){x, y, 0, t.bit, t.label, true, sw, sh, t.k}
                              : (Ctl){x, y, t.shape == 2 ? sr : t.shape == 3 ? dr : br, t.bit, t.label, false, 0, 0, t.k};
    }
    if (editing) n += edit_bar(c + n);
    return n;
}

static bool in_ctl(const Ctl *c, float x, float y) {
    float u = disp_h / 100.0f;
    if (c->rect) return fabsf(x - c->x) <= c->w / 2 + u && fabsf(y - c->y) <= c->h / 2 + u;
    float dx = x - c->x, dy = y - c->y, r = c->r * 1.25f;  // (a bit larger than drawn: thumbs)
    return dx * dx + dy * dy <= r * r;
}

// (icon layout) the control under (x, y): the edit bar, the nearest icon control (in a circle a bit larger than drawn),
// else a stick's area as in the classic layout. *k: its entry in touch_pos2.
static int hit2(float x, float y, int *k) {
    if (editing) {
        Ctl c[5];
        for (int i = 0, n = edit_bar(c); i < n; i++)
            if (fabsf(x - c[i].x) <= c[i].w / 2 && fabsf(y - c[i].y) <= c[i].h / 2) { *k = -1; return c[i].bit; }
    }
    int best = -1;
    float bd = 1e30f;
    for (int i = 0; i < I_N; i++) {
        if (i == I_MOVE || !shown2(i)) continue;
        if (i == I_MAP && best >= 0 && !editing) continue;  // (a control moved to its place goes first: no map by accident)
        float cx, cy, r = radius2(i) * 1.25f;  // (thumbs)
        pos_of2(i, &cx, &cy);
        float d = ((x - cx) * (x - cx) + (y - cy) * (y - cy)) / (r * r);
        if (d <= 1 && d < bd) bd = d, best = i;
    }
    if (best >= 0) { *k = best; return best == I_MENU ? C_MENU : C_ICON + best; }
    float R = stick_r(0);
    if (editing) {  // the left stick's resting place can be dragged
        float sx, sy;
        pos_of2(I_MOVE, &sx, &sy);
        *k = I_MOVE;
        if ((x - sx) * (x - sx) + (y - sy) * (y - sy) <= R * R) return C_STICK;
        *k = -1;
        return C_NONE;
    }
    bool half = g_settings.touch_half_areas;
    // Dynamic multi-touch pointer isolation: touching the left half while idle spawns the floating left stick;
    // once the left stick is held, the entire rest of the screen becomes the 1:1 Direct Touch Camera swipe pad.
    if (!stick[0].on && (half ? x < disp_w * 0.5f : x < disp_w * 0.45f && y > disp_h * 0.30f)) {
        *k = I_MOVE;
        return C_STICK;
    }
    *k = -1;
    return C_RSTICK;
}

extern "C" void widescreen_ui_rect(float disp_w, float disp_h, float *rx, float *ry, float *rw, float *rh);

static void ui_vp_metrics(float *rx, float *ry, float *rw, float *rh, float *hu) {
    widescreen_ui_rect(disp_w, disp_h, rx, ry, rw, rh);
    float ref_h = fminf(*rh, (*rw) * (9.0f / 16.0f));
    if (ref_h < 1.0f) ref_h = disp_h > 1.0f ? disp_h : 720.0f;
    *hu = ref_h / 100.0f;
}

static void hub_bar_band(float rx, float rw, float hu, float *bx, float *bw) {
    float max_w = hu * 100.0f * (16.0f / 9.0f) * 1.12f;
    *bw = fminf(rw, max_w);
    *bx = rx + (rw - *bw) * 0.5f;
}

// Aspect-adaptive soft-faded dark footer metrics: thicker on tall screens (4:3, 7:5), compact on 16:9 / ultrawide
static void ui_footer_metrics(float rx, float ry, float rw, float rh, float u,
                              float *core_y, float *mid_y, float *fade_y, float *cy, float *core_h_out) {
    (void)rx; (void)rw;
    float ar = (disp_h > 0.0f) ? (disp_w / disp_h) : (16.0f / 9.0f);
    float tall_t = fmaxf(0.0f, fminf(1.0f, (1.72f - ar) / 0.34f));
    float core_h = (6.2f + 2.6f * tall_t) * u;
    float mid_h  = (8.4f + 3.1f * tall_t) * u;
    float fade_h = (11.2f + 3.4f * tall_t) * u;
    if (core_y) *core_y = ry + rh - core_h;
    if (mid_y)  *mid_y  = ry + rh - mid_h;
    if (fade_y) *fade_y = ry + rh - fade_h;
    if (cy)     *cy     = ry + rh - core_h * 0.54f;
    if (core_h_out) *core_h_out = core_h;
}

static const char *kHubLabels[HUB_TAB_COUNT] = {
    "ADVENTURE LOG", "MAP", "ALBUM", "COMPENDIUM", "RUNES", "SYSTEM"
};

struct HubHeaderLayout {
    UiResponsiveBasis basis;
    float emblem_cx, emblem_cy, emblem_r;
    float close_cx, close_cy, close_r;
    float tab_x0[HUB_TAB_COUNT], tab_x1[HUB_TAB_COUNT];
    float tab_y0, tab_y1;
    float text_w[HUB_TAB_COUNT], text_h[HUB_TAB_COUNT];
    float fs, trk;
    bool use_botw;
    ImFont *hf;
};

static HubHeaderLayout g_hub_hdr_cache = {};
static bool g_hub_hdr_valid = false;

static void hub_compute_header_layout(ImFont *font, HubHeaderLayout *out) {
    UiResponsiveBasis b;
    ui_compute_responsive_basis(disp_w, disp_h, &b);
    out->basis = b;

    out->emblem_r = fmaxf(14.0f * b.fit_s, fminf(b.header_h * 0.25f, 22.0f * b.ui_s));
    out->emblem_cx = b.vp_x + b.margin_x + out->emblem_r + 6.0f * b.fit_s;
    out->emblem_cy = b.vp_y + b.header_h * 0.50f;

    const UiHudConfig *hc = config_ui_hud();
    float rx, ry, rw, rh, u;
    ui_vp_metrics(&rx, &ry, &rw, &rh, &u);
    float cfg_r = (hc->close_btn_radius_u > 0.5f ? hc->close_btn_radius_u : 2.6f) * u;
    out->close_r = fmaxf(24.0f * b.fit_s, cfg_r);
    out->close_cx = b.vp_x + b.vp_w - b.margin_x - 24.0f * b.fit_s;
    out->close_cy = b.vp_y + b.header_h * 0.50f;

    if (!botw_font_ready()) botw_font_reload();
    bool use_botw = botw_font_ready();
    ImFont *hf = menu_hub_font() ? menu_hub_font() : font;
    if (!hf && ImGui::GetCurrentContext()) hf = ImGui::GetFont();
    out->use_botw = use_botw;
    out->hf = hf;

    float fs = fmaxf(16.0f * b.fit_s, fminf(b.header_h * (use_botw ? 0.34f : 0.28f), 26.0f * b.ui_s));
    float trk = use_botw ? fmaxf(0.5f, 0.7f * b.fit_s) : 0.0f;

    float side_pad = (b.vp_x + b.vp_w) - (out->close_cx - out->close_r - 18.0f * b.fit_s);
    float band_l = b.vp_x + side_pad;
    float band_r = b.vp_x + b.vp_w - side_pad;
    float band_w = band_r - band_l;
    float min_pad_total = HUB_TAB_COUNT * 14.0f * b.fit_s;
    float max_band = 1080.0f * b.ui_s;
    if (band_w > max_band) {
        float mid = 0.5f * (band_l + band_r);
        band_l = mid - max_band * 0.5f;
        band_r = mid + max_band * 0.5f;
        band_w = max_band;
    }
    if (band_w < 240.0f) {
        band_l = b.vp_x + b.margin_x + 44.0f;
        band_r = b.vp_x + b.vp_w - b.margin_x - 44.0f;
        band_w = fmaxf(120.0f, band_r - band_l);
    }

    auto measure_all = [&](float cur_fs, float cur_trk, float *sum_w_out) {
        float s = 0.0f;
        for (int i = 0; i < HUB_TAB_COUNT; i++) {
            ImVec2 ts = use_botw ? botw_font_calc_size(cur_fs, kHubLabels[i], NULL, cur_trk)
                                 : (hf ? hf->CalcTextSizeA(cur_fs, FLT_MAX, 0, kHubLabels[i])
                                       : ImVec2((float)strlen(kHubLabels[i]) * cur_fs * 0.52f, cur_fs));
            out->text_w[i] = ts.x;
            out->text_h[i] = ts.y;
            s += ts.x;
        }
        *sum_w_out = s;
    };

    float sum_w2 = 0.0f;
    measure_all(fs, trk, &sum_w2);
    if (sum_w2 + min_pad_total > band_w && sum_w2 > 1.0f) {
        float ratio = fmaxf(0.62f, (band_w - min_pad_total) / sum_w2);
        fs *= ratio;
        trk *= ratio;
        measure_all(fs, trk, &sum_w2);
    }
    out->fs = fs;
    out->trk = trk;

    float extra = fmaxf(0.0f, band_w - sum_w2) / (float)HUB_TAB_COUNT;
    float cur_x = band_l;
    for (int i = 0; i < HUB_TAB_COUNT; i++) {
        float w = out->text_w[i] + extra;
        out->tab_x0[i] = cur_x;
        out->tab_x1[i] = cur_x + w;
        cur_x += w;
    }
    out->tab_y0 = b.vp_y;
    out->tab_y1 = b.vp_y + fmaxf(b.min_hit, b.header_h);

    g_hub_hdr_cache = *out;
    g_hub_hdr_valid = true;
}

extern "C" {
bool dt_native_comp_sensor_mode(void);
bool dt_native_comp_detail_open(void);
bool dt_native_album_detail_open(void);
bool dt_native_slate_tabs_locked(void);
bool dt_native_has_sensor_plus(void);
bool dt_native_comp_can_target(void);
void dt_native_comp_page_step(int dir);
void dt_native_album_page_step(int dir);
void dt_native_map_request_tap(float ux, float uy);
bool dt_native_map_take_tap_a_ready(void);
void dt_native_map_set_magnet_active(bool on);
bool dt_native_map_cursor_free(void);
}
static bool hub_is_modal_locked(void);
static bool hub_header_visible(void);

static int map_layout(Ctl *c) {
    const UiHudConfig *hc = config_ui_hud();
    float rx, ry, rw, rh, u;
    ui_vp_metrics(&rx, &ry, &rw, &rh, &u);
    float bx, bw;
    hub_bar_band(rx, rw, u, &bx, &bw);
    float f_core, f_mid, f_fade, f_cy, f_h;
    ui_footer_metrics(rx, ry, rw, rh, u, &f_core, &f_mid, &f_fade, &f_cy, &f_h);
    UiResponsiveBasis basis;
    ui_compute_responsive_basis(disp_w, disp_h, &basis);
    float cr = fmaxf(24.0f * basis.fit_s, (hc->close_btn_radius_u > 0.5f ? hc->close_btn_radius_u : 2.6f) * u);
    float close_cx = basis.vp_x + basis.vp_w - basis.margin_x - 24.0f * basis.fit_s;
    float close_cy = basis.vp_y + basis.header_h * 0.50f;
    int n = 0;
    bool modal_now = hub_is_modal_locked();
    c[n++] = (Ctl){close_cx, close_cy, cr, TB_B, (map_popup_open || modal_now) ? "BACK" : "CLOSE", false, 0, 0, -1};
    bool pop62 = framepace_screen_active_190(62);
    bool pop68 = framepace_screen_active_190(68);
    if (!map_popup_open && !pop62 && !pop68) {
        int sen_st = widescreen_get_map_sensor_state();
        bool show_sensor = (sen_st > 0);
        if (show_sensor) {
            float sr = fminf(2.75f * u, f_h * 0.40f);
            c[n++] = (Ctl){bx + bw - 5.2f * u, f_cy, sr, TB_Y, "SENSOR", false, 0, 0, -1};
        }
        if (framepace_screen_active_190(34)) {
            float pw = 16.5f * u, ph = fminf(4.6f * u, f_h * 0.72f);
            float lx = show_sensor ? (bx + bw - 18.8f * u) : (bx + bw - 10.5f * u);
            c[n++] = (Ctl){lx, f_cy, 0, TB_X, "LEAVE AREA", true, pw, ph, -1};
        }
    }
    return n;
}

static bool map_wanted(void) {
    if (editing || g_settings.touch_scheme != 1 || pad_fallback_on) return false;
    return widescreen_is_map_active();
}

static bool cam_pinch_active = false;
static float cam_pinch_prev_d = 0.0f;
static uint64_t cam_zoom_in_until = 0, cam_zoom_out_until = 0;

static int scope_layout(Ctl *c) {
    const UiHudConfig *hc = config_ui_hud();
    float rx, ry, rw, rh, u;
    ui_vp_metrics(&rx, &ry, &rw, &rh, &u);
    float cr = (hc->close_btn_radius_u > 0.5f ? hc->close_btn_radius_u : 2.6f) * u;
    bool cam_mode = framepace_screen_active_190(4);
    int n = 0;
    c[n++] = (Ctl){rx + rw - 5.5f * u, ry + 5.2f * u, cr, TB_B, "CLOSE", false, 0, 0, -1};
    c[n++] = (Ctl){rx + rw - 8.5f * u, ry + rh - 20.0f * u, 4.6f * u, TB_A, cam_mode ? "CAPTURE" : "PIN", false, 0, 0, -1};
    if (cam_mode) {
        c[n++] = (Ctl){rx + rw - 17.2f * u, ry + rh - 26.5f * u, 3.2f * u, TB_X, "SELFIE", false, 0, 0, -1};
        c[n++] = (Ctl){rx + rw - 13.0f * u, ry + 5.2f * u, 2.7f * u, TB_MINUS, "ALBUM", false, 0, 0, -1};
    }
    return n;
}

static bool scope_wanted(void) {
    static bool cam_prev_active = false;
    static uint64_t cam_exit_suppress_until = 0;
    bool cam_now = framepace_screen_active_190(4);
    uint64_t now = SDL_GetTicks();
    if (cam_prev_active && !cam_now) {
        // AppCamera_00 (sid=4) closes 2-3 frames before RuneMgr+0x90 bit 5 clears; suppress PIN flash
        cam_exit_suppress_until = now + 260;
    }
    cam_prev_active = cam_now;
    if (cam_now) cam_exit_suppress_until = 0;
    if (now < cam_exit_suppress_until) return false;
    if (editing || g_settings.touch_scheme != 1 || pad_fallback_on) return false;
    if (framepace_paused() || widescreen_is_title_active() || widescreen_is_map_active() ||
        widescreen_in_cutscene() || widescreen_is_modal_eui_active()) return false;
    return widescreen_is_scope_active() || native_is_scope_active() || cam_now;
}

static int ui_layout(Ctl *c) {
    const UiHudConfig *hc = config_ui_hud();
    float rx, ry, rw, rh, u;
    ui_vp_metrics(&rx, &ry, &rw, &rh, &u);
    float bx, bw;
    hub_bar_band(rx, rw, u, &bx, &bw);
    float pw = 11.5f * u, ph = 5.2f * u;
    float cr = (hc->close_btn_radius_u > 0.5f ? hc->close_btn_radius_u : 2.6f) * u;
    float py = ry + rh - (hc->pill_bottom_offset_u > 1.0f ? hc->pill_bottom_offset_u : 19.5f) * u;
    int n = 0;
    if (ui_touch_mode == 1) {
        if (hc->show_title_back_pill && widescreen_is_title_subscreen_active() && !framepace_screen_active_190(84)) {
            c[n++] = (Ctl){rx + rw - 5.5f * u, ry + 5.2f * u, cr, TB_B, "BACK", false, 0, 0, -1};
        }
        return n;
    }
    if (ui_touch_mode == 3) {
        // Unified top-right cross.png CLOSE button on any unpaused interactive menu (Shop/Dye/Stable/Fairy/unknown)
        if (widescreen_is_closable_menu_active() && !widescreen_in_cutscene()) {
            c[n++] = (Ctl){rx + rw - 5.5f * u, ry + 5.2f * u, cr, TB_B, "CLOSE", false, 0, 0, -1};
            return n;
        }
        return 0;
    }
    UiResponsiveBasis basis;
    ui_compute_responsive_basis(disp_w, disp_h, &basis);
    float cr_close = (g_hub_mode == HUB_MODE_UNIFIED)
                     ? fmaxf(24.0f * basis.fit_s, cr) : cr;
    float close_x = (g_hub_mode == HUB_MODE_UNIFIED)
                    ? (basis.vp_x + basis.vp_w - basis.margin_x - 24.0f * basis.fit_s)
                    : (rx + rw - 5.5f * u);
    float close_y = (g_hub_mode == HUB_MODE_UNIFIED)
                    ? (basis.vp_y + basis.header_h * 0.50f)
                    : (ry + 5.0f * u);
    c[n++] = (Ctl){close_x, close_y, cr_close, TB_B, hub_is_modal_locked() ? "BACK" : "CLOSE", false, 0, 0, -1};
    if (hc->show_pause_pills && widescreen_is_inventory_tab() && hub_live_group_190() == 1 && hub_live_tab_190(1) == 1) {
        float f_cy, f_h;
        ui_footer_metrics(rx, ry, rw, rh, u, NULL, NULL, NULL, &f_cy, &f_h);
        float sph = fminf(4.6f * u, f_h * 0.72f);
        c[n++] = (Ctl){bx + bw - 8.8f * u, f_cy, 0, TB_Y, "SORT", true, pw, sph, -1};
    } else if (framepace_screen_active_190(33) && !framepace_screen_active_190(62) &&
               !framepace_screen_active_190(74) && dt_native_comp_can_target()) {
        float f_cy, f_h;
        ui_footer_metrics(rx, ry, rw, rh, u, NULL, NULL, NULL, &f_cy, &f_h);
        float sph = fminf(4.6f * u, f_h * 0.72f);
        bool sens_mode = dt_native_comp_sensor_mode();
        bool det_open = dt_native_comp_detail_open();
        int tgt_bit = det_open ? TB_A : TB_Y;
        float tpw = sens_mode ? 15.8f * u : 13.0f * u;
        c[n++] = (Ctl){bx + bw - (tpw * 0.5f + 3.0f * u), f_cy, 0, tgt_bit, sens_mode ? "SET TARGET" : "TARGET", true, tpw, sph, -1};
    }
    return n;
}

static int ui_wanted(void) {
    /* elixir-priority */ if (!framepace_paused() && !widescreen_is_title_active() && (framepace_screen_active_190(11) || framepace_screen_active_190(17) || framepace_screen_active_190(51) || framepace_screen_active_190(74) || framepace_screen_active_190(76))) return 3;
    static uint64_t modal_latch_until = 0;
    if (framepace_is_movie_state()) return 0;
    if (editing || g_settings.touch_scheme != 1 || pad_fallback_on) return 0;
    if (widescreen_is_title_active()) return 1;
    if (widescreen_is_pause_menu_active() || (framepace_paused() && framepace_screen_active_190(46))) return 2;
    uint64_t now = SDL_GetTicks();
    bool modal_now = widescreen_talk() || widescreen_is_modal_eui_active() || widescreen_is_closable_menu_active() ||
                     framepace_screen_active_190(11) || framepace_screen_active_190(17) ||
                     framepace_screen_active_190(18) || framepace_screen_active_190(19) ||
                     framepace_screen_active_190(20) || framepace_screen_active_190(21) ||
                     framepace_screen_active_190(23) || framepace_screen_active_190(51) ||
                     framepace_screen_active_190(69) || framepace_screen_active_190(74) ||
                     framepace_screen_active_190(75) || framepace_screen_active_190(76);
    if (modal_now) {
        modal_latch_until = now + 450;
        return 3;
    }
    if (now < modal_latch_until) return 3;
    return 0;
}

static float ui_header_y(void) {
    const UiHudConfig *hc = config_ui_hud();
    float rx, ry, rw, rh;
    widescreen_ui_rect(disp_w, disp_h, &rx, &ry, &rw, &rh);
    float y = ry + 0.15f * rh;
    float min_y = disp_h * (hc->header_bar_frac > 0.02f ? hc->header_bar_frac : 0.14f);
    return y < min_y ? min_y : y;
}
static void ui_queue_step(int bit, uint64_t delay_ms) {
    if (ui_step_n >= 32) return;
    uint64_t now = SDL_GetTicks();
    uint64_t start = now + delay_ms;
    // Strictly chain ALL directional & confirm steps sequentially so BOTW never drops simultaneous orthogonal D-pad inputs
    for (int i = 0; i < ui_step_n; i++) {
        if (ui_step_q[i].until + 34 > start)
            start = ui_step_q[i].until + 34;
    }
    ui_step_q[ui_step_n++] = {bit, start, start + 85};
}

static void hub_btn_pos(float *cx, float *cy, float *cr) {
    float rx, ry, rw, rh, hu;
    ui_vp_metrics(&rx, &ry, &rw, &rh, &hu);
    *cx = rx + rw * 0.855f;
    *cy = ry + rh * 0.350f;
    *cr = 4.2f * hu;
}

static void hub_tab_rect(int idx, float *x0, float *y0, float *x1, float *y1) {
    if (idx < 0 || idx >= HUB_TAB_COUNT) { *x0 = *y0 = *x1 = *y1 = 0.0f; return; }
    float vx, vy, vw, vh;
    widescreen_ui_rect(disp_w, disp_h, &vx, &vy, &vw, &vh);
    if (!g_hub_hdr_valid || fabsf(g_hub_hdr_cache.basis.disp_w - disp_w) > 1.0f ||
        fabsf(g_hub_hdr_cache.basis.disp_h - disp_h) > 1.0f ||
        fabsf(g_hub_hdr_cache.basis.vp_x - vx) > 1.0f ||
        fabsf(g_hub_hdr_cache.basis.vp_y - vy) > 1.0f ||
        fabsf(g_hub_hdr_cache.basis.vp_w - vw) > 1.0f ||
        fabsf(g_hub_hdr_cache.basis.vp_h - vh) > 1.0f) {
        HubHeaderLayout tmp;
        hub_compute_header_layout(NULL, &tmp);
    }
    *x0 = g_hub_hdr_cache.tab_x0[idx];
    *x1 = g_hub_hdr_cache.tab_x1[idx];
    *y0 = g_hub_hdr_cache.tab_y0;
    *y1 = g_hub_hdr_cache.tab_y1;
}

static bool hub_is_modal_locked(void) {
    // CRITICAL LOG FIX: sid=68 (BoxCursorTV) is ALWAYS active during free browsing on Log/System/Album/Compendium.
    // Only treat sid=68 as modal when on Map (42 / 34).
    bool on_map = framepace_screen_visible_190(42) || framepace_screen_visible_190(34);
    if (on_map && framepace_screen_active_190(68)) return true;
    if (dt_native_comp_detail_open()) return true;
    return framepace_screen_active_190(62) || framepace_screen_active_190(63) ||
           framepace_screen_active_190(48) || framepace_screen_active_190(49) ||
           framepace_screen_active_190(20) ||
           framepace_screen_active_190(52) || framepace_screen_active_190(53) ||
           framepace_screen_active_190(55) || framepace_screen_active_190(56) ||
           framepace_screen_active_190(57) || framepace_screen_active_190(23);
}

static bool hub_header_visible(void) {
    if (framepace_is_movie_state()) return false;
    if (widescreen_in_cutscene() || widescreen_is_title_active()) return false;
    if (framepace_screen_active_190(4) || framepace_screen_active_190(1)) return false;
    if (framepace_screen_active_190(69) || framepace_screen_active_190(75) ||
        framepace_screen_active_190(86) || framepace_screen_active_190(89)) return false;
    if (framepace_screen_active_190(17) || framepace_screen_active_190(18) ||
        framepace_screen_active_190(74) || framepace_screen_active_190(76) || widescreen_talk()) return false;
    if (!framepace_paused() || (!map_touch_on && ui_touch_mode != 2) || scope_touch_on) return false;
    if (custom_hud_picker_held()) return false;
    if (g_hub_mode != HUB_MODE_UNIFIED && !map_touch_on) return false;
    if (!map_touch_on && ui_touch_mode == 2 && hub_live_group_190() == 1 && hub_live_tab_190(1) == 1 &&
        dt_native_peek_pause_target() != 0 && dt_native_peek_pause_target() != 2 &&
        dt_native_peek_slate_target() < 0)
        return false;
    return true;
}

static int hub_hit_top_bar(float x, float y) {
    if (!hub_header_visible() || hub_is_modal_locked()) return C_NONE;
    for (int i = 0; i < HUB_TAB_COUNT; i++) {
        float x0, y0, x1, y1;
        hub_tab_rect(i, &x0, &y0, &x1, &y1);
        if (x >= x0 && x <= x1 && y >= y0 && y <= y1) return C_HUB_TAB0 + i;
    }
    return C_NONE;
}

static int g_hub_steps_rem = 0;
static uint64_t g_hub_fade_start_ms = 0, g_hub_fade_release_ms = 0;

static int hub_live_group_190(void) {
    if (!framepace_paused()) return 0;
    if (framepace_screen_active_190(46) || framepace_screen_active_190(47)) return 1;
    if (framepace_screen_active_190(44) || framepace_slate_tab_190() >= 0) return 2;
    int dg = direct_touch_get_menu_group();
    return dg ? dg : (widescreen_is_map_active() || map_touch_on ? 2 : 1);
}

static int hub_live_tab_190(int grp) {
    if (grp == 2) {
        int st = framepace_slate_tab_190();
        if (st >= 0 && st <= 3) return st;
        int dt = direct_touch_get_slate_tab();
        return (dt >= 0 && dt <= 3) ? dt : g_hub_tr_cur_minus;
    }
    int nt = dt_native_get_pause_tab();
    if (nt >= 0 && nt <= 2) return nt;
    if (widescreen_is_inventory_tab()) return 1;
    int pt = direct_touch_get_pause_tab();
    return (pt >= 0 && pt <= 2) ? pt : g_hub_tr_cur_plus;
}

static int hub_pause_vis_to_eng(int vis) {
    // Visual: 0=Log, 1=Inventory, 2=System -> BOTW 1.9.0 engine [PauseMenu+0x3a48]: 2=Log, 0=Inventory, 1=System
    return (vis == 0) ? 2 : (vis == 1) ? 0 : 1;
}

static void hub_start_transition(int mode, int group, int idx, int hub_tab_id) {
    uint64_t now = SDL_GetTicks();
    g_hub_mode = mode;
    if (hub_tab_id >= 0) g_hub_cur_tab = hub_tab_id;
    g_hub_tr_target_group = group;
    g_hub_tr_target_idx = idx;
    g_hub_steps_rem = 0;
    if (group == 2) {
        dt_native_set_slate_target(idx);
        dt_native_set_pause_target(-1);
    } else {
        dt_native_set_slate_target(-1);
        dt_native_set_pause_target(hub_pause_vis_to_eng(idx));
    }

    int cur_group = hub_live_group_190();
    if (cur_group == 0) {
        g_hub_tr_state = HUB_TR_OPEN_SEND;
        g_hub_tr_wait_until = now;
    } else if (cur_group == group) {
        int cur = hub_live_tab_190(group);
        int diff = idx - cur;
        if (diff == 0) {
            dt_native_set_slate_target(-1);
            g_hub_tr_state = HUB_TR_IDLE;
        } else {
            // Both Sheikah Slate (group 2) and PauseMenu (group 1) jump directly via native hooks in 1 step
            if (group == 1 && (diff >= 2 || diff <= -2)) {
                g_hub_fade_start_ms = now;
                g_hub_fade_release_ms = 0;
            }
            g_hub_steps_rem = (diff > 0) ? 1 : -1;
            g_hub_tr_state = HUB_TR_STEP;
            g_hub_tr_wait_until = now;
        }
    } else {
        g_hub_fade_start_ms = now;
        g_hub_fade_release_ms = 0;
        g_hub_tr_pulse_bit = (group == 1) ? TB_PLUS : TB_MINUS;
        g_hub_tr_pulse_until = now + 45;
        g_hub_tr_state = HUB_TR_OPEN_WAIT;
        g_hub_tr_wait_until = now + 45;
    }
}

static void hub_switch_to_tab(int tab) {
    // Real BOTW 1.9.0 Sheikah Slate order: 0=Runes, 1=Map, 2=Album, 3=Compendium
    switch (tab) {
    case HUB_TAB_LOG:   hub_start_transition(HUB_MODE_UNIFIED, 1, 0, HUB_TAB_LOG);   break;
    case HUB_TAB_MAP:   hub_start_transition(HUB_MODE_UNIFIED, 2, 1, HUB_TAB_MAP);   break;
    case HUB_TAB_ALBUM: hub_start_transition(HUB_MODE_UNIFIED, 2, 2, HUB_TAB_ALBUM); break;
    case HUB_TAB_COMP:  hub_start_transition(HUB_MODE_UNIFIED, 2, 3, HUB_TAB_COMP);  break;
    case HUB_TAB_RUNES: hub_start_transition(HUB_MODE_UNIFIED, 2, 0, HUB_TAB_RUNES); break;
    case HUB_TAB_SYS:   hub_start_transition(HUB_MODE_UNIFIED, 1, 2, HUB_TAB_SYS);   break;
    default: break;
    }
}

static void hub_trans_apply(uint64_t *buttons_out) {
    uint64_t now = SDL_GetTicks();
    int opt_dir = dt_native_take_opt_step();
    if (opt_dir != 0) {
        ui_queue_step(opt_dir > 0 ? TB_RIGHT : TB_LEFT, 0);
    }
    if (framepace_paused() && g_hub_tr_state == HUB_TR_IDLE) {
        int grp = hub_live_group_190();
        int cur = hub_live_tab_190(grp);
        if (grp == 1 && cur >= 0 && cur <= 2) g_hub_tr_cur_plus = cur;
        if (grp == 2 && cur >= 0 && cur <= 3) g_hub_tr_cur_minus = cur;
        if (g_hub_mode == HUB_MODE_UNIFIED) {
            if (grp == 2) {
                static const int m2h[4] = {HUB_TAB_RUNES, HUB_TAB_MAP, HUB_TAB_ALBUM, HUB_TAB_COMP};
                g_hub_cur_tab = m2h[g_hub_tr_cur_minus & 3];
            } else if (grp == 1) {
                if (g_hub_tr_cur_plus == 0) g_hub_cur_tab = HUB_TAB_LOG;
                else if (g_hub_tr_cur_plus == 2) g_hub_cur_tab = HUB_TAB_SYS;
            }
        }
    }
    if (g_hub_tr_pulse_bit >= 0 && now < g_hub_tr_pulse_until) {
        *buttons_out |= 1ull << g_hub_tr_pulse_bit;
    } else if (g_hub_tr_pulse_bit >= 0 && now >= g_hub_tr_pulse_until) {
        g_hub_tr_pulse_bit = -1;
    }
    if (g_hub_tr_state == HUB_TR_STEP && g_hub_steps_rem == 0) {
        int cur_g = hub_live_group_190();
        int cur_t = hub_live_tab_190(g_hub_tr_target_group);
        bool settled = (g_hub_tr_target_group != 1) || native_pause_tab_settled();
        if ((cur_g == g_hub_tr_target_group && cur_t == g_hub_tr_target_idx &&
             g_hub_tr_pulse_bit < 0 && settled) || now >= g_hub_tr_wait_until) {
            g_hub_tr_state = HUB_TR_IDLE;
            if (g_hub_fade_start_ms && !g_hub_fade_release_ms) g_hub_fade_release_ms = now;
        }
        return;
    }
    if (g_hub_tr_state == HUB_TR_OPEN_WAIT && hub_live_group_190() == g_hub_tr_target_group) {
        g_hub_tr_pulse_bit = -1;
        g_hub_tr_wait_until = now;
    }
    if (g_hub_tr_state == HUB_TR_IDLE || now < g_hub_tr_wait_until || g_hub_tr_pulse_bit >= 0) return;

    if (g_hub_tr_state == HUB_TR_CLOSE_WAIT) {
        if (!framepace_paused()) {
            g_hub_tr_state = HUB_TR_OPEN_SEND;
            g_hub_tr_wait_until = now + 90;
        } else if (now > g_hub_tr_wait_until + 700) {
            g_hub_tr_pulse_bit = TB_B;
            g_hub_tr_pulse_until = now + 85;
            g_hub_tr_wait_until = now + 180;
        }
    } else if (g_hub_tr_state == HUB_TR_OPEN_SEND) {
        if (g_hub_tr_target_group == 2) dt_native_set_slate_target(g_hub_tr_target_idx);
        else dt_native_set_pause_target(hub_pause_vis_to_eng(g_hub_tr_target_idx));
        g_hub_tr_pulse_bit = (g_hub_tr_target_group == 1) ? TB_PLUS : TB_MINUS;
        g_hub_tr_pulse_until = now + 90;
        g_hub_tr_state = HUB_TR_OPEN_WAIT;
        g_hub_tr_wait_until = now + 320;
    } else if (g_hub_tr_state == HUB_TR_OPEN_WAIT) {
        int cur_g = hub_live_group_190();
        if (cur_g == g_hub_tr_target_group) {
            if (g_hub_tr_target_group == 2) {
                g_hub_tr_cur_minus = g_hub_tr_target_idx;
                g_hub_tr_state = HUB_TR_IDLE;
                if (g_hub_fade_start_ms && !g_hub_fade_release_ms) g_hub_fade_release_ms = now;
            } else {
                int cur = hub_live_tab_190(1);
                int diff = g_hub_tr_target_idx - cur;
                g_hub_steps_rem = (diff > 0) ? 1 : (diff < 0) ? -1 : 0;
                g_hub_tr_state = (diff != 0) ? HUB_TR_STEP : HUB_TR_IDLE;
                if (diff == 0 && g_hub_fade_start_ms && !g_hub_fade_release_ms) g_hub_fade_release_ms = now;
                g_hub_tr_wait_until = now;
            }
        } else if (cur_g != 0 && now > g_hub_tr_wait_until + 450) {
            g_hub_tr_pulse_bit = TB_B;
            g_hub_tr_pulse_until = now + 85;
            g_hub_tr_state = HUB_TR_CLOSE_WAIT;
            g_hub_tr_wait_until = now + 200;
        } else if (now > g_hub_tr_wait_until + 1200) {
            g_hub_tr_state = HUB_TR_IDLE;
        }
    } else if (g_hub_tr_state == HUB_TR_STEP) {
        if (g_hub_steps_rem == 0) {
            g_hub_tr_state = HUB_TR_IDLE;
        } else {
            int dir = (g_hub_steps_rem > 0) ? 1 : -1;
            if (g_hub_tr_target_group == 2) dt_native_set_slate_target(g_hub_tr_target_idx);
            else if (g_hub_tr_target_group == 1) dt_native_set_pause_target(hub_pause_vis_to_eng(g_hub_tr_target_idx));
            g_hub_tr_pulse_bit = (dir > 0) ? TB_R : TB_L;
            g_hub_tr_pulse_until = now + 85;
            g_hub_steps_rem -= dir;
            if (g_hub_tr_target_group == 1) g_hub_tr_cur_plus = g_hub_tr_target_idx;
            else g_hub_tr_cur_minus = g_hub_tr_target_idx;
            if (g_hub_steps_rem == 0) g_hub_tr_wait_until = now + 420;
            else g_hub_tr_wait_until = now + 340;
        }
    }
}

extern "C" void widescreen_ui_scale(float disp_w, float disp_h, float *kx, float *ky);
extern "C" int dt_native_get_log_tab(void);
extern "C" int dt_native_get_comp_cat(void);
extern "C" void dt_native_set_comp_target(int cat);
extern "C" int dt_native_take_comp_target(void);
extern "C" int dt_native_take_log_target(void);
extern "C" int dt_native_take_inv_cat_target(void);
extern "C" bool dt_native_msg74_has_choices(void);
extern "C" const char *framepace_event_name(void);
extern "C" void framepace_dump_nonzero_sids_190(char *out, size_t cap);

static void dt_ui_to_screen(float ux, float uy, float *sx, float *sy) {
    float kx, ky;
    widescreen_ui_scale(disp_w, disp_h, &kx, &ky);
    *sx = disp_w * 0.5f + ux * kx;
    *sy = disp_h * 0.5f - uy * ky;
}

extern "C" {
bool widescreen_is_title_active(void);
bool widescreen_is_title_subscreen_active(void);
bool widescreen_ui_centred(void);
float widescreen_factor(void);
}
static void dt_screen_to_ui(float sx, float sy, float *ux, float *uy) {
    float kx, ky;
    widescreen_ui_scale(disp_w, disp_h, &kx, &ky);
    *ux = (sx - disp_w * 0.5f) / kx;
    *uy = (disp_h * 0.5f - sy) / ky;
    /* title-wide-touch */
    if (widescreen_is_title_active() && !widescreen_is_title_subscreen_active() && widescreen_ui_centred()) {
        float wg = widescreen_factor();
        if (wg > 1.001f) *ux -= 640.0f * (wg - 1.0f);
    }
}

static int g_dt_popup_idx = 0;
static bool g_dt_popup_was_open = false;
static int g_dt_list_idx = 0;

static int dt_dedup_vertical_btns(const DirectUiBox *all, int nb, uint8_t kind, DirectUiBox *out, int max_out) {
    int n = 0;
    for (int i = 0; i < nb && n < max_out; i++) {
        if (all[i].kind != kind) continue;
        float cx = 0.5f * (all[i].x0 + all[i].x1), cy = 0.5f * (all[i].y0 + all[i].y1);
        bool dup = false;
        for (int k = 0; k < n; k++) {
            float kx = 0.5f * (out[k].x0 + out[k].x1), ky = 0.5f * (out[k].y0 + out[k].y1);
            if (fabsf(cx - kx) < 20.0f && fabsf(cy - ky) < 16.0f) { dup = true; break; }
        }
        if (!dup) out[n++] = all[i];
    }
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++) {
            float yi = 0.5f * (out[i].y0 + out[i].y1), yj = 0.5f * (out[j].y0 + out[j].y1);
            if (yj > yi) { DirectUiBox t = out[i]; out[i] = out[j]; out[j] = t; }
        }
    return n;
}

static int dt_find_live_focus_in(const DirectUiBox *all, int nb, const DirectUiBox *btns, int nbtns) {
    for (int i = 0; i < nb; i++) {
        if (all[i].kind != DT_KIND_INV_CUR) continue;
        float fx = 0.5f * (all[i].x0 + all[i].x1), fy = 0.5f * (all[i].y0 + all[i].y1);
        for (int b = 0; b < nbtns; b++) {
            if (fx >= btns[b].x0 - 24.0f && fx <= btns[b].x1 + 24.0f &&
                fy >= btns[b].y0 - 18.0f && fy <= btns[b].y1 + 18.0f) {
                return b;
            }
        }
    }
    return -1;
}

static bool dt_handle_inventory_tap(float sx, float sy) {
    float ux, uy;
    dt_screen_to_ui(sx, sy, &ux, &uy);

    DirectUiBox boxes[DIRECT_UI_MAX_BOXES];
    int nb = direct_touch_snapshot(boxes, DIRECT_UI_MAX_BOXES);

    // 1. Live vertical Popup / Dialog / System Buttons (Equip/Eat/Drop, Start/Cancel, Save/Load/Options)
    DirectUiBox pbtns[16];
    int npb = dt_dedup_vertical_btns(boxes, nb, DT_KIND_POPUP_BTN, pbtns, 16);
    if (npb >= 2) {
        int cur_p = dt_find_live_focus_in(boxes, nb, pbtns, npb);
        if (cur_p >= 0) g_dt_popup_idx = cur_p;
        else if (!g_dt_popup_was_open) g_dt_popup_idx = 0;
        g_dt_popup_was_open = true;

        int hit_p = -1;
        for (int i = 0; i < npb; i++) {
            if (ux >= pbtns[i].x0 - 14.0f && ux <= pbtns[i].x1 + 14.0f &&
                uy >= pbtns[i].y0 - 8.0f  && uy <= pbtns[i].y1 + 8.0f) {
                hit_p = i; break;
            }
        }
        if (hit_p >= 0) {
            int d = hit_p - g_dt_popup_idx;
            while (d > 0) { ui_queue_step(TB_DOWN, 0); d--; }
            while (d < 0) { ui_queue_step(TB_UP, 0);   d++; }
            g_dt_popup_idx = hit_p;
            ui_queue_step(TB_A, 0);
            return true;
        } else if (widescreen_is_inventory_tab() && !framepace_screen_active_190(57)) {
            pulse_until[TB_B] = SDL_GetTicks() + PULSE_MS;
            g_dt_popup_was_open = false;
            g_dt_popup_idx = 0;
            return true;
        }
        return true;  // tap outside dialog buttons does nothing (no accidental clicks)
    } else {
        g_dt_popup_was_open = false;
        g_dt_popup_idx = 0;
    }

    // 2. Live vertical List Rows (Save Select, Options, Adventure Log, Shops)
    DirectUiBox lrows[16];
    int nlr = dt_dedup_vertical_btns(boxes, nb, DT_KIND_LIST_ROW, lrows, 16);
    if (nlr >= 2 && !widescreen_is_inventory_tab()) {
        int cur_r = dt_find_live_focus_in(boxes, nb, lrows, nlr);
        if (cur_r >= 0) g_dt_list_idx = cur_r;
        int hit_r = -1;
        for (int i = 0; i < nlr; i++) {
            if (ux >= lrows[i].x0 - 14.0f && ux <= lrows[i].x1 + 14.0f &&
                uy >= lrows[i].y0 - 8.0f  && uy <= lrows[i].y1 + 8.0f) {
                hit_r = i; break;
            }
        }
        if (hit_r >= 0) {
            int d = hit_r - g_dt_list_idx;
            while (d > 0) { ui_queue_step(TB_DOWN, 0); d--; }
            while (d < 0) { ui_queue_step(TB_UP, 0);   d++; }
            g_dt_list_idx = hit_r;
            ui_queue_step(TB_A, 0);
            return true;
        }
        return true;  // tap outside rows does nothing
    }

    // 3. Live Inventory Category Icons & 5x4 Grid (uses real GPU 74x74 slots + real live 9b989759db6e6606 focus glow!)
    if (!widescreen_is_inventory_tab()) return false;
    float cat_xs[12]; int ncat = 0; float cat_y_sum = 0;
    for (int i = 0; i < nb; i++) {
        if (boxes[i].kind == DT_KIND_CAT_ICON && ncat < 12) {
            float cx = 0.5f * (boxes[i].x0 + boxes[i].x1);
            bool dup = false;
            for (int k = 0; k < ncat; k++) if (fabsf(cat_xs[k] - cx) < 24.0f) { dup = true; break; }
            if (!dup) { cat_xs[ncat++] = cx; cat_y_sum += 0.5f * (boxes[i].y0 + boxes[i].y1); }
        }
    }
    if (ncat >= 3) {
        for (int i = 0; i < ncat; i++)
            for (int j = i + 1; j < ncat; j++)
                if (cat_xs[j] < cat_xs[i]) { float t = cat_xs[i]; cat_xs[i] = cat_xs[j]; cat_xs[j] = t; }
        float cy = cat_y_sum / (float)ncat;
        if (fabsf(uy - cy) <= 36.0f && ux >= cat_xs[0] - 34.0f && ux <= cat_xs[ncat - 1] + 34.0f) {
            int best = 0; float best_d = 1e9f;
            for (int i = 0; i < ncat; i++) {
                float d = fabsf(ux - cat_xs[i]);
                if (d < best_d) { best_d = d; best = i; }
            }
            int diff = best - g_dt_cat_idx;
            if (diff != 0) {
                g_dt_cat_idx = best;
                g_dt_rstick_dir = (diff > 0) ? 1 : -1;
                g_dt_rstick_rem = (diff < 0 ? -diff : diff);
                g_dt_rstick_next = SDL_GetTicks();
            }
            return true;
        }
    }

    float cols[8], rows[8]; int nc = 0, nr = 0;
    float cur_cx = 0, cur_cy = 0; bool has_cur = false;
    for (int i = 0; i < nb; i++) {
        float cx = 0.5f * (boxes[i].x0 + boxes[i].x1);
        float cy = 0.5f * (boxes[i].y0 + boxes[i].y1);
        if (boxes[i].kind == DT_KIND_INV_SLOT) {
            bool found_c = false, found_r = false;
            for (int k = 0; k < nc; k++) if (fabsf(cols[k] - cx) < 35.0f) { found_c = true; break; }
            if (!found_c && nc < 8) cols[nc++] = cx;
            for (int k = 0; k < nr; k++) if (fabsf(rows[k] - cy) < 35.0f) { found_r = true; break; }
            if (!found_r && nr < 8) rows[nr++] = cy;
        } else if (boxes[i].kind == DT_KIND_INV_CUR && cx < 120.0f && cy > -280.0f && cy < 220.0f) {
            cur_cx = cx; cur_cy = cy; has_cur = true;
        }
    }
    if (nc >= 2 && nr >= 1) {
        for (int i = 0; i < nc; i++)
            for (int j = i + 1; j < nc; j++)
                if (cols[j] < cols[i]) { float t = cols[i]; cols[i] = cols[j]; cols[j] = t; }
        for (int i = 0; i < nr; i++)
            for (int j = i + 1; j < nr; j++)
                if (rows[j] > rows[i]) { float t = rows[i]; rows[i] = rows[j]; rows[j] = t; }
        int tc = -1, tr = -1;
        for (int i = 0; i < nc; i++) if (fabsf(ux - cols[i]) <= 47.0f) { tc = i; break; }
        for (int i = 0; i < nr; i++) if (fabsf(uy - rows[i]) <= 47.0f) { tr = i; break; }
        if (tc >= 0 && tr >= 0) {
            if (has_cur) {
                int cc = ui_sel_col, cr = ui_sel_row;
                float bdc = 1e9f, bdr = 1e9f;
                for (int i = 0; i < nc; i++) if (fabsf(cur_cx - cols[i]) < bdc) { bdc = fabsf(cur_cx - cols[i]); cc = i; }
                for (int i = 0; i < nr; i++) if (fabsf(cur_cy - rows[i]) < bdr) { bdr = fabsf(cur_cy - rows[i]); cr = i; }
                ui_sel_col = cc; ui_sel_row = cr;
            }
            int dc = tc - ui_sel_col, dr = tr - ui_sel_row;
            if (dc == 0 && dr == 0) {
                pulse_until[TB_A] = SDL_GetTicks() + PULSE_MS;
            } else {
                while (dc > 0) { ui_queue_step(TB_RIGHT, 0); dc--; }
                while (dc < 0) { ui_queue_step(TB_LEFT, 0);  dc++; }
                while (dr > 0) { ui_queue_step(TB_DOWN, 0);  dr--; }
                while (dr < 0) { ui_queue_step(TB_UP, 0);    dr++; }
                ui_sel_col = tc; ui_sel_row = tr;
            }
            return true;
        }
    }
    return true;  // never accidentally press A on empty Inventory background
}

static int hit(float x, float y, int *k) {  // the control under (x, y) (*k: its layout entry)
    if (!editing && framepace_is_movie_state()) {
        pulse_until[TB_X] = SDL_GetTicks() + 120;
        g_inject_plus = 10;
        *k = -1;
        return C_NONE;
    }
    bool talk_or_get = !framepace_paused() &&
                       (framepace_screen_active_190(11) || framepace_screen_active_190(17) ||
                        framepace_screen_active_190(51) || framepace_screen_active_190(74) ||
                        framepace_screen_active_190(76));
    if (!editing && !talk_or_get && widescreen_in_cutscene()) {
        if (framepace_screen_active_190(86)) {
            pulse_until[TB_X] = SDL_GetTicks() + 120;
            g_inject_plus = 10;
        }
        *k = -1;
        return C_NONE;
    }
    if (!editing && !talk_or_get && !widescreen_is_title_active() && !framepace_paused() && widescreen_is_loading_tip_active()) {
        *k = -1;
        return C_NONE;
    }

    if (scope_touch_on) {
        *k = -1;
        Ctl c[8];
        int n = scope_layout(c);
        for (int i = 0; i < n; i++) if (in_ctl(&c[i], x, y)) return c[i].bit;
        float jx, jy, jR;
        custom_hud_joystick_rest(disp_w, disp_h, &jx, &jy, &jR);
        float dx = x - jx, dy = y - jy;
        if (dx * dx + dy * dy <= (jR * 1.45f) * (jR * 1.45f))
            return C_STICK;
        if (framepace_screen_active_190(4) && x >= disp_w * 0.16f && x <= disp_w * 0.35f &&
            y >= disp_h * 0.18f && y <= disp_h * 0.72f)
            return C_CAM_ZOOM;
        if (x < disp_w * 0.34f && y > disp_h * 0.48f)
            return C_STICK;
        return C_RSTICK;
    }
    if (ui_touch_mode) {
        *k = -1;
        Ctl c[8];
        int n = ui_layout(c);
        for (int i = 0; i < n; i++) if (in_ctl(&c[i], x, y)) return c[i].bit;
        if (ui_touch_mode == 2) {
            int ht = hub_hit_top_bar(x, y);
            if (ht != C_NONE) return ht;
            if (hub_header_visible() && hub_is_modal_locked() && g_hub_hdr_valid && y <= g_hub_hdr_cache.tab_y1)
                return C_NONE;
        }
        return C_UI_AREA;
    }
    if (map_touch_on) {
        *k = -1;
        Ctl c[8];
        int n = map_layout(c);
        for (int i = 0; i < n; i++) if (in_ctl(&c[i], x, y)) return c[i].bit;

        int ht = hub_hit_top_bar(x, y);
        if (ht != C_NONE) return ht;
        if (hub_header_visible() && hub_is_modal_locked() && g_hub_hdr_valid && y <= g_hub_hdr_cache.tab_y1)
            return C_NONE;
        return C_MAP_PAN;
    }
    if (framepace_is_movie_state()) {
        pulse_until[TB_X] = SDL_GetTicks() + 120;
        g_inject_plus = 10;
        *k = -1;
        return C_NONE;
    }
    if (icons_on && !editing) {
        float hx, hy, hr;
        hub_btn_pos(&hx, &hy, &hr);
        if ((x - hx) * (x - hx) + (y - hy) * (y - hy) <= hr * hr) {
            *k = -1;
            return C_HUB_BTN;
        }
        return hit2(x, y, k);
    }
    if (icons_on) return hit2(x, y, k);
    float mx, my, mr;
    static uint64_t map_tap_ms;
    if (!editing && widescreen_minimap_at(disp_w, disp_h, &mx, &my, &mr) && (x - mx) * (x - mx) + (y - my) * (y - my) <= mr * mr) {
        uint64_t now = SDL_GetTicks();
        if (map_tap_ms && now - map_tap_ms < 350) {
            map_tap_ms = 0, *k = -1;
            return TB_MINUS;
        }
        map_tap_ms = now;
    }
    Ctl c[32];
    int n = layout(c);
    for (int i = n; i-- > 0;)  // (the bar first)
        if (in_ctl(&c[i], x, y)) { *k = c[i].k; return c[i].bit; }
    if (editing) {  // the sticks' resting places can be dragged
        for (int s = 0; s < 2; s++) {
            float sx, sy;
            pos_of(s ? K_RSTICK : K_STICK, &sx, &sy);
            if ((x - sx) * (x - sx) + (y - sy) * (y - sy) <= stick_r(s) * stick_r(s)) { *k = s ? K_RSTICK : K_STICK; return s ? C_RSTICK : C_STICK; }
        }
        *k = -1;
        return C_NONE;
    }
    // (Larger areas: each a whole half of the screen, the buttons still in front; the drag camera has no stick of its own
    // to stay near, so it takes the whole right half too)
    bool half = g_settings.touch_half_areas, right_half = half || g_settings.touch_drag_camera;
    *k = K_STICK;
    if (half ? x < disp_w * 0.5f : x < disp_w * 0.45f && y > disp_h * 0.30f) return C_STICK;
    *k = K_RSTICK;
    if (right_half ? x >= disp_w * 0.5f : x > disp_w * 0.50f && y > disp_h * 0.25f) return C_RSTICK;  // (the camera)
    *k = -1;
    return C_NONE;
}

static void stick_update(int s) {  // (t_lock held)
    float R = stick_r(s);
    float dx = stick[s].kx - stick[s].cx, dy = stick[s].ky - stick[s].cy, d = sqrtf(dx * dx + dy * dy);
    if (d > R) { dx *= R / d, dy *= R / d; stick[s].kx = stick[s].cx + dx, stick[s].ky = stick[s].cy + dy; }
    int32_t x = (int32_t)(dx / R * 32767), y = (int32_t)(-dy / R * 32767);
    if (s) g_touch_rx = x, g_touch_ry = y;
    else g_touch_lx = x, g_touch_ly = y;
}

// The camera by dragging (g_settings.touch_drag_camera; FPS-style, a Reddit request): the finger's speed, not where it
// is, tilts the right stick - the camera turns while the finger moves and stops with it. Its travel since the last frame
// (drag_dx / dy, pixels) becomes the tilt once a frame (drag_frame): a full tilt at 80% of the screen's height a second
// (times touch_drag_sens), a little smoothed (touch events and frames come at different rates), and past the stick's
// first 15% (the game's dead zone: slow drags would turn nothing).
static float drag_dx, drag_dy, drag_vx, drag_vy;
static uint64_t drag_last_ns, drag_last_input_ns;
static bool drag_first_motion;

RT_ON_RESET(touch_controls_cam_reset) {
    pthread_mutex_lock(&t_lock);
    drag_dx = drag_dy = drag_vx = drag_vy = 0;
    drag_last_ns = drag_last_input_ns = 0;
    drag_first_motion = false;
    pthread_mutex_unlock(&t_lock);
    custom_hud_reset();
}

// (the icon layout: always - no right stick drawn, the camera dragged anywhere on the right half)
static bool drag_camera(void) { return (g_settings.touch_drag_camera || icons_on) && !editing; }

static void drag_frame(void) {  // (t_lock held) once a presented frame
    uint64_t now = SDL_GetTicksNS();
    double dt = drag_last_ns ? (double)(now - drag_last_ns) / 1e9 : 0;
    drag_last_ns = now;
    if (map_touch_on) {
        if (dt <= 0 || dt > 0.25) dt = 1.0 / 30;
        if (dt_native_map_take_tap_a_ready()) {
            pulse_until[TB_A] = SDL_GetTicks() + PULSE_MS;
        }
        if (map_popup_open) {
            g_touch_lx = g_touch_ly = 0;
            g_touch_rx = g_touch_ry = 0;
            return;
        }
        if (framepace_screen_active_190(34)) {
            g_touch_lx = g_touch_ly = 0;
            if (fabsf(map_pinch_delta) >= 0.5f) {
                map3d_zoom *= expf((map_pinch_delta / fmaxf(200.0f, disp_h)) * 2.2f);
                map_pinch_delta = 0;
                float max_z = (disp_h > 0.0f && (disp_w / disp_h) > 1.86f) ? 1.45f : 1.65f;
                if (map3d_zoom < 0.70f) map3d_zoom = 0.70f;
                if (map3d_zoom > max_z) map3d_zoom = max_z;
                widescreen_set_map3d_zoom(map3d_zoom);
            }
            if (map_pan_dx == 0 && map_pan_dy == 0) {
                uint64_t now_ms = SDL_GetTicks();
                if (now_ms < map_inertia_until) {
                    float decay = expf(-(float)dt * 9.0f);
                    map_pan_vx *= decay;
                    map_pan_vy *= decay;
                    float m = hypotf(map_pan_vx, map_pan_vy);
                    if (m < 0.02f) {
                        map_pan_vx = map_pan_vy = 0;
                        map_inertia_until = 0;
                        g_touch_rx = g_touch_ry = 0;
                    } else {
                        float out = fminf(1.0f, 0.22f + 0.78f * m);
                        float k = out / m;
                        g_touch_rx = (int32_t)(map_pan_vx * k * 32767);
                        g_touch_ry = (int32_t)(map_pan_vy * k * 32767);
                    }
                } else {
                    map_pan_vx = map_pan_vy = 0;
                    g_touch_rx = g_touch_ry = 0;
                }
            } else {
                float full = disp_h * 0.28f;
                float vx = (float)(map_pan_dx / dt) / full;
                float vy = (float)(-map_pan_dy / dt) / full;
                map_pan_dx = map_pan_dy = 0;
                map_pan_vx = vx;
                map_pan_vy = vy;
                float m = hypotf(vx, vy);
                float out = m < 0.005f ? 0 : fminf(1.0f, 0.22f + 0.78f * m);
                float k = m > 0 ? out / m : 0;
                g_touch_rx = (int32_t)(vx * k * 32767);
                g_touch_ry = (int32_t)(vy * k * 32767);
            }
            return;
        }
        g_touch_rx = 0;
        const UiHudConfig *hc = config_ui_hud();
        float sens = (custom_settings_get()->map_pan_sens > 0.1f ? custom_settings_get()->map_pan_sens : 1.0f) *
                     (hc->map_pan_gain > 0.1f ? hc->map_pan_gain : 1.0f);
        float dz = hc->map_pan_deadzone_bypass >= 0.0f && hc->map_pan_deadzone_bypass < 0.9f ? hc->map_pan_deadzone_bypass : 0.45f;
        float mag_x = 0.0f, mag_y = 0.0f, mag_d = 9999.0f;
        bool has_icon = dt_native_get_map_nearest_icon(&mag_x, &mag_y, &mag_d);
        if (map_pan_dx == 0 && map_pan_dy == 0) {
            uint64_t now_ms = SDL_GetTicks();
            if (now_ms < map_inertia_until) {
                float decay = expf(-(float)dt * 10.0f);
                map_pan_vx *= decay;
                map_pan_vy *= decay;
                float m = hypotf(map_pan_vx, map_pan_vy);
                // Kill slow coasting inertia when entering an icon's magnetic capture zone so we don't overshoot
                if (m < 0.02f || (has_icon && mag_d < 64.0f && m < 0.55f)) {
                    map_pan_vx = map_pan_vy = 0;
                    map_inertia_until = 0;
                    g_touch_lx = g_touch_ly = 0;
                    if (has_icon && mag_d < 84.0f) map_snap_until = now_ms + 500;
                } else {
                    float out = fminf(1.0f, dz + (1.0f - dz) * m);
                    float k = out / m;
                    g_touch_lx = (int32_t)(map_pan_vx * k * 32767);
                    g_touch_ly = (int32_t)(map_pan_vy * k * 32767);
                }
            } else {
                if (map_inertia_until != 0) {
                    map_inertia_until = 0;
                    if (has_icon && mag_d < 84.0f) map_snap_until = now_ms + 500;
                }
                map_pan_vx = map_pan_vy = 0;
                g_touch_lx = g_touch_ly = 0;
            }
            // Smooth deadzone-free native magnetic glide onto any selectable Shrine/Tower/Lab/Stamp/Pin
            if (map_inertia_until == 0 && now_ms < map_snap_until && has_icon && mag_d > 1.2f && mag_d < 84.0f) {
                dt_native_map_set_magnet_active(true);
                g_touch_lx = g_touch_ly = 0;
            } else if (!has_icon || mag_d <= 1.2f || now_ms >= map_snap_until) {
                dt_native_map_set_magnet_active(false);
                if (mag_d <= 1.2f) map_snap_until = 0;
            }
        } else {
            dt_native_map_set_magnet_active(false);
            // Inverted Google-Maps-style panning: drag right -> map moves right -> cursor moves left
            float full = (disp_h * 0.13f) / sens;
            float vx = (float)(-map_pan_dx / dt) / full;
            float vy = (float)(map_pan_dy / dt) / full;
            map_pan_dx = map_pan_dy = 0;
            float m = hypotf(vx, vy);
            // Tactile detent damping when slow-panning toward/across any selectable icon (zero fight pulling away or fast flicks)
            if (has_icon && mag_d < 68.0f && m > 0.005f && m < 0.90f) {
                bool moving_away = (vx * mag_x + vy * mag_y) < -0.15f * mag_d * m;
                if (!moving_away) {
                    float damp = 0.28f + 0.72f * (mag_d / 68.0f);
                    vx *= damp;
                    vy *= damp;
                    m *= damp;
                }
            }
            map_pan_vx = vx;
            map_pan_vy = vy;
            map_snap_until = SDL_GetTicks() + 480;
            float out = m < 0.005f ? 0 : fminf(1.0f, dz + (1.0f - dz) * m);
            float k = m > 0 ? out / m : 0;
            g_touch_lx = (int32_t)(vx * k * 32767);
            g_touch_ly = (int32_t)(vy * k * 32767);
        }
        if (fabsf(map_pinch_delta) < 0.5f) {
            g_touch_ry = 0;
        } else {
            float vz = (float)(map_pinch_delta / dt) / (disp_h * 0.35f);
            map_pinch_delta = 0;
            float s = vz > 0 ? 1.0f : -1.0f;
            float out = fminf(1.0f, 0.25f + 0.75f * fabsf(vz));
            g_touch_ry = (int32_t)(s * out * 32767);
        }
        return;
    }
    if (!drag_camera() || !stick[1].on) {
        drag_vx = drag_vy = drag_dx = drag_dy = 0;
        drag_last_input_ns = 0;
        drag_first_motion = false;
        return;
    }
    double dt_cam = (dt <= 0.0 || dt > 0.25) ? (1.0 / 60.0) : dt;
    if (dt_cam < 0.008) dt_cam = 0.008;
    if (dt_cam > 0.05) dt_cam = 0.05;
    if (drag_dx != 0 || drag_dy != 0) {
        float fov_scale = widescreen_fov_sens_scale();
        float sens = (g_settings.touch_drag_sens > 0.1f ? g_settings.touch_drag_sens : 1.0f) * fov_scale;
        float full = disp_h * 0.8f / sens;  // (pixels a second for a full tilt)
        float tx = (float)(drag_dx / dt_cam) / full;
        float ty = (float)(-drag_dy / dt_cam) / full;
        drag_dx = drag_dy = 0;
        float alpha = 1.0f - expf(-(float)dt_cam / 0.018f);
        drag_vx += (tx - drag_vx) * alpha;
        drag_vy += (ty - drag_vy) * alpha;
        drag_last_input_ns = now;
    } else if (drag_last_input_ns != 0 && (now - drag_last_input_ns) <= 32000000ULL) {
        // Bridge missed Android touch polls while finger stays down so velocity doesn't drop to 0 mid-swipe
        float hold_decay = expf(-(float)dt_cam / 0.028f);
        drag_vx *= hold_decay;
        drag_vy *= hold_decay;
    } else {
        drag_vx = drag_vy = 0;
        g_touch_rx = g_touch_ry = 0;
        return;
    }
    float m = sqrtf(drag_vx * drag_vx + drag_vy * drag_vy);
    float out = m < 0.01f ? 0 : fminf(1.0f, 0.15f + 0.85f * m);
    float k = m > 0 ? out / m : 0;
    g_touch_rx = (int32_t)(drag_vx * k * 32767), g_touch_ry = (int32_t)(drag_vy * k * 32767);
}

// The direct camera (g_settings.touch_cam_direct, hle/touch_cam.c): a finger's travel as a turn - half the screen's width
// is half a turn at sensitivity 1, the same for the pitch times its own share. Aiming (the bow's and the throw's drag,
// or the camera's finger while their camera or the scope's runs), times the aim sensitivity (those cameras turn 0.7 and
// less of the rest already). The drag's tilt (drag_frame) goes on meanwhile for
// whatever else reads the right stick; the cameras don't see it while the finger has them.
static void cam_drag(float dx, float dy, bool aims) {  // (t_lock held) pixels
    float sens = !aims && !touch_cam_aiming() ? 1.0f : g_settings.touch_cam_aim > 0.05f ? g_settings.touch_cam_aim : 1.0f;
    float k = 360.0f / fmaxf(disp_w, disp_h) * (g_settings.touch_cam_sens > 0.05f ? g_settings.touch_cam_sens : 1.0f) * sens *
              widescreen_fov_sens_scale();
    touch_cam_move(dx * k, -dy * k * (g_settings.touch_cam_sens_y > 0.05f ? g_settings.touch_cam_sens_y : 1.0f));
}

static void stick_release(int s) {  // (t_lock held)
    stick[s].on = false;
    if (s) g_touch_rx = 0, g_touch_ry = 0, drag_dx = drag_dy = drag_vx = drag_vy = 0, drag_last_input_ns = 0, drag_first_motion = false;
    else g_touch_lx = 0, g_touch_ly = 0;
}

static bool aiming;  // (icon layout) a gesture finger tilts the right stick
static bool cam_busy;  // (icon layout) a picker or the rune wheel has the right stick: no finger turns the camera

// The rune wheel in steps: the game's moves one rune a tilt of the right stick, and a tilt that followed the finger
// overshot. Each WHEEL_STEP of the screen's width the power's finger slides sideways is one short tilt that way.
#define WHEEL_STEP 0.06f
#define FLICK_MS 110   // (a step's tilt, then that much more upright before the next)
static float wheel_base;  // (the finger's x as of the last step)
static int wheel_pending, flick_dir;
static uint64_t flick_until, flick_gap_until;
static void wheel_steps(float x, bool start, uint64_t now) {  // (t_lock held) -> g_touch_rx / ry
    float step = WHEEL_STEP * disp_w;
    if (start) wheel_base = x, wheel_pending = 0;
    while (x - wheel_base >= step) wheel_pending++, wheel_base += step;
    while (wheel_base - x >= step) wheel_pending--, wheel_base -= step;
    if (now >= flick_gap_until && wheel_pending) {
        flick_dir = wheel_pending > 0 ? 1 : -1;
        wheel_pending -= flick_dir;
        flick_until = now + FLICK_MS, flick_gap_until = flick_until + FLICK_MS;
    }
    g_touch_rx = now < flick_until ? flick_dir * 32767 : 0, g_touch_ry = 0;
}

// The rune fan, where the game's flags are read (hle/gdt_runes.c: the selected rune, the ones the player has): the
// power held shows the player's runes in an arc above it; let go over one, the game's wheel is opened (d-pad up) and
// stepped a rune at a time until the game's own selection is that one, then let go. Without them (1.0.0): the wheel in
// steps above.
extern "C" int gdt_rune(uint32_t *owned);
static const char *const rune_item[8] = {"Obj_RemoteBombBall", "Obj_RemoteBombCube", "Obj_Magnetglove", "Obj_StopTimer",
                                         "Obj_IceMaker", "Obj_Camera", "Obj_Motorcycle", "Obj_AmiiboItem"};
static int rune_now = -1;  // the game's selected rune (0-7; -1 unknown)

static bool bow_held;  // (icon layout) a finger holds the bow or throw (recompute)
static bool bow_drawn;  // (icon layout) a finger holds the bow (recompute)

// (icon layout) the map's button is on the screen: no minimap up top for a moment, so there's nothing to tap twice - in
// the Divine Beasts (the game draws a hologram of the Beast there, not the disc), shrines, with "Minimap at the top" off,
// the game's HUD off (Pro), before 1.8.2. Not for a minimap away only while an aim or a talk lasts.
#define MAP_BUTTON_MS 700
static bool map_button;
static void map_button_frame(void) {  // once a presented frame
    static uint64_t up_ms;
    float x, y, r;
    uint64_t now = SDL_GetTicks();
    if (!icons_on || widescreen_minimap_at(disp_w, disp_h, &x, &y, &r) || ((bow_held || talk_on()) && !map_button)) up_ms = now;
    map_button = now - up_ms > MAP_BUTTON_MS;
}

// (icon layout) a control on screen: Magnesis's d-pad (up pushes, down pulls; #199) only while it's the rune selected,
// the cancel only while the bow or a throw is held (or editing the layout); the others always, but the old scope's place
static bool shown2(int k) {
    if (IC[k].r == 0) return false;
    if (!editing && !config_ui_hud()->btn_visible[k]) return false;
    if (talk_on()) return k == I_A || k == I_SPRINT || k == I_MENU;  // (a talk: A, B, the app's menu - and the stick)
    if (k == I_CROUCH && place2(I_A) != I_A) return false;  // (riding: nothing to crouch with)
    if (k >= I_PUSH && k <= I_MRIGHT) return editing || g_settings.touch_dpad || rune_now == 2 ||
                                             (rune_now == 5 && (k == I_PUSH || k == I_PULL));  // (the camera's zoom, #202)
    if (k == I_CANCEL) return editing || bow_held;
    if (k == I_ARROWS) return editing || bow_drawn;
    if (k == I_ALBUM) return editing || rune_now == 5;
    if (k == I_MAP) return editing || map_button;
    return true;
}

// (touch_dpad) the cross as the game's d-pad, not Magnesis's (or the camera's zoom): up the runes, left the shields - the
// arrows with the bow drawn -, right the weapons, each held while the finger slides to one
static bool dpad_picks(int k) {
    if (!g_settings.touch_dpad || rune_now == 2) return false;
    return k == I_MLEFT || k == I_MRIGHT || (k == I_PUSH && rune_now != 5);
}

// A talk (hle/widescreen.c widescreen_talk: its box on screen) in the icon layout: the controls give way to it but the
// stick, A and B (its answers picked with them, as on a controller: tapping them sent the game past the stable's horse list)
static bool talk_on(void) { return icons_on && !editing && g_settings.touch_talk && widescreen_talk(); }
static uint32_t runes_owned = 0xFF;
static bool fan_open;
static int fan_items[8], fan_n, fan_sel = -1;  // (open) the runes shown, the one under the finger
static int rune_goal = -1;                     // (the game's wheel being stepped to it)
static uint64_t goal_start, goal_done;

// The fan: a half ring above the power button, from its left round to its right, one slice a rune (in the game's order)
#define FAN_PI 3.14159265f
static void fan_ring(float *cx, float *cy, float *ri, float *ro) {
    float rp = radius2(I_POWER);
    pos_of2(I_POWER, cx, cy);
    *ri = rp * 1.2f, *ro = rp * 3.2f;
}

static void fan_update(float fx, float fy) {  // (t_lock held) the runes shown and the slice the finger points at
    fan_n = 0;
    for (int i = 0; i < 8; i++) if (runes_owned >> i & 1) fan_items[fan_n++] = i;
    float cx, cy, ri, ro;
    fan_ring(&cx, &cy, &ri, &ro);
    float dx = fx - cx, dy = fy - cy, a = atan2f(dy, dx);  // (screen y down: the upper half is -pi..0)
    fan_sel = -1;
    if (dx * dx + dy * dy < ri * ri * 0.36f || fan_n == 0) return;  // (still on the button: none)
    if (a > 0) a = dx < 0 ? -FAN_PI : 0;  // (below the button: the nearer end)
    int s = (int)((a + FAN_PI) / (FAN_PI / fan_n));
    fan_sel = s < 0 ? 0 : s >= fan_n ? fan_n - 1 : s;
}

// (t_lock held) stepping the game's wheel to rune_goal: d-pad up held, then as many flicks as the goal is places away
// in the wheel (the player's runes, in order) - the game's selection flag changes only once the wheel closes, so it
// can't be watched on the way - a moment more, then let go
static int goal_steps;
static bool goal_step(uint64_t now) {
    if (rune_goal < 0) return false;
    if (now - goal_start > 4000) { rune_goal = -1; return false; }  // (safety)
    if (goal_steps == 0) {
        if (!goal_done) goal_done = now + 250;
        if (now >= goal_done) { rune_goal = -1; g_touch_rx = 0; return false; }
    } else if (now - goal_start > 250 && now >= flick_gap_until) {  // (the wheel open first)
        flick_dir = goal_steps > 0 ? 1 : -1;
        goal_steps -= flick_dir;
        flick_until = now + FLICK_MS, flick_gap_until = flick_until + FLICK_MS;
    }
    g_touch_rx = now < flick_until ? flick_dir * 32767 : 0, g_touch_ry = 0;
    return true;
}
static int wheel_place(int rune) {  // (its place among the player's runes)
    int p = 0;
    for (int i = 0; i < rune; i++) p += runes_owned >> i & 1;
    return p;
}

// ---- buttons a tap keeps held (touch_lock_toggle: ZL, touch_run_toggle: B), and running by the stick (touch_auto_run).
// Only while the player has Link: a talk, an event, a menu or a load lets go of all of it (a held B would skip a talk).
// A tap is a touch shorter than TAP_MS; a longer one holds the button as ever, and lets go with the finger.
#define TAP_MS 300
#define RUN_EDGE 1.7f         // (the finger this many stick radii from where it landed: sprint)
#define RUN_IDLE_MS 400       // (the stick let go this long ends a tapped sprint)
static uint64_t latched;      // button bits a tap keeps held
static bool autorun;          // Link runs on with no finger on the stick
static bool run_lock;         // the finger is where letting go starts that
static uint64_t stick_used_ms;

static bool link_free(void) { return !editing && widescreen_world_play() && !widescreen_talk() && !framepace_in_event(); }

static bool lock_tap_on(int bit) {
    return bit == TB_ZL ? g_settings.touch_lock_toggle : bit == TB_B && g_settings.touch_run_toggle && !rt_ride_state();  // (riding: B brakes, or gets off)
}
static int finger_bit(int c) { return c >= C_ICON && c < C_ICON + I_N ? IC[c - C_ICON].bit : c >= 0 && c < 16 ? c : -1; }

static void autorun_stop(void) {
    if (autorun && !stick[0].on) g_touch_lx = 0, g_touch_ly = 0;
    autorun = false;
}

// A finger is off the control c (before icon_release and its stick's release)
static void hold_release(int f, bool cancelled) {  // (t_lock held)
    int c = fingers[f].ctl, bit = finger_bit(c);
    if (editing || cancelled) return;
    if (c == C_STICK && run_lock) { autorun = true; return; }
    if (c == C_ICON + I_CANCEL || bit < 0 || !lock_tap_on(bit)) return;
    uint64_t m = 1ull << bit;
    bool tap = SDL_GetTicks() - fingers[f].t0 < TAP_MS;
    if (fingers[f].slid) return;  // (a parry: the shield stays as it was)
    // (a sprint starts only while Link moves: B alone is still a tap of B - put away, let go of a wall)
    if (!tap || !link_free() || (bit == TB_B && !stick[0].on && !autorun)) latched &= ~m;
    else latched ^= m;
}

// once a frame and on each event: what to hold now
static uint64_t hold_frame(uint64_t now, bool picking) {  // (t_lock held)
    run_lock = false;
    if (!g_settings.touch_lock_toggle) latched &= ~(1ull << TB_ZL);
    if (!g_settings.touch_run_toggle) latched &= ~(1ull << TB_B);
    if (!g_settings.touch_auto_run) autorun_stop();
    if (!latched && !autorun && !g_settings.touch_auto_run) return 0;
    if (!link_free()) {
        if (picking) return latched;  // (the game's own weapon or rune picker, open from here: a lock-on lasts through it)
        latched = 0, autorun_stop();
        return 0;
    }
    uint64_t b = 0;
    int32_t lx = g_touch_lx, ly = g_touch_ly;
    if (autorun && !stick[0].on) g_touch_lx = 0, g_touch_ly = 32767;
    if (autorun || (stick[0].on && (int64_t)lx * lx + (int64_t)ly * ly > 10000ll * 10000)) stick_used_ms = now;
    if (now - stick_used_ms > RUN_IDLE_MS) latched &= ~(1ull << TB_B);
    for (int i = 0; i < nfingers && g_settings.touch_auto_run && stick[0].on; i++) {
        if (fingers[i].ctl != C_STICK) continue;
        float R = stick_r(0), dx = (fingers[i].x - stick[0].cx) / R, dy = (fingers[i].y - stick[0].cy) / R, d = sqrtf(dx * dx + dy * dy);
        if (d < RUN_EDGE) continue;
        b |= 1ull << TB_B;
        run_lock = -dy > 0.8f * d;
    }
    return b | latched;
}

// ---- no controls while a cutscene plays (touch_hide_events): an event of the game's with neither a talk's box nor the
// minimap up (some events run while the player plays). A touch brings them back for a few seconds - it presses nothing - so
// a cutscene can still be skipped.
#define EVENT_SHOW_MS 4000
#define EVENT_WAIT_MS 500    // (this long into it, and after its last box)
static atomic_bool hold_a_active;
static SDL_FingerID hold_a_finger;
static bool hold_a_event_now(void) {
    if (editing) return false;
    bool talk_ui = widescreen_talk() ||
                   framepace_screen_active_190(74) ||
                   framepace_screen_active_190(17) ||
                   framepace_screen_active_190(76);
    bool choice_cur = framepace_screen_active_190(68);
    return custom_touch_is_hold_a_event(framepace_in_event(), framepace_event_name(),
                                        framepace_paused(), framepace_in_menu(),
                                        framepace_on_title(), talk_ui, choice_cur);
}

static atomic_bool event_hidden;
static _Atomic uint64_t event_show_until;
static void event_frame(void) {  // once a presented frame
    static uint64_t clear_ms;
    uint64_t now = SDL_GetTicks();
    // (not widescreen_world_play: a new game's opening plays before the world is drawn)
    bool quiet = g_settings.touch_hide_events && !editing && framepace_in_event() && !framepace_in_menu() && !framepace_on_title() &&
                 !widescreen_talk() && !widescreen_minimap_up() && !hold_a_event_now();
    if (!quiet) clear_ms = now;
    event_hidden = quiet && now - clear_ms > EVENT_WAIT_MS && now >= event_show_until;
}

static void recompute(void) {  // (t_lock held; also once a frame: the power's hold, the taps' pulses)
    uint64_t b = 0, now = SDL_GetTicks();
    int aim = -1;  // (icon layout) the finger whose drag tilts the right stick: the bow, throw, weapon, shield
    int wheel = -1;  // (the power's, held into the rune wheel: wheel_steps)
    bool wheel_start = false;
    if (icons_on) rune_now = gdt_rune(&runes_owned);
    fan_open = false;
    bow_held = bow_drawn = false;
    int pick = -1;  // (a picker's finger: its drag picks, before the bow's aims)
    bool cam_hold = false;  // (a finger has the camera by its travel)
    for (int i = 0; i < nfingers && !editing; i++) {
        int c = fingers[i].ctl;
        if (c == C_RSTICK && fingers[i].cam) cam_hold = true;
        if (c >= 0 && c < 16) b |= 1ull << c;
        if (c < C_ICON || c >= C_ICON + I_N) continue;
        int k = c - C_ICON;
        if (k == I_POWER) {
            bool start = !fingers[i].wheel && now - fingers[i].t0 >= POWER_HOLD_MS;
            if (start) fingers[i].wheel = true;
            if (fingers[i].wheel && rune_now >= 0 && rune_goal < 0) fan_open = true, fan_update(fingers[i].x, fingers[i].y);
            else if (fingers[i].wheel && rune_now < 0) b |= 1ull << TB_UP, wheel = i, wheel_start = start;
            continue;
        }
        if (IC[k].bit >= 0 && IC[k].bit < 16) b |= 1ull << IC[k].bit;
        if (k == I_WEAPON || k == I_SHIELD || k == I_ARROWS) aim = pick = i;
        if (dpad_picks(k)) {  // (touch_dpad: its left, right and up open the game's pickers, as the icons for them do)
            if (k == I_PUSH) wheel_start = !fingers[i].wheel, fingers[i].wheel = true, wheel = i;
            else aim = pick = i;
        }
        // (with motion controls on the phone aims, and the finger too once it slides)
        if ((k == I_BOW || k == I_R) && (!g_settings.motion || fingers[i].slid)) {
            if (fingers[i].cam) cam_hold = true;  // (its travel: the motion event)
            else aim = i;
        }
        if (k == I_BOW || k == I_R) bow_held = true;
        if (k == I_BOW) bow_drawn = true;
    }
    if (pick >= 0) aim = pick;
    if (surf_a_at && now >= surf_a_at) pulse_until[TB_A] = now + PULSE_MS, surf_a_at = 0;  // (shield surfing: A in the air)
    for (int i = 0; i < 16; i++) if (pulse_until[i] > now) b |= 1ull << i;
    for (int i = 0; i < ui_step_n; ) {
        if (now >= ui_step_q[i].at && now < ui_step_q[i].until) {
            if (ui_step_q[i].bit >= 0 && ui_step_q[i].bit < 16) b |= 1ull << ui_step_q[i].bit;
        }
        if (now >= ui_step_q[i].until) ui_step_q[i] = ui_step_q[--ui_step_n];
        else i++;
    }
    b |= hold_frame(now, pick >= 0 || wheel >= 0 || rune_goal >= 0 || now < keep_icons_until);
    bool goal = goal_step(now);
    if (goal) b |= 1ull << TB_UP;
    if (hold_a_active) {
        if (hold_a_event_now()) b |= 1ull << TB_A;
        else hold_a_active = false;
    }
    if (custom_hud_active()) {
        int32_t lx = g_touch_lx, ly = g_touch_ly, rx = g_touch_rx, ry = g_touch_ry;
        custom_hud_frame_apply(disp_w, disp_h, &b, &lx, &ly, &rx, &ry);
        g_touch_lx = lx;
        g_touch_ly = ly;
        g_touch_rx = rx;
        g_touch_ry = ry;
        hub_trans_apply(&b);
        g_touch_buttons = b;
        return;
    }
    if (scope_touch_on) {
        if (now < cam_zoom_in_until)  b |= 1ull << TB_UP;
        if (now < cam_zoom_out_until) b |= 1ull << TB_DOWN;
    }
    hub_trans_apply(&b);
    g_touch_buttons = b;
    // (a picker or the rune wheel held: the right stick is theirs)
    cam_busy = goal || wheel >= 0 || pick >= 0;
    touch_cam_hold(cam_hold && !cam_busy);
    if (goal) { aiming = true; return; }
    if (wheel >= 0) { wheel_steps(fingers[wheel].x, wheel_start, now); aiming = true; return; }
    // Another finger on the right half (the camera's) while one holds a control: the game's pickers (weapon, shield)
    // take its drag as a held stick, from where it landed - the camera's speed-driven tilt picked nothing; with the
    // bow or a throw it keeps turning the camera (drag_frame)
    int ak = aim >= 0 ? fingers[aim].ctl - C_ICON : -1;
    bool picker = ak == I_WEAPON || ak == I_SHIELD || ak == I_ARROWS || ak == I_MLEFT || ak == I_MRIGHT;
    float ox = 0, oy = 0;  // (the drag that tilts it)
    if (aim >= 0 && stick[1].on && picker) ox = stick[1].kx - stick[1].cx, oy = stick[1].ky - stick[1].cy;
    else if (aim >= 0 && !stick[1].on) ox = fingers[aim].x - fingers[aim].sx, oy = fingers[aim].y - fingers[aim].sy;
    else aim = -1;
    if (aim >= 0) {  // the drag from where the finger landed: full at 70% of a stick's radius, past a small dead zone
        // (the bow and a throw: full at 1.3 stick radii, over touch_aim_sens - 0.7 turned the aim too fast; the pickers: 0.7)
        float sens = g_settings.touch_aim_sens > 0.1f ? g_settings.touch_aim_sens : 1.0f;
        float R = stick_radius() * (picker ? 0.7f : 1.3f / sens), dx = ox / R, dy = oy / R;
        float m = sqrtf(dx * dx + dy * dy), k = m < 0.1f ? 0 : fminf(1, (m - 0.1f) / 0.9f) / m;
        g_touch_rx = (int32_t)(dx * k * 32767), g_touch_ry = (int32_t)(-dy * k * 32767);
        aiming = true;
    } else if (aiming) {
        aiming = false;
        if (!stick[1].on) g_touch_rx = 0, g_touch_ry = 0;
    }
    static int g_dt_cat_goal = -1;
    static int g_dt_cat_stuck = 0;
    static int g_dt_cat_prev_page = -1;
    if (ui_touch_mode == 2) {
        {
            uint64_t _lv_now = SDL_GetTicks();
            int _nt_comp = dt_native_take_comp_target();
            if (_nt_comp >= 0) { g_dt_comp_target = _nt_comp; g_dt_comp_steps = 0; g_dt_rstick_rem = 0; g_dt_rstick_next = _lv_now; }
            int _nt_log = dt_native_take_log_target();
            if (_nt_log >= 0) { g_dt_log_target = _nt_log; g_dt_log_steps = 0; g_dt_rstick_rem = 0; g_dt_rstick_next = _lv_now; }
            int _nt_inv = dt_native_take_inv_cat_target();
            if (_nt_inv >= 0 && _nt_inv <= 6) { g_dt_cat_idx = 100 + _nt_inv; }

            if (g_dt_log_target >= 0 && g_dt_rstick_rem == 0 && _lv_now >= g_dt_rstick_next) {
                int live_l = dt_native_get_log_tab();
                if (ui_touch_mode != 2 || hub_live_group_190() != 1 || hub_live_tab_190(1) != 0 ||
                    live_l < 0 || live_l == g_dt_log_target || g_dt_log_steps >= 6) {
                    g_dt_log_target = -1;
                    g_dt_log_steps = 0;
                } else {
                    g_dt_rstick_dir = (g_dt_log_target > live_l) ? 1 : -1;
                    g_dt_rstick_rem = 1;
                    g_dt_rstick_next = _lv_now;
                    g_dt_log_steps++;
                }
            }
            if (g_dt_comp_target >= 0 && g_dt_rstick_rem == 0 && _lv_now >= g_dt_rstick_next) {
                int live_c = dt_native_get_comp_cat();
                if (ui_touch_mode != 2 || !framepace_screen_active_190(33) ||
                    live_c < 0 || live_c == g_dt_comp_target || g_dt_comp_steps >= 6) {
                    g_dt_comp_target = -1;
                    g_dt_comp_steps = 0;
                } else {
                    g_dt_rstick_dir = (g_dt_comp_target > live_c) ? 1 : -1;
                    g_dt_rstick_rem = 1;
                    g_dt_rstick_next = _lv_now;
                    g_dt_comp_steps++;
                }
            }
        }
        if (g_dt_cat_idx >= 100) {
            // Encoded live category goal (100 + tgt_cat 0..6) set from Inventory top icon tap
            g_dt_cat_goal = g_dt_cat_idx - 100;
            g_dt_cat_idx = g_dt_cat_goal;
            g_dt_cat_stuck = 0;
            g_dt_cat_prev_page = -1;
            g_dt_rstick_rem = 0;
            g_dt_rstick_next = now;
        }
        if (g_dt_cat_goal >= 0 && g_dt_rstick_rem == 0) {
            int cur_cat = dt_native_get_inv_cat();
            int cur_pg  = dt_native_get_inv_page();
            if (cur_cat == g_dt_cat_goal || g_dt_cat_stuck >= 3) {
                g_dt_cat_goal = -1;
                g_touch_rx = 0; g_touch_ry = 0;
            } else if (cur_cat >= 0 && cur_cat <= 6) {
                int dir = (g_dt_cat_goal > cur_cat) ? 1 : -1;
                if (now >= g_dt_rstick_next && now < g_dt_rstick_next + 95) {
                    g_touch_rx = (int32_t)(dir * 32767);
                    g_touch_ry = 0;
                } else if (now >= g_dt_rstick_next + 95 && now < g_dt_rstick_next + 200) {
                    g_touch_rx = 0; g_touch_ry = 0;
                } else if (now >= g_dt_rstick_next + 200) {
                    if (cur_pg == g_dt_cat_prev_page) g_dt_cat_stuck++;
                    else { g_dt_cat_stuck = 0; g_dt_cat_prev_page = cur_pg; }
                    g_dt_rstick_next = now;
                    g_touch_rx = 0; g_touch_ry = 0;
                }
            } else {
                g_dt_cat_goal = -1;
            }
        } else if (g_dt_rstick_rem > 0) {
            g_dt_cat_goal = -1;
            if (now >= g_dt_rstick_next && now < g_dt_rstick_next + 95) {
                g_touch_rx = (int32_t)(g_dt_rstick_dir * 32767);
                g_touch_ry = 0;
            } else if (now >= g_dt_rstick_next + 95 && now < g_dt_rstick_next + 205) {
                g_touch_rx = 0;
                g_touch_ry = 0;
            } else if (now >= g_dt_rstick_next + 205) {
                g_dt_rstick_rem--;
                g_dt_rstick_next = now;
                g_touch_rx = 0;
                g_touch_ry = 0;
            }
        }
    } else if (ui_touch_mode == 3 && g_dt_rstick_rem > 0) {
        g_dt_cat_goal = -1;
        g_dt_log_target = -1;
        g_dt_comp_target = -1;
        if (now >= g_dt_rstick_next && now < g_dt_rstick_next + 110) {
            g_touch_rx = (int32_t)(g_dt_rstick_dir * 32767);
            g_touch_ry = 0;
        } else if (now >= g_dt_rstick_next + 110 && now < g_dt_rstick_next + 220) {
            g_touch_rx = 0;
            g_touch_ry = 0;
        } else if (now >= g_dt_rstick_next + 220) {
            g_dt_rstick_rem--;
            g_dt_rstick_next = now;
            g_touch_rx = 0;
            g_touch_ry = 0;
        }
    } else {
        g_dt_cat_goal = -1;
        g_dt_log_target = -1;
        g_dt_comp_target = -1;
        if (g_dt_rstick_rem > 0) g_dt_rstick_rem = 0;
    }
}

// (icon layout) a finger off an icon control: a tap shorter than PULSE_MS keeps its button that long; the power's
// tap is L, sent now (none when it was held into the rune wheel, nor when the touch was cancelled). While the game
// looks for an amiibo (the amiibo rune out, aimed), the tap that would put the rune away opens the menu on the amiibo
// picker instead (true: the caller opens it, after the lock)
static bool icon_release(int f, bool cancelled) {  // (t_lock held)
    int c = fingers[f].ctl;
    if (editing || c < C_ICON || c >= C_ICON + I_N) return false;
    int k = c - C_ICON;
    uint64_t now = SDL_GetTicks();
    if (k == I_POWER) {
        if (!fingers[f].wheel && !cancelled && nfp_reader_state() == 1) { fan_open = false; return true; }
        if (!fingers[f].wheel && !cancelled) pulse_until[TB_L] = now + PULSE_MS;
        if (fingers[f].wheel && fan_open && !cancelled && fan_sel >= 0 && fan_items[fan_sel] != rune_now) {  // (the fan's pick)
            rune_goal = fan_items[fan_sel], goal_start = now, goal_done = 0, flick_until = flick_gap_until = 0;
            goal_steps = wheel_place(rune_goal) - wheel_place(rune_now);
            fprintf(stderr, "[touch] rune fan: %d -> %d (%d steps)\n", rune_now, rune_goal, goal_steps);
        }
        fan_open = false;
    }
    else if (IC[k].bit >= 0 && IC[k].bit < 16 && now - fingers[f].t0 < PULSE_MS) pulse_until[IC[k].bit] = fingers[f].t0 + PULSE_MS;
    // (mode_check: the icon layout stays until the game is back in the world - at most 5 s - unless a real menu follows)
    if (k == I_WEAPON || k == I_SHIELD || k == I_ARROWS || dpad_picks(k) || (k == I_POWER && fingers[f].wheel)) keep_icons_until = now + 5000;
    if (k == I_MAP) dt_native_set_slate_target(1);
    if (k == I_INVENTORY || k == I_MAP) keep_icons_until = 0;
    if (k == I_BLOCK) block_up_ms = now;  // (a second touch soon: shield surfing)
    return false;
}

static void release_all(void) {
    hold_a_active = false;
    pthread_mutex_lock(&t_lock);
    bool voice_held = false;
    for (int i = 0; i < nfingers; i++) voice_held |= fingers[i].ctl == C_VOICE;
    nfingers = 0;
    stick_release(0);
    stick_release(1);
    memset(pulse_until, 0, sizeof pulse_until), surf_a_at = 0;
    aiming = false, fan_open = false, rune_goal = -1, cam_busy = false;
    dt_native_eui_cancel();
    latched = 0, autorun = run_lock = false;
    touch_cam_reset();
    g_touch_buttons = 0;
    pthread_mutex_unlock(&t_lock);
    custom_hud_reset();
    if (voice_held) coop_voice_touch_input(-1);
}

// The layout in use changes (into the world, into a menu): nothing held over from the other one. But the game's
// pickers held open from the icon layout (weapon, shield, the rune wheel) count as its menus: the icon layout stays
// while a finger is on one of its controls, and after a picker's is lifted until the game is back in the world (icon_release)
static void mode_check(void) {
    static uint64_t icon_latch_until;
    uint64_t now = SDL_GetTicks();
    bool m = icons_wanted();
    bool sc = scope_wanted();
    bool mp = sc ? false : map_wanted();
    int um = (sc || mp) ? 0 : ui_wanted();
    if (!sc && !mp && !um && !widescreen_is_scope_active() && !widescreen_is_map_active() &&
        !widescreen_is_title_active() && !widescreen_is_pause_menu_active())
        pad_fallback_on = false;
    if (m && !sc && !mp && !um) icon_latch_until = now + 350;
    if (icons_on && ui_touch_mode == 0 && !scope_touch_on && !map_touch_on && !sc && !mp && um == 2 && !editing) {
        bool picker_or_wheel = rune_goal >= 0 || now < keep_icons_until || now < icon_latch_until || custom_hud_picker_held();
        bool held = false;
        pthread_mutex_lock(&t_lock);
        for (int i = 0; i < nfingers; i++) {
            int ic = fingers[i].ctl - C_ICON;
            if (ic >= 0 && ic < I_N) {
                held = true;
                if (ic == I_MAP) dt_native_set_slate_target(1);
                if (ic == I_WEAPON || ic == I_SHIELD || ic == I_BOW || ic == I_ARROWS || ic == I_POWER)
                    picker_or_wheel = true;
            }
        }
        pthread_mutex_unlock(&t_lock);
        if (picker_or_wheel || (held && !um)) return;
    }
    if (m && rune_goal < 0) keep_icons_until = 0;  // (back in the world: the picker has closed)
    if (m != icons_on || sc != scope_touch_on || mp != map_touch_on || um != ui_touch_mode) {
        release_all();
        icons_on = m;
        scope_touch_on = sc;
        map_touch_on = mp;
        ui_touch_mode = um;
        ui_sel_col = ui_sel_row = title_sel_row = ui_step_n = 0;
        map_pan_dx = map_pan_dy = map_pinch_delta = 0;
        map_pan_vx = map_pan_vy = 0;
        map_inertia_until = 0, map_snap_until = 0;
        map_popup_open = false;
        map_pop_acc_x = map_pop_acc_y = 0;
        ui_acc_x = ui_acc_y = 0;
        ui_two_tap = ui_dragged = false;
        map_two_active = false;
        map3d_zoom = 1.0f;
        widescreen_set_map3d_zoom(1.0f);
        cam_pinch_active = false;
        cam_zoom_in_until = cam_zoom_out_until = 0;
        if (mp) {
            g_hub_mode = HUB_MODE_UNIFIED;
        } else if (um == 2) {
            if (g_hub_mode != HUB_MODE_BAG) g_hub_mode = HUB_MODE_UNIFIED;
        } else if (m && g_hub_tr_state == HUB_TR_IDLE) {
            g_hub_mode = HUB_MODE_NONE;
        }
    }
}

// The on-screen controls are up (no controller, the setting on): the game's minimap group goes up to the top right,
// out of the buttons' way (hle/widescreen.c widescreen_hud_top); with a controller it stays where the game puts it
extern "C" bool touch_hud_top(void) { return !hide_auto && g_settings.touch_controls && g_settings.touch_minimap_top; }

// ---- layout editing (the Controls tab)
extern "C" bool touch_edit_available(void) {  // the overlay is up (in game): there is something to drag
    return SDL_GetTicks() - last_draw_ms < 500 && g_settings.touch_controls;
}

// Editing a layout (the Controls tab): icons 1 the icon layout, 0 the classic one, -1 the one on the screen
extern "C" void touch_edit_begin_layout(int icons) {
    if (icons) custom_hud_edit_begin();
    memcpy(edit_pos, g_settings.touch_pos, sizeof edit_pos);
    memcpy(edit_pos2, g_settings.touch_pos2, sizeof edit_pos2);
    memcpy(edit_size, g_settings.touch_size, sizeof edit_size);
    memcpy(edit_size2, g_settings.touch_size2, sizeof edit_size2);
    edit_icons = icons >= 0 ? icons == 1 : g_settings.touch_scheme == 1 && widescreen_world_play();
    edit_sel = -1;
    release_all();
    editing = true;
    icons_on = edit_icons;
    used = true;
    last_touch_ms = SDL_GetTicks();
    menu_request_close();
}
extern "C" void touch_edit_begin(void) { touch_edit_begin_layout(-1); }

static void edit_end(int how) {  // C_DONE / C_RESET / C_CANCEL; C_SMALLER / C_BIGGER: the selected control's size
    if (how == C_SMALLER || how == C_BIGGER) {
        if (edit_sel < 0) return;
        float *s = edit_icons ? &edit_size2[edit_sel] : &edit_size[edit_sel];
        float v = (*s > 0.1f ? *s : 1.0f) + (how == C_BIGGER ? 0.1f : -0.1f);
        *s = v < 0.5f ? 0.5f : v > 2.0f ? 2.0f : v;
        return;
    }
    if (how == C_RESET) {  // (positions and sizes of the layout being edited)
        if (edit_icons) for (int k = 0; k < I_N; k++) edit_pos2[k][0] = edit_pos2[k][1] = -1, edit_size2[k] = 0;
        else for (int k = 0; k < K_N; k++) edit_pos[k][0] = edit_pos[k][1] = -1, edit_size[k] = 0;
        return;  // (still editing: the defaults on the screen)
    }
    if (how == C_DONE) {
        if (edit_icons) {
            memcpy(g_settings.touch_pos2, edit_pos2, sizeof edit_pos2);
            memcpy(g_settings.touch_size2, edit_size2, sizeof edit_size2);
            config_hot_save_ui_hud_buttons(g_settings.touch_pos2, g_settings.touch_size2);
        } else {
            memcpy(g_settings.touch_pos, edit_pos, sizeof edit_pos);
            memcpy(g_settings.touch_size, edit_size, sizeof edit_size);
        }
        settings_save();
    }
    release_all();
    editing = false;
    edit_sel = -1;
}

extern "C" void touch_layout_reset(void) {
    custom_hud_layout_reset();
    for (int k = 0; k < K_N; k++) g_settings.touch_pos[k][0] = g_settings.touch_pos[k][1] = -1, g_settings.touch_size[k] = 0;
    for (int k = 0; k < I_N; k++) g_settings.touch_pos2[k][0] = g_settings.touch_pos2[k][1] = -1, g_settings.touch_size2[k] = 0;
    settings_save();
}

extern "C" bool touch_controls_visible(void) {
    static _Atomic uint64_t checked_ms;
    uint64_t now = SDL_GetTicks();
    if (now - checked_ms > 250) {
        checked_ms = now;
        bool pad = input_pad_present();
        if (pad && !hide_auto) release_all();
        hide_auto = pad;
    }
    if (editing) return true;
    if (framepace_is_movie_state()) return false;
    if (!widescreen_is_title_active()) {
        if (framepace_fade_active_190() || framepace_screen_active_190(69)) return false;
        if (framepace_paused()) {
            if (!widescreen_is_pause_menu_active() && !widescreen_is_map_active() && !custom_hud_picker_held())
                return false;
        } else if (widescreen_is_loading_tip_active() || widescreen_hud_suppressed() || widescreen_in_cutscene()) {
            return false;
        }
    }
    return !hide_auto && !menu_input_captured() && g_settings.touch_controls;
}

// ---- the performance overlay (ui/perf_overlay.mm), dragged with a finger anywhere on the screen - with or without the
// on-screen controls (a controller connected) - and kept there (g_settings.overlay_pos); LASRecompAndroid's
extern float g_perf_rect[4];  // where it was last drawn (pixels)
static SDL_FingerID overlay_finger;
static bool overlay_dragging;
static float overlay_dx, overlay_dy;

// A double tap on it (two short touches that barely move, within 350 ms) switches compact / detailed (Swap2-Native's)
static float overlay_x0, overlay_y0;
static uint64_t overlay_down_ms, overlay_last_tap_ms;



static bool store_close_btn_hit(float x, float y) { (void)x; (void)y; return false; }

static bool cap_btn_hit(float x, float y) { (void)x; (void)y; return false; }

static bool overlay_drag(const SDL_Event *e, float x, float y) {  // true: the finger is the overlay's
    if (e->type == SDL_EVENT_FINGER_DOWN) {
        if (!editing && !framepace_paused() &&
            (framepace_screen_active_190(74) || framepace_screen_active_190(11) ||
             framepace_screen_active_190(17) || framepace_screen_active_190(76))) {
            bool in_shop_fd = framepace_screen_active_190(19) || framepace_screen_active_190(20) ||
                              framepace_screen_active_190(21) || framepace_screen_active_190(23);
            bool c68_fd = framepace_screen_active_190(68);
            if (!c68_fd && !in_shop_fd) {
                pulse_until[TB_A] = SDL_GetTicks() + 140;
            }
            fprintf(stderr, "[fdown-74] ui=%d map=%d scope=%d cut=%d mov=%d tip=%d c68=%d shop=%d nf=%d ev='%s'\n",
                    ui_touch_mode, map_touch_on, scope_touch_on,
                    widescreen_in_cutscene(), framepace_is_movie_state(),
                    widescreen_is_loading_tip_active(), c68_fd, in_shop_fd, nfingers, framepace_event_name());
        }
        const float *r = g_perf_rect;
        if (overlay_dragging || !g_settings.show_fps || r[2] <= 0 || x < r[0] || x > r[0] + r[2] || y < r[1] || y > r[1] + r[3])
            return false;
        overlay_dragging = true, overlay_finger = e->tfinger.fingerID, overlay_dx = r[0] - x, overlay_dy = r[1] - y;
        overlay_x0 = x, overlay_y0 = y, overlay_down_ms = SDL_GetTicks();
        return true;
    }
    if (!overlay_dragging || e->tfinger.fingerID != overlay_finger) return false;
    float nx = (x + overlay_dx) / disp_w, ny = (y + overlay_dy) / disp_h;  // (perf_overlay.mm keeps it on the screen)
    g_settings.overlay_pos[0] = nx < 0 ? 0 : nx > 1 ? 1 : nx;
    g_settings.overlay_pos[1] = ny < 0 ? 0 : ny > 1 ? 1 : ny;
    if (e->type == SDL_EVENT_FINGER_UP || e->type == SDL_EVENT_FINGER_CANCELED) {
        overlay_dragging = false;
        uint64_t now = SDL_GetTicks();
        float moved = fabsf(x - overlay_x0) + fabsf(y - overlay_y0), slop = (disp_w < disp_h ? disp_w : disp_h) * 0.03f;
        if (e->type == SDL_EVENT_FINGER_UP && moved < slop && now - overlay_down_ms < 300) {  // a tap
            if (overlay_last_tap_ms && now - overlay_last_tap_ms < 350) {
                g_settings.overlay_style = (g_settings.overlay_style + 1) % 3;
                overlay_last_tap_ms = 0;
            } else overlay_last_tap_ms = now;
        } else overlay_last_tap_ms = 0;
        settings_save();
    }
    return true;
}

// SDL events (the UI thread): true when the event was for the on-screen controls.
extern "C" bool touch_controls_event(const SDL_Event *e) {
    switch (e->type) {
    case SDL_EVENT_WINDOW_FOCUS_LOST: release_all(); return false;
    case SDL_EVENT_GAMEPAD_ADDED:
        if (input_pad_usable(e->gdevice.which)) hide_auto = true, release_all();
        return false;
    case SDL_EVENT_GAMEPAD_REMOVED: hide_auto = input_pad_present(); return false;
    case SDL_EVENT_KEY_DOWN:
        if (e->key.scancode == SDL_SCANCODE_AC_BACK && !e->key.repeat) {
            if (editing) { edit_end(C_CANCEL); return true; }
            if (!menu_input_captured()) { menu_test_open(); return true; }
        }
        return false;
    case SDL_EVENT_FINGER_DOWN: case SDL_EVENT_FINGER_MOTION: case SDL_EVENT_FINGER_UP: case SDL_EVENT_FINGER_CANCELED: break;
    default: return false;
    }
    if (e->type == SDL_EVENT_FINGER_DOWN) {  // LARECOMP_DEBUG_TAP=1 (diagnosis on a phone, no F9): a third finger down
        static int tap = -1;                  // dumps the next frame (as F9), also with the touch controls off or hidden
        if (tap < 0) tap = getenv("LARECOMP_DEBUG_TAP") != NULL;
        int n = 0;
        if (tap) SDL_free(SDL_GetTouchFingers(e->tfinger.touchID, &n));
        extern volatile int g_debug_frame_request;  // (hle/input.c)
        if (n == 3) g_debug_frame_request = 1, fprintf(stderr, "[touch] debug frame requested\n");
    }
    if (!editing && !menu_input_captured() && overlay_drag(e, e->tfinger.x * disp_w, e->tfinger.y * disp_h)) return true;
    if (!editing && (e->type == SDL_EVENT_FINGER_DOWN || e->type == SDL_EVENT_FINGER_MOTION ||
                     e->type == SDL_EVENT_FINGER_UP || e->type == SDL_EVENT_FINGER_CANCELED)) {
        float cap_x = e->tfinger.x * disp_w, cap_y = e->tfinger.y * disp_h;
        if (cap_btn_hit(cap_x, cap_y)) {
            if (e->type == SDL_EVENT_FINGER_DOWN) dt_screen_cap_request();
            return true;
        }
        if (store_close_btn_hit(cap_x, cap_y)) {
            if (e->type == SDL_EVENT_FINGER_DOWN) pulse_until[TB_B] = SDL_GetTicks() + PULSE_MS;
            return true;
        }
        if ((framepace_screen_active_190(62) || (map_touch_on && framepace_screen_active_190(68))) && e->type == SDL_EVENT_FINGER_DOWN && cap_y > disp_h * 0.10f) {
            float mdx, mdy; dt_screen_to_ui(cap_x, cap_y, &mdx, &mdy);
            dt_native_eui_input(mdx, mdy, true, false, false); /* map_down_native_eui */
        }
    }
    if (!editing && (menu_input_captured() || !g_settings.touch_controls || hide_auto)) { release_all(); return false; }  // (the menu's clicks)
    used = true;
    last_touch_ms = SDL_GetTicks();
    if (!editing) {
        bool hold_a_ev = hold_a_event_now();
        if (e->type == SDL_EVENT_FINGER_DOWN && hold_a_ev && !hold_a_active) {
            pthread_mutex_lock(&t_lock);
            hold_a_active = true;
            hold_a_finger = e->tfinger.fingerID;
            recompute();
            pthread_mutex_unlock(&t_lock);
            event_hidden = false;
            fprintf(stderr, "[hold-a-ev] DOWN ev='%s'\n", framepace_event_name());
            return true;
        }
        if (hold_a_active) {
            pthread_mutex_lock(&t_lock);
            bool mine = hold_a_active && (e->tfinger.fingerID == hold_a_finger);
            if (mine) {
                if (e->type == SDL_EVENT_FINGER_MOTION) {
                    if (!hold_a_ev) { hold_a_active = false; recompute(); }
                } else if (e->type == SDL_EVENT_FINGER_UP || e->type == SDL_EVENT_FINGER_CANCELED) {
                    hold_a_active = false;
                    recompute();
                    fprintf(stderr, "[hold-a-ev] UP ev='%s'\n", framepace_event_name());
                }
            }
            pthread_mutex_unlock(&t_lock);
            if (mine) return true;
        }
    }
    if (e->type == SDL_EVENT_FINGER_DOWN && g_settings.touch_hide_events && !editing) {
        event_show_until = SDL_GetTicks() + EVENT_SHOW_MS;
        if (event_hidden) { event_hidden = false; return true; }  // (it only brings the controls back)
    }
    float x = e->tfinger.x * disp_w, y = e->tfinger.y * disp_h;
    mode_check();
    if (editing && edit_icons) {
        int ed_exit = 0;
        bool ev_ok = custom_hud_edit_handle_event(e, disp_w, disp_h, &ed_exit);
        if (ed_exit == 1 || ed_exit == 2) { editing = false; edit_icons = false; release_all(); }
        return ev_ok;
    }
    if (custom_hud_active()) {
        bool voice_owned = false;
        pthread_mutex_lock(&t_lock);
        for (int i = 0; i < nfingers; i++) if (fingers[i].id == e->tfinger.fingerID && fingers[i].ctl == C_VOICE) voice_owned = true;
        pthread_mutex_unlock(&t_lock);
        bool voice_hit = (e->type == SDL_EVENT_FINGER_DOWN && voice_button_hit(x, y) && (coop_voice_touch_state() & VOICE_TOUCH_VISIBLE));
        if (!voice_owned && !voice_hit) {
            int ch_act = CHUD_ACT_NONE;
            if (custom_hud_handle_event(e, disp_w, disp_h, &ch_act)) {
                pthread_mutex_lock(&t_lock);
                recompute();
                pthread_mutex_unlock(&t_lock);
                if (ch_act == CHUD_ACT_HUB_LOG) hub_switch_to_tab(HUB_TAB_LOG);
                else if (ch_act == CHUD_ACT_HUB_MAP) hub_switch_to_tab(HUB_TAB_MAP);
                else if (ch_act == CHUD_ACT_HUB_ALBUM) hub_switch_to_tab(HUB_TAB_ALBUM);
                else if (ch_act == CHUD_ACT_HUB_SYS) hub_switch_to_tab(HUB_TAB_SYS);
                else if (ch_act == CHUD_ACT_INVENTORY) hub_start_transition(HUB_MODE_BAG, 1, 1, -1);
                else if (ch_act == CHUD_ACT_OPTIONS) { release_all(); menu_test_open(); }
                return true;
            }
        }
    }
    pthread_mutex_lock(&t_lock);
    int f = -1;
    for (int i = 0; i < nfingers; i++) if (fingers[i].id == e->tfinger.fingerID) f = i;
    int act = C_NONE;  // (after the lock: menu / the edit bar)
    int voice_action = 2;
    if (e->type == SDL_EVENT_FINGER_DOWN && f < 0 && nfingers < 10) {
        int k = -1, ctl;
        if (!editing && voice_button_hit(x, y) && (coop_voice_touch_state() & VOICE_TOUCH_VISIBLE)) {
            ctl = C_VOICE;
            for (int i = 0; i < nfingers; i++) if (fingers[i].ctl == C_VOICE) ctl = C_NONE;
            if (ctl == C_VOICE) voice_action = 1;
        } else {
            ctl = hit(x, y, &k);
        }
        int s = ctl == C_STICK ? 0 : ctl == C_RSTICK ? 1 : -1;
        if (s >= 0 && stick[s].on && !editing) {
            if (scope_touch_on && s == 1) {
                // Allow a 2nd C_RSTICK finger in Scope/Camera mode for 2-finger pinch zoom; stop single-finger pitch
                s = -1;
                stick[1].on = false;
                drag_dx = drag_dy = drag_vx = drag_vy = 0;
                for (int i = 0; i < nfingers; i++) {
                    if (fingers[i].ctl == C_RSTICK) fingers[i].cam = false;
                }
            } else {
                ctl = C_NONE, s = -1;  // (one finger per stick)
            }
        }
        float cx, cy;
        if (k >= 0 && icons_on) pos_of2(k, &cx, &cy);
        else if (k >= 0) pos_of(k, &cx, &cy);
        else cx = x, cy = y;
        fingers[nfingers] = {e->tfinger.fingerID, ctl, x, y, cx - x, cy - y, x, y, SDL_GetTicks(), false, false, false, false};
        if (!editing && icons_on && ctl == C_RSTICK) {
            float mx, my, mr;
            if (widescreen_minimap_at(disp_w, disp_h, &mx, &my, &mr) &&
                (x - mx) * (x - mx) + (y - my) * (y - my) <= mr * mr) {
                fingers[nfingers].minimap_cand = true;
            }
        }
        // (the camera by its travel: a drag on the right half, and the bow's and the throw's)
        if (!editing && touch_cam_live())
            fingers[nfingers].cam = (ctl == C_RSTICK && drag_camera()) || ctl == C_ICON + I_BOW || ctl == C_ICON + I_R;
        if (ctl == C_STICK && !editing) autorun = false;  // (the stick again)
        // (not with a tap keeping the shield up: two taps are on and off, and both thumbs are free to jump and press A)
        if (!editing && ctl == C_ICON + I_BLOCK && !g_settings.touch_lock_toggle && SDL_GetTicks() - block_up_ms < SURF_TAP_MS) {  // (shield surfing)
            uint64_t now = SDL_GetTicks();
            pulse_until[TB_X] = now + PULSE_MS, surf_a_at = now + SURF_A_MS;
        }
        if (editing && k >= 0 && ctl != C_NONE && !is_bar(ctl))  // (dragging layout entry k, now the one - / + resize)
            fingers[nfingers].ctl = (icons_on ? C_EDIT2 : 200) + k, edit_sel = k;
        nfingers++;
        if (!editing && s >= 0) {
            stick[s].on = true;
            stick[s].cx = stick[s].kx = x, stick[s].cy = stick[s].ky = y;
            if (s == 1 && drag_camera()) drag_dx = drag_dy = drag_vx = drag_vy = 0, drag_last_input_ns = 0, drag_first_motion = true;
            else stick_update(s);
        }
        if (ctl == C_PAD_FALLBACK) {
            pad_fallback_on = true;
            fingers[nfingers - 1].ctl = C_NONE;
        }
        if (ctl == C_HUB_BTN) {
            hub_switch_to_tab(HUB_TAB_MAP);
            fingers[nfingers - 1].ctl = C_NONE;
        } else if (ctl == C_ICON + I_INVENTORY && !editing) {
            // Bag button ALWAYS opens Inventory (tab 1) specifically, never Adventure Log or System
            hub_start_transition(HUB_MODE_BAG, 1, 1, -1);
            fingers[nfingers - 1].ctl = C_NONE;
        } else if (ctl == C_UI_AREA && ui_touch_mode) {
            float ux, uy;
            dt_screen_to_ui(x, y, &ux, &uy);
            dt_native_eui_input(ux, uy, true, false, false);
            if (ui_touch_mode == 3) {
                bool in_get = framepace_screen_active_190(11) || framepace_screen_active_190(51) || framepace_screen_active_190(75);
                bool in_talk = framepace_screen_active_190(17) || framepace_screen_active_190(74) || framepace_screen_active_190(76) || widescreen_talk();
                bool in_shop = framepace_screen_active_190(19) || framepace_screen_active_190(20) || framepace_screen_active_190(21) || framepace_screen_active_190(23);
                bool c68 = framepace_screen_active_190(68);
                if (in_get || (in_talk && !in_shop && !c68)) {
                    uint64_t now_d = SDL_GetTicks();
                    pulse_until[TB_A] = now_d + 110;
                }
                if (framepace_screen_active_190(74)) {
                    char sbuf[160];
                    framepace_dump_nonzero_sids_190(sbuf, sizeof sbuf);
                    fprintf(stderr, "[elixir-dn] mode=%d talk=%d shop=%d c68=%d ev='%s' ux=%.0f uy=%.0f sids=[%s]\n",
                            ui_touch_mode, in_talk, in_shop, c68, framepace_event_name(), ux, uy, sbuf);
                }
            }
        } else if (ctl >= C_HUB_TAB0 && ctl < C_HUB_TAB0 + HUB_TAB_COUNT) {
            int htab = ctl - C_HUB_TAB0;
            if (htab == HUB_TAB_MAP && framepace_screen_active_190(33) && dt_native_comp_sensor_mode()) {
                pulse_until[TB_B] = SDL_GetTicks() + PULSE_MS;
            } else {
                hub_switch_to_tab(htab);
            }
            fingers[nfingers - 1].ctl = C_NONE;
        } else if (ctl == TB_B && (ui_touch_mode == 2 || map_touch_on)) {
            // Only abort any pending tab transition; mode_check() resets g_hub_mode once we actually return to world play
            g_hub_tr_state = HUB_TR_IDLE;
        }
        if (ui_touch_mode && ctl == C_UI_AREA) {
            int n_ui = 0;
            for (int i = 0; i < nfingers; i++) if (fingers[i].ctl == C_UI_AREA) n_ui++;
            if (n_ui == 1) { ui_acc_x = ui_acc_y = 0; ui_two_tap = ui_dragged = false; }
            else if (n_ui == 2) ui_two_tap = true;
        }
        if (map_touch_on) {
            dt_native_map_set_magnet_active(false);
            if (ctl == C_MAP_PAN) {
                if (dt_native_map_cursor_free()) {
                    dt_native_eui_cancel();
                } else {
                    float mux, muy;
                    dt_screen_to_ui(x, y, &mux, &muy);
                    dt_native_eui_input(mux, muy, true, false, false);
                }
            }
            map_inertia_until = 0, map_snap_until = 0;
            map_pan_vx = map_pan_vy = 0;
            g_touch_lx = g_touch_ly = 0;
            map_pop_acc_x = map_pop_acc_y = 0;
            int n_pan = 0, p_idx[2] = {-1, -1};
            for (int i = 0; i < nfingers; i++) {
                if (fingers[i].ctl == C_MAP_PAN && n_pan < 2) p_idx[n_pan++] = i;
            }
            if (n_pan == 2 && !map_popup_open) {
                dt_native_eui_cancel();
                map_two_active = true;
                map_prev_pinch_d = hypotf(fingers[p_idx[1]].x - fingers[p_idx[0]].x,
                                          fingers[p_idx[1]].y - fingers[p_idx[0]].y);
                map_two_avg_x0 = 0.5f * (fingers[p_idx[0]].x + fingers[p_idx[1]].x);
                map_pan_dx = map_pan_dy = 0;
            }
        }
        if (scope_touch_on && ctl == C_RSTICK) {
            int n_cam = 0, c_idx[2] = {-1, -1};
            for (int i = 0; i < nfingers; i++) {
                if (fingers[i].ctl == C_RSTICK && n_cam < 2) c_idx[n_cam++] = i;
            }
            if (n_cam == 2) {
                cam_pinch_active = true;
                cam_pinch_prev_d = hypotf(fingers[c_idx[1]].x - fingers[c_idx[0]].x,
                                          fingers[c_idx[1]].y - fingers[c_idx[0]].y);
                drag_dx = drag_dy = drag_vx = drag_vy = 0;
                stick_release(1);
                for (int i = 0; i < nfingers; i++) {
                    if (fingers[i].ctl == C_RSTICK) fingers[i].cam = false;
                }
            }
        }
        if (ctl == C_MENU && !editing) act = C_MENU;
        if (ctl == TB_L && !editing && nfp_reader_state() == 1)  // (the classic layout's L: the amiibo's, as the power's)
            fingers[nfingers - 1].ctl = C_NONE, act = C_MENU;
        if (is_bar(ctl)) act = ctl;
    } else if (e->type == SDL_EVENT_FINGER_MOTION && f >= 0) {
        float px = fingers[f].x, py = fingers[f].y;
        fingers[f].x = x, fingers[f].y = y;
        if (fingers[f].minimap_cand) {
            float dx = x - fingers[f].sx, dy = y - fingers[f].sy;
            if (dx * dx + dy * dy >= 15.0f * 15.0f) fingers[f].minimap_cand = false;
        }
        if (fingers[f].ctl == C_VOICE && !voice_button_hit(x, y)) {
            fingers[f].ctl = C_NONE;
            voice_action = -1;
        }
        if (fingers[f].ctl == C_ICON + I_BLOCK && !editing) {
            // Parry (the game's: A with the shield up): the finger slid some way, any way - the shield stays up; again
            // from where it got to, as it slides again - not sooner than PARRY_MS after the last: a parry each slide would
            // beat any timing
            static uint64_t parry_ms;
            uint64_t now = SDL_GetTicks();
            float dx = x - fingers[f].sx, dy = y - fingers[f].sy, r = radius2(I_BLOCK) * 0.6f;
            if (dx * dx + dy * dy > r * r) {
                if (now - parry_ms > PARRY_MS) pulse_until[TB_A] = now + PULSE_MS, parry_ms = now;
                fingers[f].sx = x, fingers[f].sy = y, fingers[f].slid = true;
            }
        }
        if (ui_touch_mode && fingers[f].ctl == C_UI_AREA && !ui_two_tap) {
            float tdx = x - fingers[f].sx, tdy = y - fingers[f].sy;
            if (ui_touch_mode == 2 && widescreen_is_inventory_tab()) {
                float sux, suy;
                dt_screen_to_ui(fingers[f].sx, fingers[f].sy, &sux, &suy);
                if (sux > 60.0f && suy > -280.0f && suy < 200.0f) {
                    if (fabsf(tdx) > 8.0f || fabsf(tdy) > 8.0f) {
                        ui_dragged = true;
                        dt_native_add_link_rot((x - px) * 0.45f);
                    }
                } else if (fabsf(tdx) > 70.0f && fabsf(tdx) > fabsf(tdy) * 1.4f) {
                    ui_dragged = true;
                }
            } else if (ui_touch_mode == 2 &&
                       ((framepace_screen_active_190(33) && !dt_native_comp_detail_open()) ||
                        (framepace_screen_active_190(32) && !dt_native_album_detail_open())) &&
                       fabsf(tdx) > 75.0f && fabsf(tdx) > fabsf(tdy) * 1.35f) {
                ui_dragged = true;
                if (framepace_screen_active_190(33))
                    dt_native_comp_page_step(tdx < 0.0f ? 1 : -1);
                else
                    dt_native_album_page_step(tdx < 0.0f ? 1 : -1);
                fingers[f].sx = x;
                fingers[f].sy = y;
            } else if ((ui_touch_mode == 2 || ui_touch_mode == 3) && fabsf(tdx) > 70.0f && fabsf(tdx) > fabsf(tdy) * 1.4f) {
                ui_dragged = true;
            } else {
                bool is_vlist = (ui_touch_mode == 1 && widescreen_is_title_subscreen_active()) ||
                                (ui_touch_mode == 2 && !widescreen_is_inventory_tab());
                if (is_vlist && fabsf(tdy) > 54.0f && fabsf(tdy) > fabsf(tdx) * 1.4f) {
                    const float row_h = fmaxf(66.0f, disp_h * 0.058f);
                    ui_acc_y += y - py;
                    while (ui_acc_y >= row_h)  { ui_queue_step(TB_UP, 0);   ui_acc_y -= row_h; ui_dragged = true; }
                    while (ui_acc_y <= -row_h) { ui_queue_step(TB_DOWN, 0); ui_acc_y += row_h; ui_dragged = true; }
                }
            }
            if (ui_dragged) {
                dt_native_eui_cancel();
            } else {
                float ux, uy;
                dt_screen_to_ui(x, y, &ux, &uy);
                dt_native_eui_input(ux, uy, false, true, false);
            }
        }
        if (map_touch_on && fingers[f].ctl == C_MAP_PAN) {
            if (framepace_screen_active_190(62) || dt_native_had_down_hit()) {
                float mux, muy; dt_screen_to_ui(x, y, &mux, &muy);
                dt_native_eui_input(mux, muy, false, true, false);
            } else {
                int n_pan = 0, p_idx[2] = {-1, -1};
                for (int i = 0; i < nfingers; i++) {
                    if (fingers[i].ctl == C_MAP_PAN && n_pan < 2) p_idx[n_pan++] = i;
                }
                if (n_pan == 2) {
                    float d = hypotf(fingers[p_idx[1]].x - fingers[p_idx[0]].x,
                                     fingers[p_idx[1]].y - fingers[p_idx[0]].y);
                    if (map_two_active) map_pinch_delta += d - map_prev_pinch_d;
                    map_prev_pinch_d = d;
                    map_two_active = true;
                } else if (n_pan == 1 && !map_two_active && fingers[f].sy >= ui_header_y()) {
                    map_pan_dx += x - px;
                    map_pan_dy += y - py;
                }
            }
        }
        if (scope_touch_on) {
            if (fingers[f].ctl == C_CAM_ZOOM && framepace_screen_active_190(4)) {
                float dy_rail = y - py;
                uint64_t znow = SDL_GetTicks();
                if (dy_rail < -1.5f) { cam_zoom_in_until = znow + 110; cam_zoom_out_until = 0; }
                else if (dy_rail > 1.5f) { cam_zoom_out_until = znow + 110; cam_zoom_in_until = 0; }
            } else if (fingers[f].ctl == C_RSTICK) {
                int n_cam = 0, c_idx[2] = {-1, -1};
                for (int i = 0; i < nfingers; i++) {
                    if (fingers[i].ctl == C_RSTICK && n_cam < 2) c_idx[n_cam++] = i;
                }
                if (n_cam >= 2) {
                    cam_pinch_active = true;
                    float d = hypotf(fingers[c_idx[1]].x - fingers[c_idx[0]].x,
                                     fingers[c_idx[1]].y - fingers[c_idx[0]].y);
                    float dd = d - cam_pinch_prev_d;
                    cam_pinch_prev_d = d;
                    uint64_t znow = SDL_GetTicks();
                    if (dd > 2.2f) { cam_zoom_in_until = znow + 120; cam_zoom_out_until = 0; }
                    else if (dd < -2.2f) { cam_zoom_out_until = znow + 120; cam_zoom_in_until = 0; }
                }
            }
        }
        float mdx = x - px, mdy = y - py;
        if (fingers[f].ctl == C_RSTICK && drag_camera() && !cam_pinch_active && drag_first_motion) {
            drag_first_motion = false;
            float max_step = fmaxf(disp_h * 0.08f, 48.0f);
            float step = hypotf(mdx, mdy);
            if (step > max_step && step > 1e-4f) {
                float sc = max_step / step;
                mdx *= sc;
                mdy *= sc;
            }
        }
        if ((fingers[f].ctl == C_ICON + I_BOW || fingers[f].ctl == C_ICON + I_R) && g_settings.motion && !fingers[f].slid && !editing) {
            float dx = x - fingers[f].sx, dy = y - fingers[f].sy, r = radius2(I_BOW) * 0.5f;  // (a thumb at rest moves a little)
            if (dx * dx + dy * dy > r * r) fingers[f].slid = true, fingers[f].sx = x, fingers[f].sy = y;
        }
        if (fingers[f].cam && !editing && !cam_busy && !cam_pinch_active) {  // (its travel turns the camera: cam_drag)
            bool aims = fingers[f].ctl != C_RSTICK;
            // (motion controls on and the finger still, or a finger on the camera: those aim)
            if (!aims || ((!g_settings.motion || fingers[f].slid) && !stick[1].on)) cam_drag(mdx, mdy, aims);
        }
        if (fingers[f].ctl == C_RSTICK && drag_camera() && !cam_pinch_active) {  // (its travel: drag_frame turns it into the tilt)
            drag_dx += mdx, drag_dy += mdy;
            stick[1].kx = x, stick[1].ky = y;
        } else if (fingers[f].ctl >= C_EDIT2 || (fingers[f].ctl >= 200 && fingers[f].ctl < 200 + K_N)) {
            // (editing) the control follows the finger, kept on the screen
            bool two = fingers[f].ctl >= C_EDIT2;
            float *p = two ? edit_pos2[fingers[f].ctl - C_EDIT2] : edit_pos[fingers[f].ctl - 200];
            float nx = (x + fingers[f].dx) / disp_w, ny = (y + fingers[f].dy) / disp_h;
            p[0] = nx < 0.02f ? 0.02f : nx > 0.98f ? 0.98f : nx;
            p[1] = ny < 0.03f ? 0.03f : ny > 0.97f ? 0.97f : ny;
        } else if ((fingers[f].ctl == C_STICK || (fingers[f].ctl == C_RSTICK && !cam_pinch_active)) && !editing) {
            int s = fingers[f].ctl == C_RSTICK;
            stick[s].kx = x, stick[s].ky = y;
            stick_update(s);
        }
    } else if ((e->type == SDL_EVENT_FINGER_UP || e->type == SDL_EVENT_FINGER_CANCELED) && f >= 0) {
        if (scope_touch_on && e->type == SDL_EVENT_FINGER_UP) {
            uint64_t now = SDL_GetTicks();
            if (fingers[f].ctl == C_RSTICK) {
                float dx = x - fingers[f].sx, dy = y - fingers[f].sy;
                if (!cam_pinch_active && now - fingers[f].t0 < 220 && dx * dx + dy * dy < 18.0f * 18.0f)
                    pulse_until[TB_A] = now + PULSE_MS;
                int rem_cam = 0;
                for (int i = 0; i < nfingers; i++) {
                    if (i != f && fingers[i].ctl == C_RSTICK) rem_cam++;
                }
                if (rem_cam == 0) cam_pinch_active = false;
            } else if (fingers[f].ctl >= 0 && fingers[f].ctl < 16 && now - fingers[f].t0 < PULSE_MS) {
                pulse_until[fingers[f].ctl] = fingers[f].t0 + PULSE_MS;
            }
        }
        if (!editing && !scope_touch_on && !ui_touch_mode && !map_touch_on && e->type == SDL_EVENT_FINGER_UP && widescreen_is_loading_tip_active()) {
            uint64_t now = SDL_GetTicks();
            float dx = x - fingers[f].sx, dy = y - fingers[f].sy;
            if (now - fingers[f].t0 < 250 && dx * dx + dy * dy < 20.0f * 20.0f) {
                pulse_until[TB_A] = now + PULSE_MS;
            }
        }
        if (ui_touch_mode && e->type == SDL_EVENT_FINGER_UP) {
            uint64_t now = SDL_GetTicks();
            float dx = x - fingers[f].sx, dy = y - fingers[f].sy;
            float hy = ui_header_y(); (void)hy;
            if (fingers[f].ctl == C_UI_AREA) {
                if (ui_two_tap) {
                    if (now - fingers[f].t0 < 260 && dx * dx + dy * dy < 20.0f * 20.0f)
                        pulse_until[TB_B] = now + PULSE_MS;
                    ui_two_tap = ui_dragged = false;
                } else if (!ui_dragged) {
                    float ux, uy;
                    dt_screen_to_ui(x, y, &ux, &uy);
                    bool down_hit = dt_native_had_down_hit();
                    dt_native_eui_input(ux, uy, false, false, true);
                    if (ui_touch_mode == 3) {
                        bool in_get_card = framepace_screen_active_190(11) || framepace_screen_active_190(51) ||
                                           framepace_screen_active_190(75);
                        bool in_talk = framepace_screen_active_190(17) || framepace_screen_active_190(74) ||
                                       framepace_screen_active_190(76) || widescreen_talk();
                        bool in_shop = framepace_screen_active_190(19) || framepace_screen_active_190(20) ||
                                       framepace_screen_active_190(21) || framepace_screen_active_190(23);
                        bool has_choices = dt_native_msg74_has_choices();
                        uint64_t a_hold = (PULSE_MS > 180) ? PULSE_MS : 180;
                        bool cursor68 = framepace_screen_active_190(68);
                        if (framepace_screen_active_190(74)) {
                            fprintf(stderr, "[elixir-up] talk=%d shop=%d get=%d c68=%d ch=%d down=%d ev='%s' ux=%.0f uy=%.0f\n",
                                    in_talk, in_shop, in_get_card, cursor68, has_choices, down_hit, framepace_event_name(), ux, uy);
                        }
                        if (in_get_card || (in_talk && !in_shop && !cursor68)) {
                            pulse_until[TB_A] = now + 110;
                        } else if (!down_hit) {
                            bool on_choice_stack = has_choices && (ux >= 280.0f && uy >= -270.0f && uy <= -30.0f);
                            if (in_shop && !has_choices && uy >= 165.0f && uy <= 320.0f && ux >= -520.0f && ux <= -40.0f) {
                                // Merchant Sell upper category strip fallback: step category left/right
                                g_dt_rstick_dir = (ux < -280.0f) ? -1 : 1;
                                g_dt_rstick_rem = 1;
                                g_dt_rstick_next = now;
                            } else if (ux >= 340.0f && uy <= -275.0f) {
                                pulse_until[TB_B] = now + PULSE_MS;
                            } else if (in_talk && !on_choice_stack && !(in_shop && uy >= 160.0f)) {
                                if (!in_shop || !has_choices || (ux >= -380.0f && ux <= 270.0f && uy <= -135.0f)) {
                                    pulse_until[TB_A] = now + a_hold;
                                }
                            }
                        }
                    } else if (ui_touch_mode == 2 && !down_hit) {
                        int grp = hub_live_group_190();
                        int ptab = hub_live_tab_190(1);
                        if (grp == 1 && (ptab == 1 || widescreen_is_inventory_tab())) {
                            if (uy >= 145.0f && uy <= 265.0f && ux >= -520.0f && ux <= 20.0f) {
                                // Live unlocked PauseMenu_00 TabIcon panes: works identically on fresh 3-icon saves and full 7-icon saves
                                int tgt = dt_native_hit_inv_cat(ux, uy);
                                if (tgt >= 0 && tgt <= 6) {
                                    g_dt_cat_idx = 100 + tgt;
                                }
                            } else if (uy >= -140.0f && uy <= 140.0f && (ux <= -490.0f || (ux >= -65.0f && ux <= 45.0f))) {
                                g_dt_rstick_dir = (ux <= -490.0f) ? -1 : 1;
                                g_dt_rstick_rem = 1;
                                g_dt_rstick_next = now;
                            }
                        } else if (grp == 2 && framepace_screen_active_190(33)) {
                            if (dt_native_comp_detail_open()) {
                                if (uy >= -190.0f && uy <= 160.0f && (ux <= -430.0f || ux >= 430.0f)) {
                                    ui_queue_step(ux < 0.0f ? TB_LEFT : TB_RIGHT, 0);
                                }
                            } else if (uy >= -190.0f && uy <= 155.0f && (ux <= -540.0f || ux >= 540.0f)) {
                                // Compendium grid < > arrows: native full-page scroll
                                dt_native_comp_page_step(ux < 0.0f ? -1 : 1);
                            }
                        } else if (grp == 2 && framepace_screen_active_190(32)) {
                            if (dt_native_album_detail_open()) {
                                if (uy >= -160.0f && uy <= 160.0f && (ux <= -430.0f || ux >= 430.0f)) {
                                    // Album detail left/right < > photo arrows
                                    ui_queue_step(ux < 0.0f ? TB_LEFT : TB_RIGHT, 0);
                                }
                            } else if (uy >= -190.0f && uy <= 155.0f && (ux <= -540.0f || ux >= 540.0f)) {
                                // Album grid < > arrows: native full-page scroll
                                dt_native_album_page_step(ux < 0.0f ? -1 : 1);
                            }
                        }
                    }
                } else {
                    dt_native_eui_cancel();
                    if (ui_touch_mode == 3 && fabsf(dx) > 70.0f && fabsf(dx) > fabsf(dy) * 1.3f) {
                        bool in_shop = framepace_screen_active_190(19) || framepace_screen_active_190(20) ||
                                       framepace_screen_active_190(21) || framepace_screen_active_190(23);
                        if (in_shop && !dt_native_msg74_has_choices()) {
                            g_dt_rstick_dir = (dx < 0.0f) ? 1 : -1;
                            g_dt_rstick_rem = 1;
                            g_dt_rstick_next = now;
                        }
                    } else if (ui_touch_mode == 2 && fabsf(dx) > 70.0f && fabsf(dx) > fabsf(dy) * 1.3f) {
                        float sux, suy;
                        dt_screen_to_ui(fingers[f].sx, fingers[f].sy, &sux, &suy);
                        bool inv_ok = widescreen_is_inventory_tab() && sux <= 60.0f;
                        if (framepace_screen_active_190(33)) {
                            if (dt_native_comp_detail_open()) {
                                ui_queue_step(dx < 0.0f ? TB_RIGHT : TB_LEFT, 0);
                            }
                        } else if (framepace_screen_active_190(32)) {
                            if (dt_native_album_detail_open()) {
                                ui_queue_step(dx < 0.0f ? TB_RIGHT : TB_LEFT, 0);
                            }
                        } else {
                        bool other_ok = !widescreen_is_inventory_tab() && (hub_live_tab_190(1) == 0);
                        if (inv_ok || other_ok) {
                            g_dt_rstick_dir = (dx < 0.0f) ? 1 : -1;
                            g_dt_rstick_rem = 1;
                            g_dt_rstick_next = now;
                            if (inv_ok) {
                                g_dt_cat_idx += g_dt_rstick_dir;
                                if (g_dt_cat_idx < 0) g_dt_cat_idx = 0;
                                if (g_dt_cat_idx > 6) g_dt_cat_idx = 6;
                            }
                        }
                        }
                    }
                }
                ui_dragged = false;
            } else if (fingers[f].ctl >= 0 && fingers[f].ctl < 16 && now - fingers[f].t0 < PULSE_MS) {
                pulse_until[fingers[f].ctl] = fingers[f].t0 + PULSE_MS;
            }
        }
        if (map_touch_on && e->type == SDL_EVENT_FINGER_UP) {
            uint64_t now = SDL_GetTicks();
            float dx = x - fingers[f].sx, dy = y - fingers[f].sy;
            float hy = ui_header_y();
            if (fingers[f].ctl == C_MAP_PAN) {
                if (map_two_active) {
                    map_two_active = false;
        cam_pinch_active = false;
        cam_zoom_in_until = cam_zoom_out_until = 0;
                    map_pinch_delta = 0;
                    g_touch_ry = 0;
                } else if (fingers[f].sy < hy) {
                    if (!hub_header_visible() || hub_is_modal_locked()) {
                        // Do not pulse L/R on header strip when unified header is active or modal-locked
                    }
                    if (!hub_header_visible() && fabsf(dx) > 45.0f && fabsf(dx) > fabsf(dy) * 1.4f) {
                        pulse_until[dx > 0 ? TB_L : TB_R] = now + PULSE_MS;
                    } else if (!hub_header_visible() && now - fingers[f].t0 < 450 && dx * dx + dy * dy < 15.0f * 15.0f &&
                               x > disp_w * 0.16f && x < disp_w * 0.84f) {
                        pulse_until[x < disp_w * 0.5f ? TB_L : TB_R] = now + PULSE_MS;
                    }
                } else if (now - fingers[f].t0 < 420 && dx * dx + dy * dy < 28.0f * 28.0f) {
                    float mux, muy; dt_screen_to_ui(x, y, &mux, &muy);
                    bool mhit = dt_native_had_down_hit();
                    bool pop62 = framepace_screen_active_190(62);
                    bool cur68 = framepace_screen_active_190(68);
                    dt_native_eui_input(mux, muy, false, false, true); /* map_up_native_eui */
                    if (!mhit && !pop62) {
                        if (cur68 && mux >= -170.0f && mux <= 170.0f && muy >= -295.0f && muy <= -215.0f) {
                            // Sheikah Sensor "X OFF" row
                            pulse_until[TB_X] = now + PULSE_MS;
                        } else if (!cur68 && !framepace_screen_active_190(34) && dt_native_map_cursor_free()) {
                            // Direct-touch map tap: jump straight to tapped icon (select) or tapped terrain (stamp/pin)
                            dt_native_map_request_tap(mux, muy);
                        } else if (!cur68 || muy > -75.0f) {
                            pulse_until[TB_A] = now + PULSE_MS;
                        }
                    }
                    map_popup_open = false;
                    map_inertia_until = 0, map_snap_until = 0;
                    map_pan_vx = map_pan_vy = 0;
                } else if (!map_popup_open && hypotf(map_pan_vx, map_pan_vy) > 0.25f) {
                    const UiHudConfig *hc = config_ui_hud();
                    map_inertia_until = now + (uint64_t)(hc->map_inertia_ms > 0 ? hc->map_inertia_ms : 0);
                    map_snap_until = now + 620;
                } else {
                    map_pan_vx = map_pan_vy = 0;
                    g_touch_lx = g_touch_ly = 0;
                    if (!map_popup_open && !framepace_screen_active_190(34) && dt_native_map_cursor_free())
                        map_snap_until = now + 450;
                }
                map_pan_dx = map_pan_dy = 0;
            } else {
                if (fingers[f].ctl == TB_B && map_popup_open) map_popup_open = false;
                if (fingers[f].ctl >= 0 && fingers[f].ctl < 16 && now - fingers[f].t0 < PULSE_MS)
                    pulse_until[fingers[f].ctl] = fingers[f].t0 + PULSE_MS;
            }
        }
        if (e->type == SDL_EVENT_FINGER_UP && fingers[f].minimap_cand) {
            uint64_t now = SDL_GetTicks();
            float dx = x - fingers[f].sx, dy = y - fingers[f].sy;
            if (now - fingers[f].t0 < 220 && dx * dx + dy * dy < 15.0f * 15.0f) {
                dt_native_set_slate_target(1); pulse_until[TB_MINUS] = now + PULSE_MS;
            }
        }
        if (!editing && !scope_touch_on && !ui_touch_mode && !map_touch_on && icons_on &&
            e->type == SDL_EVENT_FINGER_UP && fingers[f].ctl == C_RSTICK) {
            uint64_t now = SDL_GetTicks();
            float dx = x - fingers[f].sx, dy = y - fingers[f].sy;
            if (now - fingers[f].t0 < 220 && dx * dx + dy * dy < 18.0f * 18.0f &&
                fingers[f].sx >= disp_w * 0.45f && fingers[f].sx <= disp_w * 0.82f &&
                fingers[f].sy >= disp_h * 0.62f && fingers[f].sy <= disp_h * 0.86f) {
                pulse_until[TB_A] = now + PULSE_MS;
            }
        }
        hold_release(f, e->type == SDL_EVENT_FINGER_CANCELED);
        if ((fingers[f].ctl == C_STICK || fingers[f].ctl == C_RSTICK) && !editing) stick_release(fingers[f].ctl == C_RSTICK);
        if (fingers[f].ctl == C_VOICE)
            voice_action = e->type == SDL_EVENT_FINGER_UP && voice_button_hit(x, y) ? 0 : -1;
        if (icon_release(f, e->type == SDL_EVENT_FINGER_CANCELED)) act = C_MENU;
        fingers[f] = fingers[--nfingers];
    }
    recompute();
    pthread_mutex_unlock(&t_lock);
    if (voice_action != 2) coop_voice_touch_input(voice_action);
    if (act == C_MENU) { release_all(); menu_test_open(); }
    else if (act >= C_DONE) edit_end(act);
    return true;
}

// One persistent atlas in the menu's ImGui context (the context survives game reboots).
// Transparent frame holes let the existing fill and opacity settings show through.
static ImTextureID touch_skin;
static void load_touch_skin(void) {
    static bool attempted;
    if (attempted) return;
    attempted = true;
    char path[1100];
    FILE *chk = fopen("skins/sheikah-touch-atlas.png", "rb");
    if (chk) {
        fclose(chk);
        snprintf(path, sizeof path, "skins/sheikah-touch-atlas.png");
    } else if (!rt_resource("sheikah-touch-atlas.png", "assets/artwork/sheikah-touch-atlas-v1.png", path, sizeof path)) {
        return;
    }
    SDL_Surface *source = SDL_LoadPNG(path);
    SDL_Surface *rgba = source ? SDL_ConvertSurface(source, SDL_PIXELFORMAT_RGBA32) : NULL;
    if (source) SDL_DestroySurface(source);
    if (!rgba) return;
    std::vector<uint8_t> pixels((size_t)rgba->w * rgba->h * 4);
    for (int y = 0; y < rgba->h; y++)
        memcpy(pixels.data() + (size_t)y * rgba->w * 4,
               (const uint8_t *)rgba->pixels + (size_t)y * rgba->pitch, (size_t)rgba->w * 4);
    touch_skin = (ImTextureID)vk_imgui_texture_rgba(pixels.data(), rgba->w, rgba->h);
    if (touch_skin) fprintf(stderr, "[touch] Sheikah skin loaded (%dx%d)\n", rgba->w, rgba->h);
    SDL_DestroySurface(rgba);
}

// ---- the icon layout's pictures. The actions' (jump, sprint, crouch, whistle, inventory): one strip of five 256-pixel
// squares (assets/artwork/touch-actions-v1.png, from design/touch-controls-concept's atlas)
enum { ACT_JUMP, ACT_SPRINT, ACT_CROUCH, ACT_WHISTLE, ACT_BAG, ACT_N };
static ImTextureID act_tex;
static ImTextureID texture_from_png(const char *name, const char *dev_rel) {
    char path[1100], skin_path[1100];
    snprintf(skin_path, sizeof skin_path, "skins/%s", name);
    FILE *chk = fopen(skin_path, "rb");
    if (chk) {
        fclose(chk);
        snprintf(path, sizeof path, "%s", skin_path);
    } else if (!rt_resource(name, dev_rel, path, sizeof path)) {
        return 0;
    }
    SDL_Surface *source = SDL_LoadPNG(path);
    SDL_Surface *rgba = source ? SDL_ConvertSurface(source, SDL_PIXELFORMAT_RGBA32) : NULL;
    if (source) SDL_DestroySurface(source);
    if (!rgba) return 0;
    std::vector<uint8_t> pixels((size_t)rgba->w * rgba->h * 4);
    for (int y = 0; y < rgba->h; y++)
        memcpy(pixels.data() + (size_t)y * rgba->w * 4, (const uint8_t *)rgba->pixels + (size_t)y * rgba->pitch, (size_t)rgba->w * 4);
    ImTextureID t = (ImTextureID)vk_imgui_texture_rgba(pixels.data(), rgba->w, rgba->h);
    SDL_DestroySurface(rgba);
    return t;
}

// The game's own item icons (UI/StockItem/<item>.sbitemico in its RomFS: a Yaz0-compressed BNTX of one RGBA8 texture,
// 144x144, in the GPU's block-linear layout), read from the player's game files - never shipped
enum { GI_SWORD, GI_BOW, GI_SHIELD, GI_SLATE, GI_BOMB, GI_N };
static const char *const gi_item[GI_N] = {"Weapon_Sword_070", "Weapon_Bow_036", "Weapon_Shield_030", "Obj_DRStone_Get",
                                          "Obj_RemoteBombBall"};
static ImTextureID gi_tex[GI_N];

static std::vector<uint8_t> yaz0(const uint8_t *s, size_t n) {
    std::vector<uint8_t> out;
    if (n < 16 || memcmp(s, "Yaz0", 4)) return out;
    size_t size = (size_t)s[4] << 24 | (size_t)s[5] << 16 | (size_t)s[6] << 8 | s[7], i = 16;
    if (size > (64u << 20)) return out;
    out.resize(size);
    size_t o = 0;
    while (o < size && i < n) {
        uint8_t code = s[i++];
        for (int b = 0; b < 8 && o < size && i < n; b++, code <<= 1) {
            if (code & 0x80) { out[o++] = s[i++]; continue; }
            if (i + 1 >= n) break;
            size_t b1 = s[i++], b2 = s[i++], dist = ((b1 & 0xF) << 8 | b2) + 1, len = b1 >> 4;
            if (!len) { if (i >= n) break; len = (size_t)s[i++] + 0x12; } else len += 2;
            if (dist > o) { out.clear(); return out; }
            for (; len-- && o < size; o++) out[o] = out[o - dist];
        }
    }
    if (o < size) out.clear();
    return out;
}

// A BNTX's first texture as RGBA (its RGBA8 formats only)
static bool bntx_rgba(const std::vector<uint8_t> &f, std::vector<uint8_t> &px, uint32_t *w, uint32_t *h) {
    size_t base = 0;
    while (base + 8 <= f.size() && memcmp(&f[base], "BNTX\0\0\0\0", 8)) base++;
    auto u32 = [&](size_t o) { uint32_t v = 0; if (base + o + 4 <= f.size()) memcpy(&v, &f[base + o], 4); return v; };
    auto u64 = [&](size_t o) { uint64_t v = 0; if (base + o + 8 <= f.size()) memcpy(&v, &f[base + o], 8); return v; };
    if (base + 0x30 > f.size()) return false;
    uint64_t ti = u64(u64(0x28));
    if (!ti || base + ti + 0x78 > f.size() || memcmp(&f[base + ti], "BRTI", 4)) return false;
    uint32_t fmt = u32(ti + 0x1C), bh = u32(ti + 0x34);
    *w = u32(ti + 0x24), *h = u32(ti + 0x28);
    uint64_t data = u64(u64(ti + 0x70));
    if ((fmt >> 8) != 0x0B || !*w || !*h || *w > 1024 || *h > 1024 || bh > 5) return false;  // (R8G8B8A8)
    uint32_t pitch = *w * 4, wg = (pitch + 63) / 64;
    px.assign((size_t)pitch * *h, 0);
    for (uint32_t y = 0; y < *h; y++)
        for (uint32_t x = 0; x < pitch; x++) {  // (x in bytes: the GOB layout, as tools/export_watch_map.py)
            uint32_t gy = y >> 3;
            uint64_t a = ((uint64_t)(gy >> bh) * wg + (x >> 6)) * (512u << bh) + (gy & ((1u << bh) - 1)) * 512 +
                         ((x & 63) >> 5) * 256 + ((y & 7) >> 1) * 64 + (((x & 63) >> 4) & 1) * 32 + (y & 1) * 16 + (x & 15);
            if (base + data + a >= f.size()) return false;
            px[(size_t)y * pitch + x] = f[base + data + a];
        }
    return true;
}

static int read_item_icon(const char *item, std::vector<uint8_t> &px, uint32_t *w, uint32_t *h) {
    char path[128];
    snprintf(path, sizeof path, "UI/StockItem/%s.sbitemico", item);
    size_t n = 0;
    int why = 0;
    uint8_t *raw = fs_romfs_read_ex(path, &n, &why);
    if (!raw) return why == FS_ROMFS_ABSENT ? ICON_ABSENT : ICON_RETRY;
    std::vector<uint8_t> f = yaz0(raw, n);
    free(raw);
    return bntx_rgba(f, px, w, h) ? ICON_OK : ICON_ABSENT;
}
static ImTextureID decode_item_icon(const char *item) {  // (a fixed icon, kept: 0 - not there, not decoded)
    std::vector<uint8_t> px;
    uint32_t w, h;
    return read_item_icon(item, px, &w, &h) == ICON_OK ? (ImTextureID)vk_imgui_texture_rgba(px.data(), (int)w, (int)h) : 0;
}

// The equipped weapon, bow, shield and rune (hle/pouch.c), by actor name: their icons through icon_cache.h - at most
// ICON_CACHE_MAX names and ICON_BYTES of images, the least recently drawn replaced first (a DLC item or one not read:
// the fixed icon stays). Tests: LARECOMP_ICON_CAP=<n> fewer entries, LARECOMP_ICON_STATS=1 the counts every 600 frames,
// LARECOMP_ICON_CYCLE=<frames>:<item>,<item>,... the weapon shown as each item in turn.
enum { ICON_BYTES = 8 << 20 };  // (144 pixels square: ~81 KB each)
extern "C" bool pouch_equipped(char out[4][64]);
static char equipped[4][64];
static IconCache icons;
static struct { uint64_t reads, decoded, uploads, upload_failed; } icon_io;
static IconLoad load_item_icon(void *, const char *item) {
    IconLoad r = {ICON_RETRY, 0, 0};
    std::vector<uint8_t> px;
    uint32_t w = 0, h = 0;
    icon_io.reads++;
    r.result = read_item_icon(item, px, &w, &h);
    if (r.result != ICON_OK) return r;
    icon_io.decoded++;
    r.tex = vk_imgui_texture_rgba_dyn(px.data(), (int)w, (int)h);
    if (!r.tex) { icon_io.upload_failed++; r.result = ICON_RETRY; return r; }
    icon_io.uploads++;
    r.bytes = (uint64_t)w * h * 4;
    return r;
}
static void drop_item_icon(void *, uint64_t tex) { vk_imgui_texture_drop(tex); }
static ImTextureID item_icon(const char *item) {
    static bool init;
    if (!init) {
        init = true;
        const char *e = getenv("LARECOMP_ICON_CAP");
        icons.cap = e && atoi(e) > 0 ? atoi(e) : ICON_CACHE_MAX;
        icons.max_bytes = ICON_BYTES;
    }
    uint64_t frame = (uint64_t)ImGui::GetFrameCount();
    static uint64_t gen_frame = ~0ull;
    static uint32_t gen;
    if (frame != gen_frame) gen_frame = frame, gen = fs_romfs_generation();
    return (ImTextureID)icon_cache_get(&icons, item, frame, SDL_GetTicks(), gen, load_item_icon, drop_item_icon, NULL);
}
static void item_icons_frame(void) {
    vk_imgui_textures_collect();
    static int stats = -1, cycle_frames;
    static std::vector<std::string> cycle;
    if (stats < 0) {
        stats = getenv("LARECOMP_ICON_STATS") != NULL;
        const char *c = getenv("LARECOMP_ICON_CYCLE");
        if (c && atoi(c) > 0 && strchr(c, ':')) {
            cycle_frames = atoi(c);
            for (const char *p = strchr(c, ':') + 1; *p;) {
                const char *q = strchr(p, ',');
                size_t len = q ? (size_t)(q - p) : strlen(p);
                if (len && len < 64) cycle.emplace_back(p, len);
                p += len + (q ? 1 : 0);
            }
            fprintf(stderr, "[touch] icon test: the weapon cycles through %zu items, %d frames each\n", cycle.size(), cycle_frames);
        }
    }
    uint64_t f = (uint64_t)ImGui::GetFrameCount();
    if (!cycle.empty()) snprintf(equipped[0], sizeof equipped[0], "%s", cycle[(f / cycle_frames) % cycle.size()].c_str());
    if (stats && f % 600 == 0) {
        uint32_t live, dying;
        uint64_t live_b, dying_b;
        vk_imgui_textures_stats(&live, &live_b, &dying, &dying_b);
        const IconStats &s = icons.st;
        fprintf(stderr, "[touch] icons f%llu: entries %d/%d (%llu KB) asks %llu hits %llu misses %llu loads %llu (ok %llu absent "
                "%llu retry %llu) evicted %llu no_slot %llu invalidated %llu | reads %llu decoded %llu uploads %llu failed %llu "
                "| images live %u (%llu KB) dropped-pending %u (%llu KB)\n",
                (unsigned long long)f, icons.n, icons.cap, (unsigned long long)(icons.bytes >> 10),
                (unsigned long long)s.asks, (unsigned long long)s.hits, (unsigned long long)s.misses,
                (unsigned long long)s.loads, (unsigned long long)s.ok, (unsigned long long)s.absent,
                (unsigned long long)s.retry, (unsigned long long)s.evicted, (unsigned long long)s.no_slot,
                (unsigned long long)s.invalidated, (unsigned long long)icon_io.reads, (unsigned long long)icon_io.decoded,
                (unsigned long long)icon_io.uploads, (unsigned long long)icon_io.upload_failed, live,
                (unsigned long long)(live_b >> 10), dying, (unsigned long long)(dying_b >> 10));
    }
}
static void poll_equipped(void) {  // twice a second
    static uint64_t last;
    uint64_t now = SDL_GetTicks();
    if (now - last < 500) return;
    last = now;
    char e[4][64] = {};
    if (!pouch_equipped(e) || !memcmp(e, equipped, sizeof e)) return;
    memcpy(equipped, e, sizeof equipped);
    fprintf(stderr, "[touch] equipped: %s, %s, %s, %s\n", e[0][0] ? e[0] : "-", e[1][0] ? e[1] : "-", e[2][0] ? e[2] : "-",
            e[3][0] ? e[3] : "-");
}

static void load_icon_art(void) {
    static bool act_tried;
    if (!act_tried) {
        act_tried = true;
        act_tex = texture_from_png("touch-actions.png", "assets/artwork/touch-actions-v1.png");
    }
    // (the game's: once its RomFS is open - a few tries, a second apart)
    static int tries;
    static uint64_t last_ms;
    uint64_t now = SDL_GetTicks();
    if (tries >= 5 || now - last_ms < 1000) return;
    bool missing = false;
    for (int i = 0; i < GI_N; i++) missing |= !gi_tex[i];
    if (!missing) return;
    last_ms = now;
    if (!fs_romfs_generation()) return;  // (not open yet: not a try)
    tries++;
    for (int i = 0; i < GI_N; i++) {
        if (gi_tex[i]) continue;
        gi_tex[i] = decode_item_icon(gi_item[i]);
        fprintf(stderr, "[touch] icon %s: %s\n", gi_item[i], gi_tex[i] ? "loaded" : "not there yet");
    }
}

enum { SKIN_BUTTON, SKIN_SHOULDER, SKIN_STICK, SKIN_KNOB };
static bool skin_image(ImDrawList *dl, int sprite, ImVec2 a, ImVec2 b, ImU32 tint) {
    if (!touch_skin) return false;
    // Pixel bounds of the four independent drawings in the original 1254-square atlas.
    static const float bounds[4][4] = {{24, 26, 602, 562}, {633, 185, 1247, 412},
                                      {22, 617, 606, 1187}, {706, 677, 1175, 1138}};
    const float *uv = bounds[sprite];
    dl->AddImage(touch_skin, a, b, ImVec2(uv[0] / 1254, uv[1] / 1254),
                 ImVec2(uv[2] / 1254, uv[3] / 1254), tint);
    return true;
}

static void sheikah_eye(ImDrawList *dl, ImVec2 p, float r, ImU32 color) {
    float w = r * 0.55f, h = r * 0.22f, stroke = fmaxf(1, r * 0.06f);
    dl->PathLineTo(ImVec2(p.x - w, p.y));
    dl->PathBezierCubicCurveTo(ImVec2(p.x - w * 0.35f, p.y - h * 1.8f),
                              ImVec2(p.x + w * 0.35f, p.y - h * 1.8f), ImVec2(p.x + w, p.y));
    dl->PathBezierCubicCurveTo(ImVec2(p.x + w * 0.35f, p.y + h * 1.8f),
                              ImVec2(p.x - w * 0.35f, p.y + h * 1.8f), ImVec2(p.x - w, p.y));
    dl->PathStroke(color, ImDrawFlags_Closed, stroke);
    dl->AddCircle(p, r * 0.15f, color, 16, stroke);
    for (int i = -1; i <= 1; i++) {
        float x = p.x + i * r * 0.28f, y = p.y - r * 0.38f;
        dl->AddTriangleFilled(ImVec2(x - r * 0.08f, y), ImVec2(x + r * 0.08f, y),
                              ImVec2(x, y - r * 0.18f), color);
    }
    dl->AddTriangleFilled(ImVec2(p.x - r * 0.09f, p.y + h), ImVec2(p.x + r * 0.09f, p.y + h),
                          ImVec2(p.x, p.y + r * 0.66f), color);
}

// Two curved arrows around a control (the weapon and shield pickers): a swap
static void swap_arrows(ImDrawList *dl, ImVec2 p, float r, ImU32 col) {
    float t = fmaxf(1.5f, r * 0.09f), rr = r * 0.86f;
    for (int i = 0; i < 2; i++) {
        float a0 = i ? 0.35f : 3.49f, a1 = a0 + 1.6f;  // (radians: one upper right, one lower left)
        dl->PathArcTo(p, rr, a0, a1, 16);
        dl->PathStroke(col, 0, t);
        float ex = p.x + cosf(a1) * rr, ey = p.y + sinf(a1) * rr, tx = -sinf(a1), ty = cosf(a1), h = r * 0.2f;
        dl->AddTriangleFilled(ImVec2(ex + tx * h, ey + ty * h), ImVec2(ex + cosf(a1) * h * 0.6f, ey + sinf(a1) * h * 0.6f),
                              ImVec2(ex - cosf(a1) * h * 0.6f, ey - sinf(a1) * h * 0.6f), col);
    }
}

// The scope (R3): a spyglass
static void spyglass(ImDrawList *dl, ImVec2 p, float r, ImU32 col) {
    float t = fmaxf(1.5f, r * 0.1f);
    dl->AddCircle(ImVec2(p.x - r * 0.12f, p.y - r * 0.12f), r * 0.32f, col, 24, t);
    dl->AddLine(ImVec2(p.x + r * 0.12f, p.y + r * 0.12f), ImVec2(p.x + r * 0.45f, p.y + r * 0.45f), col, t * 1.6f);
}

// The map: a sheet folded in three
static void folded_map(ImDrawList *dl, ImVec2 p, float r, ImU32 col) {
    float t = fmaxf(1.5f, r * 0.08f), w = r * 0.17f, h = r * 0.34f, f = r * 0.11f;
    ImVec2 top[4], bottom[4];
    for (int i = 0; i < 4; i++) {
        float x = p.x + (2 * i - 3) * w, d = i & 1 ? f : -f;
        top[i] = ImVec2(x, p.y - h + d), bottom[i] = ImVec2(x, p.y + h + d);
        dl->AddLine(top[i], bottom[i], col, t);
        if (i) dl->AddLine(top[i - 1], top[i], col, t), dl->AddLine(bottom[i - 1], bottom[i], col, t);
    }
}

static void draw_ghost_vector_icon(ImDrawList *dl, ImFont *font, int k, ImVec2 c, float r, ImU32 col, ImU32 cyan, float st) {
    float x = c.x, y = c.y;
    switch (k) {
    case I_ATTACK: {  // Sword blade + crossguard
        float d = r * 0.42f;
        dl->AddLine(ImVec2(x - d, y + d), ImVec2(x + d, y - d), col, st);
        dl->AddLine(ImVec2(x - d * 0.65f, y + d * 0.15f), ImVec2(x - d * 0.15f, y + d * 0.65f), col, st);
        break;
    }
    case I_A: {  // Interact ring / dot
        dl->AddCircle(c, r * 0.34f, col, 24, st);
        dl->AddCircleFilled(c, fmaxf(1.8f, r * 0.09f), col, 12);
        break;
    }
    case I_JUMP: {  // Upward chevron / glider wing
        float w = r * 0.36f, h = r * 0.24f;
        dl->AddLine(ImVec2(x - w, y + h * 0.5f), ImVec2(x, y - h), col, st);
        dl->AddLine(ImVec2(x, y - h), ImVec2(x + w, y + h * 0.5f), col, st);
        dl->AddLine(ImVec2(x - w * 0.6f, y + h * 1.1f), ImVec2(x, y + h * 0.2f), col, st);
        dl->AddLine(ImVec2(x, y + h * 0.2f), ImVec2(x + w * 0.6f, y + h * 1.1f), col, st);
        break;
    }
    case I_SPRINT: {  // Double forward dash chevrons
        float w = r * 0.24f, h = r * 0.32f;
        for (int s = -1; s <= 1; s += 2) {
            float ox = s * r * 0.16f;
            dl->AddLine(ImVec2(x + ox - w * 0.5f, y - h), ImVec2(x + ox + w * 0.7f, y), col, st);
            dl->AddLine(ImVec2(x + ox + w * 0.7f, y), ImVec2(x + ox - w * 0.5f, y + h), col, st);
        }
        break;
    }
    case I_BLOCK: {  // Flat shield outline
        float w = r * 0.34f, h = r * 0.38f;
        ImVec2 pts[5] = {{x - w, y - h * 0.8f}, {x + w, y - h * 0.8f}, {x + w * 0.85f, y + h * 0.2f},
                         {x, y + h}, {x - w * 0.85f, y + h * 0.2f}};
        dl->AddPolyline(pts, 5, col, ImDrawFlags_Closed, st);
        break;
    }
    case I_BOW: {  // Bow arc + arrow
        float br = r * 0.42f;
        dl->PathArcTo(ImVec2(x - br * 0.35f, y), br, -1.1f, 1.1f, 16);
        dl->PathStroke(col, 0, st);
        dl->AddLine(ImVec2(x - br * 0.55f, y), ImVec2(x + br * 0.85f, y), col, st);
        dl->AddLine(ImVec2(x + br * 0.55f, y - br * 0.25f), ImVec2(x + br * 0.85f, y), col, st);
        dl->AddLine(ImVec2(x + br * 0.55f, y + br * 0.25f), ImVec2(x + br * 0.85f, y), col, st);
        break;
    }
    case I_POWER: {  // Sheikah diamond rune
        float d = r * 0.38f;
        ImVec2 pts[4] = {{x, y - d}, {x + d * 0.8f, y}, {x, y + d}, {x - d * 0.8f, y}};
        dl->AddPolyline(pts, 4, col, ImDrawFlags_Closed, st);
        dl->AddCircleFilled(c, fmaxf(1.8f, r * 0.10f), cyan, 12);
        break;
    }
    case I_R: {  // Throw arc + dot
        dl->PathArcTo(ImVec2(x, y + r * 0.25f), r * 0.42f, -2.5f, -0.6f, 12);
        dl->PathStroke(col, 0, st);
        dl->AddCircleFilled(ImVec2(x + r * 0.32f, y - r * 0.12f), fmaxf(2.0f, r * 0.10f), col, 12);
        break;
    }
    case I_INVENTORY: {  // Minimalist pouch/satchel bag outline
        float w = r * 0.34f, h = r * 0.30f;
        dl->AddRect(ImVec2(x - w, y - h * 0.55f), ImVec2(x + w, y + h * 1.05f), col, r * 0.14f, 0, st);
        dl->AddLine(ImVec2(x - w * 0.92f, y - h * 0.20f), ImVec2(x, y + h * 0.25f), col, st);
        dl->AddLine(ImVec2(x, y + h * 0.25f), ImVec2(x + w * 0.92f, y - h * 0.20f), col, st);
        dl->PathArcTo(ImVec2(x, y - h * 0.55f), w * 0.45f, -3.14159f, 0.0f, 12);
        dl->PathStroke(col, 0, st);
        break;
    }
    case I_SLATE: spyglass(dl, c, r, col); break;
    case I_MAP: folded_map(dl, c, r, col); break;
    case I_WEAPON: case I_SHIELD: case I_ARROWS: {
        if (k == I_WEAPON) {
            float d = r * 0.34f;
            dl->AddLine(ImVec2(x - d, y + d), ImVec2(x + d, y - d), col, st);
        } else if (k == I_SHIELD) {
            float w = r * 0.28f, h = r * 0.32f;
            ImVec2 pts[5] = {{x - w, y - h * 0.7f}, {x + w, y - h * 0.7f}, {x + w * 0.8f, y + h * 0.2f},
                             {x, y + h * 0.9f}, {x - w * 0.8f, y + h * 0.2f}};
            dl->AddPolyline(pts, 5, col, ImDrawFlags_Closed, st);
        } else {
            dl->AddLine(ImVec2(x - r * 0.35f, y + r * 0.35f), ImVec2(x + r * 0.35f, y - r * 0.35f), col, st);
        }
        swap_arrows(dl, c, r, cyan);
        break;
    }
    default: {
        static const char *const label[I_N] = {"", "Crouch", ">", "<", "Whistle", "Scope", "", "+", "Y", "L", "ZL", "ZR", "X", "B", "A", "R", "", "^", "v", "<", ">", "B", "<", "Cam", "Map"};
        float fs = r * 0.65f;
        ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0, label[k]);
        dl->AddText(font, fs, ImVec2(x - ts.x / 2, y - ts.y / 2), col, label[k]);
        break;
    }
    }
}

// (icon layout) its controls and the left stick; the right one only while a finger holds it
static void draw_icons(ImDrawList *dl, ImFont *font, float alpha, float op, ImU32 fill, ImU32 fill_on, ImU32 line, ImU32 text) {
    (void)fill;
    load_icon_art();
    poll_equipped();
    item_icons_frame();
    uint32_t pressed = 0;  // (the controls a finger is on)
    pthread_mutex_lock(&t_lock);
    for (int i = 0; i < nfingers; i++)
        if (fingers[i].ctl >= C_ICON && fingers[i].ctl < C_ICON + I_N) pressed |= 1u << (fingers[i].ctl - C_ICON);
    if (latched >> TB_ZL & 1) pressed |= 1u << I_BLOCK;  // (kept held by a tap)
    if (latched >> TB_B & 1) pressed |= 1u << I_SPRINT;
    pthread_mutex_unlock(&t_lock);
    const UiHudConfig *hc = config_ui_hud();
    ImU32 ivory = IM_COL32(hc->ivory_r, hc->ivory_g, hc->ivory_b, (int)(205 * alpha));
    ImU32 cyan = IM_COL32(hc->cyan_r, hc->cyan_g, hc->cyan_b, (int)(235 * op));
    int fill_a = (int)(fmaxf(0.0f, fminf(255.0f, (float)hc->right_fill_alpha)) * alpha);
    ImU32 ghost_fill = IM_COL32(10, 14, 16, fill_a);
    ImU32 cyan_fill = IM_COL32(hc->cyan_r, hc->cyan_g, hc->cyan_b, (int)(fmaxf(0.0f, fminf(255.0f, (float)hc->cyan_fill_alpha)) * op));
    float stroke = hc->stroke_width > 0.4f ? hc->stroke_width : 1.5f;
    bool riding = place2(I_A) != I_A;
    (void)riding;
    for (int k = 0; k < I_N; k++) {
        if (k == I_MOVE || !shown2(k)) continue;
        float x, y, r = radius2(k);
        pos_of2(k, &x, &y);
        ImVec2 c(x, y);
        bool is_on = (pressed >> k) & 1;

        // Circular Ghost icon buttons for Crouch & Whistle at bottom-left
        if (k == I_CROUCH || k == I_WHISTLE) {
            if (!hc->show_crouch_whistle_icons) {
                const char *pill = k == I_CROUCH ? "CROUCH" : "WHISTLE";
                float fs = fmaxf(12.0f, r * 0.56f);
                ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0, pill);
                ImVec2 tp(x - ts.x * 0.5f, y - ts.y * 0.5f);
                dl->AddText(font, fs, ImVec2(tp.x + 1.0f, tp.y + 1.0f), IM_COL32(0, 0, 0, (int)(110 * alpha)), pill);
                dl->AddText(font, fs, tp, is_on ? cyan : ivory, pill);
                continue;
            }
            float br = (hc->crouch_whistle_radius_u > 0.5f ? hc->crouch_whistle_radius_u : 3.2f) * (disp_h / 100.0f);
            ImU32 col = is_on ? cyan : ivory;
            dl->AddCircleFilled(c, br, is_on ? cyan_fill : ghost_fill, 32);
            dl->AddCircle(c, br, col, 32, stroke);
            if (k == I_CROUCH) {
                // Minimalist crouching-figure vector icon (head + bent torso + bent knee)
                dl->AddCircle(ImVec2(x + br * 0.08f, y - br * 0.34f), br * 0.16f, col, 16, stroke);
                dl->AddLine(ImVec2(x - br * 0.08f, y - br * 0.12f), ImVec2(x + br * 0.16f, y + br * 0.08f), col, stroke);
                dl->AddLine(ImVec2(x + br * 0.16f, y + br * 0.08f), ImVec2(x - br * 0.20f, y + br * 0.24f), col, stroke);
                dl->AddLine(ImVec2(x - br * 0.20f, y + br * 0.24f), ImVec2(x + br * 0.12f, y + br * 0.38f), col, stroke);
            } else {
                // Minimalist whistle vector icon (circular chamber + mouthpiece + sound arcs)
                dl->AddCircle(ImVec2(x - br * 0.10f, y + br * 0.12f), br * 0.22f, col, 20, stroke);
                dl->AddLine(ImVec2(x + br * 0.05f, y - br * 0.04f), ImVec2(x + br * 0.34f, y - br * 0.18f), col, stroke);
                dl->AddLine(ImVec2(x + br * 0.34f, y - br * 0.18f), ImVec2(x + br * 0.34f, y - br * 0.02f), col, stroke);
                dl->AddLine(ImVec2(x + br * 0.08f, y - br * 0.30f), ImVec2(x + br * 0.22f, y - br * 0.42f), col, stroke);
            }
            continue;
        }

        bool right_side = (x >= disp_w * 0.45f);
        if (is_on) dl->AddCircleFilled(c, r, cyan_fill, 40);
        else if (right_side) dl->AddCircleFilled(c, r, ghost_fill, 40);
        dl->AddCircle(c, r, is_on ? cyan : ivory, 40, stroke);

        if (k == I_MENU) { sheikah_eye(dl, c, r, is_on ? cyan : IM_COL32(66, 215, 245, (int)(195 * alpha))); continue; }
        if (k == I_CANCEL) {  // (a cross)
            float t = r * 0.34f;
            ImU32 red = IM_COL32(240, 90, 80, (int)(225 * alpha));
            dl->AddLine(ImVec2(x - t, y - t), ImVec2(x + t, y + t), red, stroke);
            dl->AddLine(ImVec2(x - t, y + t), ImVec2(x + t, y - t), red, stroke);
            continue;
        }
        if (k >= I_PUSH && k <= I_MRIGHT) {  // (Magnesis's d-pad: an arrow its way, the magnet's cyan)
            static const float dir[4][2] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
            float dx = dir[k - I_PUSH][0], dy = dir[k - I_PUSH][1], t = r * 0.42f;
            dl->AddTriangleFilled(ImVec2(x + dx * t, y + dy * t), ImVec2(x - dx * t * 0.6f - dy * t, y - dy * t * 0.6f + dx * t),
                                  ImVec2(x - dx * t * 0.6f + dy * t, y - dy * t * 0.6f - dx * t), cyan);
            continue;
        }
        draw_ghost_vector_icon(dl, font, k, c, r, is_on ? cyan : ivory, cyan, stroke);
    }
    ImU32 img = IM_COL32(239, 233, 213, (int)(220 * alpha));
    (void)line; (void)text;
    pthread_mutex_lock(&t_lock);
    bool fo = fan_open;
    int n = fan_n, sel = fan_sel, items[8];
    memcpy(items, fan_items, sizeof items);
    pthread_mutex_unlock(&t_lock);
    if (fo && n > 0) {  // a half ring of slices, each a rune's icon at its middle
        float cx, cy, ri, ro;
        fan_ring(&cx, &cy, &ri, &ro);
        float span = FAN_PI / n, gap = 0.03f;
        ImU32 rim = IM_COL32(255, 255, 255, (int)(150 * alpha)), shade = IM_COL32(20, 30, 33, (int)(170 * alpha));
        for (int i = 0; i < n; i++) {
            float a0 = -FAN_PI + i * span + gap, a1 = -FAN_PI + (i + 1) * span - gap;
            ImU32 col = i == sel ? fill_on : shade;
            const int seg = 12;
            for (int s = 0; s < seg; s++) {  // (quads: an annular sector isn't convex)
                float b0 = a0 + (a1 - a0) * s / seg, b1 = a0 + (a1 - a0) * (s + 1) / seg;
                dl->AddQuadFilled(ImVec2(cx + cosf(b0) * ri, cy + sinf(b0) * ri), ImVec2(cx + cosf(b0) * ro, cy + sinf(b0) * ro),
                                  ImVec2(cx + cosf(b1) * ro, cy + sinf(b1) * ro), ImVec2(cx + cosf(b1) * ri, cy + sinf(b1) * ri), col);
            }
            dl->PathArcTo(ImVec2(cx, cy), ro, a0, a1, seg);
            dl->PathArcTo(ImVec2(cx, cy), ri, a1, a0, seg);
            dl->PathStroke(items[i] == rune_now ? cyan : rim, ImDrawFlags_Closed, fmaxf(1.5f, ri * (items[i] == rune_now ? 0.05f : 0.025f)));
            float am = (a0 + a1) * 0.5f, rm = (ri + ro) * 0.5f, x = cx + cosf(am) * rm, y = cy + sinf(am) * rm;
            float b = fminf((ro - ri) * 0.36f, rm * span * 0.42f) * (i == sel ? 1.15f : 1.0f);
            if (ImTextureID it = item_icon(rune_item[items[i]]))
                dl->AddImage(it, ImVec2(x - b, y - b), ImVec2(x + b, y + b), ImVec2(0, 0), ImVec2(1, 1), img);
        }
    }
    (void)op;
}

extern "C" bool touch_controls_get_pad_fallback(void) { return pad_fallback_on; }
extern "C" void touch_controls_set_pad_fallback(bool on) { pad_fallback_on = on; }

// Drawn with the in-game overlay (ui/menu.mm menu_render), between ImGui's NewFrame and Render.
extern "C" void touch_controls_draw(ImVec2 display, ImFont *font) {
    const UiHudConfig *hc = config_ui_hud();
    disp_w = display.x, disp_h = display.y;
    last_draw_ms = SDL_GetTicks();
    mode_check();
    event_frame();
    pthread_mutex_lock(&t_lock);
    drag_frame();
    recompute();  // (the power held into the rune wheel, the taps' pulses ending)
    map_button_frame();
    // Stale g_dt_rstick_x (1.0f deadzone overwrite) removed; recompute() drives full +-32767 R-stick cleanly
    pthread_mutex_unlock(&t_lock);
    static float hud_fade_alpha = 0.0f;
    static uint64_t fade_prev_ms = 0;
    uint64_t now_draw = SDL_GetTicks();
    float dt_fade = fade_prev_ms ? fminf(0.1f, (float)(now_draw - fade_prev_ms) / 1000.0f) : (1.0f / 60.0f);
    fade_prev_ms = now_draw;
    if (!touch_controls_visible() || event_hidden) {
        hud_fade_alpha = 0.0f;
        return;
    }
    static int hud_settle_frames = 0;
    float fade_s = hc->fade_in_ms > 10 ? (float)hc->fade_in_ms / 1000.0f : 0.35f;
    if (icons_on && !editing) {
        if (hud_settle_frames < 2) {
            hud_settle_frames++;
            hud_fade_alpha = 0.0f;
        } else {
            hud_fade_alpha = fminf(1.0f, hud_fade_alpha + dt_fade / fade_s);
        }
    } else {
        hud_settle_frames = 0;
        hud_fade_alpha = editing ? 1.0f : 0.0f;
    }
    load_touch_skin();
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    Ctl c[32];
    int n = (scope_touch_on ? scope_layout(c) : map_touch_on ? map_layout(c) : ui_touch_mode ? ui_layout(c) : icons_on ? (editing ? edit_bar(c) : 0) : 0);
    uint64_t held = g_touch_buttons;
    float u = disp_h / 100.0f;
    float op = g_settings.touch_opacity > 0.05f ? g_settings.touch_opacity : 1.0f;
    uint64_t idle_ms = SDL_GetTicks() - last_touch_ms;
    uint64_t idle_thr = hc->idle_fade_ms > 0 ? (uint64_t)hc->idle_fade_ms : 2500;
    float idle_a = hc->idle_fade_alpha > 0.05f ? hc->idle_fade_alpha : 0.45f;
    float idle_fade = (!used || (!editing && !nfingers && idle_ms > idle_thr)) ? idle_a : 1.0f;
    float alpha = (editing ? 1.0f : idle_fade) * op * (icons_on ? hud_fade_alpha : 1.0f);
    float op_eff = op * (icons_on ? hud_fade_alpha : 1.0f);
    // Alpha values and idle fading are unchanged from the original touch controls.
    ImU32 fill = IM_COL32(20, 30, 33, (int)(40 * alpha)), fill_on = IM_COL32(45, 205, 235, (int)(120 * op));
    ImU32 line = IM_COL32(255, 255, 255, (int)(110 * alpha)), text = IM_COL32(240, 235, 219, (int)(200 * alpha));
    if (editing) {
        dl->AddRectFilled(ImVec2(0, 0), display, IM_COL32(0, 0, 0, 90));
        const char *tip = tr("Drag the controls to move them");
        float fs = 4.5f * u;
        ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0, tip);
        dl->AddText(font, fs, ImVec2(disp_w / 2 - ts.x / 2, 20 * u), IM_COL32(255, 255, 255, 230), tip);
    }
    { extern void framepace_log_active_screens_190(void); framepace_log_active_screens_190(); }
    {
        char tbuf[64];
        if (dt_cap_toast(tbuf, sizeof tbuf)) {
            float cfs = fmaxf(13.0f, 2.0f * u);
            ImVec2 ts = font->CalcTextSizeA(cfs, FLT_MAX, 0, tbuf);
            dl->AddRectFilled(ImVec2(1.5f * u, 12.2f * u), ImVec2(3.5f * u + ts.x, 13.6f * u + ts.y),
                              IM_COL32(12, 48, 30, 210), 0.9f * u);
            dl->AddText(font, cfs, ImVec2(2.5f * u, 12.9f * u), IM_COL32(110, 255, 165, 255), tbuf);
        }
    }
    {
        // CAP debug button permanently removed
        // Legacy small Buy X removed; unified top-right cross.png CLOSE handles Buy & Sell
        char sbuf[64];
        if (dt_screen_cap_toast(sbuf, sizeof sbuf)) {
            float tfs = fmaxf(14.0f, 2.0f * u);
            ImVec2 ts = font->CalcTextSizeA(tfs, FLT_MAX, 0, sbuf);
            dl->AddRectFilled(ImVec2(8.0f * u, 22.0f * u), ImVec2(10.0f * u + ts.x, 23.4f * u + ts.y),
                              IM_COL32(12, 54, 34, 225), 0.9f * u);
            dl->AddText(font, tfs, ImVec2(9.0f * u, 22.7f * u), IM_COL32(110, 255, 170, 255), sbuf);
        }
    }
    if (g_settings.touch_scheme == 1 && !pad_fallback_on && !editing &&
        !scope_touch_on && !map_touch_on && !ui_touch_mode && !custom_hud_active()) {
        return;
    }
    if (icons_on && !scope_touch_on && g_hub_tr_state == HUB_TR_IDLE) {
        if (editing && edit_icons) {
            custom_hud_edit_draw(dl, font, display);
            return;
        }
        if (custom_hud_active()) {
            custom_hud_draw(dl, font, display, alpha, op_eff);
        }
    }
    // Smooth Sheikah-navy cross-fade veil during Slate <-> System/Adventure Log switches (drawn UNDER border & header)
    if (g_hub_fade_start_ms) {
        uint64_t fnow = SDL_GetTicks();
        uint64_t elapsed = (fnow >= g_hub_fade_start_ms) ? (fnow - g_hub_fade_start_ms) : 0;
        if (!framepace_paused() || elapsed > 500) {
            g_hub_fade_start_ms = g_hub_fade_release_ms = 0;
        } else {
            if (!g_hub_fade_release_ms && (g_hub_tr_state == HUB_TR_IDLE || elapsed >= 220)) {
                g_hub_fade_release_ms = fnow;
            }
            float fa = 1.0f;
            if (!g_hub_fade_release_ms) {
                fa = fminf(1.0f, (float)elapsed / 42.0f);
            } else {
                uint64_t rel = (fnow >= g_hub_fade_release_ms) ? (fnow - g_hub_fade_release_ms) : 0;
                if (rel >= 135) {
                    fa = 0.0f;
                    g_hub_fade_start_ms = g_hub_fade_release_ms = 0;
                } else {
                    float t = (float)rel / 135.0f;
                    fa = (1.0f - t) * (1.0f - t);  // smooth ease-out
                }
            }
            if (fa > 0.01f) {
                float frx, fry, frw, frh, ffu;
                ui_vp_metrics(&frx, &fry, &frw, &frh, &ffu);
                dl->AddRectFilled(ImVec2(frx, fry), ImVec2(frx + frw, fry + frh),
                                  IM_COL32(7, 20, 32, (int)(238.0f * fa)));
            }
        }
    }
    // Universal authentic Sheikah brown frame anchored cleanly to viewport across Map, Album, Compendium, Runes, Adventure Log & System
    if (!framepace_is_movie_state() && framepace_paused() &&
        !widescreen_is_title_active() && !framepace_screen_active_190(4) &&
        (map_touch_on || (ui_touch_mode == 2 && g_hub_mode != HUB_MODE_BAG && !widescreen_is_inventory_tab()))) {
        float srx, sry, srw, srh, sfu;
        ui_vp_metrics(&srx, &sry, &srw, &srh, &sfu);
        custom_hud_draw_sheikah_frame(dl, srx, sry, srw, srh);
    }
    if (hub_header_visible()) {
        HubHeaderLayout hl;
        hub_compute_header_layout(font, &hl);
        const UiResponsiveBasis &b = hl.basis;
        bool modal_locked = hub_is_modal_locked();
        float tab_alpha = modal_locked ? 0.30f : 1.0f;

        constexpr float kHubShear = 0.18f;
        float sep_offset = fmaxf(5.0f, fminf(7.5f, 6.0f * b.fit_s));
        float glow_cap_h = fminf(18.0f * b.fit_s, b.header_h * 0.34f);

        // Unified subtle frosted top header across ALL 6 tabs (including Map)
        float hdr_top = b.vp_y;
        float hdr_solid_end = b.vp_y + b.header_h * 0.65f;
        float hdr_bot = b.vp_y + b.header_h;
        float vx0 = b.vp_x, vx1 = b.vp_x + b.vp_w;
        int top_a = (int)((map_touch_on ? 156.0f : 72.0f) * (modal_locked ? 0.65f : 1.0f));
        dl->AddRectFilled(ImVec2(vx0, hdr_top), ImVec2(vx1, hdr_solid_end), IM_COL32(6, 16, 24, top_a));
        dl->AddRectFilledMultiColor(ImVec2(vx0, hdr_solid_end), ImVec2(vx1, hdr_bot),
                                    IM_COL32(6, 16, 24, top_a), IM_COL32(6, 16, 24, top_a),
                                    IM_COL32(6, 16, 24, 0),     IM_COL32(6, 16, 24, 0));
        // Top-left decorative Sheikah Eye emblem removed

        for (int ti = 0; ti < HUB_TAB_COUNT; ti++) {
            float x0 = hl.tab_x0[ti], x1 = hl.tab_x1[ti];
            float tcx = 0.5f * (x0 + x1);
            float tcy = b.vp_y + b.header_h * 0.48f;
            bool act = (ti == g_hub_cur_tab);
            float tw = hl.text_w[ti], th = hl.text_h[ti];
            float tx = tcx - tw * 0.5f - (hl.use_botw ? hl.fs * kHubShear * 0.45f : 0.0f);
            float ty = tcy - th * 0.5f;

            if (act) {
                float u_hw = fmaxf(tw * 0.54f, 22.0f * b.fit_s);
                float uy_local = fminf(b.vp_y + b.header_h - 3.0f, ty + th + sep_offset);
                float gh = fminf(glow_cap_h, fmaxf(6.0f, uy_local - b.vp_y - 2.0f));
                custom_hud_draw_tab_underline_and_upglow(dl, tcx, u_hw, uy_local,
                                                         fmaxf(1.5f, fminf(2.5f, 2.0f * b.fit_s)), gh, tab_alpha);
            }

            ImU32 tcol = act ? IM_COL32(255, 255, 255, (int)(255.0f * tab_alpha))
                             : IM_COL32(218, 236, 246, (int)(128.0f * tab_alpha));
            if (hl.use_botw) {
                botw_font_draw_text(dl, ImVec2(tx, ty), hl.fs, tcol, kHubLabels[ti], false, NULL, hl.trk, kHubShear, act && !modal_locked);
            } else if (hl.hf) {
                if (act) {
                    dl->AddText(hl.hf, hl.fs, ImVec2(tx + 1.0f, ty + 1.5f), IM_COL32(0, 8, 16, (int)(175.0f * tab_alpha)), kHubLabels[ti]);
                }
                dl->AddText(hl.hf, hl.fs, ImVec2(tx, ty), tcol, kHubLabels[ti]);
            }
        }
    }
    if (!framepace_is_movie_state() &&
        ui_touch_mode == 2 && !map_touch_on &&
        g_hub_cur_tab == 5 && hub_live_group_190() == 1 && hub_live_tab_190(1) == 2 &&
        !framepace_screen_active_190(48) && !framepace_screen_active_190(49) &&
        !framepace_screen_active_190(50) && !framepace_screen_active_190(52) &&
        !framepace_screen_active_190(53) && !framepace_screen_active_190(55) &&
        !framepace_screen_active_190(56) && !framepace_screen_active_190(57) &&
        !framepace_screen_active_190(59) && !framepace_screen_active_190(60) &&
        !framepace_screen_active_190(61) && !framepace_screen_active_190(62) &&
        !framepace_screen_active_190(63) && !framepace_screen_active_190(74) &&
        !framepace_screen_active_190(76) &&
        g_hub_tr_state == HUB_TR_IDLE && g_hub_cur_tab == HUB_TAB_SYS &&
        native_pause_tab_settled()) {
        float rx, ry, rw, rh;
        widescreen_ui_rect(disp_w, disp_h, &rx, &ry, &rw, &rh);
        custom_hud_draw_system_controls(dl, rx, ry, rw, rh);
    }
    // Hub fade lifecycle handled directly above under Sheikah border & header
    if (ui_touch_mode == 2 && getenv("LARECOMP_DEBUG_HITBOX")) {
        DirectUiBox dbg[DIRECT_UI_MAX_BOXES];
        int nd = direct_touch_snapshot(dbg, DIRECT_UI_MAX_BOXES);
        for (int i = 0; i < nd; i++) {
            float sx0, sy0, sx1, sy1;
            dt_ui_to_screen(dbg[i].x0, dbg[i].y1, &sx0, &sy0);
            dt_ui_to_screen(dbg[i].x1, dbg[i].y0, &sx1, &sy1);
            ImU32 dc = dbg[i].kind == DT_KIND_INV_CUR ? IM_COL32(0, 255, 255, 190) :
                       dbg[i].kind == DT_KIND_CAT_ICON ? IM_COL32(255, 220, 0, 170) :
                       IM_COL32(60, 255, 120, 130);
            dl->AddRect(ImVec2(sx0, sy0), ImVec2(sx1, sy1), dc, 4.0f, 0, 2.0f);
        }
    }
    // Ghost pill & circular vector icon styling for scope_touch_on, map_touch_on, and ui_touch_mode
    if (scope_touch_on || map_touch_on || ui_touch_mode) {
        ImU32 m_ivory = IM_COL32(hc->ivory_r, hc->ivory_g, hc->ivory_b, (int)(195 * alpha));
        ImU32 m_cyan = IM_COL32(hc->cyan_r, hc->cyan_g, hc->cyan_b, (int)(235 * op));
        int fill_a = (int)(fmaxf(0.0f, fminf(255.0f, (float)hc->right_fill_alpha)) * alpha);
        ImU32 m_fill = IM_COL32(10, 14, 16, fill_a);
        ImU32 m_fill_on = IM_COL32(hc->cyan_r, hc->cyan_g, hc->cyan_b, (int)(fmaxf(0.0f, fminf(255.0f, (float)hc->cyan_fill_alpha)) * op));
        float st = hc->stroke_width > 0.4f ? hc->stroke_width : 1.5f;
        for (int i = 0; i < n; i++) {
            bool on = c[i].bit >= 0 && c[i].bit < 16 && (held >> c[i].bit & 1);
            if (!on && (c[i].bit == C_MAP3D_ZIN || c[i].bit == C_MAP3D_ZOUT)) {
                for (int fi = 0; fi < nfingers; fi++)
                    if (fingers[fi].ctl == c[i].bit) { on = true; break; }
            }
            ImU32 col = on ? m_cyan : m_ivory;
            if (!c[i].rect) {
                ImVec2 ctr(c[i].x, c[i].y);
                float r = c[i].r;
                int scope_kind = !strcmp(c[i].label, "PIN") ? 0 : !strcmp(c[i].label, "CAPTURE") ? 1 :
                                 !strcmp(c[i].label, "SELFIE") ? 2 : !strcmp(c[i].label, "ALBUM") ? 3 : -1;
                bool is_close = (scope_kind < 0) && strcmp(c[i].label, "SENSOR") && strcmp(c[i].label, "EDIT") && strcmp(c[i].label, "Z+") && strcmp(c[i].label, "Z-");
                if (is_close && custom_hud_draw_close_icon(dl, ctr.x, ctr.y, r, col, map_touch_on)) {
                    // Rendered borderless cyan cross.png + cross_glow.png directly (no circle stroke/fill)
                } else if (scope_kind >= 0 &&
                           custom_hud_draw_scope_button(dl, ctr.x, ctr.y, r, scope_kind, on, op)) {
                    // Rendered sumi-e Scope Pin, Camera Capture, Selfie, or Album button
                } else {
                    dl->AddCircleFilled(ctr, r, on ? m_fill_on : m_fill, 32);
                    dl->AddCircle(ctr, r, col, 32, st);
                    if (!strcmp(c[i].label, "Z+") || !strcmp(c[i].label, "Z-")) {
                        float arm = r * 0.38f;
                        float lw = fmaxf(2.0f, st * 1.25f);
                        dl->AddLine(ImVec2(ctr.x - arm, ctr.y), ImVec2(ctr.x + arm, ctr.y), col, lw);
                        if (!strcmp(c[i].label, "Z+"))
                            dl->AddLine(ImVec2(ctr.x, ctr.y - arm), ImVec2(ctr.x, ctr.y + arm), col, lw);
                    } else if (!strcmp(c[i].label, "SENSOR")) {
                        int sen_st = widescreen_get_map_sensor_state();
                        if (custom_hud_draw_map_sensor_icon(dl, ctr.x, ctr.y, r, sen_st, on, alpha, op)) {
                            continue;
                        }
                        bool is_lv2 = (sen_st == 3 || sen_st == 4);
                        bool is_on  = (sen_st == 2 || sen_st == 4);
                        ImU32 scol = on ? m_cyan :
                                     (is_on && is_lv2) ? IM_COL32(82, 244, 146, (int)(242 * op)) :
                                     is_on ? IM_COL32(72, 224, 255, (int)(242 * op)) :
                                     IM_COL32(175, 182, 178, (int)(155 * alpha));
                        if (!on && is_on) {
                            ImU32 glow_fill = is_lv2 ? IM_COL32(20, 74, 44, (int)(115 * alpha))
                                                     : IM_COL32(16, 58, 76, (int)(115 * alpha));
                            dl->AddCircleFilled(ctr, r, glow_fill, 32);
                            dl->AddCircle(ctr, r, scol, 32, st * 1.15f);
                        }
                        if (is_lv2) {
                            // Upgraded Sheikah Sensor+ (emerald): double diamond + bright core + twin radar arcs
                            dl->AddQuad(ImVec2(ctr.x, ctr.y - r * 0.32f), ImVec2(ctr.x + r * 0.32f, ctr.y + r * 0.06f),
                                        ImVec2(ctr.x, ctr.y + r * 0.40f), ImVec2(ctr.x - r * 0.32f, ctr.y + r * 0.06f), scol, st);
                            dl->AddCircleFilled(ImVec2(ctr.x, ctr.y + r * 0.06f), fmaxf(2.4f, r * 0.14f), scol, 16);
                            dl->PathArcTo(ImVec2(ctr.x, ctr.y + r * 0.06f), r * 0.50f, -2.35f, -0.79f, 12);
                            dl->PathStroke(scol, 0, st);
                            dl->PathArcTo(ImVec2(ctr.x, ctr.y + r * 0.06f), r * 0.72f, -2.25f, -0.89f, 12);
                            dl->PathStroke(scol, 0, st * 0.9f);
                        } else {
                            // Classic Sheikah Shrine Sensor (cyan): shrine diamond + dot + twin radar arcs
                            dl->AddQuad(ImVec2(ctr.x, ctr.y - r * 0.30f), ImVec2(ctr.x + r * 0.26f, ctr.y + r * 0.06f),
                                        ImVec2(ctr.x, ctr.y + r * 0.38f), ImVec2(ctr.x - r * 0.26f, ctr.y + r * 0.06f), scol, st);
                            dl->AddCircleFilled(ImVec2(ctr.x, ctr.y + r * 0.06f), fmaxf(2.0f, r * 0.10f), scol, 12);
                            dl->PathArcTo(ImVec2(ctr.x, ctr.y + r * 0.06f), r * 0.54f, -2.35f, -0.79f, 12);
                            dl->PathStroke(scol, 0, st);
                            dl->PathArcTo(ImVec2(ctr.x, ctr.y + r * 0.06f), r * 0.74f, -2.22f, -0.92f, 12);
                            dl->PathStroke(scol, 0, st * 0.85f);
                        }
                        if (!is_on) {
                            float sl = r * 0.52f;
                            dl->AddLine(ImVec2(ctr.x - sl, ctr.y + sl), ImVec2(ctr.x + sl, ctr.y - sl), scol, st * 1.15f);
                        }
                    } else if (!strcmp(c[i].label, "EDIT")) {
                        // Minimalist Ghost Edit Pins glyph (pin + pencil diagonal)
                        ImVec2 head(ctr.x - r * 0.14f, ctr.y - r * 0.14f);
                        dl->AddCircle(head, r * 0.20f, col, 16, st);
                        dl->AddTriangleFilled(ImVec2(ctr.x - r * 0.25f, ctr.y + r * 0.02f),
                                              ImVec2(ctr.x - r * 0.03f, ctr.y + r * 0.02f),
                                              ImVec2(ctr.x - r * 0.14f, ctr.y + r * 0.36f), col);
                        dl->AddLine(ImVec2(ctr.x + r * 0.12f, ctr.y + r * 0.32f),
                                    ImVec2(ctr.x + r * 0.38f, ctr.y - r * 0.22f), col, st * 1.15f);
                    } else if (!strcmp(c[i].label, "PIN")) {
                        // Minimalist map/scope Pin marker glyph
                        ImVec2 head(ctr.x, ctr.y - r * 0.14f);
                        dl->AddCircle(head, r * 0.26f, col, 18, st);
                        dl->AddCircleFilled(head, fmaxf(1.6f, r * 0.09f), col, 12);
                        dl->AddTriangleFilled(ImVec2(ctr.x - r * 0.15f, ctr.y + r * 0.06f),
                                              ImVec2(ctr.x + r * 0.15f, ctr.y + r * 0.06f),
                                              ImVec2(ctr.x, ctr.y + r * 0.48f), col);
                    } else {
                        float xr = r * 0.36f;
                        dl->AddLine(ImVec2(ctr.x - xr, ctr.y - xr), ImVec2(ctr.x + xr, ctr.y + xr), col, st);
                        dl->AddLine(ImVec2(ctr.x - xr, ctr.y + xr), ImVec2(ctr.x + xr, ctr.y - xr), col, st);
                    }
                }
            } else {
                bool use_botw = botw_font_ready();
                float fs = c[i].h * (use_botw ? 0.56f : 0.44f);
                float trk = use_botw ? fmaxf(0.4f, c[i].h * 0.018f) : 0.0f;
                constexpr float kPillShear = 0.16f;
                ImVec2 ts = use_botw ? botw_font_calc_size(fs, c[i].label, NULL, trk)
                                     : font->CalcTextSizeA(fs, FLT_MAX, 0, c[i].label);
                ImVec2 a(c[i].x - c[i].w / 2, c[i].y - c[i].h / 2), b(c[i].x + c[i].w / 2, c[i].y + c[i].h / 2);
                dl->AddRectFilled(a, b, on ? m_fill_on : m_fill, c[i].h * 0.45f);
                dl->AddRect(a, b, col, c[i].h * 0.45f, 0, st);
                float tx = c[i].x - ts.x * 0.5f - (use_botw ? fs * kPillShear * 0.45f : 0.0f);
                float ty = c[i].y - ts.y * 0.5f;
                if (use_botw) {
                    botw_font_draw_text(dl, ImVec2(tx, ty), fs, col, c[i].label, true, NULL, trk, kPillShear, true);
                } else {
                    dl->AddText(font, fs, ImVec2(tx, ty), col, c[i].label);
                }
            }
        }
        return;
    }
    for (int i = 0; i < n; i++) {
        bool bar = is_bar(c[i].bit);
        bool on = c[i].bit >= 0 && c[i].bit < 16 && (held >> c[i].bit & 1);
        float fs = (c[i].rect ? c[i].h * (bar ? 0.45f : 0.48f) : c[i].r * 0.9f);
        ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0, c[i].label);
        ImU32 f = bar ? IM_COL32(60, 90, 70, 230) : on ? fill_on : fill, l = bar ? IM_COL32(236, 194, 84, 255) : line;
        ImU32 tx = bar ? IM_COL32(255, 255, 255, 255) : text;
        if (c[i].rect) {
            ImVec2 a(c[i].x - c[i].w / 2, c[i].y - c[i].h / 2), b(c[i].x + c[i].w / 2, c[i].y + c[i].h / 2);
            dl->AddRectFilled(a, b, f, 1.5f * u);
            if (bar || !skin_image(dl, SKIN_SHOULDER, a, b, l))
                dl->AddRect(a, b, l, 1.5f * u, 0, 0.3f * u);
        } else {
            dl->AddCircleFilled(ImVec2(c[i].x, c[i].y), c[i].r, f, 32);
            ImVec2 a(c[i].x - c[i].r, c[i].y - c[i].r), b(c[i].x + c[i].r, c[i].y + c[i].r);
            if (!skin_image(dl, SKIN_BUTTON, a, b, l))
                dl->AddCircle(ImVec2(c[i].x, c[i].y), c[i].r, l, 32, 0.3f * u);
        }
        if (c[i].bit == C_MENU) {
            sheikah_eye(dl, ImVec2(c[i].x, c[i].y), c[i].r, IM_COL32(66, 215, 245, (int)(200 * alpha)));
        } else if (c[i].bit >= TB_LEFT && c[i].bit <= TB_DOWN) {  // d-pad: a triangle pointing its way
            static const float dir[4][2] = {{-1, 0}, {0, -1}, {1, 0}, {0, 1}};  // LEFT, UP, RIGHT, DOWN
            const float *d = dir[c[i].bit - TB_LEFT];
            float r = c[i].r * 0.5f, px = -d[1], py = d[0];
            ImVec2 tip(c[i].x + d[0] * r, c[i].y + d[1] * r);
            ImVec2 b1(c[i].x - d[0] * r * 0.6f + px * r * 0.8f, c[i].y - d[1] * r * 0.6f + py * r * 0.8f);
            ImVec2 b2(c[i].x - d[0] * r * 0.6f - px * r * 0.8f, c[i].y - d[1] * r * 0.6f - py * r * 0.8f);
            dl->AddTriangleFilled(tip, b1, b2, tx);
        } else {
            dl->AddText(font, fs, ImVec2(c[i].x - ts.x / 2, c[i].y - ts.y / 2), tx, c[i].label);
        }
    }
    // the sticks: where each started (or its resting place) and the knob - none for the drag camera, and only while a
    // finger holds them with "only while touched" (but always while editing the layout: they're dragged into place)
    if (scope_touch_on && !editing) {
        pthread_mutex_lock(&t_lock);
        bool s_on = stick[0].on;
        float scx = stick[0].cx, scy = stick[0].cy, skx = stick[0].kx, sky = stick[0].ky;
        pthread_mutex_unlock(&t_lock);
        custom_hud_draw_scope_joystick(dl, ImVec2(disp_w, disp_h), s_on, scx, scy, skx, sky, op);
    }
    for (int s = 0; s < 2 && !custom_hud_active() && !icons_on; s++) {
        if (s == 1 && drag_camera()) continue;
        pthread_mutex_lock(&t_lock);
        bool on = stick[s].on, running = s == 0 && autorun, lock = s == 0 && run_lock;
        if (g_settings.touch_sticks_hidden && !on && !editing && !running) { pthread_mutex_unlock(&t_lock); continue; }
        if (icons_on && s == 1 && !on) { pthread_mutex_unlock(&t_lock); continue; }  // (the icon layout's: only while held)
        float R = stick_r(s);
        float rx, ry;
        if (icons_on) pos_of2(I_MOVE, &rx, &ry);
        else pos_of(s ? K_RSTICK : K_STICK, &rx, &ry);
        float cx = on ? stick[s].cx : rx, cy = on ? stick[s].cy : ry, kx = on ? stick[s].kx : cx, ky = on ? stick[s].ky : cy;
        pthread_mutex_unlock(&t_lock);
        if (running && !on) ky = cy - R;
        if (s == 0 && g_settings.touch_auto_run && !editing && (on || running)) {  // (where letting go keeps Link running)
            float y = cy - R * (RUN_EDGE + 0.1f), t = R * 0.2f;
            ImU32 col = running || lock ? IM_COL32(66, 215, 245, (int)(235 * op)) : IM_COL32(255, 255, 255, (int)(90 * alpha));
            for (int i = 0; i < 2; i++)
                dl->AddLine(ImVec2(cx - t, y + t * (i + 0.6f)), ImVec2(cx, y + t * (i - 0.1f)), col, fmaxf(2, t * 0.2f)),
                dl->AddLine(ImVec2(cx, y + t * (i - 0.1f)), ImVec2(cx + t, y + t * (i + 0.6f)), col, fmaxf(2, t * 0.2f));
        }
        if (icons_on && s == 0) {
            // Floating left stick: completely transparent (0% dark fill), thin warm-ivory ring + center dot
            ImU32 s_ivory = IM_COL32(239, 233, 213, (int)(175 * alpha));
            ImU32 s_cyan = IM_COL32(66, 215, 245, (int)(225 * op));
            dl->AddCircle(ImVec2(cx, cy), R, s_ivory, 48, 1.5f);
            dl->AddCircleFilled(ImVec2(kx, ky), fmaxf(4.0f, R * 0.14f), on ? s_cyan : s_ivory, 24);
        } else {
            dl->AddCircleFilled(ImVec2(cx, cy), R, fill, 48);
            if (!skin_image(dl, SKIN_STICK, ImVec2(cx - R, cy - R), ImVec2(cx + R, cy + R), line))
                dl->AddCircle(ImVec2(cx, cy), R, line, 48, 0.3f * u);
            float kr = R * 0.45f;
            ImU32 knob = IM_COL32(255, 255, 255, (int)(on ? 120 * op : 70 * alpha));
            if (!skin_image(dl, SKIN_KNOB, ImVec2(kx - kr, ky - kr), ImVec2(kx + kr, ky + kr), knob))
                dl->AddCircleFilled(ImVec2(kx, ky), kr, on ? fill_on : IM_COL32(20, 30, 33, (int)(70 * alpha)), 32);
        }
    }
    int voice = editing ? 0 : coop_voice_touch_state();
    if (voice & VOICE_TOUCH_VISIBLE) {
        bool live = (voice & VOICE_TOUCH_LIVE) != 0;
        bool crossed = (voice & VOICE_TOUCH_OPEN) && !(voice & VOICE_TOUCH_ARMED);
        ImVec2 c = voice_button_center();
        float r = voice_button_radius();
        dl->AddCircleFilled(c, r, live ? fill_on : fill, 32);
        if (!skin_image(dl, SKIN_BUTTON, ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), line))
            dl->AddCircle(c, r, line, 32, 0.3f * u);
        ImU32 mic_color = live ? IM_COL32(140, 242, 255, (int)(255 * op)) : text;
        coop_voice_mic_icon(dl, c, r / 17, mic_color, crossed);
    }
    if (editing && edit_sel >= 0) {  // the control the bar's - / + resize: a gold ring
        ImU32 gold = IM_COL32(236, 194, 84, 255);
        float x, y, r = 0;
        if (icons_on) {
            pos_of2(edit_sel, &x, &y);
            r = edit_sel == I_MOVE ? stick_r(0) : radius2(edit_sel);
        } else if (edit_sel == K_STICK || edit_sel == K_RSTICK) {
            pos_of(edit_sel, &x, &y);
            r = stick_r(edit_sel == K_RSTICK);
        } else {
            for (int i = 0; i < n; i++)
                if (c[i].k == edit_sel) x = c[i].x, y = c[i].y, r = c[i].rect ? fmaxf(c[i].w, c[i].h) * 0.6f : c[i].r;
        }
        if (r > 0) dl->AddCircle(ImVec2(x, y), r * 1.12f, gold, 48, fmaxf(2, 0.5f * u));
    }
}
#endif
