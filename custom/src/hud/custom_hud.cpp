#ifdef __ANDROID__
#include "custom_hud.h"
#include "botw_font.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <vector>

extern "C" {
#include "config_hot.h"
#include "cloud_auth.h"
#include "cloud_sync.h"
#include "settings.h"
#include "touch_cam.h"
#include "platform.h"

extern uint64_t g_guest_lo;
extern int g_game_version;

uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);
uint64_t vk_imgui_texture_rgba_crisp(const void *rgba, int w, int h);
int nfp_reader_state(void);
int gdt_rune(uint32_t *owned);
bool gdt_set_rune(int rune);
void audio_ui_sfx_trigger(int kind, int slot);
bool pouch_equipped(char out[4][64]);
bool widescreen_minimap_at(float w, float h, float *x, float *y, float *r);
bool widescreen_talk(void);
float widescreen_fov_sens_scale(void);
uint8_t *fs_romfs_read(const char *path, size_t *size);
}

namespace {

// Switch button bits (matching runtime/hle/input.c)
enum {
    TB_A = 0, TB_B, TB_X, TB_Y, TB_LSTICK, TB_RSTICK, TB_L, TB_R,
    TB_ZL, TB_ZR, TB_PLUS, TB_MINUS, TB_LEFT, TB_UP, TB_RIGHT, TB_DOWN
};

// Atlas 1 & 2: 27 small 160x160 normalized sprites + thin-rim glows (6x6 grid in 1024x1024)
// Atlas 4 holds 512x512 high-res border_action & border_joystick + glows.
enum AssetId {
    AST_RING_SMALL = 0,
    AST_ACTION_SWORD,
    AST_ACTION_ABILITY,
    AST_ACTION_BOW,
    AST_ACTION_DASH,
    AST_ACTION_HORSE,
    AST_ACTION_SHIELD,
    AST_CROSS,
    AST_CROUCH,
    AST_JUMP,
    AST_RES_063,
    AST_SCOPE,
    AST_MENU_HELMET,
    AST_MENU_CLOTH,
    AST_MENU_WEAPON,
    AST_MENU_BAG,
    AST_MENU_SETTING,
    AST_SWITCH_BOW,
    AST_SWITCH_ARROW,
    AST_RUNE_0,
    AST_RUNE_1,
    AST_RUNE_2,
    AST_RUNE_3,
    AST_RUNE_4,
    AST_RUNE_5,
    AST_RUNE_6,
    AST_RUNE_7,
    AST_ACTION_THROW,
    AST_ACTION_SOOTHE,
    AST_ACTION_UNDERFOOT,
    AST_ACTION_PUSH,
    AST_ACTION_PULL,
    AST_ACTION_PIN,
    AST_ACTION_CAPTURE,
    AST_HORSE_DASH,
    AST_BIKE_GAS,
    AST_MAP_BTN,
    AST_BIKE_BRAKE,
    AST_BIKE_BTN,
    AST_ACTION_SELFIE,
    AST_COUNT
};

static const char *const kAssetStem[AST_COUNT] = {
    "ring_small",
    "action_sword",
    "action_ability",
    "action_bow",
    "action_dash",
    "action_horse",
    "action_shield",
    "cross",
    "crouch",
    "jump",
    "res_063_white",
    "scope",
    "menu_settings_helmet",
    "menu_settings_cloth",
    "menu_settings_weapon",
    "menu_settings_bag",
    "menu_settings_setting",
    "switch_bow",
    "switch_arrow",
    "rune_0_bomb",
    "rune_1_cube",
    "rune_2_magnesis",
    "rune_3_stasis",
    "rune_4_cryonis",
    "rune_5_camera",
    "rune_6_cycle",
    "rune_7_amiibo",
    "action_throw",
    "action_soothe",
    "action_underfoot",
    "action_push",
    "action_pull",
    "action_pin",
    "action_capture",
    "horse_dash",
    "bike_gas",
    "map_btn",
    "bike_brake",
    "bike_btn",
    "action_selfie",
};

// Atlas 3 (1024x1024): 18 pre-masked 160x160 enso cutout rings (rows 0..2, 6x3),
// plus 256x256 sumi-wash knob, 160x160 cross_glow_inner, and 512x48 sumi-e XP bar & glow.
enum CutoutId {
    CUT_SWORD = 0,
    CUT_BOW,
    CUT_SHIELD,
    CUT_ABILITY,
    CUT_JUMP,
    CUT_CROUCH,
    CUT_QUICK_WEAP,
    CUT_SWITCH_BOW,
    CUT_SWITCH_ARROW,
    CUT_CANCEL,
    CUT_RUNE_0,
    CUT_RUNE_1,
    CUT_RUNE_2,
    CUT_RUNE_3,
    CUT_RUNE_4,
    CUT_RUNE_5,
    CUT_RUNE_6,
    CUT_RUNE_7,
    CUT_KNOB,
    CUT_CROSS_GLOW_INNER,
    CUT_XP_BAR,
    CUT_XP_GLOW,
    CUT_THROW,
    CUT_SOOTHE,
    CUT_UNDERFOOT,
    CUT_PUSH,
    CUT_PULL,
    CUT_FAN_ARCH,
    CUT_PIN,
    CUT_CAPTURE,
    CUT_HORSE_DASH,
    CUT_BIKE_GAS,
    CUT_MAP_BTN,
    CUT_BIKE_BRAKE,
    CUT_SELFIE,
    CUT_WHEEL_SWIRL,
    CUT_COUNT
};

static const char *const kCutoutStem[CUT_COUNT] = {
    "ring_cut_sword",
    "ring_cut_bow",
    "ring_cut_shield",
    "ring_cut_ability",
    "ring_cut_jump",
    "ring_cut_crouch",
    "ring_cut_quick_weap",
    "ring_cut_switch_bow",
    "ring_cut_switch_arrow",
    "ring_cut_cancel",
    "ring_cut_rune_0_bomb",
    "ring_cut_rune_1_cube",
    "ring_cut_rune_2_magnesis",
    "ring_cut_rune_3_stasis",
    "ring_cut_rune_4_cryonis",
    "ring_cut_rune_5_camera",
    "ring_cut_rune_6_cycle",
    "ring_cut_rune_7_amiibo",
    "joy_knob",
    "cross_glow_inner",
    "xp_brush_bar",
    "xp_brush_glow",
    "ring_cut_throw",
    "ring_cut_soothe",
    "ring_cut_underfoot",
    "ring_cut_push",
    "ring_cut_pull",
    "rune_fan_arch",
    "ring_cut_pin",
    "ring_cut_capture",
    "ring_cut_horse_dash",
    "ring_cut_bike_gas",
    "ring_cut_map_btn",
    "ring_cut_bike_brake",
    "ring_cut_selfie",
    "wheel_swirl_tex",
};

// Atlas 4 (1024x1024, 2x2 512x512 quadrants): High-res Japanese sumi-e large borders & glows
enum HiresId {
    HI_BORDER_ACTION = 0,
    HI_BORDER_ACTION_GLOW,
    HI_BORDER_JOYSTICK,
    HI_BORDER_JOYSTICK_GLOW,
    HI_COUNT
};

static const char *const kHiresStem[HI_COUNT] = {
    "border_action",
    "border_action_glow",
    "border_joystick",
    "border_joystick_glow",
};

// Interactive HUD button slots
enum HudSlot {
    SLOT_MAIN = 0,      // Large border_action: Melee Sword (TB_Y) in default, Bow Draw/Aim (TB_ZR) in Bow Mode
    SLOT_CROUCH,        // Right-side arc: Crouch (TB_LSTICK, standard ring + 1.33x inner icon)
    SLOT_JUMP,          // Jump / Paraglider (TB_X)
    SLOT_ABILITY,       // Dedicated Rune / Ability (TB_L tap, hold >= 200ms for 360-deg TOTK Rune Wheel)
    SLOT_STANCE_SWAP,   // Upper-left swap: action_bow in default <-> action_sword in Bow Mode
    SLOT_QUICK_ARROW,   // Arrow switch slider (switch_arrow, auto-enters Bow Mode)
    SLOT_SHIELD,        // Shield / Target (TB_ZL)
    SLOT_QUICK_WEAP,    // Context switch: res_063_white (Melee TB_RIGHT) -> switch_bow (Bow TB_ZR + TB_RIGHT)
    SLOT_HORSE,         // Outer bottom-right edge: borderless floating Horse Whistle (TB_DOWN)
    SLOT_CANCEL,        // Left-side contextual cancel (cross.png): above joystick near left edge; only while drawing/fan
    SLOT_MENU_HELMET,   // Hub: Adventure Log
    SLOT_MENU_CLOTH,    // Hub: Sheikah Slate / Album
    SLOT_MENU_WEAPON,   // Hub: System / Pause
    SLOT_MENU_BAG,      // Inventory
    SLOT_MENU_SETTING,  // Options menu
    SLOT_MENU_SCOPE,    // Borderless cyan Scope (TB_RSTICK)
    SLOT_DROP,          // Contextual Drop (action_pull.png): Glide / Climb / Carry / Bomb ONLY
    SLOT_CYCLE,         // Borderless Master Cycle Zero floating left of Horse (GDT bit 6 only)
    SLOT_THROW,         // Contextual Melee Weapon / Boomerang / Master Sword Beam Throw (TB_R)
    SLOT_SHIELD_LOCK,   // Permanent Shield / Target Lock toggle (TB_ZL) beside Shield
    SLOT_BIKE_BRAKE,    // Master Cycle Zero Brake / Reverse / Drift (TB_B) right thumb near Gas
    SLOT_DYNAMIC_MAP,   // Dynamic Map button (TB_MINUS) shown when minimap disappears (Castles/Beasts/Dungeons)
    SLOT_COUNT
};
static constexpr int EDIT_JOYSTICK = SLOT_COUNT;
static constexpr int EDIT_COUNT = SLOT_COUNT + 1;

struct AtlasRect {
    float u0, v0, u1, v1;
    bool valid;
};

struct HudBtnGeom {
    float x, y, r;
    bool visible;
    float alpha_mul;
    float scale;
};

struct FingerState {
    SDL_FingerID id;
    int slot;
    int bit;
    bool is_melee_main;
    bool is_flurry_slash;
    bool is_bow_draw;
    bool is_throw_main;
    bool is_throw_hold;
    bool is_bomb_detonate;
    bool is_rune_cast_main;
    bool is_crouch_drop;
    bool is_ride_gas;
    bool is_stance_swap;
    bool is_ability;
    bool is_melee_picker;
    bool is_bow_picker;
    bool is_arrow_picker;
    bool is_shield_picker;
    bool suppressed;
    float x, y;
    float sx, sy;
    float max_dist;
    uint64_t t0;
    bool wheel;
    bool cam;
    bool minimap_cand;
};

struct InteractRipple {
    float x, y;
    uint64_t start_ms;
    bool active;
};

struct ThemeCfg {
    int accent_mode;        // 0=auto, 1=cyan, 2=volcanic, 3=frost, 4=gold, 5=crimson
    bool adaptive_contrast;
    float hud_opacity;
    bool xp_widget;
    bool topbar_avoid_minimap;
    uint64_t last_check_ms;
};

enum ElementAffinity {
    ELEM_NONE = 0,
    ELEM_FIRE,
    ELEM_ICE,
    ELEM_SHOCK,
    ELEM_BOMB,
    ELEM_ANCIENT,
};

struct LiveGameState {
    bool in_world;
    bool in_shrine;
    bool in_beast;
    bool blood_moon;
    bool combat_danger;
    bool low_durability_melee;
    bool low_durability_bow;
    bool low_durability_shield;
    bool horse_unlocked;
    float ambient_luma;
    float temp_c;
    uint32_t climate;
    float pos[3];
    int cur_hearts_q;
    int max_hearts_q;
    ElementAffinity sword_elem;
    ElementAffinity bow_elem;
    ElementAffinity arrow_elem;
    int32_t botw_gdt_xp;
    int32_t discovered_towers;
    bool is_climbing;
    bool is_gliding;
    bool is_swimming;
    bool is_carrying;
    bool is_riding;
    bool is_riding_bike;
    bool minimap_gone;
    bool is_airborne;
    bool has_melee_weapon;
    bool holding_round_bomb;
    bool holding_cube_bomb;
    bool magnesis_grabbing;
    uint8_t bomb_live_mask;  // bit 0 = Round Bomb live in world, bit 1 = Cube Bomb live in world
    char area_key[64];
};

struct XpSystem {
    bool loaded;
    int64_t milestone_xp;
    int64_t last_botw_xp;
    int level;
    float cur_prog;
    uint64_t last_save_ms;
    bool dirty;
    char visited_shrines[32][32];
    int n_visited_shrines;
};

// ---------------- Constants ----------------
static constexpr uint64_t PULSE_MS = 100;
static constexpr uint64_t POWER_HOLD_MS = 200;
static constexpr uint64_t SURF_TAP_MS = 300;
static bool hud_icontains(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    for (const char *h = hay; *h; ++h) {
        const char *p = h, *q = needle;
        while (*p && *q) {
            char a = *p, b = *q;
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
            ++p; ++q;
        }
        if (!*q) return true;
    }
    return false;
}
extern "C" const char *fs_aoc_image(void);
extern "C" bool native_is_riding_motorcycle(void);
extern "C" bool native_minimap_visible(void);
extern "C" bool native_is_scope_active(void);
extern "C" bool native_flurry_rush_prompt(float *out_lx, float *out_ly, float *out_lsz);
extern "C" bool widescreen_in_cutscene(void);
extern "C" bool widescreen_is_scope_active(void);
extern "C" bool widescreen_talk(void);
static bool g_slock_talk_mode = false;
static constexpr uint64_t SURF_A_MS = 150;
static constexpr uint64_t PARRY_MS = 600;
static constexpr uint64_t SPRINT_LOCK_HOLD_MS = 180;
static constexpr uint64_t TAP_INTERACT_MAX_MS = 150;
static constexpr float TAP_INTERACT_MAX_PX = 10.0f;
static constexpr uint64_t RIPPLE_DUR_MS = 380;
static constexpr float WHEEL_STEP = 0.06f;
static constexpr uint64_t FLICK_MS = 75;
static constexpr float PI_F = 3.14159265f;

// ---------------- Shared State (guarded by g_lock) ----------------
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static FingerState g_fingers[10];
static int g_nfingers = 0;

static bool g_stick_on = false;
static float g_stick_cx = 0, g_stick_cy = 0, g_stick_kx = 0, g_stick_ky = 0;
static bool g_sprint_locked = false;
static uint64_t g_sprint_zone_enter_ms = 0;

static bool g_cam_on = false;
static float g_cam_kx = 0, g_cam_ky = 0;
static float g_drag_dx = 0, g_drag_dy = 0;
static float g_drag_vx = 0.0f, g_drag_vy = 0.0f;
static float g_bow_drag_dx = 0, g_bow_drag_dy = 0;
static uint64_t g_drag_last_ns = 0;
static uint64_t g_drag_last_input_ns = 0;
static bool g_drag_first_motion = false;

static uint64_t g_pulse_until[16];
static uint64_t g_pulse_start[16];
static uint64_t g_block_up_ms = 0;
static uint64_t g_surf_a_at = 0;
static uint64_t g_parry_ms = 0;
static uint64_t g_quick_weap_flick_until = 0;

// Stance, Cancel & Spin Charge State
static bool g_bow_mode = false;
static uint64_t g_bow_cancel_zr_until = 0;
static uint64_t g_picker_cancel_zr_until = 0;
static uint64_t g_cancel_flash_until = 0;
static uint64_t g_sword_hold_start_ms = 0;
static uint64_t g_flurry_press_until = 0;
static bool g_rune_active_mode = false;
static int g_rune_active_idx = -1;
static bool g_bomb_in_hand = false;
static bool g_bomb_armed = false;
static uint8_t g_bomb_armed_mask = 0;
static int g_rcast_phase = 0;   // 0=idle, 1=wait pause=0, 2=wait TB_B clear, 3=settle -> TB_L
static int g_rcast_target = -1;
static int g_rcast_start = -1;
static uint64_t g_rcast_t0 = 0;
static uint64_t g_rcast_at = 0;
static float g_throw_vis_t = 0.0f;
static bool g_cancel_was_drop = false;
static bool g_rune_auto_cast = false;
static uint64_t g_throw_cancel_r_until = 0;

// Anti-misfire tap-to-interact visual ripples
static InteractRipple g_ripples[6];
static int g_ripple_next = 0;

// Rune fan & wheel state
static uint32_t g_runes_owned = 0;
static int g_rune_now = -1;
static bool g_fan_open = false;
static bool g_fan_open_atomic = false;
static bool g_bow_equip_req = false;
static int g_fan_items[8];
static int g_fan_n = 0;
static int g_fan_sel = -1;
static int g_fan_cursor_place = -1;
static int g_fan_start_rune = -1;
static bool g_fan_drag_active = false;
static float g_fan_drag_angle = 0.0f;
static bool g_pick_detent_on = false;
static float g_pick_detent_sx = 0.0f;
static int g_pick_sent_step = 0;
static uint64_t g_picker_grace_until = 0;
static uint64_t g_hud_now_ms = 0;
extern "C" bool framepace_screen_active_190(int sid);
extern "C" bool framepace_paused(void);
static int g_rune_goal = -1;
static volatile bool g_wheel_commit_hide_atomic = false;
static uint64_t g_cycle_cast_ready_at = 0;
static int g_goal_steps = 0;
static uint64_t g_goal_start = 0, g_goal_done = 0;
static float g_wheel_base = 0;
static int g_wheel_pending = 0, g_flick_dir = 0;
static uint64_t g_flick_until = 0, g_flick_gap_until = 0;
static bool g_aiming = false;

// Visual animation state (UI thread)
static float g_disp_w = 1.0f, g_disp_h = 1.0f;
static float g_press_anim[SLOT_COUNT];
static float g_bow_stance_t = 0.0f;
static float g_cancel_vis_t = 0.0f;
static float g_drop_vis_t = 0.0f;
static uint64_t g_drop_flash_until = 0;

// Custom HUD per-control saved layout (normalized 0..1 coords, -1 = default; scale 0.5..2.0, 0 = 1.0)
static bool g_layout_loaded = false;
static float g_lay_x[EDIT_COUNT];
static float g_lay_y[EDIT_COUNT];
static float g_lay_s[EDIT_COUNT];

// Interactive Action Layout Editor state
static bool g_edit_active = false;
static float g_ed_x[EDIT_COUNT];
static float g_ed_y[EDIT_COUNT];
static float g_ed_s[EDIT_COUNT];
static int g_ed_sel = -1;
static int g_ed_drag_idx = -1;
static SDL_FingerID g_ed_drag_fid = 0;
static float g_ed_drag_ox = 0.0f, g_ed_drag_oy = 0.0f;
static float g_sprint_lock_t = 0.0f;
static float g_sword_charge_t = 0.0f;
static float g_main_elem_t = 0.0f;
static float g_main_elem_rgb[3] = {68.0f, 232.0f, 206.0f};
static float g_accent_rgb[3] = {68.0f, 232.0f, 206.0f};
static float g_wheel_open_t = 0.0f;
static float g_wheel_hover_t[8] = {};
static int g_wheel_last_rune = -1;
static float g_wheel_arrow_angle = -PI_F * 0.5f;
static float g_wheel_arrow_vel = 0.0f;
static float g_wheel_arrow_len_t = 0.0f;
static bool g_wheel_arrow_init = false;
static float g_fan_drag_dist = 0.0f;
static float g_wheel_ax = 0.0f, g_wheel_ay = 0.0f;
static float g_wheel_avx = 0.0f, g_wheel_avy = 0.0f;
static int g_wheel_arrow_wedge = -1;
static float g_wheel_r_cur = 0.0f, g_wheel_r_vel = 0.0f;
static int g_direct_rune_target = -1;
static int g_direct_rune_frames = 0;
static volatile int g_wheel_want_rune = -1;
static volatile int g_wheel_synced_rune = -1;
static int g_wheel_commit_rune = -1;
static uint64_t g_wheel_commit_until = 0;
static uint64_t g_wheel_commit_synced_at = 0;
static bool g_cycle_cast_after_sync = false;
static bool g_cycle_cast_wait_unpause = false;
static uint64_t g_cycle_cast_t0 = 0;
static int g_cycle_cast_target = -1;
static int g_last_combat_rune = -1;
static int g_wheel_flash_wedge = -1;
static uint64_t g_wheel_flash_t0 = 0;
static uint64_t g_wheel_flash_until = 0;
static uint64_t g_prev_draw_ms = 0;

// 4 GPU Atlases total out of 64: small sprites (6x6), thin glows (6x6), cutouts+knob+xp, and 512px hires borders
static ImTextureID g_atlas_sprite = 0;
static ImTextureID g_atlas_glow = 0;
static ImTextureID g_atlas_cutout = 0;
static ImTextureID g_atlas_hires = 0;
static AtlasRect g_uv_sprite[AST_COUNT];
static AtlasRect g_uv_glow[AST_COUNT];
static AtlasRect g_uv_cutout[CUT_COUNT];
static AtlasRect g_uv_hires[HI_COUNT];
static bool g_atlas_attempted = false;

static const char *const kRuneItem[8] = {
    "Obj_RemoteBombBall", "Obj_RemoteBombCube", "Obj_Magnetglove", "Obj_StopTimer",
    "Obj_IceMaker", "Obj_Camera", "Obj_Motorcycle", "Obj_AmiiboItem"
};
static const char *const kRuneShort[8] = {"BOMB", "CUBE", "MAG", "STAT", "ICE", "CAM", "MOTO", "AMI"};

static ThemeCfg g_theme = {0, true, 1.0f, true, true, 0};
static LiveGameState g_game = {};
static XpSystem g_xp = {};

// ---------------- Helpers ----------------
static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline float lerpf(float a, float b, float t) { return a + (b - a) * t; }

static inline uint64_t guest_canon(uint64_t addr) {
    return (g_guest_lo && addr >= 0x7000000000ull) ? (addr - 0x7000000000ull + g_guest_lo) : 0;
}

static inline bool guest_range_ok(uint64_t p, size_t bytes) {
    return g_guest_lo && p >= g_guest_lo && p + bytes <= (g_guest_lo + 0x320000000ull);
}

static inline bool guest_ptr_ok(uint64_t p, size_t bytes) {
    return guest_range_ok(p, bytes) && !(p & 7ull);
}

static inline uint32_t rd32(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static inline uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }

static uint32_t crc32_text(const char *s) {
    uint32_t c = 0xFFFFFFFFu;
    for (; *s; s++) {
        c ^= (uint8_t)*s;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & -(c & 1u));
    }
    return ~c;
}

static void pulse_button_locked(int bit, uint64_t start_ms, uint64_t dur_ms) {
    if (bit < 0 || bit >= 16) return;
    g_pulse_start[bit] = start_ms;
    g_pulse_until[bit] = start_ms + dur_ms;
}

static void spawn_ripple_locked(float x, float y, uint64_t now_ms) {
    g_ripples[g_ripple_next] = {x, y, now_ms, true};
    g_ripple_next = (g_ripple_next + 1) % (int)(sizeof(g_ripples) / sizeof(g_ripples[0]));
}

// ---------------- Theme INI Loader ----------------
static void theme_reload_if_needed(uint64_t now_ms) {
    if (g_theme.last_check_ms && now_ms - g_theme.last_check_ms < 2000) return;
    g_theme.last_check_ms = now_ms;
    char path[1100];
    snprintf(path, sizeof path, "%s/hud_theme.ini", config_hotfix_dir());
    FILE *f = fopen(path, "r");
    if (!f) {
        FILE *wf = fopen(path, "w");
        if (wf) {
            fprintf(wf,
                    "# BOTW Custom Gameplay HUD Theme Config\n"
                    "# accent_mode: auto | cyan | volcanic | frost | gold | crimson\n"
                    "accent_mode=auto\n"
                    "adaptive_contrast=1\n"
                    "hud_opacity=1.00\n"
                    "xp_widget=1\n"
                    "topbar_avoid_minimap=1\n");
            fclose(wf);
        }
        return;
    }
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        char *k = line, *v = eq + 1;
        while (*k && isspace((unsigned char)*k)) k++;
        char *ke = k + strlen(k);
        while (ke > k && isspace((unsigned char)ke[-1])) *--ke = 0;
        while (*v && isspace((unsigned char)*v)) v++;
        char *ve = v + strlen(v);
        while (ve > v && isspace((unsigned char)ve[-1])) *--ve = 0;
        if (!strcmp(k, "accent_mode")) {
            if (!strcmp(v, "cyan")) g_theme.accent_mode = 1;
            else if (!strcmp(v, "volcanic")) g_theme.accent_mode = 2;
            else if (!strcmp(v, "frost")) g_theme.accent_mode = 3;
            else if (!strcmp(v, "gold")) g_theme.accent_mode = 4;
            else if (!strcmp(v, "crimson")) g_theme.accent_mode = 5;
            else g_theme.accent_mode = 0;
        } else if (!strcmp(k, "adaptive_contrast")) {
            g_theme.adaptive_contrast = atoi(v) != 0;
        } else if (!strcmp(k, "hud_opacity")) {
            g_theme.hud_opacity = clampf((float)atof(v), 0.25f, 1.5f);
        } else if (!strcmp(k, "xp_widget")) {
            g_theme.xp_widget = atoi(v) != 0;
        } else if (!strcmp(k, "topbar_avoid_minimap")) {
            g_theme.topbar_avoid_minimap = atoi(v) != 0;
        }
    }
    fclose(f);
}

// ---------------- 3x 1536x1536 (7x7 up to 192px) + 1x 1024x1024 Hires (2x2 512px) Atlas Loader ----------------
static void load_atlases_once(void) {
    if (g_atlas_attempted) return;
    g_atlas_attempted = true;

    const int atlas_w = 1536, atlas_h = 1536;
    const int hires_w = 1024, hires_h = 1024;
    const int grid_cols = 7, tile_stride = 200, max_tile = 192;
    std::vector<uint8_t> sprite_buf((size_t)atlas_w * atlas_h * 4, 0);
    std::vector<uint8_t> glow_buf((size_t)atlas_w * atlas_h * 4, 0);
    std::vector<uint8_t> cutout_buf((size_t)atlas_w * atlas_h * 4, 0);
    std::vector<uint8_t> hires_buf((size_t)hires_w * hires_h * 4, 0);

    char dir_buf[1024] = "";
    char probe_buf[1100];
    struct stat st;
    const char *cand_bases[4] = {
        getenv("LARECOMP_RES_DIR"),
        config_hotfix_dir(),
        "/storage/emulated/0/Download/BOTWRecompHotfix",
        "."
    };
    for (int ci = 0; ci < 4; ci++) {
        if (!cand_bases[ci] || !cand_bases[ci][0]) continue;
        snprintf(probe_buf, sizeof probe_buf, "%s/ui_assets/manifest.json", cand_bases[ci]);
        if (stat(probe_buf, &st) == 0 && S_ISREG(st.st_mode)) {
            snprintf(dir_buf, sizeof dir_buf, "%s/ui_assets", cand_bases[ci]);
            break;
        }
    }
    if (!dir_buf[0]) {
        const char *res_fb = getenv("LARECOMP_RES_DIR");
        snprintf(dir_buf, sizeof dir_buf, "%s/ui_assets",
                 (res_fb && *res_fb) ? res_fb : "/storage/emulated/0/Download/BOTWRecompHotfix");
    }

    auto blit_tile_ex = [](const char *path, std::vector<uint8_t> &dst, int dst_w, int dst_h,
                           int dx, int dy, int *out_w, int *out_h) -> bool {
        SDL_Surface *src = SDL_LoadPNG(path);
        if (!src) return false;
        SDL_Surface *rgba = SDL_ConvertSurface(src, SDL_PIXELFORMAT_RGBA32);
        SDL_DestroySurface(src);
        if (!rgba) return false;
        int w = rgba->w, h = rgba->h;
        if (w <= 0 || h <= 0 || dx + w > dst_w || dy + h > dst_h) {
            SDL_DestroySurface(rgba);
            return false;
        }
        for (int y = 0; y < h; y++) {
            const uint8_t *srow = (const uint8_t *)rgba->pixels + (size_t)y * rgba->pitch;
            uint8_t *drow = dst.data() + ((size_t)(dy + y) * dst_w + dx) * 4;
            memcpy(drow, srow, (size_t)w * 4);
        }
        *out_w = w;
        *out_h = h;
        SDL_DestroySurface(rgba);
        return true;
    };

    int loaded_cnt = 0;
    for (int i = 0; i < AST_COUNT; i++) {
        int col = i % grid_cols;
        int row = i / grid_cols;
        int dx = 16 + col * tile_stride;
        int dy = 16 + row * tile_stride;
        if (dx + max_tile > atlas_w || dy + max_tile > atlas_h) break;

        char spath[1100], gpath[1100];
        snprintf(spath, sizeof spath, "%s/%s.png", dir_buf, kAssetStem[i]);
        snprintf(gpath, sizeof gpath, "%s/%s_glow.png", dir_buf, kAssetStem[i]);

        int sw = 0, sh = 0, gw = 0, gh = 0;
        if (blit_tile_ex(spath, sprite_buf, atlas_w, atlas_h, dx, dy, &sw, &sh)) {
            g_uv_sprite[i] = {
                (float)dx / atlas_w,
                (float)dy / atlas_h,
                (float)(dx + sw) / atlas_w,
                (float)(dy + sh) / atlas_h,
                true
            };
            loaded_cnt++;
        }
        if (blit_tile_ex(gpath, glow_buf, atlas_w, atlas_h, dx, dy, &gw, &gh)) {
            g_uv_glow[i] = {
                (float)dx / atlas_w,
                (float)dy / atlas_h,
                (float)(dx + gw) / atlas_w,
                (float)(dy + gh) / atlas_h,
                true
            };
        }
    }

    int cut_cnt = 0;
    for (int i = 0; i < CUT_COUNT; i++) {
        int dx = 16, dy = 16;
        if (i < CUT_KNOB) {
            int col = i % grid_cols;
            int row = i / grid_cols;
            dx = 16 + col * tile_stride;
            dy = 16 + row * tile_stride;
        } else if (i == CUT_KNOB) {
            dx = 16; dy = 632;    // 256x256 razor-sharp frosted light-grey joy_knob
        } else if (i == CUT_CROSS_GLOW_INNER) {
            dx = 288; dy = 632;   // 160x160 tight sapphire/sky-blue inner bloom for cross X
        } else if (i == CUT_XP_BAR) {
            dx = 464; dy = 636;   // 512x48 sumi-e XP brush bar
        } else if (i == CUT_XP_GLOW) {
            dx = 464; dy = 700;   // 512x48 matching soft upward glow strip
        } else if (i == CUT_FAN_ARCH) {
            dx = 464; dy = 764;   // 608x304 sumi-e charcoal Rune Fan arch (y=764..1068)
        } else if (i == CUT_PIN) {
            dx = 16; dy = 896;    // 160x160 sumi-e Scope Pin enso cutout (x=16..176, y=896..1056)
        } else if (i == CUT_CAPTURE) {
            dx = 216; dy = 896;   // 160x160 sumi-e Camera Capture enso cutout (x=216..376, y=896..1056)
        } else if (i == CUT_WHEEL_SWIRL) {
            dx = 1100; dy = 632;  // 320x320 Sheikah topographic swirl tile for 7-fin wheel (x=1100..1420, y=632..952)
        } else if (i >= CUT_HORSE_DASH) {
            dx = 16 + (i - CUT_HORSE_DASH) * tile_stride;
            dy = 1280;            // 4x 160x160 Ride / Bike / Map cutout rings (y=1280..1440)
        } else {
            dx = 16 + (i - CUT_THROW) * tile_stride;
            dy = 1080;            // 5x 160x160 contextual enso cutout rings cleanly below fan arch
        }

        char cpath[1100];
        snprintf(cpath, sizeof cpath, "%s/%s.png", dir_buf, kCutoutStem[i]);
        int cw = 0, ch = 0;
        if (blit_tile_ex(cpath, cutout_buf, atlas_w, atlas_h, dx, dy, &cw, &ch)) {
            g_uv_cutout[i] = {
                (float)dx / atlas_w,
                (float)dy / atlas_h,
                (float)(dx + cw) / atlas_w,
                (float)(dy + ch) / atlas_h,
                true
            };
            cut_cnt++;
        }
    }

    int hi_cnt = 0;
    for (int i = 0; i < HI_COUNT; i++) {
        int dx = (i % 2) * 512;
        int dy = (i / 2) * 512;
        char hpath[1100];
        snprintf(hpath, sizeof hpath, "%s/%s.png", dir_buf, kHiresStem[i]);
        int hw = 0, hh = 0;
        if (blit_tile_ex(hpath, hires_buf, hires_w, hires_h, dx, dy, &hw, &hh)) {
            g_uv_hires[i] = {
                (float)dx / hires_w,
                (float)dy / hires_h,
                (float)(dx + hw) / hires_w,
                (float)(dy + hh) / hires_h,
                true
            };
            hi_cnt++;
        }
    }

    if (loaded_cnt > 0) {
        g_atlas_sprite = (ImTextureID)vk_imgui_texture_rgba_crisp(sprite_buf.data(), atlas_w, atlas_h);
        g_atlas_glow = (ImTextureID)vk_imgui_texture_rgba_crisp(glow_buf.data(), atlas_w, atlas_h);
        if (cut_cnt > 0) g_atlas_cutout = (ImTextureID)vk_imgui_texture_rgba(cutout_buf.data(), atlas_w, atlas_h);
        if (hi_cnt > 0) g_atlas_hires = (ImTextureID)vk_imgui_texture_rgba(hires_buf.data(), hires_w, hires_h);
        fprintf(stderr, "[custom_hud] Loaded %d/%d sprites, %d/%d cutouts, %d/%d hires (4 atlases) from %s\n",
                loaded_cnt, AST_COUNT, cut_cnt, CUT_COUNT, hi_cnt, HI_COUNT, dir_buf);
    } else {
        fprintf(stderr, "[custom_hud] Warning: no UI assets found in %s; using fallback glyphs\n", dir_buf);
    }
}

// ---------------- RomFS Rune Icons (for Rune Fan wheel) ----------------
static std::vector<uint8_t> yaz0_dec(const uint8_t *s, size_t n) {
    std::vector<uint8_t> out;
    if (n < 16 || memcmp(s, "Yaz0", 4)) return out;
    size_t size = ((size_t)s[4] << 24) | ((size_t)s[5] << 16) | ((size_t)s[6] << 8) | s[7], i = 16;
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

static bool bntx_rgba_dec(const std::vector<uint8_t> &f, std::vector<uint8_t> &px, uint32_t *w, uint32_t *h) {
    size_t base = 0;
    while (base + 8 <= f.size() && memcmp(&f[base], "BNTX\0\0\0\0", 8)) base++;
    auto u32 = [&](size_t o) { uint32_t v = 0; if (base + o + 4 <= f.size()) memcpy(&v, &f[base + o], 4); return v; };
    auto u64 = [&](size_t o) { uint64_t v = 0; if (base + o + 8 <= f.size()) memcpy(&v, &f[base + o], 8); return v; };
    if (base + 0x30 > f.size()) return false;
    uint64_t ti = u64(u64(0x28));
    if (!ti || base + ti + 0x78 > f.size() || memcmp(&f[base + ti], "BRTI", 4)) return false;
    uint32_t fmt = u32(ti + 0x1C), bh = u32(ti + 0x34);
    *w = u32(ti + 0x24);
    *h = u32(ti + 0x28);
    uint64_t data = u64(u64(ti + 0x70));
    if ((fmt >> 8) != 0x0B || !*w || !*h || *w > 1024 || *h > 1024 || bh > 5) return false;
    uint32_t pitch = *w * 4, wg = (pitch + 63) / 64;
    px.assign((size_t)pitch * *h, 0);
    for (uint32_t y = 0; y < *h; y++)
        for (uint32_t x = 0; x < pitch; x++) {
            uint32_t gy = y >> 3;
            uint64_t a = ((uint64_t)(gy >> bh) * wg + (x >> 6)) * (512u << bh) +
                         (gy & ((1u << bh) - 1)) * 512 + ((x & 63) >> 5) * 256 +
                         ((y & 7) >> 1) * 64 + (((x & 63) >> 4) & 1) * 32 +
                         (y & 1) * 16 + (x & 15);
            if (base + data + a >= f.size()) return false;
            px[(size_t)y * pitch + x] = f[base + data + a];
        }
    return true;
}

static ImTextureID rune_item_icon(int r) {
    static ImTextureID tex[8];
    static bool tried[8];
    if (r < 0 || r >= 8) return 0;
    if (tried[r]) return tex[r];
    tried[r] = true;
    char path[128];
    snprintf(path, sizeof path, "UI/StockItem/%s.sbitemico", kRuneItem[r]);
    size_t n = 0;
    uint8_t *raw = fs_romfs_read(path, &n);
    if (!raw) return 0;
    std::vector<uint8_t> f = yaz0_dec(raw, n), px;
    free(raw);
    uint32_t w = 0, h = 0;
    if (bntx_rgba_dec(f, px, &w, &h))
        tex[r] = (ImTextureID)vk_imgui_texture_rgba(px.data(), (int)w, (int)h);
    return tex[r];
}

// ---------------- Safe BOTW 1.9.0 Game Memory Inspection ----------------
struct EnemyXpEntry {
    const char *flag;
    int points;
    int max_count;
};

static const EnemyXpEntry kEnemyXpTable[] = {
    {"Defeated_Enemy_Bokoblin_Middle_Num", 5, 10},
    {"Defeated_Enemy_Bokoblin_Senior_Num", 15, 10},
    {"Defeated_Enemy_Bokoblin_Gold_Num", 25, 10},
    {"Defeated_Enemy_Bokoblin_Bone_Num", 2, 10},
    {"Defeated_Enemy_Moblin_Middle_Num", 12, 10},
    {"Defeated_Enemy_Moblin_Senior_Num", 20, 10},
    {"Defeated_Enemy_Moblin_Gold_Num", 30, 10},
    {"Defeated_Enemy_Moblin_Bone_Num", 5, 10},
    {"Defeated_Enemy_Lizalfos_Middle_Num", 10, 10},
    {"Defeated_Enemy_Lizalfos_Senior_Num", 20, 10},
    {"Defeated_Enemy_Lizalfos_Electric_Num", 20, 10},
    {"Defeated_Enemy_Lizalfos_Fire_Num", 20, 10},
    {"Defeated_Enemy_Lizalfos_Ice_Num", 20, 10},
    {"Defeated_Enemy_Lizalfos_Gold_Num", 35, 10},
    {"Defeated_Enemy_Lizalfos_Bone_Num", 5, 10},
    {"Defeated_Enemy_Lynel_Junior_Num", 50, 10},
    {"Defeated_Enemy_Lynel_Middle_Num", 60, 10},
    {"Defeated_Enemy_Lynel_Senior_Num", 80, 10},
    {"Defeated_Enemy_Lynel_Dark_Num", 120, 10},
    {"Defeated_Enemy_Lynel_Gold_Num", 150, 10},
    {"Defeated_Enemy_Guardian_A_Num", 50, 10},
    {"Defeated_Enemy_Guardian_B_Num", 35, 10},
    {"Defeated_Enemy_Guardian_C_Num", 60, 10},
    {"Defeated_Enemy_Guardian_A_Fixed_Moss_Num", 25, 10},
    {"Defeated_Enemy_Giant_Junior_Num", 25, 10},
    {"Defeated_Enemy_Giant_Middle_Num", 35, 10},
    {"Defeated_Enemy_Giant_Senior_Num", 45, 10},
    {"Defeated_Enemy_Giant_Bone_Num", 30, 10},
    {"Defeated_Enemy_Golem_Junior_Num", 25, 10},
    {"Defeated_Enemy_Golem_Middle_Num", 35, 10},
    {"Defeated_Enemy_Golem_Senior_Num", 45, 10},
    {"Defeated_Enemy_Sandworm_Num", 50, 10},
    {"Defeated_Enemy_Wizzrobe_Fire_Num", 12, 10},
    {"Defeated_Enemy_Wizzrobe_Ice_Num", 12, 10},
    {"Defeated_Enemy_Wizzrobe_Electric_Num", 12, 10},
    {"Defeated_Enemy_Assassin_Middle_Num", 20, 10},
    {"Defeated_Enemy_Assassin_Senior_Num", 40, 10},
    {"Defeated_Enemy_SiteBoss_Sword_Num", 300, 1},
    {"Defeated_Enemy_SiteBoss_Bow_Num", 300, 1},
    {"Defeated_Enemy_SiteBoss_Spear_Num", 300, 1},
    {"Defeated_Enemy_SiteBoss_Lsword_Num", 300, 1},
};

struct GdtFlagCache {
    uint64_t tp;
    uint64_t hp_cur_f;
    uint64_t hp_max_f;
    uint64_t enemy_f[sizeof(kEnemyXpTable) / sizeof(kEnemyXpTable[0])];
    uint64_t tower_f[15];
    uint64_t horse_ride_f;
    uint64_t bike_ride_f;
    uint64_t castle_f;
    uint64_t dungeon_f;
    uint64_t horse_reg_f;
    uint64_t horse_active_f;
    uint64_t last_scan_ms;
    bool scanned;
};
static GdtFlagCache g_gdt = {};

static uint64_t gdt_find_s32(uint64_t tp, uint32_t crc) {
    uint32_t cnt = rd32(tp + 0x18);
    uint64_t ptrs = rd64(tp + 0x20);
    if (cnt == 0 || cnt > 40000 || !guest_ptr_ok(ptrs, (size_t)cnt * 8)) return 0;
    for (uint32_t i = 0; i < cnt; i++) {
        uint64_t f = rd64(ptrs + 8ull * i);
        if (guest_ptr_ok(f, 0x20) && rd32(f + 0x1c) == crc) return f;
    }
    return 0;
}

static uint64_t gdt_find_bool(uint64_t tp, uint32_t crc) {
    uint32_t cnt = rd32(tp + 0x08);
    uint64_t ptrs = rd64(tp + 0x10);
    if (cnt == 0 || cnt > 400000 || !guest_ptr_ok(ptrs, (size_t)cnt * 8)) return 0;
    for (uint32_t i = 0; i < cnt; i++) {
        uint64_t f = rd64(ptrs + 8ull * i);
        if (guest_ptr_ok(f, 0x10) && rd32(f + 0x0c) == crc) return f;
    }
    return 0;
}

static ElementAffinity elem_from_actor(const char *name) {
    if (!name || !name[0]) return ELEM_NONE;
    if (!strcmp(name, "BombArrow_A")) return ELEM_BOMB;
    if (strstr(name, "Fire") || strstr(name, "Flame") || strstr(name, "Meteor") || !strcmp(name, "FireArrow"))
        return ELEM_FIRE;
    if (strstr(name, "Ice") || strstr(name, "Frost") || strstr(name, "Blizzard") || !strcmp(name, "IceArrow"))
        return ELEM_ICE;
    if (strstr(name, "Electric") || strstr(name, "Thunder") || !strcmp(name, "ElectricArrow"))
        return ELEM_SHOCK;
    if (strstr(name, "Ancient") || strstr(name, "Guardian") || !strcmp(name, "Weapon_Sword_070") || !strcmp(name, "AncientArrow"))
        return ELEM_ANCIENT;
    return ELEM_NONE;
}

static void inspect_pouch_190(LiveGameState *gs) {
    gs->has_melee_weapon = false;
    gs->low_durability_melee = false;
    gs->low_durability_bow = false;
    gs->low_durability_shield = false;
    gs->sword_elem = ELEM_NONE;
    gs->bow_elem = ELEM_NONE;
    gs->arrow_elem = ELEM_NONE;

    if (g_game_version != 190 || !g_guest_lo) return;
    uint64_t ref = guest_canon(0x7001e18570ull);
    if (!guest_ptr_ok(ref, 8)) return;
    uint64_t inst = rd64(ref);
    static constexpr uint64_t PM_LIST = 0x68, PM_ITEMS = 0x98, PM_ITEM_SIZE = 0x298, PM_NITEMS = 420;
    if (!guest_ptr_ok(inst, PM_ITEMS + PM_NITEMS * PM_ITEM_SIZE)) return;
    uint64_t head = inst + PM_LIST;
    uint64_t lo = inst + PM_ITEMS, hi = lo + PM_NITEMS * PM_ITEM_SIZE;
    if ((int32_t)rd32(head + 0x14) != 8) return;

    uint64_t node = rd64(head + 8);
    for (int n = 0; node != head; n++) {
        uint64_t item = node - 8;
        if (n > (int)PM_NITEMS || item < lo || item >= hi || (item - lo) % PM_ITEM_SIZE) break;
        int32_t type = (int32_t)rd32(item + 0x18);
        int32_t value = (int32_t)rd32(item + 0x20);
        uint8_t equipped = *(volatile uint8_t *)(uintptr_t)(item + 0x24);
        if (equipped && type >= 0 && type <= 3) {
            const char *s = (const char *)(uintptr_t)(item + 0x3C);
            char name[64];
            int k = 0;
            for (; k < 63 && s[k]; k++) {
                char ch = s[k];
                if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_'))
                    break;
                name[k] = ch;
            }
            name[k] = 0;
            ElementAffinity el = elem_from_actor(name);
            bool low_dur = (value > 0 && value <= 300);
            if (type == 0) {
                gs->has_melee_weapon = true;
                gs->sword_elem = el;
                gs->low_durability_melee = low_dur && strcmp(name, "Weapon_Sword_070") != 0;
            } else if (type == 1) {
                gs->bow_elem = el;
                gs->low_durability_bow = low_dur;
            } else if (type == 2) {
                gs->arrow_elem = el;
            } else if (type == 3) {
                gs->low_durability_shield = low_dur;
            }
        }
        node = rd64(node + 8);
    }
}


// Exact read-only Switch v1.9.0 ActorLink::isValid (exefs/main 0x1517e0c)
static bool actor_link_valid_190(uint64_t link_addr) {
    if (!guest_ptr_ok(link_addr, 0x10)) return false;
    int32_t id = (int32_t)rd32(link_addr + 0x8);
    if (id == -1) return false;
    uint64_t unit = rd64(link_addr);
    if (!guest_ptr_ok(unit, 0x50)) return false;
    if ((int32_t)rd32(unit + 0x40) != id) return false;
    uint64_t actor = rd64(unit + 0x48);
    if (!actor || !guest_ptr_ok(actor, 0x68)) return false;
    uint8_t flag = *(volatile uint8_t *)(uintptr_t)(link_addr + 0xc);
    if (flag != 0) return true;
    uint8_t state = *(volatile uint8_t *)(uintptr_t)(actor + 0x64);
    return state != 3;
}

// Per-frame 0ms-latency engine truth reader (Bombs, Airborne, Carrying, Active Slate Rune)
static void inspect_fast_combat_state(uint64_t now_ms) {
    LiveGameState &gs = g_game;
    gs.holding_round_bomb = false;
    gs.holding_cube_bomb = false;
    gs.magnesis_grabbing = false;
    gs.bomb_live_mask = 0;
    gs.is_airborne = false;

    if (g_game_version != 190 || !g_guest_lo) return;

    bool climb = false, glide = false, swim = false, carry = false, ride_as = false, air_as = false;
    bool slate_as = false;
    uint8_t pa_d11 = 0, pa_d12 = 0, pa_d13 = 0;

    uint64_t a_pinfo = guest_canon(0x7001e13ed0ull);
    if (guest_ptr_ok(a_pinfo, 8)) {
        uint64_t pinfo = rd64(a_pinfo);
        if (guest_ptr_ok(pinfo, 0x98)) {
            uint64_t pa = rd64(pinfo + 0x60);
            if (guest_ptr_ok(pa, 0xd20)) {
                // Switch v1.9.0 exact HUD check (0xe26904..0xe26944):
                // +0xd11 = real live isCarrying (auto-clears on throw/drop/explode), +0xd12 = Round, +0xd13 = Cube
                pa_d11 = *(volatile uint8_t *)(uintptr_t)(pa + 0xd11);
                pa_d12 = *(volatile uint8_t *)(uintptr_t)(pa + 0xd12);
                pa_d13 = *(volatile uint8_t *)(uintptr_t)(pa + 0xd13);
                uint64_t as_ctl = rd64(pa + 0x560);
                if (guest_ptr_ok(as_ctl, 0xc8)) {
                    uint32_t scnt = rd32(as_ctl + 0xb8);
                    uint64_t sarr = rd64(as_ctl + 0xc0);
                    if (scnt > 0 && scnt <= 16 && guest_ptr_ok(sarr, (size_t)scnt * 0x50)) {
                        int max_s = scnt < 2 ? (int)scnt : 2;
                        for (int s = 0; s < max_s; s++) {
                            uint64_t sl = sarr + (uint64_t)s * 0x50;
                            uint32_t lcnt = rd32(sl + 0x20);
                            uint64_t larr = rd64(sl + 0x28);
                            if (lcnt == 0 || lcnt > 16 || !guest_ptr_ok(larr, (size_t)lcnt * 0x98)) continue;
                            int max_l = lcnt < 3 ? (int)lcnt : 3;
                            for (int l = 0; l < max_l; l++) {
                                uint64_t rec = larr + (uint64_t)l * 0x98;
                                if (!rd64(rec + 0x18)) continue;
                                uint64_t rptr = rd64(rec);
                                if (!guest_ptr_ok(rptr, 0x18)) continue;
                                uint64_t nptr = rd64(rptr + 0x10);
                                if (!guest_range_ok(nptr, 32)) continue;
                                const char *nm = (const char *)(uintptr_t)nptr;
                                char buf[40];
                                int k = 0;
                                for (; k < 39 && nm[k] >= 0x20 && nm[k] < 0x7f; k++) buf[k] = nm[k];
                                buf[k] = 0;
                                if (!buf[0]) continue;
                                if (!strncmp(buf, "Climb", 5) || !strncmp(buf, "Ladder", 6) ||
                                    !strncmp(buf, "WallOff", 7) || !strncmp(buf, "Wall_Dash", 9)) climb = true;
                                if (!strncmp(buf, "Parashawl", 9) || !strncmp(buf, "Float_", 6) ||
                                    !strncmp(buf, "Equip_Float", 11) || strstr(buf, "Parasail")) glide = true;
                                if (!strncmp(buf, "Swim", 4) || !strncmp(buf, "WaterDive", 9) ||
                                    !strncmp(buf, "Waterfall", 9)) swim = true;
                                if (!strncmp(buf, "Lift_", 5) || !strncmp(buf, "Carry", 5) ||
                                    strstr(buf, "Carry")) carry = true;
                                if (!strncmp(buf, "Horse_", 6) && strncmp(buf, "Horse_Call", 10) != 0) ride_as = true;
                                if (!strstr(buf, "Land") &&
                                    (!strncmp(buf, "Jump", 4) || !strncmp(buf, "Fall", 4) || !strncmp(buf, "Air", 3) ||
                                     strstr(buf, "Jump") || strstr(buf, "InAir") || strstr(buf, "BowSlow"))) {
                                    air_as = true;
                                }
                                if (strstr(buf, "Magnet") || strstr(buf, "StopTimer") ||
                                    strstr(buf, "IceMaker") || strstr(buf, "Amiibo")) {
                                    slate_as = true;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Switch v1.9.0 RuneMgr (GOT 0x7001d690b0):
    // - Live Bombs: +0x2b0 (Round), +0x2d8 (Cube), slot+0x20 bit3 = detonating (0xb334e4)
    // - Active Slate Rune flag: +0x90 bit4 (0x10) (0xb339c8 / 0xd40298)
    bool rune_active_flag = false;
    uint64_t got = guest_canon(0x7001d690b0ull);
    if (guest_ptr_ok(got, 8)) {
        uint64_t inst_ptr = rd64(got);
        if (guest_ptr_ok(inst_ptr, 8)) {
            uint64_t mgr = rd64(inst_ptr);
            if (guest_ptr_ok(mgr, 0x330)) {
                if (actor_link_valid_190(mgr + 0x2b0ull) &&
                    ((*(volatile uint8_t *)(uintptr_t)(mgr + 0x2b0ull + 0x20ull) & 0x8u) == 0)) {
                    gs.bomb_live_mask |= 1u;
                }
                if (actor_link_valid_190(mgr + 0x2d8ull) &&
                    ((*(volatile uint8_t *)(uintptr_t)(mgr + 0x2d8ull + 0x20ull) & 0x8u) == 0)) {
                    gs.bomb_live_mask |= 2u;
                }
                rune_active_flag = ((*(volatile uint8_t *)(uintptr_t)(mgr + 0x90ull) & 0x10u) != 0);
            }
        }
    }

    // Switch v1.9.0 exact MagnetGloveMgr::isGrabbing() (0x7001e15f18 -> +0xd8 + [mgr+0x148], exefs/main 0xd406ac / 0xe6af04)
    uint64_t a_mag = guest_canon(0x7001e15f18ull);
    if (guest_ptr_ok(a_mag, 8)) {
        uint64_t mmgr = rd64(a_mag);
        if (guest_ptr_ok(mmgr, 0x150)) {
            uint32_t midx = rd32(mmgr + 0x148ull);
            uint64_t faddr = mmgr + 0xd8ull + (midx < 2u ? (uint64_t)midx : 0ull);
            if (*(volatile uint8_t *)(uintptr_t)faddr != 0) {
                gs.magnesis_grabbing = true;
            }
        }
    }

    // Real carrying & held-bomb truth directly from BOTW Player+0xd11/+0xd12/+0xd13 & BombMgr
    gs.is_climbing = climb;
    gs.is_gliding  = glide;
    gs.is_swimming = swim;
    gs.is_carrying = (pa_d11 != 0) || carry;
    gs.holding_round_bomb = (pa_d11 != 0) && (pa_d12 != 0) && ((gs.bomb_live_mask & 1u) != 0);
    gs.holding_cube_bomb  = (pa_d11 != 0) && (pa_d13 != 0) && ((gs.bomb_live_mask & 2u) != 0);
    bool native_bike = native_is_riding_motorcycle();
    gs.is_riding_bike = native_bike;
    if (ride_as || native_bike) gs.is_riding = true;
    {
        static uint64_t s_mm_gone_since = 0;
        bool live_play = !framepace_paused() && !widescreen_in_cutscene() &&
                         !widescreen_is_scope_active() && !native_is_scope_active() &&
                         !framepace_screen_active_190(4) && !widescreen_talk() && !g_slock_talk_mode;
        if (live_play && !native_minimap_visible()) {
            if (s_mm_gone_since == 0) s_mm_gone_since = now_ms;
            gs.minimap_gone = (now_ms - s_mm_gone_since >= 150);
        } else {
            s_mm_gone_since = 0;
            gs.minimap_gone = false;
        }
    }
    gs.is_airborne = !gs.is_riding && !swim && !climb && (glide || air_as);

    bool holding_bomb = gs.holding_round_bomb || gs.holding_cube_bomb;
    bool in_slate_rune = (g_rune_now == 2 || g_rune_now == 3 || g_rune_now == 4 || g_rune_now == 7);

    g_bomb_in_hand = holding_bomb;
    g_bomb_armed_mask = gs.bomb_live_mask;
    g_bomb_armed = ((g_rune_now == 0 && (gs.bomb_live_mask & 1u) && !gs.holding_round_bomb) ||
                    (g_rune_now == 1 && (gs.bomb_live_mask & 2u) && !gs.holding_cube_bomb));

    if (gs.magnesis_grabbing) {
        g_rune_active_mode = true;
        g_rune_active_idx = 2;
    } else if ((rune_active_flag || slate_as) && in_slate_rune && !gs.is_carrying) {
        g_rune_active_mode = true;
        g_rune_active_idx = g_rune_now;
    } else {
        g_rune_active_mode = false;
        g_rune_active_idx = -1;
    }
    (void)now_ms;
}

static void inspect_live_game(uint64_t now_ms) {
    static uint64_t last_poll_ms = 0;
    if (now_ms - last_poll_ms < 120) return;
    last_poll_ms = now_ms;

    LiveGameState &gs = g_game;
    gs.in_world = false;
    gs.in_shrine = false;
    gs.in_beast = false;
    gs.blood_moon = false;
    gs.combat_danger = false;
    gs.is_climbing = false;
    gs.is_gliding = false;
    gs.is_swimming = false;
    gs.is_carrying = false;
    gs.is_riding = native_is_riding_motorcycle();
    gs.is_riding_bike = gs.is_riding;
    gs.ambient_luma = 0.55f;
    gs.temp_c = 20.0f;
    gs.climate = 0;
    gs.area_key[0] = 0;

    if (g_game_version != 190 || !g_guest_lo) return;

    uint64_t a_type = guest_canon(0x7001dae3a0ull);
    uint64_t a_name = guest_canon(0x7001dae3d8ull);
    char mtype[40] = {}, mname[40] = {};
    if (guest_ptr_ok(a_type, 16) && guest_ptr_ok(a_name, 16)) {
        uint64_t tp = rd64(a_type + 8), np = rd64(a_name + 8);
        if (guest_range_ok(tp, 32)) {
            const char *s = (const char *)(uintptr_t)tp;
            for (int i = 0; i < 39 && s[i] >= 0x20 && s[i] < 0x7f; i++) mtype[i] = s[i];
        }
        if (guest_range_ok(np, 32)) {
            const char *s = (const char *)(uintptr_t)np;
            for (int i = 0; i < 39 && s[i] >= 0x20 && s[i] < 0x7f; i++) mname[i] = s[i];
        }
        if (!strcmp(mtype, "CDungeon")) gs.in_shrine = true;
        else if (!strncmp(mtype, "Remains", 7) || !strncmp(mname, "Remains", 7)) gs.in_beast = true;
        snprintf(gs.area_key, sizeof gs.area_key, "%.24s/%.24s", mtype, mname);
    }

    uint64_t a_pinfo = guest_canon(0x7001e13ed0ull);
    if (guest_ptr_ok(a_pinfo, 8)) {
        uint64_t pinfo = rd64(a_pinfo);
        if (guest_ptr_ok(pinfo, 0x98)) {
            float p[3];
            memcpy(p, (const void *)(uintptr_t)(pinfo + 0x88), 12);
            if (isfinite(p[0]) && isfinite(p[1]) && isfinite(p[2]) &&
                (p[0] != 0.0f || p[1] != 0.0f || p[2] != 0.0f)) {
                gs.in_world = true;
                gs.pos[0] = p[0];
                gs.pos[1] = p[1];
                gs.pos[2] = p[2];
            }
            // Read live player AS animation names (verified layout from runtime/coop.c: actor=pinfo+0x60, AS=actor+0x560)
            uint64_t pa = rd64(pinfo + 0x60);
            if (guest_ptr_ok(pa, 0x570)) {
                uint64_t as_ctl = rd64(pa + 0x560);
                if (guest_ptr_ok(as_ctl, 0xc8)) {
                    uint32_t scnt = rd32(as_ctl + 0xb8);
                    uint64_t sarr = rd64(as_ctl + 0xc0);
                    if (scnt > 0 && scnt <= 16 && guest_ptr_ok(sarr, (size_t)scnt * 0x50)) {
                        int max_s = scnt < 2 ? (int)scnt : 2;
                        for (int s = 0; s < max_s; s++) {
                            uint64_t sl = sarr + (uint64_t)s * 0x50;
                            uint32_t lcnt = rd32(sl + 0x20);
                            uint64_t larr = rd64(sl + 0x28);
                            if (lcnt == 0 || lcnt > 16 || !guest_ptr_ok(larr, (size_t)lcnt * 0x98)) continue;
                            int max_l = lcnt < 3 ? (int)lcnt : 3;
                            for (int l = 0; l < max_l; l++) {
                                uint64_t rec = larr + (uint64_t)l * 0x98;
                                if (!rd64(rec + 0x18)) continue;
                                uint64_t rptr = rd64(rec);
                                if (!guest_ptr_ok(rptr, 0x18)) continue;
                                uint64_t nptr = rd64(rptr + 0x10);
                                if (!guest_range_ok(nptr, 32)) continue;
                                const char *nm = (const char *)(uintptr_t)nptr;
                                char buf[40];
                                int k = 0;
                                for (; k < 39 && nm[k] >= 0x20 && nm[k] < 0x7f; k++) buf[k] = nm[k];
                                buf[k] = 0;
                                if (!buf[0]) continue;
                                if (!strncmp(buf, "Climb", 5) || !strncmp(buf, "Ladder", 6) ||
                                    !strncmp(buf, "WallOff", 7) || !strncmp(buf, "Wall_Dash", 9)) {
                                    gs.is_climbing = true;
                                }
                                if (!strncmp(buf, "Parashawl", 9) || !strncmp(buf, "Float_", 6) ||
                                    !strncmp(buf, "Equip_Float", 11) || strstr(buf, "Parasail")) {
                                    gs.is_gliding = true;
                                }
                                if (!strncmp(buf, "Swim", 4) || !strncmp(buf, "WaterDive", 9) ||
                                    !strncmp(buf, "Waterfall", 9)) {
                                    gs.is_swimming = true;
                                }
                                if (!strncmp(buf, "Lift_", 5) || !strncmp(buf, "Carry", 5) ||
                                    strstr(buf, "Carry")) {
                                    gs.is_carrying = true;
                                }
                                if (!strncmp(buf, "Horse_", 6) && strncmp(buf, "Horse_Call", 10) != 0) {
                                    gs.is_riding = true;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    uint64_t a_wm = guest_canon(0x7001e57580ull);
    if (guest_ptr_ok(a_wm, 8)) {
        uint64_t wm = rd64(a_wm);
        if (guest_ptr_ok(wm, 0x7e0) && rd32(wm + 0x5c0) >= 7) {
            gs.climate = rd32(wm + 0x780);
            uint64_t mgrs = rd64(wm + 0x5c8);
            if (guest_ptr_ok(mgrs, 0x30)) {
                uint64_t tm = rd64(mgrs);
                if (guest_ptr_ok(tm, 0x160)) {
                    float tdeg = 180.0f;
                    memcpy(&tdeg, (const void *)(uintptr_t)(tm + 0xb8), 4);
                    if (isfinite(tdeg) && tdeg >= 0.0f && tdeg <= 360.0f) {
                        float hour = tdeg / 15.0f;
                        float day_f = 0.0f;
                        if (hour >= 6.0f && hour <= 19.5f) {
                            day_f = sinf(clampf((hour - 6.0f) / 13.5f, 0.0f, 1.0f) * PI_F);
                        }
                        gs.ambient_luma = gs.in_shrine ? 0.20f : (0.18f + 0.78f * day_f);

                        uint8_t moon_day = *(volatile uint8_t *)(uintptr_t)(tm + 0x152);
                        float moon_timer = 0.0f;
                        memcpy(&moon_timer, (const void *)(uintptr_t)(tm + 0xc8), 4);
                        if ((moon_day & 1) && (hour >= 21.0f && hour < 24.0f)) gs.blood_moon = true;
                        else if (isfinite(moon_timer) && moon_timer >= 2520.0f && (hour >= 21.0f && hour < 24.0f)) gs.blood_moon = true;
                    }
                }
                uint64_t tempmgr = rd64(mgrs + 0x20);
                if (guest_ptr_ok(tempmgr, 0x68)) {
                    float tc = 20.0f;
                    memcpy(&tc, (const void *)(uintptr_t)(tempmgr + 0x60), 4);
                    if (isfinite(tc) && tc > -80.0f && tc < 120.0f) gs.temp_c = tc;
                }
            }
        }
    }

    uint64_t a_gdt = guest_canon(0x7001e3b188ull);
    if (guest_ptr_ok(a_gdt, 8)) {
        uint64_t gdt = rd64(a_gdt);
        if (guest_ptr_ok(gdt, 0xc10)) {
            uint64_t tp = rd64(gdt + 0xc00);
            if (guest_ptr_ok(tp, 0x30)) {
                if (!g_gdt.scanned || g_gdt.tp != tp || now_ms - g_gdt.last_scan_ms > 4000) {
                    g_gdt.tp = tp;
                    g_gdt.last_scan_ms = now_ms;
                    g_gdt.scanned = true;
                    g_gdt.hp_cur_f = gdt_find_s32(tp, crc32_text("CurrentHart"));
                    g_gdt.hp_max_f = gdt_find_s32(tp, crc32_text("MaxHartValue"));
                    int ne = (int)(sizeof(kEnemyXpTable) / sizeof(kEnemyXpTable[0]));
                    for (int i = 0; i < ne; i++) {
                        g_gdt.enemy_f[i] = gdt_find_s32(tp, crc32_text(kEnemyXpTable[i].flag));
                    }
                    for (int i = 0; i < 15; i++) {
                        char tname[24];
                        snprintf(tname, sizeof tname, "MapTower_%02d", i + 1);
                        g_gdt.tower_f[i] = gdt_find_bool(tp, crc32_text(tname));
                    }
                    g_gdt.horse_ride_f = gdt_find_bool(tp, crc32_text("Horse_IsRide"));
                    g_gdt.horse_reg_f = gdt_find_bool(tp, crc32_text("HorseRegistered"));
                    g_gdt.horse_active_f = gdt_find_s32(tp, crc32_text("Horse_ActiveIndex"));
                }
                if (g_gdt.hp_cur_f && guest_ptr_ok(g_gdt.hp_cur_f, 0x20)) {
                    int32_t hp = (int32_t)rd32(g_gdt.hp_cur_f + 0x18);
                    if (hp >= 0 && hp <= 160) gs.cur_hearts_q = hp;
                }
                if (g_gdt.hp_max_f && guest_ptr_ok(g_gdt.hp_max_f, 0x20)) {
                    int32_t mhp = (int32_t)rd32(g_gdt.hp_max_f + 0x18);
                    if (mhp >= 12 && mhp <= 160) gs.max_hearts_q = mhp;
                }
                if (gs.cur_hearts_q > 0 && gs.cur_hearts_q <= 4) gs.combat_danger = true;

                int32_t ex_xp = 0;
                int ne = (int)(sizeof(kEnemyXpTable) / sizeof(kEnemyXpTable[0]));
                for (int i = 0; i < ne; i++) {
                    uint64_t ef = g_gdt.enemy_f[i];
                    if (ef && guest_ptr_ok(ef, 0x20)) {
                        int32_t cnt = (int32_t)rd32(ef + 0x18);
                        if (cnt > 0) {
                            if (cnt > kEnemyXpTable[i].max_count) cnt = kEnemyXpTable[i].max_count;
                            ex_xp += cnt * kEnemyXpTable[i].points;
                        }
                    }
                }
                int32_t tw = 0;
                for (int i = 0; i < 15; i++) {
                    uint64_t tf = g_gdt.tower_f[i];
                    if (tf && guest_ptr_ok(tf, 0x10) && (*(volatile uint8_t *)(uintptr_t)(tf + 0xb) & 1))
                        tw++;
                }
                if (g_gdt.horse_ride_f && guest_ptr_ok(g_gdt.horse_ride_f, 0x10) &&
                    (*(volatile uint8_t *)(uintptr_t)(g_gdt.horse_ride_f + 0xb) & 1)) {
                    gs.is_riding = true;
                }
                bool horse_reg = (g_gdt.horse_reg_f && guest_ptr_ok(g_gdt.horse_reg_f, 0x10) &&
                                  (*(volatile uint8_t *)(uintptr_t)(g_gdt.horse_reg_f + 0xb) & 1));
                int32_t horse_act = (g_gdt.horse_active_f && guest_ptr_ok(g_gdt.horse_active_f, 0x20))
                                    ? (int32_t)rd32(g_gdt.horse_active_f + 0x18) : -1;
                gs.horse_unlocked = horse_reg || (horse_act >= 0) || gs.is_riding;
                gs.discovered_towers = tw;
                gs.botw_gdt_xp = ex_xp + tw * 35;
            }
        }
    }

    inspect_pouch_190(&gs);
}

// ---------------- 100% Real GDT & Shrine Milestone Progression ----------------
static int64_t xp_threshold_for_level(int lvl) {
    if (lvl <= 1) return 0;
    int64_t d = lvl - 1;
    return 100 * d + 45 * d * d;
}

static void xp_recompute_level(void) {
    int64_t total = g_xp.milestone_xp + g_xp.last_botw_xp;
    if (total < 0) total = 0;
    int lvl = 1;
    while (lvl < 99 && total >= xp_threshold_for_level(lvl + 1)) lvl++;
    int64_t lo = xp_threshold_for_level(lvl);
    int64_t hi = xp_threshold_for_level(lvl + 1);
    g_xp.level = lvl;
    g_xp.cur_prog = (hi > lo) ? clampf((float)(total - lo) / (float)(hi - lo), 0.0f, 1.0f) : 1.0f;
}

static void xp_load_once(void) {
    if (g_xp.loaded) return;
    g_xp.loaded = true;
    char path[1100];
    snprintf(path, sizeof path, "%s/hybrid_xp.dat", config_hotfix_dir());
    FILE *f = fopen(path, "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            long long val = 0;
            if (sscanf(line, "milestone_xp=%lld", &val) == 1 && val >= 0) g_xp.milestone_xp = val;
            else if (sscanf(line, "botw_xp=%lld", &val) == 1 && val >= 0) g_xp.last_botw_xp = val;
            else if (!strncmp(line, "shrine=", 7) && g_xp.n_visited_shrines < 32) {
                char *s = line + 7;
                char *nl = strpbrk(s, "\r\n");
                if (nl) *nl = 0;
                if (s[0]) snprintf(g_xp.visited_shrines[g_xp.n_visited_shrines++], 32, "%s", s);
            }
        }
        fclose(f);
    }
    xp_recompute_level();
}

static void xp_save_if_needed(uint64_t now_ms) {
    if (!g_xp.dirty || now_ms - g_xp.last_save_ms < 5000) return;
    g_xp.last_save_ms = now_ms;
    g_xp.dirty = false;
    char path[1100];
    snprintf(path, sizeof path, "%s/hybrid_xp.dat", config_hotfix_dir());
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "# BOTW Real GDT & Shrine Milestone Progression\n");
    fprintf(f, "milestone_xp=%lld\nbotw_xp=%lld\nlevel=%d\ntotal_xp=%lld\n",
            (long long)g_xp.milestone_xp, (long long)g_xp.last_botw_xp,
            g_xp.level, (long long)(g_xp.milestone_xp + g_xp.last_botw_xp));
    for (int i = 0; i < g_xp.n_visited_shrines; i++) {
        fprintf(f, "shrine=%s\n", g_xp.visited_shrines[i]);
    }
    fclose(f);
}

static void xp_update(uint64_t now_ms) {
    xp_load_once();
    if (g_game.botw_gdt_xp > g_xp.last_botw_xp) {
        g_xp.last_botw_xp = g_game.botw_gdt_xp;
        g_xp.dirty = true;
        xp_recompute_level();
    }
    if (g_game.in_shrine && g_game.area_key[0]) {
        bool seen = false;
        for (int i = 0; i < g_xp.n_visited_shrines; i++) {
            if (!strcmp(g_xp.visited_shrines[i], g_game.area_key)) { seen = true; break; }
        }
        if (!seen) {
            if (g_xp.n_visited_shrines < 32)
                snprintf(g_xp.visited_shrines[g_xp.n_visited_shrines++], 32, "%s", g_game.area_key);
            g_xp.milestone_xp += 40;
            g_xp.dirty = true;
            xp_recompute_level();
        }
    }
    xp_save_if_needed(now_ms);
}

// ---------------- Dynamic Color Accent & Elemental Tinting ----------------
static void target_accent_rgb(float out[3]) {
    auto set = [&](float r, float g, float b) { out[0] = r; out[1] = g; out[2] = b; };
    if (g_theme.accent_mode == 1) { set(68, 232, 206); return; }
    if (g_theme.accent_mode == 2) { set(255, 118, 48); return; }
    if (g_theme.accent_mode == 3) { set(122, 218, 255); return; }
    if (g_theme.accent_mode == 4) { set(246, 194, 76); return; }
    if (g_theme.accent_mode == 5) { set(255, 68, 76); return; }

    if (g_game.blood_moon || g_game.combat_danger) { set(255, 68, 76); return; }
    if (g_game.in_shrine || g_game.in_beast) { set(54, 234, 255); return; }
    if (g_game.in_world) {
        float x = g_game.pos[0], y = g_game.pos[1], z = g_game.pos[2];
        if (g_game.temp_c >= 42.0f || (x > 950.0f && z < -1150.0f)) { set(255, 118, 48); return; }
        if (g_game.temp_c <= 0.0f || (x < -1150.0f && z < -1050.0f) ||
            (x > 2500.0f && z > 600.0f && y > 350.0f)) { set(122, 218, 255); return; }
        if ((x < -1350.0f && z > 1100.0f) || g_game.temp_c >= 31.0f) { set(246, 194, 76); return; }
    }
    set(68, 232, 206);  // Default crisp Sheikah cyan-emerald
}

static void element_tint_rgb(ElementAffinity el, const float base[3], float out[3]) {
    switch (el) {
    case ELEM_SHOCK:   out[0] = 255; out[1] = 224; out[2] = 52;  break;
    case ELEM_FIRE:    out[0] = 255; out[1] = 118; out[2] = 36;  break;
    case ELEM_ICE:     out[0] = 102; out[1] = 224; out[2] = 255; break;
    case ELEM_BOMB:    out[0] = 255; out[1] = 72;  out[2] = 38;  break;
    case ELEM_ANCIENT: out[0] = 56;  out[1] = 240; out[2] = 255; break;
    default:           out[0] = base[0]; out[1] = base[1]; out[2] = base[2]; break;
    }
}

// ---------------- Custom Layout Persistence (custom_hud_layout.ini) ----------------
static void layout_set_defaults(float lx[EDIT_COUNT], float ly[EDIT_COUNT], float ls[EDIT_COUNT]) {
    for (int i = 0; i < EDIT_COUNT; i++) { lx[i] = -1.0f; ly[i] = -1.0f; ls[i] = 1.0f; }
}

static void layout_load_once(void) {
    if (g_layout_loaded) return;
    g_layout_loaded = true;
    layout_set_defaults(g_lay_x, g_lay_y, g_lay_s);
    char path[1100];
    snprintf(path, sizeof path, "%s/custom_hud_layout.ini", config_hotfix_dir());
    FILE *f = fopen(path, "r");
    if (!f) return;
    bool has[EDIT_COUNT] = {};
    float tx[EDIT_COUNT] = {}, ty[EDIT_COUNT] = {}, ts[EDIT_COUNT] = {};
    for (int i = 0; i < EDIT_COUNT; i++) { tx[i] = -1.0f; ty[i] = -1.0f; ts[i] = 1.0f; }
    int lay_ver = 1;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        if (strstr(line, "version=4")) lay_ver = 4;
        else if (strstr(line, "version=3")) lay_ver = 3;
        else if (strstr(line, "version=2")) lay_ver = 2;
        int idx = -1;
        float x = -1.0f, y = -1.0f, s = 1.0f;
        if (sscanf(line, "ctl_%d=%f,%f,%f", &idx, &x, &y, &s) == 4 && idx >= 0 && idx < EDIT_COUNT) {
            has[idx] = true;
            tx[idx] = (x >= 0.0f && x <= 1.0f) ? x : -1.0f;
            ty[idx] = (y >= 0.0f && y <= 1.0f) ? y : -1.0f;
            ts[idx] = (s >= 0.50f && s <= 2.00f) ? s : 1.0f;
        }
    }
    fclose(f);
    // Migrate legacy v1 (joystick=17), v2 (18), v3 (19) -> v4 (SLOT_COUNT=22, EDIT_JOYSTICK=22)
    int old_joy = -1;
    if (lay_ver == 1 && !has[EDIT_JOYSTICK] && has[SLOT_CYCLE]) old_joy = SLOT_CYCLE;
    else if (lay_ver == 2 && !has[EDIT_JOYSTICK] && has[SLOT_THROW]) old_joy = SLOT_THROW;
    else if (lay_ver == 3 && !has[EDIT_JOYSTICK] && has[SLOT_SHIELD_LOCK]) old_joy = SLOT_SHIELD_LOCK;
    if (old_joy >= 0) {
        tx[EDIT_JOYSTICK] = tx[old_joy];
        ty[EDIT_JOYSTICK] = ty[old_joy];
        ts[EDIT_JOYSTICK] = ts[old_joy];
        tx[old_joy] = -1.0f; ty[old_joy] = -1.0f; ts[old_joy] = 1.0f;
    }
    for (int i = 0; i < EDIT_COUNT; i++) {
        g_lay_x[i] = tx[i];
        g_lay_y[i] = ty[i];
        g_lay_s[i] = ts[i];
    }
}

static void layout_save_disk(void) {
    char path[1100];
    snprintf(path, sizeof path, "%s/custom_hud_layout.ini", config_hotfix_dir());
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "# BOTW Custom Action HUD Layout version=4 (index=norm_x,norm_y,scale)\n");
    for (int i = 0; i < EDIT_COUNT; i++) {
        fprintf(f, "ctl_%d=%.4f,%.4f,%.2f\n", i, g_lay_x[i], g_lay_y[i], g_lay_s[i]);
    }
    fclose(f);
}

static inline float cur_lay_x(int i) { layout_load_once(); return g_edit_active ? g_ed_x[i] : g_lay_x[i]; }
static inline float cur_lay_y(int i) { layout_load_once(); return g_edit_active ? g_ed_y[i] : g_lay_y[i]; }
static inline float cur_lay_s(int i) {
    layout_load_once();
    float s = g_edit_active ? g_ed_s[i] : g_lay_s[i];
    return (s >= 0.50f && s <= 2.00f) ? s : 1.0f;
}

// ---------------- Layout Geometry ----------------
extern "C" void widescreen_ui_rect(float disp_w, float disp_h, float *rx, float *ry, float *rw, float *rh);

static void hud_vp_rect(float disp_w, float disp_h, float *rx, float *ry, float *rw, float *rh, float *u) {
    widescreen_ui_rect(disp_w, disp_h, rx, ry, rw, rh);
    float ref_h = fminf(*rh, (*rw) * (9.0f / 16.0f));
    if (ref_h < 1.0f) ref_h = disp_h > 1.0f ? disp_h : 720.0f;
    *u = ref_h / 100.0f;
}

static bool flurry_prompt_screen_rect(float disp_w, float disp_h,
                                      float *out_lx, float *out_ly, float *out_lsz,
                                      float *out_ix, float *out_iy, float *out_ir,
                                      float *out_px0, float *out_py0, float *out_px1, float *out_py1) {
    float lx = 54.0f, ly = -220.0f, lsz = 32.64f;
    if (!native_flurry_rush_prompt(&lx, &ly, &lsz)) return false;
    float rx, ry, rw, rh, u;
    hud_vp_rect(disp_w, disp_h, &rx, &ry, &rw, &rh, &u);
    float k = (u * 100.0f) / 720.0f;
    float ix = rx + rw * 0.5f + lx * k;
    float iy = ry + rh * 0.5f - ly * k;
    float ir = fmaxf(14.0f, 0.58f * lsz * k);
    if (out_lx) *out_lx = lx;
    if (out_ly) *out_ly = ly;
    if (out_lsz) *out_lsz = lsz;
    if (out_ix) *out_ix = ix;
    if (out_iy) *out_iy = iy;
    if (out_ir) *out_ir = ir;
    if (out_px0) *out_px0 = ix - ir * 1.9f;
    if (out_py0) *out_py0 = iy - ir * 1.9f;
    if (out_px1) *out_px1 = ix + ir * 5.6f;
    if (out_py1) *out_py1 = iy + ir * 1.9f;
    return true;
}

static void trigger_flurry_y_locked(uint64_t now) {
    // Guarantee >= 36ms released gap between back-to-back TB_Y pulses so rapid taps never jam into held Y.
    uint64_t gap = 36;
    uint64_t t0 = (g_pulse_until[TB_Y] != 0 && now < g_pulse_until[TB_Y] + gap)
                      ? (g_pulse_until[TB_Y] + gap) : now;
    if (t0 - now > 180) t0 = now;
    pulse_button_locked(TB_Y, t0, 45);
    g_flurry_press_until = now + 135;
}

static void compute_joystick_rest(float w, float h, float *cx, float *cy, float *r) {
    float rx, ry, rw, rh, u;
    hud_vp_rect(w, h, &rx, &ry, &rw, &rh, &u);
    float sc = g_settings.touch_scale > 0.2f ? g_settings.touch_scale : 1.0f;
    *r = 13.2f * u * sc * cur_lay_s(EDIT_JOYSTICK);
    float lx = cur_lay_x(EDIT_JOYSTICK), ly = cur_lay_y(EDIT_JOYSTICK);
    if (lx >= 0.0f && ly >= 0.0f) {
        *cx = rx + lx * rw;
        *cy = ry + ly * rh;
    } else {
        *cx = rx + 15.5f * u;
        *cy = ry + rh - 25.0f * u;
    }
}

static void compute_buttons(float w, float h, HudBtnGeom out[SLOT_COUNT], bool talk_mode) {
    float rx, ry, rw, rh, u;
    hud_vp_rect(w, h, &rx, &ry, &rw, &rh, &u);
    float sc = g_settings.touch_scale > 0.2f ? g_settings.touch_scale : 1.0f;
    float main_r = 8.3f * u * sc;
    float small_r = 4.15f * u * sc;
    float arc_r = 18.8f * u * sc;
    float main_x = rx + rw - 23.0f * u;
    float main_y = ry + rh - 27.5f * u;

    auto set_btn = [&](int idx, float x, float y, float r, bool vis, float a_mul = 1.0f, float s_mul = 1.0f) {
        float lx = cur_lay_x(idx), ly = cur_lay_y(idx);
        if (lx >= 0.0f && ly >= 0.0f) { x = rx + lx * rw; y = ry + ly * rh; }
        out[idx] = {x, y, r * cur_lay_s(idx), vis, a_mul, s_mul};
    };
    auto arc_pos = [&](float deg, float *ox, float *oy) {
        float rad = deg * (PI_F / 180.0f);
        *ox = main_x + cosf(rad) * arc_r;
        *oy = main_y + sinf(rad) * arc_r;
    };

    set_btn(SLOT_MAIN, main_x, main_y, main_r, true);

    float bx, by;
    arc_pos(-16.0f, &bx, &by);   // East-NE: Crouch (or Dynamic Ride Gas / Horse Dash when riding)
    set_btn(SLOT_CROUCH, bx, by, small_r, !talk_mode);

    arc_pos(-52.0f, &bx, &by);   // Upper-right: Jump / Paraglider
    set_btn(SLOT_JUMP, bx, by, small_r, !talk_mode);

    arc_pos(-88.0f, &bx, &by);   // Top-center: Rune / Ability (GDT-gated: hidden until a rune is unlocked or riding horse)
    bool ability_vis = !talk_mode && (((g_runes_owned & 0xFFu) != 0) || g_game.is_riding);
    set_btn(SLOT_ABILITY, bx, by, small_r, ability_vis);

    arc_pos(-124.0f, &bx, &by);  // Upper-left: Stance Swap (action_bow <-> action_sword)
    set_btn(SLOT_STANCE_SWAP, bx, by, small_r, !talk_mode);

    arc_pos(-160.0f, &bx, &by);  // Upper-mid-left: Arrow Switch slider
    set_btn(SLOT_QUICK_ARROW, bx, by, small_r, !talk_mode);

    arc_pos(164.0f, &bx, &by);   // Lower-mid-left: Shield / Target
    set_btn(SLOT_SHIELD, bx, by, small_r, !talk_mode);
    g_slock_talk_mode = talk_mode;

    // Permanent Shield Lock toggle left of Shield (hidden when riding Master Cycle Zero)
    float sl_r = out[SLOT_SHIELD].r * 0.92f;
    set_btn(SLOT_SHIELD_LOCK, fmaxf(rx + sl_r * 1.25f, out[SLOT_SHIELD].x - out[SLOT_SHIELD].r * 2.38f),
            out[SLOT_SHIELD].y - out[SLOT_SHIELD].r * 0.08f, small_r * 0.92f,
            !talk_mode && !g_game.is_riding_bike);

    arc_pos(128.0f, &bx, &by);   // Lower-left: Context Weapon / Bow Switch
    set_btn(SLOT_QUICK_WEAP, bx, by, small_r, !talk_mode);

    // Outer bottom-right edge: borderless floating Horse Whistle (GDT-gated) + Master Cycle Zero to its left
    bool horse_vis = !talk_mode && g_game.horse_unlocked;
    set_btn(SLOT_HORSE, rx + rw - 5.8f * u, ry + rh - 10.8f * u, small_r * 0.94f, horse_vis);
    bool cycle_vis = !talk_mode && !g_game.is_riding_bike && ((g_runes_owned & (1u << 6)) != 0) && (fs_aoc_image() != nullptr);
    set_btn(SLOT_CYCLE, rx + rw - 14.8f * u, ry + rh - 10.8f * u, small_r * 0.94f, cycle_vis);

    // Dedicated right-side Master Cycle Zero Brake / Reverse / Drift beside Gas & Main (only while riding bike)
    set_btn(SLOT_BIKE_BRAKE, rx + rw - 13.4f * u, ry + rh - 19.0f * u, small_r * 0.96f,
            !talk_mode && g_game.is_riding_bike);

    // Separate contextual slots: Cancel (X for Bow/Throw/Rune) & Drop (Glide/Climb/Carry/Bomb)
    float jy_def = ry + rh - 25.0f * u, jr_def = 13.2f * u * sc;
    set_btn(SLOT_CANCEL, rx + 5.8f * u, jy_def - jr_def - 7.5f * u, small_r,
            !talk_mode && g_cancel_vis_t > 0.04f, g_cancel_vis_t, 0.84f + 0.16f * g_cancel_vis_t);
    set_btn(SLOT_DROP, rx + 16.5f * u, jy_def - jr_def - 7.5f * u, small_r,
            !talk_mode && g_drop_vis_t > 0.04f, g_drop_vis_t, 0.84f + 0.16f * g_drop_vis_t);
    arc_pos(20.0f, &bx, &by);    // Contextual Melee Weapon / Boomerang / Master Sword Beam Throw (TB_R)
    set_btn(SLOT_THROW, bx, by, small_r,
            !talk_mode && g_throw_vis_t > 0.04f, g_throw_vis_t, 0.84f + 0.16f * g_throw_vis_t);

    // Top-right horizontal menu shortcut row shifted cleanly past minimap & left temperature/time/sound gauges
    float mr = 2.65f * u;
    float m_gap = 5.9f * u;
    float my = ry + 5.2f * u;
    float end_x = rx + rw - 5.0f * u;
    if (g_theme.topbar_avoid_minimap) {
        float mmx, mmy, mmr;
        if (widescreen_minimap_at(w, h, &mmx, &mmy, &mmr)) {
            // Minimap's temperature, time, and sound gauges sit ~13.5u to the left of the minimap disc edge
            float safe_right = mmx - mmr - 13.8f * u;
            if (safe_right < end_x && safe_right > rx + m_gap * 5.6f) end_x = safe_right;
        }
    }
    const int m_slots[6] = {
        SLOT_MENU_HELMET, SLOT_MENU_CLOTH, SLOT_MENU_WEAPON,
        SLOT_MENU_BAG, SLOT_MENU_SETTING, SLOT_MENU_SCOPE
    };
    for (int i = 0; i < 6; i++) {
        float mx = end_x - (5 - i) * m_gap;
        bool vis = (!talk_mode || m_slots[i] == SLOT_MENU_SETTING);
        set_btn(m_slots[i], mx, my, mr, vis);
    }
    // Dynamic Map button (Castles / Divine Beasts / Dungeons / Pro HUD) neatly left of menu row
    set_btn(SLOT_DYNAMIC_MAP, fmaxf(rx + mr * 1.4f, out[SLOT_MENU_HELMET].x - m_gap * 1.05f),
            my, mr * 1.08f, !talk_mode && g_game.minimap_gone);
}

// Fixed 7-fin TOTK/Sheikah muscle-memory layout (360 / 7 = 51.4286 deg per fin).
// Top radial divider is anchored on 12 o'clock (-90 deg); Cryonis sits dead-center at 6 o'clock (+90 deg).
// Master Cycle Zero (rune 6) is completely excluded from the combat/utility wheel (handled by SLOT_CYCLE).
static constexpr int kWheelFinCount = 7;
static constexpr int kWheelSlotRune[kWheelFinCount] = {
    2,   // 0: Top-Left     (-115.71 deg) -> Magnesis
    3,   // 1: Top-Right    ( -64.29 deg) -> Stasis
    0,   // 2: Right        ( -12.86 deg) -> Remote Bomb (Round)
    1,   // 3: Bottom-Right ( +38.57 deg) -> Remote Bomb (Square)
    4,   // 4: Bottom       ( +90.00 deg) -> Cryonis
    5,   // 5: Bottom-Left  (+141.43 deg) -> Camera
    7,   // 6: Left         (+192.86 deg) -> Amiibo
};

static inline bool is_combat_rune(int r) {
    return r >= 0 && r < 8 && r != 6;
}

static inline float wheel_wedge_angle(int w) {
    constexpr float kStep = 2.0f * PI_F / (float)kWheelFinCount;
    float a = -PI_F * 0.5f + ((float)w - 0.5f) * kStep;
    while (a >  PI_F) a -= 2.0f * PI_F;
    while (a < -PI_F) a += 2.0f * PI_F;
    return a;
}

static inline float wrap_angle_pi(float a) {
    while (a >  PI_F) a -= 2.0f * PI_F;
    while (a < -PI_F) a += 2.0f * PI_F;
    return a;
}

static void fan_update_locked(float fx, float fy, float sx, float sy) {
    g_fan_n = kWheelFinCount;
    for (int w = 0; w < kWheelFinCount; w++) {
        int r = kWheelSlotRune[w];
        g_fan_items[w] = (is_combat_rune(r) && ((g_runes_owned >> r) & 1u) != 0) ? r : -1;
    }
    g_fan_items[7] = -1;

    float u = (g_disp_h > 1.0f ? g_disp_h : 1080.0f) / 100.0f;
    float deadzone = 1.35f * u;
    float dx = fx - sx;
    float dy = fy - sy;
    float dist = sqrtf(dx * dx + dy * dy);
    g_fan_drag_dist = dist;
    if (dist < deadzone) {
        g_fan_drag_active = false;
        g_fan_sel = -1;
        return;
    }

    float a = atan2f(dy, dx);
    g_fan_drag_active = true;
    g_fan_drag_angle = a;

    const float max_ang = 33.0f * (PI_F / 180.0f);
    const float hyst_ang = 2.4f * (PI_F / 180.0f);
    int prev_sel = g_fan_sel;
    int best = -1;
    float best_d = max_ang;
    for (int w = 0; w < kWheelFinCount; w++) {
        if (g_fan_items[w] < 0) continue;
        float d = fabsf(wrap_angle_pi(a - wheel_wedge_angle(w)));
        if (d <= best_d) {
            best_d = d;
            best = w;
        }
    }
    if (prev_sel >= 0 && prev_sel < kWheelFinCount && g_fan_items[prev_sel] >= 0) {
        float prev_d = fabsf(wrap_angle_pi(a - wheel_wedge_angle(prev_sel)));
        if (prev_d <= max_ang + hyst_ang) {
            if (best < 0 || best == prev_sel || !(best_d < prev_d - hyst_ang)) {
                best = prev_sel;
            }
        }
    }
    g_fan_sel = best;
}

static int wheel_place(int rune) {
    int p = 0;
    for (int i = 0; i < rune; i++) p += (g_runes_owned >> i) & 1;
    return p;
}

static void wheel_steps_locked(float x, bool start, uint64_t now) {
    float step = WHEEL_STEP * g_disp_w;
    if (start) { g_wheel_base = x; g_wheel_pending = 0; }
    while (x - g_wheel_base >= step) { g_wheel_pending++; g_wheel_base += step; }
    while (g_wheel_base - x >= step) { g_wheel_pending--; g_wheel_base -= step; }
    if (now >= g_flick_gap_until && g_wheel_pending) {
        g_flick_dir = g_wheel_pending > 0 ? 1 : -1;
        g_wheel_pending -= g_flick_dir;
        g_flick_until = now + FLICK_MS;
        g_flick_gap_until = g_flick_until + FLICK_MS;
    }
}

static bool sprint_lock_allowed_locked(void) {
    if (g_game.is_gliding || g_game.is_climbing || g_game.is_swimming ||
        g_game.is_carrying || g_game.is_riding || g_bomb_in_hand ||
        (g_rune_active_mode && !g_bomb_armed)) {
        return false;
    }
    for (int i = 0; i < g_nfingers; i++) {
        const FingerState &fs = g_fingers[i];
        if (!fs.suppressed && (fs.is_bow_draw || fs.is_throw_main || fs.is_throw_hold))
            return false;
    }
    return true;
}

static void stick_update_locked(float w, float h, uint64_t now_ms) {
    if (!sprint_lock_allowed_locked()) {
        g_sprint_locked = false;
        g_sprint_zone_enter_ms = 0;
        return;
    }
    float jx, jy, R;
    compute_joystick_rest(w, h, &jx, &jy, &R);
    float dx = g_stick_kx - g_stick_cx;
    float dy = g_stick_ky - g_stick_cy;
    float d = sqrtf(dx * dx + dy * dy);

    // Highly resistive Sprint Lock: dy <= -1.62*R, radial d >= 1.65*R, |dx| <= 0.44*R held ~180ms
    bool in_latch_zone = (d >= R * 1.65f) && (dy <= -R * 1.62f) && (fabsf(dx) <= R * 0.44f);
    if (!g_sprint_locked) {
        if (in_latch_zone) {
            if (!g_sprint_zone_enter_ms) g_sprint_zone_enter_ms = now_ms;
            else if (now_ms - g_sprint_zone_enter_ms >= SPRINT_LOCK_HOLD_MS) g_sprint_locked = true;
        } else {
            g_sprint_zone_enter_ms = 0;
        }
    } else {
        if (dy > -R * 1.25f || fabsf(dx) > R * 0.62f) {
            g_sprint_locked = false;
            g_sprint_zone_enter_ms = 0;
        }
    }
}

static int slot_to_default_bit(int slot) {
    switch (slot) {
    case SLOT_SHIELD:     return TB_ZL;
    case SLOT_JUMP:       return TB_X;
    case SLOT_HORSE:      return TB_DOWN;
    case SLOT_CROUCH:     return TB_LSTICK;
    case SLOT_BIKE_BRAKE: return TB_B;
    case SLOT_MENU_SCOPE: return TB_RSTICK;
    default:              return -1;
    }
}

// ---------------- Draw Helpers ----------------
static ImTextureID g_tex_switch_shield = 0;
static bool g_tex_switch_shield_tried = false;
static bool g_swap_arrow_to_shield_icon = false;
static FILE *open_ui_asset_file(const char *filename) {
    char path[1100];
    const char *hub = config_hotfix_dir();
    if (hub && *hub) {
        snprintf(path, sizeof path, "%s/ui_assets/%s", hub, filename);
        if (FILE *fp = fopen(path, "rb")) return fp;
    }
    const char *res = getenv("LARECOMP_RES_DIR");
    if (res && *res) {
        snprintf(path, sizeof path, "%s/ui_assets/%s", res, filename);
        if (FILE *fp = fopen(path, "rb")) return fp;
    }
    snprintf(path, sizeof path, "/storage/emulated/0/Download/BOTWRecompHotfix/ui_assets/%s", filename);
    if (FILE *fp = fopen(path, "rb")) return fp;
    snprintf(path, sizeof path, "ui_assets/%s", filename);
    return fopen(path, "rb");
}

static void load_switch_shield_tex_once(void) {
    if (g_tex_switch_shield_tried) return;
    g_tex_switch_shield_tried = true;
    FILE *fp = open_ui_asset_file("switch_shield.rgba");
    if (!fp) return;
    uint32_t wh[2] = {0, 0};
    if (fread(wh, 4, 2, fp) == 2 && wh[0] > 0 && wh[0] <= 1024 && wh[1] > 0 && wh[1] <= 1024) {
        size_t nb = (size_t)wh[0] * (size_t)wh[1] * 4u;
        void *buf = malloc(nb);
        if (buf) {
            if (fread(buf, 1, nb, fp) == nb) {
                g_tex_switch_shield = (ImTextureID)vk_imgui_texture_rgba(buf, (int)wh[0], (int)wh[1]);
            }
            free(buf);
        }
    }
    fclose(fp);
}

static bool g_shield_locked = false;

static bool shield_lock_allowed_locked(void) {
    if (g_slock_talk_mode || g_game.is_climbing || g_game.is_gliding ||
        g_game.is_swimming || g_game.is_carrying || g_bomb_in_hand ||
        g_game.is_riding_bike || (g_rune_active_mode && g_rune_active_idx >= 2)) {
        return false;
    }
    return true;
}

static bool g_force_white_rune_icon = false;

static ImTextureID g_atlas_rune_color = 0;
static bool g_atlas_rune_color_tried = false;
static void load_colored_rune_atlas_once(void) {
    if (g_atlas_rune_color_tried) return;
    g_atlas_rune_color_tried = true;
    FILE *fp = open_ui_asset_file("wheel_runes_color.rgba");
    if (!fp) return;
    uint32_t wh[2] = {0, 0};
    if (fread(wh, 4, 2, fp) == 2 && wh[0] > 0 && wh[0] <= 2048 && wh[1] > 0 && wh[1] <= 2048) {
        size_t nb = (size_t)wh[0] * (size_t)wh[1] * 4u;
        void *buf = malloc(nb);
        if (buf) {
            if (fread(buf, 1, nb, fp) == nb) {
                g_atlas_rune_color = (ImTextureID)vk_imgui_texture_rgba_crisp(buf, (int)wh[0], (int)wh[1]);
            }
            free(buf);
        }
    }
    fclose(fp);
}

static void draw_atlas_quad(ImDrawList *dl, ImTextureID tex, const AtlasRect &uv,
                            float cx, float cy, float half_sz, ImU32 col) {
    if (g_swap_arrow_to_shield_icon) {
        const auto &_au = g_uv_sprite[AST_SWITCH_ARROW];
        if (tex == g_atlas_sprite && _au.valid &&
            uv.u0 == _au.u0 && uv.v0 == _au.v0 && uv.u1 == _au.u1 && uv.v1 == _au.v1) {
            load_switch_shield_tex_once();
            if (g_tex_switch_shield) {
                auto _full = _au;
                _full.u0 = 0.0f; _full.v0 = 0.0f; _full.u1 = 1.0f; _full.v1 = 1.0f; _full.valid = true;
                g_swap_arrow_to_shield_icon = false;
                draw_atlas_quad(dl, g_tex_switch_shield, _full, cx, cy, half_sz, col);
                g_swap_arrow_to_shield_icon = true;
                return;
            }
        }
        const auto &_ag = g_uv_glow[AST_SWITCH_ARROW];
        if (tex == g_atlas_glow && _ag.valid &&
            uv.u0 == _ag.u0 && uv.v0 == _ag.v0 && uv.u1 == _ag.u1 && uv.v1 == _ag.v1) {
            return;
        }
    }
    if (!g_force_white_rune_icon && tex == g_atlas_sprite) {
        load_colored_rune_atlas_once();
        if (g_atlas_rune_color) {
            for (int _r = 0; _r < 8; _r++) {
                const auto &_ru = g_uv_sprite[AST_RUNE_0 + _r];
                if (_ru.valid && uv.u0 == _ru.u0 && uv.v0 == _ru.v0 &&
                    uv.u1 == _ru.u1 && uv.v1 == _ru.v1) {
                    auto _cuv = _ru;
                    _cuv.u0 = (float)(_r % 4) * 0.25f;
                    _cuv.v0 = (float)(_r / 4) * 0.50f;
                    _cuv.u1 = _cuv.u0 + 0.25f;
                    _cuv.v1 = _cuv.v0 + 0.50f;
                    // Preserve full original rune colors (not washed by biome tint) while respecting opacity
                    ImU32 _ccol = (col & 0xFF000000u) | 0x00FFFFFFu;
                    draw_atlas_quad(dl, g_atlas_rune_color, _cuv, cx, cy, half_sz, _ccol);
                    return;
                }
            }
        }
    }

    if (!tex || !uv.valid) return;
    dl->AddImage(tex, ImVec2(cx - half_sz, cy - half_sz), ImVec2(cx + half_sz, cy + half_sz),
                 ImVec2(uv.u0, uv.v0), ImVec2(uv.u1, uv.v1), col);
}

static ImU32 col32(float r, float g, float b, float a) {
    return IM_COL32((int)clampf(r, 0.0f, 255.0f), (int)clampf(g, 0.0f, 255.0f),
                    (int)clampf(b, 0.0f, 255.0f), (int)clampf(a, 0.0f, 255.0f));
}

// Minimalist organic button renderer:
// - ZERO dark/black circle fills at rest; subtle dark backing fades in ONLY while pressed/held.
// - Border/cutout ring directly tinted by border_rgb (accent or calm 4.0s durability crimson).
// - Inner gameplay icons ALWAYS pure white (#FFFFFF); optional glow halo behind icon on active/element/charge.
static void draw_organic_button(ImDrawList *dl, const HudBtnGeom &g,
                                ImTextureID ring_tex, const AtlasRect &ring_uv,
                                ImTextureID glow_ring_tex, const AtlasRect &glow_ring_uv,
                                int icon_ast, float press_t, float vis_op, const float border_rgb[3],
                                const float icon_glow_rgb[3], bool warn_breathe, float warn_wave,
                                bool is_big_main, float icon_scale_mul = 1.0f,
                                float extra_rim_boost = 0.0f, bool draw_icon_glow = false,
                                float icon_glow_strength = 0.0f, float active_backing = 0.0f) {
    if (!g.visible || g.alpha_mul <= 0.01f) return;
    float a_eff = vis_op * g.alpha_mul;
    float r = g.r * g.scale * (1.0f + 0.05f * press_t);
    ImVec2 c(g.x, g.y);

    // 1. Dark translucent backing ONLY fades in while actively pressed/held/selected (zero muddy circle at rest)
    float back_a = fmaxf(86.0f * press_t, 118.0f * active_backing);
    if (back_a > 1.5f) {
        dl->AddCircleFilled(c, r * 0.90f, col32(10, 12, 16, back_a * a_eff), 36);
    }
    if (is_big_main && (press_t > 0.02f || extra_rim_boost > 0.02f)) {
        float rad_a = (26.0f * press_t + 36.0f * extra_rim_boost) * a_eff;
        dl->AddCircleFilled(c, r * 0.84f, col32(icon_glow_rgb[0], icon_glow_rgb[1], icon_glow_rgb[2], rad_a), 32);
    }

    // 2. Border color (directly multiplied onto textured/cutout ring)
    float act_t = fmaxf(press_t, extra_rim_boost);
    float br = border_rgb[0], bg = border_rgb[1], bb = border_rgb[2];
    if (act_t > 0.01f) {
        br = lerpf(br, fminf(255.0f, br * 1.15f + 22.0f), act_t);
        bg = lerpf(bg, fminf(255.0f, bg * 1.15f + 22.0f), act_t);
        bb = lerpf(bb, fminf(255.0f, bb * 1.15f + 22.0f), act_t);
    }
    if (warn_breathe) {
        float wt = 0.92f * warn_wave;
        br = lerpf(br, 212.0f, wt);
        bg = lerpf(bg, 65.0f,  wt);
        bb = lerpf(bb, 22.0f,  wt);
    }

    float glow_r = r * (is_big_main ? 1.18f : 1.16f);
    float ring_draw_r = r * (is_big_main ? 1.16f : 1.14f);
    // Scale small button inner icons boldly (~82-86% of ring diameter) so they cross into enso cutout breaks
    float icon_draw_r = r * (is_big_main ? 0.74f : 0.98f) * icon_scale_mul;

    // 3. Tight rim-glow halo strictly while pressed/boosted/warning (zero white ghosting inside buttons at rest)
    if (glow_ring_tex && glow_ring_uv.valid) {
        float ga = (0.36f * press_t + 0.30f * extra_rim_boost) * a_eff;
        if (warn_breathe) ga = fmaxf(ga, (0.14f + 0.62f * warn_wave) * a_eff);
        if (ga > 0.01f) {
            draw_atlas_quad(dl, glow_ring_tex, glow_ring_uv, g.x, g.y, glow_r,
                            col32(br, bg, bb, 255.0f * ga));
        }
    }

    // 4. Directly tinted organic / cutout ring sprite (no ring if ring_tex == 0, e.g. floating Horse/Cycle)
    if (ring_tex && ring_uv.valid) {
        float frame_a = (210.0f + 45.0f * act_t) * a_eff;
        draw_atlas_quad(dl, ring_tex, ring_uv, g.x, g.y, ring_draw_r, col32(br, bg, bb, frame_a));
    }

    // 5. Optional colored glow halo behind inner icon (also boosted in vivid crimson on durability warning)
    bool do_iglow = (icon_ast >= 0 && g_uv_glow[icon_ast].valid) &&
                    ((draw_icon_glow && icon_glow_strength > 0.02f) || (warn_breathe && warn_wave > 0.05f));
    if (do_iglow) {
        float gr = warn_breathe ? lerpf(icon_glow_rgb[0], 212.0f, warn_wave) : icon_glow_rgb[0];
        float gg = warn_breathe ? lerpf(icon_glow_rgb[1], 65.0f,  warn_wave) : icon_glow_rgb[1];
        float gb = warn_breathe ? lerpf(icon_glow_rgb[2], 22.0f,  warn_wave) : icon_glow_rgb[2];
        float gs = fmaxf(draw_icon_glow ? icon_glow_strength : 0.0f, warn_breathe ? 0.75f * warn_wave : 0.0f);
        draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[icon_ast], g.x, g.y, icon_draw_r * 1.14f,
                        col32(gr, gg, gb, 255.0f * clampf(gs, 0.0f, 0.88f) * a_eff));
    }

    // 6. Inner icon pure white (#FFFFFF) normally; flashes #d44116 when badly damaged
    if (icon_ast >= 0 && g_uv_sprite[icon_ast].valid) {
        float icon_a = (238.0f + 17.0f * act_t) * a_eff;
        float ir = 255.0f, ig = 255.0f, ib = 255.0f;
        if (warn_breathe) {
            float iwt = 0.88f * warn_wave;
            ir = lerpf(255.0f, 212.0f, iwt);
            ig = lerpf(255.0f, 65.0f,  iwt);
            ib = lerpf(255.0f, 22.0f,  iwt);
        }
        draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[icon_ast], g.x, g.y, icon_draw_r,
                        col32(ir, ig, ib, icon_a));
    }
}

static const char *const kRuneFullName[8] = {
    "Remote Bomb (Round)", "Remote Bomb (Square)", "Magnesis", "Stasis",
    "Cryonis", "Camera", "Master Cycle Zero", "Amiibo"
};

static void draw_wheel_radial_dim(ImDrawList *dl, float cx, float cy, float r_solid, float r_fade, float alpha_01) {
    if (alpha_01 <= 0.005f) return;
    constexpr int SEG = 48;
    const ImU32 c_in = col32(0.0f, 0.0f, 0.0f, 255.0f * 0.14f * alpha_01);
    const ImU32 c_out = col32(0.0f, 0.0f, 0.0f, 0.0f);
    const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();

    dl->PrimReserve(SEG * 9, 1 + 2 * SEG);
    const ImDrawIdx base = (ImDrawIdx)dl->_VtxCurrentIdx;
    dl->_VtxWritePtr[0].pos = ImVec2(cx, cy);
    dl->_VtxWritePtr[0].uv = uv;
    dl->_VtxWritePtr[0].col = c_in;
    dl->_VtxWritePtr++;

    for (int i = 0; i < SEG; i++) {
        float a = (2.0f * PI_F * (float)i) / (float)SEG;
        float cs = cosf(a), sn = sinf(a);
        dl->_VtxWritePtr[0].pos = ImVec2(cx + cs * r_solid, cy + sn * r_solid);
        dl->_VtxWritePtr[0].uv = uv;
        dl->_VtxWritePtr[0].col = c_in;
        dl->_VtxWritePtr++;
    }
    for (int i = 0; i < SEG; i++) {
        float a = (2.0f * PI_F * (float)i) / (float)SEG;
        float cs = cosf(a), sn = sinf(a);
        dl->_VtxWritePtr[0].pos = ImVec2(cx + cs * r_fade, cy + sn * r_fade);
        dl->_VtxWritePtr[0].uv = uv;
        dl->_VtxWritePtr[0].col = c_out;
        dl->_VtxWritePtr++;
    }

    for (int i = 0; i < SEG; i++) {
        int j = (i + 1) % SEG;
        ImDrawIdx i0 = (ImDrawIdx)(base + 1 + i);
        ImDrawIdx i1 = (ImDrawIdx)(base + 1 + j);
        ImDrawIdx o0 = (ImDrawIdx)(base + 1 + SEG + i);
        ImDrawIdx o1 = (ImDrawIdx)(base + 1 + SEG + j);
        dl->_IdxWritePtr[0] = base; dl->_IdxWritePtr[1] = i0; dl->_IdxWritePtr[2] = i1;
        dl->_IdxWritePtr[3] = i0;   dl->_IdxWritePtr[4] = o0; dl->_IdxWritePtr[5] = o1;
        dl->_IdxWritePtr[6] = i0;   dl->_IdxWritePtr[7] = o1; dl->_IdxWritePtr[8] = i1;
        dl->_IdxWritePtr += 9;
    }
    dl->_VtxCurrentIdx += (ImDrawIdx)(1 + 2 * SEG);
}

static int build_parallel_wedge_poly(ImVec2 *out, float cx, float cy, float r_in, float r_out,
                                     float am, float half_slot_rad, float radial_inset_px, int arc_steps) {
    float a0_out = am - half_slot_rad + radial_inset_px / fmaxf(r_out, 1.0f);
    float a1_out = am + half_slot_rad - radial_inset_px / fmaxf(r_out, 1.0f);
    float a0_in  = am - half_slot_rad + radial_inset_px / fmaxf(r_in,  1.0f);
    float a1_in  = am + half_slot_rad - radial_inset_px / fmaxf(r_in,  1.0f);
    if (a1_out <= a0_out) { a0_out = a1_out = am; }
    if (a1_in  <= a0_in)  { a0_in  = a1_in  = am; }
    int idx = 0;
    for (int i = 0; i <= arc_steps; i++) {
        float t = (float)i / (float)arc_steps;
        float a = a0_out + (a1_out - a0_out) * t;
        out[idx++] = ImVec2(cx + cosf(a) * r_out, cy + sinf(a) * r_out);
    }
    for (int i = arc_steps; i >= 0; i--) {
        float t = (float)i / (float)arc_steps;
        float a = a0_in + (a1_in - a0_in) * t;
        out[idx++] = ImVec2(cx + cosf(a) * r_in, cy + sinf(a) * r_in);
    }
    return idx;
}

static void draw_wedge_glass_core(ImDrawList *dl, float cx, float cy, float r_in, float r_out,
                                  float am, float half_slot_rad, float radial_inset_px,
                                  int arc_steps, ImU32 c_in, ImU32 c_out) {
    float a0_out = am - half_slot_rad + radial_inset_px / fmaxf(r_out, 1.0f);
    float a1_out = am + half_slot_rad - radial_inset_px / fmaxf(r_out, 1.0f);
    float a0_in  = am - half_slot_rad + radial_inset_px / fmaxf(r_in,  1.0f);
    float a1_in  = am + half_slot_rad - radial_inset_px / fmaxf(r_in,  1.0f);
    if (a1_out <= a0_out || a1_in <= a0_in) return;
    const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
    const int vcount = (arc_steps + 1) * 2;
    const int icount = arc_steps * 6;
    dl->PrimReserve(icount, vcount);
    const ImDrawIdx base = (ImDrawIdx)dl->_VtxCurrentIdx;
    for (int i = 0; i <= arc_steps; i++) {
        float t = (float)i / (float)arc_steps;
        float ao = a0_out + (a1_out - a0_out) * t;
        float ai = a0_in  + (a1_in  - a0_in)  * t;
        dl->_VtxWritePtr[0].pos = ImVec2(cx + cosf(ao) * r_out, cy + sinf(ao) * r_out);
        dl->_VtxWritePtr[0].uv = uv;
        dl->_VtxWritePtr[0].col = c_out;
        dl->_VtxWritePtr[1].pos = ImVec2(cx + cosf(ai) * r_in, cy + sinf(ai) * r_in);
        dl->_VtxWritePtr[1].uv = uv;
        dl->_VtxWritePtr[1].col = c_in;
        dl->_VtxWritePtr += 2;
    }
    for (int i = 0; i < arc_steps; i++) {
        ImDrawIdx o0 = (ImDrawIdx)(base + i * 2);
        ImDrawIdx i0 = (ImDrawIdx)(base + i * 2 + 1);
        ImDrawIdx o1 = (ImDrawIdx)(base + (i + 1) * 2);
        ImDrawIdx i1 = (ImDrawIdx)(base + (i + 1) * 2 + 1);
        dl->_IdxWritePtr[0] = o0; dl->_IdxWritePtr[1] = o1; dl->_IdxWritePtr[2] = i1;
        dl->_IdxWritePtr[3] = o0; dl->_IdxWritePtr[4] = i1; dl->_IdxWritePtr[5] = i0;
        dl->_IdxWritePtr += 6;
    }
    dl->_VtxCurrentIdx += (ImDrawIdx)vcount;
}

static void draw_wedge_gutter_frame(ImDrawList *dl, const ImVec2 *outer_pts, const ImVec2 *inner_pts,
                                    int npts, ImU32 col) {
    if (npts < 4 || (col >> 24) == 0) return;
    const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
    const int vcount = npts * 2;
    const int icount = npts * 6;
    dl->PrimReserve(icount, vcount);
    const ImDrawIdx base = (ImDrawIdx)dl->_VtxCurrentIdx;
    for (int i = 0; i < npts; i++) {
        dl->_VtxWritePtr[0].pos = outer_pts[i];
        dl->_VtxWritePtr[0].uv = uv;
        dl->_VtxWritePtr[0].col = col;
        dl->_VtxWritePtr[1].pos = inner_pts[i];
        dl->_VtxWritePtr[1].uv = uv;
        dl->_VtxWritePtr[1].col = col;
        dl->_VtxWritePtr += 2;
    }
    for (int i = 0; i < npts; i++) {
        int j = (i + 1) % npts;
        ImDrawIdx o0 = (ImDrawIdx)(base + i * 2);
        ImDrawIdx i0 = (ImDrawIdx)(base + i * 2 + 1);
        ImDrawIdx o1 = (ImDrawIdx)(base + j * 2);
        ImDrawIdx i1 = (ImDrawIdx)(base + j * 2 + 1);
        dl->_IdxWritePtr[0] = o0; dl->_IdxWritePtr[1] = o1; dl->_IdxWritePtr[2] = i1;
        dl->_IdxWritePtr[3] = o0; dl->_IdxWritePtr[4] = i1; dl->_IdxWritePtr[5] = i0;
        dl->_IdxWritePtr += 6;
    }
    dl->_VtxCurrentIdx += (ImDrawIdx)vcount;
}

static int wheel_wedge_for_rune(int rune_id) {
    if (!is_combat_rune(rune_id)) return -1;
    for (int w = 0; w < kWheelFinCount; w++) {
        if (kWheelSlotRune[w] == rune_id) return w;
    }
    return -1;
}

static void draw_fin_sheen_band(ImDrawList *dl, float cx, float cy, float r_in, float r_out,
                                float a0, float a1, int arc_steps, ImU32 c_in, ImU32 c_out) {
    const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
    const int vcount = (arc_steps + 1) * 2;
    const int icount = arc_steps * 6;
    dl->PrimReserve(icount, vcount);
    const ImDrawIdx base = (ImDrawIdx)dl->_VtxCurrentIdx;
    for (int i = 0; i <= arc_steps; i++) {
        float a = a0 + (a1 - a0) * ((float)i / (float)arc_steps);
        float cs = cosf(a), sn = sinf(a);
        dl->_VtxWritePtr[0].pos = ImVec2(cx + cs * r_out, cy + sn * r_out);
        dl->_VtxWritePtr[0].uv = uv;
        dl->_VtxWritePtr[0].col = c_out;
        dl->_VtxWritePtr[1].pos = ImVec2(cx + cs * r_in, cy + sn * r_in);
        dl->_VtxWritePtr[1].uv = uv;
        dl->_VtxWritePtr[1].col = c_in;
        dl->_VtxWritePtr += 2;
    }
    for (int i = 0; i < arc_steps; i++) {
        ImDrawIdx o0 = (ImDrawIdx)(base + i * 2);
        ImDrawIdx i0 = (ImDrawIdx)(base + i * 2 + 1);
        ImDrawIdx o1 = (ImDrawIdx)(base + (i + 1) * 2);
        ImDrawIdx i1 = (ImDrawIdx)(base + (i + 1) * 2 + 1);
        dl->_IdxWritePtr[0] = o0; dl->_IdxWritePtr[1] = o1; dl->_IdxWritePtr[2] = i1;
        dl->_IdxWritePtr[3] = o0; dl->_IdxWritePtr[4] = i1; dl->_IdxWritePtr[5] = i0;
        dl->_IdxWritePtr += 6;
    }
    dl->_VtxCurrentIdx += (ImDrawIdx)vcount;
}

static void draw_fin_swirl_tex(ImDrawList *dl, float cx, float cy, float r_in, float r_out,
                               float a0, float a1, int arc_steps, ImU32 col) {
    if (!g_atlas_cutout || !g_uv_cutout[CUT_WHEEL_SWIRL].valid) return;
    const AtlasRect &uv = g_uv_cutout[CUT_WHEEL_SWIRL];
    float inv_span = 1.0f / fmaxf(1.0f, r_out * 2.0f);
    auto uv_at = [&](const ImVec2 &p) {
        float nx = clampf((p.x - (cx - r_out)) * inv_span, 0.0f, 1.0f);
        float ny = clampf((p.y - (cy - r_out)) * inv_span, 0.0f, 1.0f);
        return ImVec2(lerpf(uv.u0, uv.u1, nx), lerpf(uv.v0, uv.v1, ny));
    };
    for (int i = 0; i < arc_steps; i++) {
        float t0 = (float)i / (float)arc_steps;
        float t1 = (float)(i + 1) / (float)arc_steps;
        float ang0 = lerpf(a0, a1, t0), ang1 = lerpf(a0, a1, t1);
        float c0 = cosf(ang0), s0 = sinf(ang0), c1 = cosf(ang1), s1 = sinf(ang1);
        ImVec2 o0(cx + c0 * r_out, cy + s0 * r_out);
        ImVec2 o1(cx + c1 * r_out, cy + s1 * r_out);
        ImVec2 i1(cx + c1 * r_in,  cy + s1 * r_in);
        ImVec2 i0(cx + c0 * r_in,  cy + s0 * r_in);
        dl->AddImageQuad(g_atlas_cutout, o0, o1, i1, i0,
                         uv_at(o0), uv_at(o1), uv_at(i1), uv_at(i0), col);
    }
}

static void draw_rune_fan(ImDrawList *dl, ImFont *font, float disp_w, float disp_h,
                          float dt, float base_vis_op, uint64_t now_ms) {
    (void)font;
    pthread_mutex_lock(&g_lock);
    bool open = g_fan_open;
    int sel = g_fan_sel;
    int items[8];
    memcpy(items, g_fan_items, sizeof items);
    int rnow = g_rune_now;
    int last_combat = g_last_combat_rune;
    uint32_t owned = g_runes_owned;
    bool drag_act = g_fan_drag_active;
    float drag_ang = g_fan_drag_angle;
    float drag_dist = g_fan_drag_dist;
    int flash_wedge = g_wheel_flash_wedge;
    uint64_t flash_t0 = g_wheel_flash_t0;
    uint64_t flash_until = g_wheel_flash_until;
    if (flash_wedge >= 0 && now_ms >= flash_until) {
        g_wheel_flash_wedge = -1;
        flash_wedge = -1;
    }
    pthread_mutex_unlock(&g_lock);

    bool flash_active = (flash_wedge >= 0 && flash_wedge < kWheelFinCount && now_ms < flash_until);
    float flash_t = 0.0f;
    if (flash_active && flash_until > flash_t0) {
        float lin = 1.0f - (float)(now_ms - flash_t0) / (float)(flash_until - flash_t0);
        flash_t = clampf(lin * lin, 0.0f, 1.0f);
    }

    int display_rune = is_combat_rune(rnow) ? rnow : last_combat;

    float open_step = dt / 0.10f;
    if (open) {
        g_wheel_open_t = clampf(g_wheel_open_t + open_step, 0.0f, 1.0f);
        if (sel >= 0 && sel < kWheelFinCount && items[sel] >= 0) g_wheel_last_rune = items[sel];
        else if (is_combat_rune(display_rune)) g_wheel_last_rune = display_rune;
    } else {
        g_wheel_open_t = clampf(g_wheel_open_t - open_step, 0.0f, 1.0f);
    }
    if (g_wheel_open_t <= 0.005f && !open && !flash_active) {
        for (int w = 0; w < 8; w++) g_wheel_hover_t[w] = 0.0f;
        g_wheel_last_rune = -1;
        g_wheel_arrow_vel = 0.0f;
        g_wheel_arrow_len_t = 0.0f;
        g_wheel_arrow_init = false;
        g_wheel_arrow_wedge = -1;
        g_wheel_r_cur = g_wheel_r_vel = 0.0f;
        return;
    }

    float u = disp_h / 100.0f;
    int cur_wedge = wheel_wedge_for_rune(display_rune);
    int hov_wedge = (open && sel >= 0 && sel < kWheelFinCount && items[sel] >= 0) ? sel : -1;
    int active_wedge = (hov_wedge >= 0) ? hov_wedge : cur_wedge;

    float hk = clampf(dt * 22.0f, 0.0f, 1.0f);
    for (int w = 0; w < kWheelFinCount; w++) {
        bool is_hov = open && (w == active_wedge) && (items[w] >= 0);
        float tgt_h = is_hov ? 1.0f : (flash_active && w == flash_wedge ? 0.90f * flash_t : 0.0f);
        g_wheel_hover_t[w] = lerpf(g_wheel_hover_t[w], tgt_h, hk);
    }

    // Damped elastic spring for center-anchored pointer
    if (open && !g_wheel_arrow_init) {
        g_wheel_arrow_wedge = hov_wedge;
        g_wheel_arrow_angle = (active_wedge >= 0) ? wheel_wedge_angle(active_wedge) : -PI_F * 0.5f;
        g_wheel_arrow_vel = 0.0f;
        g_wheel_r_cur = 0.0f;
        g_wheel_r_vel = 0.0f;
        g_wheel_arrow_init = true;
    }

    float r_tgt = 0.0f;
    float ang_tgt = g_wheel_arrow_angle;
    bool has_ang_tgt = false;

    if (open && drag_act) {
        float raw_pull = (drag_dist - 0.90f * u) / (3.85f * u);
        if (raw_pull <= 1.0f) {
            r_tgt = clampf(raw_pull, 0.16f, 1.0f);
        } else {
            r_tgt = 1.0f + 0.10f * tanhf((raw_pull - 1.0f) * 1.4f);
        }
        if (hov_wedge >= 0) {
            float wa = wheel_wedge_angle(hov_wedge);
            ang_tgt = wrap_angle_pi(wa + 0.20f * wrap_angle_pi(drag_ang - wa));
            has_ang_tgt = true;
            if (hov_wedge != g_wheel_arrow_wedge && g_wheel_r_cur > 0.25f) {
                g_wheel_r_vel += 1.65f;
            }
            g_wheel_arrow_wedge = hov_wedge;
        } else {
            ang_tgt = drag_ang;
            has_ang_tgt = true;
            g_wheel_arrow_wedge = -1;
        }
    } else {
        r_tgt = 0.0f;
        g_wheel_arrow_wedge = -1;
    }

    {
        float clamped_dt = clampf(dt, 0.001f, 0.05f);
        float sub_dt = clamped_dt * 0.25f;
        constexpr float kRad = 320.0f, cRad = 13.5f;
        constexpr float kAng = 420.0f, cAng = 15.5f;
        for (int si = 0; si < 4; si++) {
            float r_acc = kRad * (r_tgt - g_wheel_r_cur) - cRad * g_wheel_r_vel;
            g_wheel_r_vel += r_acc * sub_dt;
            g_wheel_r_cur += g_wheel_r_vel * sub_dt;
            if (g_wheel_r_cur < 0.0f) { g_wheel_r_cur = 0.0f; g_wheel_r_vel *= -0.35f; }
            if (g_wheel_r_cur > 1.24f) { g_wheel_r_cur = 1.24f; g_wheel_r_vel *= -0.25f; }

            if (has_ang_tgt) {
                if (g_wheel_r_cur < 0.08f && fabsf(g_wheel_r_vel) < 0.5f) {
                    g_wheel_arrow_angle = ang_tgt;
                    g_wheel_arrow_vel = 0.0f;
                } else {
                    float a_err = wrap_angle_pi(ang_tgt - g_wheel_arrow_angle);
                    float a_acc = kAng * a_err - cAng * g_wheel_arrow_vel;
                    g_wheel_arrow_vel += a_acc * sub_dt;
                    g_wheel_arrow_angle = wrap_angle_pi(g_wheel_arrow_angle + g_wheel_arrow_vel * sub_dt);
                }
            }
        }
        g_wheel_arrow_len_t = g_wheel_r_cur;
    }

    float open_vis = fmaxf(g_wheel_open_t, flash_active ? 0.65f * flash_t : 0.0f);
    float ease = 1.0f - (1.0f - open_vis) * (1.0f - open_vis);
    float anim_scale = lerpf(0.86f, 1.0f, ease);
    float wheel_a = base_vis_op * ease;

    float cx = disp_w * 0.5f;
    float cy = disp_h * 0.475f;
    float inner_r = 9.6f * u * anim_scale;
    float outer_r = 21.4f * u * anim_scale;

    constexpr int ARC_STEPS = 36;
    ImVec2 pts_outer[2 * (ARC_STEPS + 1)];
    ImVec2 pts_inner[2 * (ARC_STEPS + 1)];

    // 7 equal fins (51.4286 deg each), uniform 3-4 px transparent radial gaps, 3-4 px look-through rim gutter
    constexpr float kHalfSlotRad = (180.0f / (float)kWheelFinCount) * (PI_F / 180.0f);
    const float half_gap_px = clampf(0.17f * u, 1.55f, 2.15f);
    const float gutter_px   = clampf(0.34f * u, 3.10f, 4.20f);
    const float outer_bw    = clampf(0.135f * u, 1.25f, 1.55f);
    const float inner_bw    = clampf(0.095f * u, 0.95f, 1.15f);

    auto draw_wedge = [&](int w) {
        int r_id = kWheelSlotRune[w];
        bool unlocked = open ? (items[w] >= 0) : (is_combat_rune(r_id) && ((owned >> r_id) & 1u) != 0);
        float ht = unlocked ? g_wheel_hover_t[w] : 0.0f;
        bool is_flashing = unlocked && flash_active && (w == flash_wedge);
        float am = wheel_wedge_angle(w);

        // Tight, refined native pop-out (+3.6% outward lift)
        float w_in  = lerpf(inner_r, inner_r * 1.012f, ht);
        float w_out = lerpf(outer_r, outer_r * 1.036f, ht);
        float gap_px = lerpf(half_gap_px, half_gap_px * 0.88f, ht);

        int npts_o = build_parallel_wedge_poly(pts_outer, cx, cy, w_in, w_out, am, kHalfSlotRad, gap_px, ARC_STEPS);
        float c_in  = w_in  + gutter_px;
        float c_out = w_out - gutter_px;
        int npts_i = build_parallel_wedge_poly(pts_inner, cx, cy, c_in, c_out, am, kHalfSlotRad, gap_px + gutter_px, ARC_STEPS);

        if (!unlocked) {
            draw_wedge_gutter_frame(dl, pts_outer, pts_inner, npts_o, col32(10.0f, 14.0f, 17.0f, 42.0f * wheel_a));
            draw_wedge_glass_core(dl, cx, cy, c_in, c_out, am, kHalfSlotRad, gap_px + gutter_px, ARC_STEPS,
                                  col32(10.0f, 14.0f, 17.0f, 92.0f * wheel_a),
                                  col32(10.0f, 14.0f, 17.0f, 74.0f * wheel_a));
            dl->AddPolyline(pts_outer, npts_o, col32(236.0f, 228.0f, 200.0f, 38.0f * wheel_a), ImDrawFlags_Closed, outer_bw * 0.9f);
            dl->AddPolyline(pts_inner, npts_i, col32(255.0f, 250.0f, 232.0f, 18.0f * wheel_a), ImDrawFlags_Closed, inner_bw * 0.9f);
            return;
        }

        // 1. Narrow look-through gutter under outer border (alpha ~0.24 unselected -> ~0.30 selected)
        float gut_r = lerpf(10.0f, 18.0f, ht);
        float gut_g = lerpf(14.0f, 34.0f, ht);
        float gut_b = lerpf(17.0f, 42.0f, ht);
        float gut_a = lerpf(62.0f, 76.0f, ht) * wheel_a;
        draw_wedge_gutter_frame(dl, pts_outer, pts_inner, npts_o, col32(gut_r, gut_g, gut_b, gut_a));

        // 2. Clean translucent obsidian glass core (outer 0.52 -> inner 0.62 unselected; 0.68 Sheikah slate-teal selected)
        ImU32 core_in  = col32(lerpf(10.0f, 18.0f, ht), lerpf(14.0f, 34.0f, ht), lerpf(17.0f, 42.0f, ht),
                               lerpf(158.0f, 174.0f, ht) * wheel_a);
        ImU32 core_out = col32(lerpf(10.0f, 18.0f, ht), lerpf(14.0f, 34.0f, ht), lerpf(17.0f, 42.0f, ht),
                               lerpf(133.0f, 170.0f, ht) * wheel_a);
        draw_wedge_glass_core(dl, cx, cy, c_in, c_out, am, kHalfSlotRad, gap_px + gutter_px, ARC_STEPS, core_in, core_out);

        // 3. Very subtle Sheikah glass etching watermark (6-8% opacity only)
        {
            float ca0 = am - kHalfSlotRad + (gap_px + gutter_px) / fmaxf(0.5f * (c_in + c_out), 1.0f);
            float ca1 = am + kHalfSlotRad - (gap_px + gutter_px) / fmaxf(0.5f * (c_in + c_out), 1.0f);
            if (ca1 > ca0) {
                draw_fin_swirl_tex(dl, cx, cy, c_in, c_out, ca0, ca1, 20,
                                   col32(190.0f, 228.0f, 238.0f, lerpf(16.0f, 21.0f, ht) * wheel_a));
            }
        }

        // Subtle inner cyan/warm radial sheen on selected glass
        if (ht > 0.02f) {
            float ca0 = am - kHalfSlotRad + (gap_px + gutter_px) / fmaxf(0.5f * (c_in + c_out), 1.0f);
            float ca1 = am + kHalfSlotRad - (gap_px + gutter_px) / fmaxf(0.5f * (c_in + c_out), 1.0f);
            if (ca1 > ca0) {
                draw_fin_sheen_band(dl, cx, cy, c_in, c_out, ca0, ca1, 24,
                                    col32(124.0f, 238.0f, 255.0f, 32.0f * ht * wheel_a),
                                    col32(245.0f, 231.0f, 184.0f, 18.0f * ht * wheel_a));
            }
        }

        if (is_flashing) {
            draw_wedge_glass_core(dl, cx, cy, c_in, c_out, am, kHalfSlotRad, gap_px + gutter_px, ARC_STEPS,
                                  col32(255.0f, 245.0f, 200.0f, 92.0f * flash_t * wheel_a),
                                  col32(255.0f, 245.0f, 200.0f, 72.0f * flash_t * wheel_a));
        }

        // 4. Layered BOTW double-border: crisp outer hairline (1.25-1.5px) + thin inner hairline (1.0px)
        float obr = lerpf(236.0f, 245.0f, ht);
        float obg = lerpf(228.0f, 231.0f, ht);
        float obb = lerpf(200.0f, 184.0f, ht);
        float oba = lerpf(76.0f,  238.0f, ht) * wheel_a;
        if (is_flashing) {
            obr = lerpf(obr, 255.0f, flash_t);
            obg = lerpf(obg, 248.0f, flash_t);
            obb = lerpf(obb, 215.0f, flash_t);
        }
        if (ht > 0.02f || is_flashing) {
            float glow_k = fmaxf(ht, is_flashing ? flash_t : 0.0f);
            dl->AddPolyline(pts_outer, npts_o, col32(124.0f, 238.0f, 255.0f, 24.0f * glow_k * wheel_a),
                            ImDrawFlags_Closed, outer_bw * 3.6f);
            dl->AddPolyline(pts_outer, npts_o, col32(obr, obg, obb, 62.0f * glow_k * wheel_a),
                            ImDrawFlags_Closed, outer_bw * 2.0f);
        }
        dl->AddPolyline(pts_outer, npts_o, col32(obr, obg, obb, oba), ImDrawFlags_Closed, outer_bw);
        dl->AddPolyline(pts_inner, npts_i,
                        col32(lerpf(255.0f, 245.0f, ht), lerpf(250.0f, 231.0f, ht), lerpf(232.0f, 184.0f, ht),
                              lerpf(36.0f, 122.0f, ht) * wheel_a),
                        ImDrawFlags_Closed, inner_bw);

        // 5. Icon hierarchy: unselected 0.78 opacity, selected 1.0 brightness with soft Sheikah glow
        float mid_r = lerpf(w_in, w_out, 0.50f);
        float ix = cx + cosf(am) * mid_r;
        float iy = cy + sinf(am) * mid_r;
        float bsz = (outer_r - inner_r) * 0.365f * lerpf(1.0f, 1.08f, ht);
        int ast = AST_RUNE_0 + r_id;
        if (ht > 0.02f) {
            static constexpr float kRuneGlowRgb[8][3] = {
                { 30.0f, 212.0f, 255.0f},  // 0: Round Bomb (cyan)
                { 30.0f, 212.0f, 255.0f},  // 1: Square Bomb (cyan)
                {255.0f,  86.0f,  36.0f},  // 2: Magnesis (orange-red)
                {255.0f, 212.0f,  42.0f},  // 3: Stasis (gold)
                { 42.0f, 240.0f, 206.0f},  // 4: Cryonis (mint ice)
                {168.0f, 248.0f,  48.0f},  // 5: Camera (lime)
                {155.0f, 118.0f, 240.0f},  // 6: Master Cycle
                {248.0f, 240.0f, 205.0f},  // 7: Amiibo (cream-gold)
            };
            const float *grgb = kRuneGlowRgb[r_id & 7];
            if (g_atlas_glow && g_uv_glow[ast].valid) {
                draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[ast], ix, iy, bsz * 1.03f,
                                col32(grgb[0], grgb[1], grgb[2], 125.0f * ht * wheel_a));
            }
        }
        if (g_atlas_sprite && g_uv_sprite[ast].valid) {
            draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[ast], ix, iy, bsz,
                            col32(255.0f, 255.0f, 255.0f, lerpf(199.0f, 255.0f, ht) * wheel_a));
        } else {
            const char *lbl = kRuneShort[r_id];
            float lfs = fmaxf(11.0f, bsz * 0.8f);
            ImVec2 ts = botw_font_calc_size(lfs, lbl);
            botw_font_draw_text(dl, ImVec2(ix - ts.x * 0.5f, iy - ts.y * 0.5f), lfs,
                                col32(255.0f, 255.0f, 255.0f, lerpf(199.0f, 255.0f, ht) * wheel_a), lbl, false);
        }
    };

    int top_w = (active_wedge >= 0 && active_wedge < kWheelFinCount) ? active_wedge : (flash_active ? flash_wedge : -1);
    for (int w = 0; w < kWheelFinCount; w++) {
        if (w != top_w) draw_wedge(w);
    }
    if (top_w >= 0 && top_w < kWheelFinCount) {
        draw_wedge(top_w);
    }

    // Subtle cream-cyan indicator pips in the 7 radial gaps
    {
        float gap_dot_r = 0.5f * (inner_r + outer_r);
        float dot_sz = fmaxf(1.4f, 0.17f * u * anim_scale);
        constexpr float kStep = 2.0f * PI_F / (float)kWheelFinCount;
        for (int k = 0; k < kWheelFinCount; k++) {
            float div_a = -PI_F * 0.5f + (float)k * kStep;
            dl->AddCircleFilled(ImVec2(cx + cosf(div_a) * gap_dot_r, cy + sinf(div_a) * gap_dot_r),
                                dot_sz, col32(220.0f, 232.0f, 218.0f, 96.0f * wheel_a), 12);
        }
    }

    // Sleek Sheikah directional chevron + thin curved highlight arc on the inner ring
    if (open && drag_act) {
        float arc_r = inner_r - 0.55f * u;
        constexpr int kArcSeg = 14;
        constexpr float kArcSpan = 14.0f * (PI_F / 180.0f);
        for (int s = 0; s < kArcSeg; s++) {
            float t0 = (float)s / (float)kArcSeg;
            float t1 = (float)(s + 1) / (float)kArcSeg;
            float env = sinf(0.5f * (t0 + t1) * PI_F);
            float a0_s = drag_ang + lerpf(-kArcSpan, kArcSpan, t0);
            float a1_s = drag_ang + lerpf(-kArcSpan, kArcSpan, t1);
            ImVec2 p0(cx + cosf(a0_s) * arc_r, cy + sinf(a0_s) * arc_r);
            ImVec2 p1(cx + cosf(a1_s) * arc_r, cy + sinf(a1_s) * arc_r);
            dl->AddLine(p0, p1, col32(124.0f, 238.0f, 255.0f, 54.0f * env * wheel_a), fmaxf(2.6f, 0.30f * u));
            dl->AddLine(p0, p1, col32(226.0f, 248.0f, 252.0f, 196.0f * env * wheel_a), fmaxf(1.25f, 0.14f * u));
        }
        float tip_r  = inner_r - 0.15f * u;
        float base_r = inner_r - 0.85f * u;
        float cs = cosf(drag_ang), sn = sinf(drag_ang);
        float px_n = -sn, py_n = cs;
        float half_w = 0.44f * u;
        ImVec2 tip(cx + cs * tip_r, cy + sn * tip_r);
        ImVec2 bl(cx + cs * base_r + px_n * half_w, cy + sn * base_r + py_n * half_w);
        ImVec2 br(cx + cs * base_r - px_n * half_w, cy + sn * base_r - py_n * half_w);
        dl->AddTriangleFilled(tip, bl, br, col32(236.0f, 249.0f, 252.0f, 232.0f * wheel_a));
        dl->AddTriangle(tip, bl, br, col32(124.0f, 238.0f, 255.0f, 150.0f * wheel_a), fmaxf(1.0f, 0.10f * u));
    }

    int title_rune = -1;
    if (open) {
        if (sel >= 0 && sel < kWheelFinCount && items[sel] >= 0) title_rune = items[sel];
        else if (is_combat_rune(display_rune)) title_rune = display_rune;
    } else {
        title_rune = g_wheel_last_rune;
    }
    if (is_combat_rune(title_rune)) {
        const char *name = kRuneFullName[title_rune];
        float nfs = fmaxf(19.0f, 3.85f * u * anim_scale);
        constexpr float kTitleShear = 0.22f;
        ImVec2 ts = botw_font_calc_size(nfs, name);
        float tx = cx - ts.x * 0.5f - nfs * kTitleShear * 0.45f;
        float cy_lbl = cy + outer_r * 1.18f;
        float ty = cy_lbl - ts.y * 0.5f;

        // Soft horizontally feathered dark-obsidian gradient strip (0% -> 45% -> 0%) + faint gold/cream hairline
        float strip_w = fmaxf(ts.x + 14.0f * u, 28.0f * u);
        float strip_h = ts.y + 1.3f * u;
        float sx0 = cx - strip_w * 0.5f;
        float sx1 = cx + strip_w * 0.5f;
        float sy0 = cy_lbl - strip_h * 0.5f;
        float sy1 = cy_lbl + strip_h * 0.5f;
        ImU32 bg_mid  = col32(8.0f, 12.0f, 15.0f, 115.0f * wheel_a);
        ImU32 bg_edge = col32(8.0f, 12.0f, 15.0f, 0.0f);
        dl->AddRectFilledMultiColor(ImVec2(sx0, sy0), ImVec2(cx, sy1), bg_edge, bg_mid, bg_mid, bg_edge);
        dl->AddRectFilledMultiColor(ImVec2(cx, sy0), ImVec2(sx1, sy1), bg_mid, bg_edge, bg_edge, bg_mid);

        ImU32 hl_mid  = col32(245.0f, 231.0f, 184.0f, 72.0f * wheel_a);
        ImU32 hl_edge = col32(245.0f, 231.0f, 184.0f, 0.0f);
        dl->AddRectFilledMultiColor(ImVec2(sx0, sy0), ImVec2(cx, sy0 + 1.0f), hl_edge, hl_mid, hl_mid, hl_edge);
        dl->AddRectFilledMultiColor(ImVec2(cx, sy0), ImVec2(sx1, sy0 + 1.0f), hl_mid, hl_edge, hl_edge, hl_mid);
        dl->AddRectFilledMultiColor(ImVec2(sx0, sy1 - 1.0f), ImVec2(cx, sy1), hl_edge, hl_mid, hl_mid, hl_edge);
        dl->AddRectFilledMultiColor(ImVec2(cx, sy1 - 1.0f), ImVec2(sx1, sy1), hl_mid, hl_edge, hl_edge, hl_mid);

        botw_font_draw_text(dl, ImVec2(tx, ty), nfs,
                            col32(252, 250, 244, 255.0f * wheel_a),
                            name, false, NULL, 0.0f, kTitleShear, true);
    }
}

// Textured Japanese sumi-e calligraphy brush-stroke XP bar anchored to hud_vp_rect bottom edge
// so it scales and aligns consistently across all aspect ratios (7:5, 16:9, 16:10, 19.5:9, 20:9, 21:9).
static void draw_xp_bottom_brush_bar(ImDrawList *dl, float w, float h, float vis_op, const float accent[3]) {
    if (!g_theme.xp_widget) return;
    float rx, ry, rw, rh, u;
    hud_vp_rect(w, h, &rx, &ry, &rw, &rh, &u);
    float bar_h    = fmaxf(3.5f, 0.48f * u);
    float bg_h     = fmaxf(2.0f, 0.24f * u);
    float glow_pad = fmaxf(2.5f, 0.36f * u);
    float bar_pad  = fmaxf(1.0f, 0.12f * u);
    float x0 = rx;
    float x1 = rx + rw;
    float y1 = ry + rh;
    float y0 = y1 - bar_h;
    float prog = clampf(g_xp.cur_prog, 0.0f, 1.0f);
    dl->AddRectFilled(ImVec2(x0, y1 - bg_h), ImVec2(x1, y1), col32(255, 255, 255, 18.0f * vis_op));

    float fill_w = rw * prog;
    if (fill_w <= 2.0f) return;
    float fill_x1 = x0 + fill_w;

    auto draw_sumie_strip = [&](const AtlasRect &uv, float sy0, float sy1, ImU32 col) {
        if (!g_atlas_cutout || !uv.valid) return false;
        float tip_px = fminf(fill_w * 0.45f, fmaxf(12.0f, 1.54f * u));
        float body_end = x0 + (fill_w - tip_px);
        float u_split = lerpf(uv.u0, uv.u1, 0.90f);
        if (body_end > x0 + 1.0f) {
            dl->AddImage(g_atlas_cutout, ImVec2(x0, sy0), ImVec2(body_end, sy1),
                         ImVec2(uv.u0, uv.v0), ImVec2(u_split, uv.v1), col);
        }
        dl->AddImage(g_atlas_cutout, ImVec2(fmaxf(x0, body_end), sy0), ImVec2(fill_x1, sy1),
                     ImVec2(u_split, uv.v0), ImVec2(uv.u1, uv.v1), col);
        return true;
    };

    if (!draw_sumie_strip(g_uv_cutout[CUT_XP_GLOW], y0 - glow_pad, y1,
                          col32(accent[0], accent[1], accent[2], 165.0f * vis_op))) {
        dl->AddRectFilledMultiColor(ImVec2(x0, y0 - glow_pad + 1.0f), ImVec2(fill_x1, y0 + 1.0f),
                                    col32(accent[0], accent[1], accent[2], 0.0f),
                                    col32(accent[0], accent[1], accent[2], 0.0f),
                                    col32(accent[0], accent[1], accent[2], 82.0f * vis_op),
                                    col32(accent[0], accent[1], accent[2], 82.0f * vis_op));
    }
    if (!draw_sumie_strip(g_uv_cutout[CUT_XP_BAR], y0 - bar_pad, y1,
                          col32(accent[0], accent[1], accent[2], 242.0f * vis_op))) {
        dl->AddRectFilled(ImVec2(x0, y0), ImVec2(fill_x1, y1),
                          col32(accent[0], accent[1], accent[2], 230.0f * vis_op));
    }
}

}  // namespace

// ---------------- Public API ----------------
static int g_cloud_hud_last_frame = -1;
extern "C" void custom_hud_reset(void) {
    pthread_mutex_lock(&g_lock);
    g_nfingers = 0;
    g_stick_on = false;
    g_sprint_locked = false;
    g_sprint_zone_enter_ms = 0;
    g_cam_on = false;
    g_drag_dx = g_drag_dy = 0.0f;
    g_drag_vx = g_drag_vy = 0.0f;
    g_drag_last_ns = 0;
    g_drag_last_input_ns = 0;
    g_drag_first_motion = false;
    g_cloud_hud_last_frame = -1;
    g_bow_drag_dx = g_bow_drag_dy = 0.0f;
    memset(g_pulse_until, 0, sizeof g_pulse_until);
    memset(g_pulse_start, 0, sizeof g_pulse_start);
    memset(g_ripples, 0, sizeof g_ripples);
    g_surf_a_at = 0;
    g_quick_weap_flick_until = 0;
    g_bow_mode = false;
    g_bow_cancel_zr_until = 0;
    g_picker_cancel_zr_until = 0;
    g_cancel_flash_until = 0;
    g_drop_flash_until = 0;
    g_sword_hold_start_ms = 0;
    g_rune_active_mode = false;
    g_rune_active_idx = -1;
    g_bomb_in_hand = false;
    g_bomb_armed = false;
    g_bomb_armed_mask = 0;
    g_rcast_phase = 0;
    g_rcast_target = -1;
    g_rcast_start = -1;
    g_rcast_t0 = 0;
    g_rcast_at = 0;
    g_throw_vis_t = 0.0f;
    g_cancel_was_drop = false;
    g_rune_auto_cast = false;
    g_throw_cancel_r_until = 0;
    g_fan_open = false;
    g_fan_n = 0;
    g_fan_sel = -1;
    for (int i = 0; i < 8; i++) g_fan_items[i] = -1;
    g_fan_cursor_place = -1;
    g_fan_start_rune = -1;
    g_fan_drag_active = false;
    g_fan_drag_angle = 0.0f;
    g_wheel_open_t = 0.0f;
    for (int i = 0; i < 8; i++) g_wheel_hover_t[i] = 0.0f;
    g_wheel_last_rune = -1;
    g_wheel_arrow_angle = -PI_F * 0.5f;
    g_wheel_arrow_vel = 0.0f;
    g_wheel_arrow_len_t = 0.0f;
    g_wheel_arrow_init = false;
    g_fan_drag_dist = 0.0f;
    g_wheel_ax = g_wheel_ay = g_wheel_avx = g_wheel_avy = 0.0f;
    g_wheel_arrow_wedge = -1;
    g_wheel_r_cur = g_wheel_r_vel = 0.0f;
    g_direct_rune_target = -1;
    g_direct_rune_frames = 0;
    g_shield_locked = false;
    memset(g_press_anim, 0, sizeof g_press_anim);
    __atomic_store_n(&g_wheel_want_rune, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_wheel_synced_rune, -1, __ATOMIC_RELEASE);
    g_wheel_commit_rune = -1;
    g_wheel_commit_until = 0;
    g_wheel_commit_synced_at = 0;
    g_cycle_cast_after_sync = false;
    g_cycle_cast_wait_unpause = false;
    g_cycle_cast_t0 = 0;
    g_cycle_cast_target = -1;
    g_last_combat_rune = -1;
    g_wheel_flash_wedge = -1;
    g_wheel_flash_t0 = 0;
    g_wheel_flash_until = 0;
    __atomic_store_n(&g_fan_open_atomic, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_wheel_commit_hide_atomic, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bow_equip_req, false, __ATOMIC_RELEASE);
    g_rune_goal = -1;
    g_aiming = false;
    pthread_mutex_unlock(&g_lock);
    touch_cam_reset();
}

extern "C" bool custom_hud_rune_fan_open(void) {
    return __atomic_load_n(&g_fan_open_atomic, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&g_wheel_commit_hide_atomic, __ATOMIC_ACQUIRE) ||
           (__atomic_load_n(&g_wheel_want_rune, __ATOMIC_ACQUIRE) >= 0);
}

extern "C" bool custom_hud_take_bow_equip_req(void) {
    return __atomic_exchange_n(&g_bow_equip_req, false, __ATOMIC_ACQ_REL);
}

bool custom_hud_picker_held(void) {
    uint64_t now = SDL_GetTicks();
    pthread_mutex_lock(&g_lock);
    // Kill Magnesis SLOT_JUMP (TB_UP) strobe immediately if pressed without gripping metal
    if (framepace_paused()) {
        for (int i = 0; i < g_nfingers; i++) {
            if (g_fingers[i].slot == SLOT_JUMP && g_fingers[i].bit == TB_UP && !g_fingers[i].suppressed) {
                g_fingers[i].suppressed = true;
                g_fingers[i].bit = -1;
                g_pulse_until[TB_UP] = 0;
            }
        }
    }
    // Stay active across Rune Fan release, pending auto-cast pulses (TB_L/TB_B/TB_A), and quick-select close grace
    bool active = g_fan_open ||
                  (g_rune_goal >= 0) ||
                  (now < g_picker_grace_until) ||
                  (now < g_pulse_until[TB_L] + 60) ||
                  (now < g_pulse_until[TB_B] + 60) ||
                  (now < g_pulse_until[TB_A] + 60) ||
                  (now < g_quick_weap_flick_until) ||
                  (now < g_pulse_until[TB_UP] + 150) ||
                  (now < g_pulse_until[TB_RIGHT] + 150) ||
                  (now < g_pulse_until[TB_LEFT] + 150) ||
                  (now < g_picker_cancel_zr_until + 120) ||
                  (now < g_bow_cancel_zr_until + 120) ||
                  (now < g_throw_cancel_r_until + 120);
    for (int i = 0; i < g_nfingers && !active; i++) {
        const FingerState &fs = g_fingers[i];
        if (fs.is_ability || fs.is_bow_draw || fs.is_throw_main || fs.is_throw_hold ||
            fs.is_rune_cast_main || (fs.is_melee_picker || fs.is_shield_picker) || fs.is_bow_picker || fs.is_arrow_picker || fs.slot == SLOT_SHIELD) {
            active = true;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return active;
}

bool custom_hud_has_active_touches(void) {
    pthread_mutex_lock(&g_lock);
    bool any = g_nfingers > 0;
    pthread_mutex_unlock(&g_lock);
    return any;
}

bool custom_hud_draw_close_icon(ImDrawList *dl, float cx, float cy, float r, ImU32 col, bool use_blue_glow) {
    (void)col;
    if (!dl) return false;
    load_atlases_once();
    if (!g_atlas_sprite || !g_uv_sprite[AST_CROSS].valid) return false;
    // Borderless X: Map keeps luminous sky-blue glow (#45B6FF / #1E78FF); menubar/menus render pure white with zero glow
    float icon_r = r * 1.24f;
    if (use_blue_glow) {
        if (g_atlas_glow && g_uv_glow[AST_CROSS].valid) {
            draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[AST_CROSS], cx, cy, icon_r * 1.24f,
                            col32(30.0f, 120.0f, 255.0f, 218.0f));
        }
        if (g_atlas_cutout && g_uv_cutout[CUT_CROSS_GLOW_INNER].valid) {
            draw_atlas_quad(dl, g_atlas_cutout, g_uv_cutout[CUT_CROSS_GLOW_INNER], cx, cy, icon_r * 1.08f,
                            col32(69.0f, 182.0f, 255.0f, 238.0f));
        }
    }
    draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[AST_CROSS], cx, cy, icon_r,
                    col32(255.0f, 255.0f, 255.0f, 255.0f));
    return true;
}

bool custom_hud_draw_scope_button(ImDrawList *dl, float cx, float cy, float r, int kind, bool pressed, float vis_op) {
    if (!dl) return false;
    load_atlases_once();
    int icon_ast = AST_ACTION_PIN;
    int cut_id   = CUT_PIN;
    float icon_scale = 1.02f;
    bool no_outer_ring = false;
    if (kind == 1) {
        icon_ast = AST_ACTION_CAPTURE;
        cut_id = CUT_CAPTURE;
        icon_scale = 0.96f;
    } else if (kind == 2) {
        icon_ast = AST_ACTION_SELFIE;
        cut_id = CUT_SELFIE;
        icon_scale = 0.96f;
    } else if (kind == 3) {
        icon_ast = AST_MENU_CLOTH;
        cut_id = -1;
        icon_scale = 1.14f;
        no_outer_ring = true;
    }
    if (!g_atlas_sprite || !g_uv_sprite[icon_ast].valid) return false;

    float pt = pressed ? 1.0f : 0.0f;
    float draw_r = r * (1.0f + 0.06f * pt);
    float rgb[3] = { g_accent_rgb[0], g_accent_rgb[1], g_accent_rgb[2] };
    if (rgb[0] + rgb[1] + rgb[2] < 1.0f) {
        rgb[0] = 42.0f; rgb[1] = 224.0f; rgb[2] = 200.0f;
    }
    HudBtnGeom bg_geom = {cx, cy, draw_r, true, 1.0f, 1.0f};
    ImTextureID rtex = 0;
    AtlasRect ruv = {};
    if (!no_outer_ring) {
        bool has_cut = (cut_id >= 0 && g_atlas_cutout && g_uv_cutout[cut_id].valid);
        rtex = has_cut ? g_atlas_cutout : g_atlas_sprite;
        ruv  = has_cut ? g_uv_cutout[cut_id] : g_uv_sprite[AST_RING_SMALL];
    }
    ImTextureID gtex = pressed ? g_atlas_glow : 0;
    const AtlasRect &guv = g_uv_glow[no_outer_ring ? icon_ast : AST_RING_SMALL];
    draw_organic_button(dl, bg_geom, rtex, ruv, gtex, guv, icon_ast, pt, vis_op,
                        rgb, rgb, false, 0.0f, false, icon_scale,
                        0.0f, pressed, pressed ? 0.55f : 0.0f);
    return true;
}

void custom_hud_joystick_rest(float w, float h, float *cx, float *cy, float *r) {
    compute_joystick_rest(w, h, cx, cy, r);
}

void custom_hud_draw_scope_joystick(ImDrawList *dl, ImVec2 display, bool stick_on,
                                    float scx, float scy, float skx, float sky, float vis_op) {
    if (!dl) return;
    load_atlases_once();
    float jx0, jy0, jR;
    compute_joystick_rest(display.x, display.y, &jx0, &jy0, &jR);
    float cx = stick_on ? scx : jx0;
    float cy = stick_on ? scy : jy0;
    float kx = stick_on ? skx : cx;
    float ky = stick_on ? sky : cy;
    float dx = kx - cx, dy = ky - cy;
    float d = sqrtf(dx * dx + dy * dy);
    if (d > jR && d > 1e-4f) {
        kx = cx + dx * (jR / d);
        ky = cy + dy * (jR / d);
        dx = kx - cx; dy = ky - cy; d = jR;
    }
    float stick_act = stick_on ? 1.0f : 0.0f;
    float jr = lerpf(g_accent_rgb[0], fminf(255.0f, g_accent_rgb[0] * 1.15f + 22.0f), stick_act);
    float jg = lerpf(g_accent_rgb[1], fminf(255.0f, g_accent_rgb[1] * 1.15f + 22.0f), stick_act);
    float jb = lerpf(g_accent_rgb[2], fminf(255.0f, g_accent_rgb[2] * 1.15f + 22.0f), stick_act);

    if (stick_on && d > jR * 0.12f) {
        float ang = atan2f(dy, dx);
        float str = clampf(d / jR, 0.25f, 1.0f);
        const int seg = 14;
        const float half_cone = 0.58f;
        float r_mid = jR * 0.62f, r_rim = jR * 0.98f;
        ImU32 c_center = col32(jr, jg, jb, 10.0f * str * vis_op);
        for (int i = 0; i < seg; i++) {
            float a0 = ang + lerpf(-half_cone, half_cone, (float)i / (float)seg);
            float a1 = ang + lerpf(-half_cone, half_cone, (float)(i + 1) / (float)seg);
            float w0 = 1.0f - powf(fabsf(((float)i / (float)seg) * 2.0f - 1.0f), 1.6f);
            float w1 = 1.0f - powf(fabsf(((float)(i + 1) / (float)seg) * 2.0f - 1.0f), 1.6f);
            ImVec2 p_c(cx, cy);
            ImVec2 m0(cx + cosf(a0) * r_mid, cy + sinf(a0) * r_mid);
            ImVec2 m1(cx + cosf(a1) * r_mid, cy + sinf(a1) * r_mid);
            ImVec2 o0(cx + cosf(a0) * r_rim, cy + sinf(a0) * r_rim);
            ImVec2 o1(cx + cosf(a1) * r_rim, cy + sinf(a1) * r_rim);
            dl->AddTriangleFilled(p_c, m0, m1, c_center);
            dl->AddQuadFilled(m0, o0, o1, m1,
                              col32(jr, jg, jb, (24.0f + 78.0f * 0.5f * (w0 + w1)) * str * vis_op));
        }
        dl->PathArcTo(ImVec2(cx, cy), jR * 0.99f, ang - 0.50f, ang + 0.50f, 16);
        dl->PathStroke(col32(jr, jg, jb, 235.0f * str * vis_op), 0, fmaxf(2.6f, jR * 0.045f));
    }
    if (g_atlas_hires && g_uv_hires[HI_BORDER_JOYSTICK_GLOW].valid) {
        float ga = (0.08f + 0.28f * stick_act) * vis_op;
        draw_atlas_quad(dl, g_atlas_hires, g_uv_hires[HI_BORDER_JOYSTICK_GLOW], cx, cy, jR * 1.15f,
                        col32(jr, jg, jb, 255.0f * ga));
    }
    if (g_atlas_hires && g_uv_hires[HI_BORDER_JOYSTICK].valid) {
        draw_atlas_quad(dl, g_atlas_hires, g_uv_hires[HI_BORDER_JOYSTICK], cx, cy, jR * 1.12f,
                        col32(jr, jg, jb, (206.0f + 49.0f * stick_act) * vis_op));
    } else {
        dl->AddCircle(ImVec2(cx, cy), jR, col32(jr, jg, jb, 208.0f * vis_op), 48, 1.8f);
    }
    float kr = fmaxf(12.0f, jR * 0.30f);
    if (g_atlas_cutout && g_uv_cutout[CUT_KNOB].valid) {
        draw_atlas_quad(dl, g_atlas_cutout, g_uv_cutout[CUT_KNOB], kx, ky, kr * 1.25f,
                        col32(236.0f, 240.0f, 244.0f, (202.0f + 40.0f * stick_act) * vis_op));
    } else {
        dl->AddCircleFilled(ImVec2(kx, ky), kr, col32(228.0f, 232.0f, 236.0f, 185.0f * vis_op), 32);
    }
}

static void rune_fan_auto_activate_locked(int chosen, int start_rune, uint64_t now) {
    if (chosen < 0 || chosen >= 8) return;
    if (g_game.is_riding || g_game.is_climbing || g_game.is_swimming || g_game.is_airborne) return;
    // Queue real-state C sequencer: waits for pause=4 exit, cancels held bomb/rune with TB_B until clear, then TB_L!
    g_rcast_target = chosen;
    g_rcast_start = start_rune;
    g_rcast_phase = 1;
    g_rcast_t0 = now;
    g_rcast_at = 0;
    g_picker_grace_until = now + 360;
}

static void tick_rune_fan_sequencer_locked(uint64_t now) {
    if (g_rcast_phase == 0) return;
    if (now > g_rcast_t0 + 1600) { g_rcast_phase = 0; return; }
    if (g_fan_open || g_rune_goal >= 0) return;

    if (g_rcast_phase == 1) {
        if (framepace_paused()) return;  // Wait until BOTW exits pause=4 back to overworld
        if (g_game.is_riding || g_game.is_climbing || g_game.is_swimming || g_game.is_airborne) {
            g_rcast_phase = 0;
            return;
        }
        bool holding_bomb = g_game.holding_round_bomb || g_game.holding_cube_bomb;
        if (g_game.is_carrying && !holding_bomb) {
            // Holding a non-bomb rock/barrel -> equip rune cleanly without dropping the object
            g_rcast_phase = 0;
            return;
        }
        bool was_slate = g_rune_active_mode || g_game.magnesis_grabbing;
        bool target_live = (g_rcast_target == 0 && (g_game.bomb_live_mask & 1u)) ||
                           (g_rcast_target == 1 && (g_game.bomb_live_mask & 2u));
        if (g_rcast_target == g_rcast_start && (was_slate || holding_bomb || target_live)) {
            g_rcast_phase = 0;
            return;
        }
        if (holding_bomb || was_slate) {
            // Cancel/despawn held bomb OR dismiss active Slate Rune cleanly with TB_B (never drops stray bomb!)
            pulse_button_locked(TB_B, now + 30, 110);
            g_rcast_phase = 2;
            g_rcast_at = now + 120;
        } else {
            g_rcast_phase = 3;
            g_rcast_at = now + 45;
        }
        return;
    }

    if (g_rcast_phase == 2) {
        if (now < g_rcast_at) return;
        // Wait for real BOTW RAM confirmation that held bomb despawned / prior Slate Rune closed
        if (!g_game.is_carrying && !g_rune_active_mode && !g_game.magnesis_grabbing) {
            g_rcast_phase = 3;
            g_rcast_at = now + 50;
        }
        return;
    }

    if (g_rcast_phase == 3) {
        if (now < g_rcast_at) return;
        bool target_live = (g_rcast_target == 0 && (g_game.bomb_live_mask & 1u)) ||
                           (g_rcast_target == 1 && (g_game.bomb_live_mask & 2u));
        g_bow_mode = false;
        if (!target_live) {
            pulse_button_locked(TB_L, now, 125);
        }
        g_rcast_phase = 0;
    }
}

bool custom_hud_handle_event(const SDL_Event *e, float disp_w, float disp_h, int *out_action) {
    *out_action = CHUD_ACT_NONE;
    if (!e || disp_w <= 1.0f || disp_h <= 1.0f) return false;
    if (e->type != SDL_EVENT_FINGER_DOWN && e->type != SDL_EVENT_FINGER_MOTION &&
        e->type != SDL_EVENT_FINGER_UP && e->type != SDL_EVENT_FINGER_CANCELED) {
        return false;
}

    float x = e->tfinger.x * disp_w;
    float y = e->tfinger.y * disp_h;
    uint64_t now = SDL_GetTicks();
    bool talk = g_settings.touch_talk && widescreen_talk();

    HudBtnGeom btns[SLOT_COUNT];
    compute_buttons(disp_w, disp_h, btns, talk);
    float jx0, jy0, jR;
    compute_joystick_rest(disp_w, disp_h, &jx0, &jy0, &jR);

    pthread_mutex_lock(&g_lock);
    g_disp_w = disp_w;
    g_disp_h = disp_h;

    int f = -1;
    for (int i = 0; i < g_nfingers; i++) {
        if (g_fingers[i].id == e->tfinger.fingerID) { f = i; break; }
    }

    if (e->type == SDL_EVENT_FINGER_DOWN && f < 0 && g_nfingers < 10) {
        int best_slot = -1;
        float best_d2 = 1e30f;
        for (int s = 0; s < SLOT_COUNT; s++) {
            if (!btns[s].visible) continue;
            float hr = btns[s].r * 1.24f;
            float dx = x - btns[s].x, dy = y - btns[s].y;
            float d2 = (dx * dx + dy * dy) / (hr * hr);
            if (d2 <= 1.0f && d2 < best_d2) {
                best_d2 = d2;
                best_slot = s;
            }
        }

        int ctl_slot = best_slot;
        bool minimap_cand = false;
        float fl_px0 = 0.0f, fl_py0 = 0.0f, fl_px1 = 0.0f, fl_py1 = 0.0f;
        bool flurry_on = !talk && flurry_prompt_screen_rect(disp_w, disp_h, nullptr, nullptr, nullptr,
                                                            nullptr, nullptr, nullptr,
                                                            &fl_px0, &fl_py0, &fl_px1, &fl_py1);
        if (ctl_slot < 0 && flurry_on && x >= fl_px0 && x <= fl_px1 && y >= fl_py0 && y <= fl_py1) {
            ctl_slot = -4;  // Native Flurry Rush DoCommand_00 prompt pill/icon tap -> rapid TB_Y
        }
        if (ctl_slot < 0) {
            bool half = g_settings.touch_half_areas;
            if (!g_stick_on && (half ? x < disp_w * 0.5f : (x < disp_w * 0.45f && y > disp_h * 0.30f))) {
                ctl_slot = -2;
                float d0 = hypotf(x - jx0, y - jy0);
                g_stick_on = true;
                g_sprint_zone_enter_ms = 0;
                if (d0 <= jR * 1.65f) {
                    g_stick_cx = jx0;
                    g_stick_cy = jy0;
                } else {
                    float u = disp_h / 100.0f;
                    g_stick_cx = clampf(x, jR + 2.0f * u, disp_w * 0.45f);
                    g_stick_cy = clampf(y, jR + 2.0f * u, disp_h - jR - 2.0f * u);
                }
                g_stick_kx = x;
                g_stick_ky = y;
                stick_update_locked(disp_w, disp_h, now);
            } else if (!g_cam_on) {
                ctl_slot = -3;
                g_cam_on = true;
                g_cam_kx = x;
                g_cam_ky = y;
                g_drag_dx = g_drag_dy = 0.0f;
                g_drag_vx = g_drag_vy = 0.0f;
                g_drag_last_input_ns = 0;
                g_drag_first_motion = true;
                float mmx, mmy, mmr;
                if (widescreen_minimap_at(disp_w, disp_h, &mmx, &mmy, &mmr) &&
                    (x - mmx) * (x - mmx) + (y - mmy) * (y - mmy) <= mmr * mmr) {
                    minimap_cand = true;
                }
            }
        }

        FingerState fs = {};
        fs.id = e->tfinger.fingerID;
        fs.slot = ctl_slot;
        fs.x = x; fs.y = y;
        fs.sx = x; fs.sy = y;
        fs.max_dist = 0.0f;
        fs.t0 = now;
        fs.minimap_cand = minimap_cand;
        fs.bit = -1;

        if (ctl_slot >= 0) g_rcast_phase = 0;
        if (ctl_slot == -4) {
            fs.is_flurry_slash = true;
            trigger_flurry_y_locked(now);
        } else if (ctl_slot == SLOT_MAIN) {
            // Strictly Sword (Melee Mode) & Bow (Bow Mode) — never hijacked by Runes, Bombs, or Carry
            if (g_bow_mode) {
                fs.is_bow_draw = true;
                fs.bit = TB_ZR;
                fs.cam = true;
                g_bow_drag_dx = g_bow_drag_dy = 0.0f;
            } else if (flurry_on) {
                fs.is_flurry_slash = true;
                trigger_flurry_y_locked(now);
            } else {
                fs.is_melee_main = true;
                fs.bit = TB_Y;
            }
        } else if (ctl_slot == SLOT_THROW) {
            if (g_game.holding_round_bomb || g_game.holding_cube_bomb || g_game.is_carrying) {
                fs.is_throw_main = true;  // Bomb/rock: tap throws or hold-drag aims & throws (TB_R on release)
                fs.bit = -1;
            } else {
                fs.is_throw_hold = true;  // Melee weapon: hold/drag aims TB_R; quick-tap cancels safely
                fs.bit = TB_R;
            }
            fs.cam = true;
            g_bow_drag_dx = g_bow_drag_dy = 0.0f;
        } else if (ctl_slot == SLOT_STANCE_SWAP) {
            fs.is_stance_swap = true;
        } else if (ctl_slot == SLOT_ABILITY) {
            fs.is_ability = true;
            fs.bit = TB_L;
        } else if (ctl_slot == SLOT_QUICK_WEAP) {
            if (g_bow_mode) fs.is_bow_picker = true;
            else fs.is_melee_picker = true;
        } else if (ctl_slot == SLOT_QUICK_ARROW) {
            if (!g_bow_mode) {
                // Melee Mode: open native Shield Quick-Select (D-Pad Left only, no bow/ZR)
                fs.is_shield_picker = true;
            } else {
                // Auto-switch into Bow Mode whenever player uses the Arrow Switch button
                bool enter_bow = !g_bow_mode;
                if (enter_bow) g_bow_mode = true;
                g_bomb_in_hand = false;
                g_bomb_armed = false;
                fs.is_arrow_picker = true;
                if (enter_bow && !g_game.is_gliding && !g_game.is_climbing &&
                    !g_game.is_swimming && !g_game.is_riding && !g_game.is_carrying) {
                    __atomic_store_n(&g_bow_equip_req, true, __ATOMIC_RELEASE);
                }
            }
        } else if (ctl_slot == SLOT_CYCLE) {
            if ((g_runes_owned & (1u << 6)) != 0 && fs_aoc_image() != nullptr && !g_game.is_riding_bike) {
                if (g_rune_now == 6) {
                    pulse_button_locked(TB_L, now, 115);
                } else {
                    // Native C 1-tick sync to Master Cycle Zero (rune 6) -> leave BOTW on rune 6 for full summon
                    g_rune_goal = -1;
                    g_goal_steps = 0;
                    g_rune_auto_cast = false;
                    g_wheel_commit_rune = 6;
                    g_wheel_commit_until = now + 750;
                    g_wheel_commit_synced_at = 0;
                    g_cycle_cast_after_sync = true;
                    g_cycle_cast_wait_unpause = false;
                    g_cycle_cast_ready_at = 0;
                    g_cycle_cast_target = 6;
                    __atomic_store_n(&g_wheel_commit_hide_atomic, true, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_wheel_synced_rune, -1, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_wheel_want_rune, 6, __ATOMIC_RELEASE);
                    g_picker_grace_until = now + 800;
                }
                g_rune_active_mode = false;
                g_rune_active_idx = -1;
                g_bomb_in_hand = false;
                g_bomb_armed = false;
                g_bow_mode = false;
            }
            fs.bit = -1;
        } else if (ctl_slot == SLOT_JUMP && g_game.magnesis_grabbing) {
            fs.bit = TB_UP;    // Magnesis Push Farther (ONLY while gripping metal — zero Rune bar popup!)
        } else if (ctl_slot == SLOT_CROUCH && g_game.is_riding) {
            fs.is_ride_gas = true;
            fs.bit = TB_A;     // Bike Gas (hold) / Horse Dash (tap/hold)
        } else if (ctl_slot == SLOT_CROUCH && (g_game.magnesis_grabbing || (g_rune_active_mode && g_rune_active_idx == 4))) {
            fs.bit = TB_DOWN;  // Magnesis Pull Closer (gripping metal) or Cryonis Aim Underfoot
        } else if (ctl_slot == SLOT_SHIELD_LOCK) {
            if (g_shield_locked) {
                g_shield_locked = false;
            } else if (shield_lock_allowed_locked()) {
                g_shield_locked = true;
                g_sprint_locked = false;  // Guard lock cleanly cancels Sprint Lock
            }
            fs.bit = -1;
        } else if (ctl_slot == SLOT_DYNAMIC_MAP) {
            pulse_button_locked(TB_MINUS, now, PULSE_MS);
            fs.bit = -1;
        } else if (ctl_slot >= 0) {
            fs.bit = slot_to_default_bit(ctl_slot);
        }

        if (ctl_slot == -3 && touch_cam_live()) {
            fs.cam = true;
        }

        g_fingers[g_nfingers++] = fs;

        if (fs.is_melee_main) {
            g_sword_hold_start_ms = now;
        }
        if (ctl_slot == SLOT_SHIELD && now - g_block_up_ms < SURF_TAP_MS) {
            g_shield_locked = false;  // Double-tap Shield Surf takes over cleanly
            pulse_button_locked(TB_X, now, PULSE_MS);
            g_surf_a_at = now + SURF_A_MS;
        }

        if (ctl_slot == SLOT_CANCEL) {
            bool any_bow = false, any_throw = false;
            for (int i = 0; i < g_nfingers; i++) {
                if (g_fingers[i].is_bow_draw && !g_fingers[i].suppressed) {
                    g_fingers[i].suppressed = true;
                    g_fingers[i].cam = false;
                    any_bow = true;
                } else if ((g_fingers[i].is_throw_main || g_fingers[i].is_throw_hold) && !g_fingers[i].suppressed) {
                    g_fingers[i].suppressed = true;
                    g_fingers[i].cam = false;
                    any_throw = true;
                }
            }
            if (any_bow) g_bow_cancel_zr_until = now + 36;
            if (any_throw) g_throw_cancel_r_until = now + 36;
            bool holding_bomb = g_game.holding_round_bomb || g_game.holding_cube_bomb;
            if (any_bow || any_throw || g_rune_active_mode || holding_bomb) {
                g_rcast_phase = 0;
                g_rune_active_mode = false;
                g_rune_active_idx = -1;
                pulse_button_locked(TB_B, now, 150);
                g_cancel_flash_until = now + 240;
            }
            g_fingers[g_nfingers - 1].bit = -1;
        } else if (ctl_slot == SLOT_DROP) {
            if (g_game.holding_round_bomb || g_game.holding_cube_bomb || g_game.is_carrying) {
                pulse_button_locked(TB_A, now, 120);
                g_drop_flash_until = now + 240;
            } else if (g_game.is_climbing || g_game.is_gliding) {
                pulse_button_locked(TB_B, now, 150);
                g_drop_flash_until = now + 240;
            }
            g_fingers[g_nfingers - 1].bit = -1;
        }

        if (ctl_slot == SLOT_MENU_HELMET) { *out_action = CHUD_ACT_HUB_LOG; g_fingers[g_nfingers - 1].slot = -1; }
        else if (ctl_slot == SLOT_MENU_CLOTH) { *out_action = CHUD_ACT_HUB_ALBUM; g_fingers[g_nfingers - 1].slot = -1; }
        else if (ctl_slot == SLOT_MENU_WEAPON) { *out_action = CHUD_ACT_HUB_SYS; g_fingers[g_nfingers - 1].slot = -1; }
        else if (ctl_slot == SLOT_MENU_BAG) { *out_action = CHUD_ACT_INVENTORY; g_fingers[g_nfingers - 1].slot = -1; }
        else if (ctl_slot == SLOT_MENU_SETTING) { *out_action = CHUD_ACT_OPTIONS; g_fingers[g_nfingers - 1].slot = -1; }

    } else if (e->type == SDL_EVENT_FINGER_MOTION && f >= 0) {
        float px = g_fingers[f].x, py = g_fingers[f].y;
        g_fingers[f].x = x;
        g_fingers[f].y = y;
        float dist_from_start = hypotf(x - g_fingers[f].sx, y - g_fingers[f].sy);
        if (dist_from_start > g_fingers[f].max_dist) g_fingers[f].max_dist = dist_from_start;
        if (g_fingers[f].minimap_cand && dist_from_start >= 15.0f) {
            g_fingers[f].minimap_cand = false;
        }

        if (g_fingers[f].slot == -2) {
            g_stick_kx = x;
            g_stick_ky = y;
            stick_update_locked(disp_w, disp_h, now);
        } else if (g_fingers[f].slot == -3) {
            float mdx = x - px, mdy = y - py;
            if (g_drag_first_motion) {
                g_drag_first_motion = false;
                float max_step = fmaxf(disp_h * 0.08f, 48.0f);
                float step = hypotf(mdx, mdy);
                if (step > max_step && step > 1e-4f) {
                    float sc = max_step / step;
                    mdx *= sc;
                    mdy *= sc;
                }
            }
            bool use_direct = g_fingers[f].cam && touch_cam_live() && !g_fan_open && g_rune_goal < 0;
            if (use_direct) {
                g_drag_dx = g_drag_dy = 0.0f;
                g_drag_vx = g_drag_vy = 0.0f;
                g_drag_last_input_ns = 0;
                float sens = !touch_cam_aiming() ? 1.0f : (g_settings.touch_cam_aim > 0.05f ? g_settings.touch_cam_aim : 1.0f);
                float k = 360.0f / fmaxf(disp_w, disp_h) * (g_settings.touch_cam_sens > 0.05f ? g_settings.touch_cam_sens : 1.0f) * sens *
                          widescreen_fov_sens_scale();
                touch_cam_move(mdx * k, -mdy * k * (g_settings.touch_cam_sens_y > 0.05f ? g_settings.touch_cam_sens_y : 1.0f));
            } else {
                g_drag_dx += mdx;
                g_drag_dy += mdy;
            }
            g_cam_kx = x;
            g_cam_ky = y;
        } else if ((g_fingers[f].is_bow_draw ||
                    (g_fingers[f].is_stance_swap && !g_bow_mode && !g_rune_active_mode &&
                     !g_game.holding_round_bomb && !g_game.holding_cube_bomb && !g_game.is_carrying &&
                     hypotf(g_fingers[f].x - g_fingers[f].sx, g_fingers[f].y - g_fingers[f].sy) >= 14.0f) ||
                    g_fingers[f].is_throw_main || g_fingers[f].is_throw_hold || g_fingers[f].is_rune_cast_main) && !g_fingers[f].suppressed) {
            if (g_fingers[f].is_stance_swap && !g_fingers[f].is_bow_draw) {
                g_fingers[f].is_bow_draw = true;
                g_fingers[f].cam = true;
                g_bow_mode = true;
                g_bow_drag_dx = g_bow_drag_dy = 0.0f;
            }
            g_bow_drag_dx += x - px;
            g_bow_drag_dy += y - py;
            if (touch_cam_live()) {
                float aim_sens = g_settings.touch_cam_aim > 0.05f ? g_settings.touch_cam_aim : 1.0f;
                float k = 360.0f / fmaxf(disp_w, disp_h) *
                          (g_settings.touch_cam_sens > 0.05f ? g_settings.touch_cam_sens : 1.0f) * aim_sens *
                          widescreen_fov_sens_scale();
                touch_cam_move((x - px) * k,
                               -(y - py) * k * (g_settings.touch_cam_sens_y > 0.05f ? g_settings.touch_cam_sens_y : 1.0f));
            }
        } else if (g_fingers[f].slot == SLOT_SHIELD) {
            float dx = x - g_fingers[f].sx, dy = y - g_fingers[f].sy;
            float r = btns[SLOT_SHIELD].r * 0.65f;
            if (dx * dx + dy * dy > r * r) {
                if (!g_surf_a_at && now - g_parry_ms > PARRY_MS) {
                    pulse_button_locked(TB_A, now, PULSE_MS);
                    g_parry_ms = now;
                }
                g_fingers[f].sx = x;
                g_fingers[f].sy = y;
            }
        }
    } else if ((e->type == SDL_EVENT_FINGER_UP || e->type == SDL_EVENT_FINGER_CANCELED) && f >= 0) {
        bool cancelled = (e->type == SDL_EVENT_FINGER_CANCELED);
        const FingerState fs_up = g_fingers[f];
        int slot = fs_up.slot;
        float final_dist = fmaxf(fs_up.max_dist, hypotf(x - fs_up.sx, y - fs_up.sy));

        if (!cancelled && fs_up.minimap_cand) {
            if (now - fs_up.t0 < 220 && final_dist < 15.0f) {
                pulse_button_locked(TB_MINUS, now, PULSE_MS);
            }
        }
        if (slot == -2) {
            g_stick_on = false;
            g_sprint_locked = false;
            g_sprint_zone_enter_ms = 0;
        } else if (slot == -3) {
            g_cam_on = false;
            g_drag_dx = g_drag_dy = 0.0f;
            g_drag_vx = g_drag_vy = 0.0f;
            g_drag_last_input_ns = 0;
            g_drag_first_motion = false;
            if (!cancelled && !fs_up.minimap_cand &&
                (now - fs_up.t0 <= TAP_INTERACT_MAX_MS) && (final_dist <= TAP_INTERACT_MAX_PX)) {
                bool bow_drawing = false, picker_open = (g_fan_open || g_rune_goal >= 0);
                for (int i = 0; i < g_nfingers; i++) {
                    if (i == f) continue;
                    const FingerState &of = g_fingers[i];
                    if (of.is_bow_draw && !of.suppressed) bow_drawing = true;
                    if ((of.is_melee_picker || of.is_shield_picker) || of.is_bow_picker || of.is_arrow_picker) picker_open = true;
                }
                if (!bow_drawing && !picker_open) {
                    pulse_button_locked(TB_A, now, PULSE_MS);
                    spawn_ripple_locked(x, y, now);
                        // Bomb placed state updates natively from BOTW RAM
                }
            }
        } else if (slot >= 0 && slot < SLOT_COUNT) {
            if (fs_up.is_flurry_slash) {
                // Keep rapid TB_Y pulse crisp and separated; never stretch into Spin Attack
            } else if (fs_up.is_melee_main) {
                g_sword_hold_start_ms = 0;
                if (!cancelled && now - fs_up.t0 < PULSE_MS) {
                    pulse_button_locked(TB_Y, fs_up.t0, PULSE_MS);
                }
            } else if (fs_up.is_throw_main) {
                g_bow_drag_dx = g_bow_drag_dy = 0.0f;
                if (!fs_up.suppressed && !cancelled) {
                    // Release throws held bomb/rock right where you aimed (TB_R); RAM updates state natively
                    pulse_button_locked(TB_R, now, 120);
                }
            } else if (fs_up.is_throw_hold) {
                // Hold (>=165ms) or drag (>=14px) aims & throws; quick-tap cancels cleanly so you never chuck your sword!
                g_bow_drag_dx = g_bow_drag_dy = 0.0f;
                bool quick_tap = (now - fs_up.t0 < 165) && (final_dist < 14.0f);
                if (!fs_up.suppressed && !cancelled && quick_tap) {
                    g_throw_cancel_r_until = now + 48;
                    pulse_button_locked(TB_B, now + 12, 120);
                }
            } else if (fs_up.is_rune_cast_main) {
                g_bow_drag_dx = g_bow_drag_dy = 0.0f;
                if (!fs_up.suppressed && !cancelled) {
                    pulse_button_locked(TB_A, now, 110);
                }
            } else if (fs_up.is_stance_swap) {
                if (fs_up.is_bow_draw) {
                    g_bow_drag_dx = g_bow_drag_dy = 0.0f;
                    if (!fs_up.suppressed && !cancelled) g_bow_mode = true;
                } else if (!cancelled && now - fs_up.t0 < 350) {
                    bool holding_bomb = g_game.holding_round_bomb || g_game.holding_cube_bomb;
                    (void)holding_bomb;
                    if (false) {
                        // Cleanly cancel active Slate Rune OR despawn held Bomb via TB_B!
                        g_rcast_phase = 0;
                        g_rune_active_mode = false;
                        g_rune_active_idx = -1;
                        pulse_button_locked(TB_B, now, 140);
                    } else {
                        bool was_bow = g_bow_mode;
                        g_bow_mode = !g_bow_mode;
                        if (was_bow) {
                            if (!g_game.is_gliding && !g_game.is_climbing) {
                                pulse_button_locked(TB_Y, now, 100);
                            }
                        } else {
                            if (g_game.is_airborne) {
                                // Midair quick-tap on Small Bow -> instant relaxed no-aim Bullet Time (Wind Bomb native!)
                                pulse_button_locked(TB_ZR, now, 100);
                            } else if (!g_game.is_climbing && !g_game.is_swimming &&
                                       !g_game.is_riding && !g_game.is_carrying) {
                                // Ground quick-tap -> native Bow-in-hand transition without firing an arrow
                                __atomic_store_n(&g_bow_equip_req, true, __ATOMIC_RELEASE);
                            }
                        }
                    }
                }
            } else if (fs_up.is_ability) {
                if (!fs_up.suppressed) {
                    if (!fs_up.wheel && !cancelled) {
                        bool slate_aim = g_rune_active_mode && g_rune_active_idx >= 2 && g_rune_active_idx <= 7;
                        if (g_game.is_riding_bike) {
                            // Safely ignored while riding Master Cycle Zero (casting paused until dismount)
                        } else if (g_game.is_riding && !g_game.is_riding_bike) {
                            if (now - fs_up.t0 < 60) pulse_button_locked(TB_L, now, PULSE_MS);
                        } else if (g_game.magnesis_grabbing) {
                            pulse_button_locked(TB_B, now, 120);
                        } else if (slate_aim) {
                            pulse_button_locked(TB_A, now, 110);
                        } else if (g_rune_now == 6) {
                            // Safety guard: switch BOTW from rune 6 back to g_last_combat_rune first, then fire TB_L
                            if (is_combat_rune(g_last_combat_rune)) {
                                g_rune_goal = -1;
                                g_goal_steps = 0;
                                g_rune_auto_cast = false;
                                g_wheel_commit_rune = g_last_combat_rune;
                                g_wheel_commit_until = now + 380;
                                g_wheel_commit_synced_at = 0;
                                g_cycle_cast_after_sync = true;
                                g_cycle_cast_wait_unpause = false;
                                g_cycle_cast_target = g_last_combat_rune;
                                __atomic_store_n(&g_wheel_commit_hide_atomic, true, __ATOMIC_RELEASE);
                                __atomic_store_n(&g_wheel_synced_rune, -1, __ATOMIC_RELEASE);
                                __atomic_store_n(&g_wheel_want_rune, g_last_combat_rune, __ATOMIC_RELEASE);
                                g_picker_grace_until = now + 800;
                            }
                        } else {
                            pulse_button_locked(TB_L, now, PULSE_MS);
                        }
                    } else if (fs_up.wheel && g_fan_open && !cancelled) {
                        fan_update_locked(x, y, fs_up.sx, fs_up.sy);
                        if (g_fan_sel >= 0 && g_fan_sel < kWheelFinCount && g_fan_items[g_fan_sel] >= 0) {
                            g_wheel_flash_wedge = g_fan_sel;
                            g_wheel_flash_t0 = now;
                            g_wheel_flash_until = now + 135;
                            int chosen = g_fan_items[g_fan_sel];
                            if (is_combat_rune(chosen)) {
                                g_last_combat_rune = chosen;
                                g_direct_rune_target = -1;
                                g_direct_rune_frames = 0;
                                g_rune_goal = -1;
                                g_goal_steps = 0;
                                g_rune_auto_cast = false;
                                if (!g_game.is_riding_bike) {
                                    // On foot: silently equip selected combat rune onto SLOT_ABILITY (NO auto-cast TB_L)
                                    if (chosen != g_rune_now) {
                                        g_wheel_commit_rune = chosen;
                                        g_wheel_commit_until = now + 380;
                                        g_wheel_commit_synced_at = 0;
                                        g_cycle_cast_after_sync = false;
                                        g_cycle_cast_wait_unpause = false;
                                        g_cycle_cast_target = -1;
                                        __atomic_store_n(&g_wheel_commit_hide_atomic, true, __ATOMIC_RELEASE);
                                        __atomic_store_n(&g_wheel_synced_rune, -1, __ATOMIC_RELEASE);
                                        __atomic_store_n(&g_wheel_want_rune, chosen, __ATOMIC_RELEASE);
                                        g_picker_grace_until = now + 800;
                                    } else {
                                        g_wheel_commit_rune = -1;
                                        g_wheel_commit_until = 0;
                                        g_wheel_commit_synced_at = 0;
                                        g_cycle_cast_after_sync = false;
                                        g_cycle_cast_wait_unpause = false;
                                        g_cycle_cast_t0 = 0;
                                        g_cycle_cast_target = -1;
                                        __atomic_store_n(&g_wheel_want_rune, -1, __ATOMIC_RELEASE);
                                    }
                                } else {
                                    // On bike: pre-select g_last_combat_rune for dismount without casting TB_L
                                    g_wheel_commit_rune = -1;
                                    g_wheel_commit_until = 0;
                                    g_wheel_commit_synced_at = 0;
                                    g_cycle_cast_after_sync = false;
                                    g_cycle_cast_wait_unpause = false;
                                    g_cycle_cast_target = -1;
                                    __atomic_store_n(&g_wheel_want_rune, -1, __ATOMIC_RELEASE);
                                }
                            }
                        }
                        g_fan_cursor_place = -1;
                    }
                }
                g_fan_open = false;
                g_fan_sel = -1;
                g_fan_drag_active = false;
                g_fan_cursor_place = -1;
                g_fan_start_rune = -1;
            } else if ((fs_up.is_melee_picker || fs_up.is_shield_picker)) {
                if (!cancelled && now - fs_up.t0 < 200) {
                    pulse_button_locked(TB_RIGHT, now, 220);
                    g_quick_weap_flick_until = now + 300;
                }
            } else if (fs_up.is_bow_picker || fs_up.is_arrow_picker) {
                bool other_bow_draw = false;
                for (int i = 0; i < g_nfingers; i++) {
                    if (i != f && g_fingers[i].is_bow_draw && !g_fingers[i].suppressed)
                        other_bow_draw = true;
                }
                if (!other_bow_draw) {
                    g_picker_cancel_zr_until = now + 45;
                    pulse_button_locked(TB_B, now + 18, 130);
                }
            } else if (fs_up.is_bow_draw) {
                if (fs_up.is_stance_swap && !fs_up.suppressed && !cancelled) g_bow_mode = true;
                g_bow_drag_dx = g_bow_drag_dy = 0.0f;
                if (!fs_up.suppressed && !cancelled) {
                    bool quick_tap = !fs_up.is_stance_swap && (now - fs_up.t0 < 165) && (final_dist < 14.0f);
                    if (quick_tap) {
                        if (g_game.is_airborne) {
                            // Midair quick-tap -> relaxed no-aim Bullet Time (Wind Bomb native!)
                            pulse_button_locked(TB_ZR, fs_up.t0, 100);
                        } else {
                            // Choice A on Ground -> cancel draw before releasing ZR so ZERO arrows fire, return to Bow-in-hand!
                            g_bow_cancel_zr_until = now + 48;
                            pulse_button_locked(TB_B, now + 12, 120);
                            if (!g_game.is_climbing && !g_game.is_swimming && !g_game.is_riding && !g_game.is_carrying) {
                                __atomic_store_n(&g_bow_equip_req, true, __ATOMIC_RELEASE);
                            }
                        }
                    }
                }
            } else if (slot != SLOT_CANCEL && slot != SLOT_DROP) {
                int bit = fs_up.bit;
                if (slot == SLOT_SHIELD && !cancelled && g_surf_a_at != 0 &&
                    (now - fs_up.t0 >= 75 || fs_up.max_dist >= 6.0f)) {
                    // Tighten tap + 2nd-tap-hold/drag Shield Surf so TB_ZL stays held through g_surf_a_at + TB_A
                    uint64_t need_dur = (g_surf_a_at > fs_up.t0 ? (g_surf_a_at - fs_up.t0) : 0) + PULSE_MS;
                    if (need_dur < PULSE_MS) need_dur = PULSE_MS;
                    pulse_button_locked(TB_ZL, fs_up.t0, need_dur);
                } else if (bit >= 0 && bit < 16 && !cancelled && now - fs_up.t0 < PULSE_MS) {
                    pulse_button_locked(bit, fs_up.t0, PULSE_MS);
                }
            }
            if (slot == SLOT_SHIELD) g_block_up_ms = now;
        }
        g_fingers[f] = g_fingers[--g_nfingers];
    }

    pthread_mutex_unlock(&g_lock);
    return true;
}

void custom_hud_frame_apply(float disp_w, float disp_h, uint64_t *buttons_inout,
                            int32_t *lx_inout, int32_t *ly_inout,
                            int32_t *rx_inout, int32_t *ry_inout) {
    uint64_t now = SDL_GetTicks();
    uint64_t now_ns = SDL_GetTicksNS();
    bool talk = g_settings.touch_talk && widescreen_talk();

    HudBtnGeom btns[SLOT_COUNT];
    compute_buttons(disp_w, disp_h, btns, talk);
    float jx0, jy0, jR;
    compute_joystick_rest(disp_w, disp_h, &jx0, &jy0, &jR);

    pthread_mutex_lock(&g_lock);
    g_disp_w = disp_w;
    g_disp_h = disp_h;

    double dt = g_drag_last_ns ? (double)(now_ns - g_drag_last_ns) / 1e9 : 0.0;
    g_drag_last_ns = now_ns;
    if (dt <= 0.0 || dt > 0.25) dt = 1.0 / 30.0;

    g_hud_now_ms = now;
    inspect_fast_combat_state(now);
    g_rune_now = gdt_rune(&g_runes_owned);
    if (is_combat_rune(g_rune_now) && ((g_runes_owned >> g_rune_now) & 1u) != 0) {
        g_last_combat_rune = g_rune_now;
    } else if (!is_combat_rune(g_last_combat_rune) || ((g_runes_owned >> g_last_combat_rune) & 1u) == 0) {
        g_last_combat_rune = -1;
        for (int w = 0; w < kWheelFinCount; w++) {
            int r = kWheelSlotRune[w];
            if (is_combat_rune(r) && ((g_runes_owned >> r) & 1u) != 0) {
                g_last_combat_rune = r;
                break;
            }
        }
    }
    bool prev_fan_open = g_fan_open;
    g_fan_open = false;

    uint64_t b = *buttons_inout;
    int bow_idx = -1, pick_idx = -1, wheel_idx = -1;
    bool wheel_start = false;
    bool cam_hold = false;

    for (int i = 0; i < g_nfingers; i++) {
        FingerState &fs = g_fingers[i];
        int s = fs.slot;
        if (s == -3 && fs.cam) cam_hold = true;
        if (s < 0 || s >= SLOT_COUNT) continue;

        if (fs.is_ability) {
            if (fs.suppressed) continue;
            if (g_game.is_riding && !g_game.is_riding_bike) {
                b |= 1ull << TB_L;  // Horseback Heart (Soothe): never open Rune Wheel when held
                continue;
            }
            bool start = !fs.wheel && (now - fs.t0 >= POWER_HOLD_MS);
            if (start) fs.wheel = true;
            if (fs.wheel && g_rune_now >= 0 && g_rune_goal < 0 && (g_runes_owned & ~(1u << 6)) != 0) {
                g_direct_rune_target = -1; g_direct_rune_frames = 0;
                g_fan_open = true;
                b |= 1ull << TB_UP;  // Immediate native pause=4 freeze while custom Rune Wheel is open
                fan_update_locked(fs.x, fs.y, fs.sx, fs.sy);
            } else if (fs.wheel && g_rune_now < 0) {
                b |= 1ull << TB_UP;
                wheel_idx = i;
                wheel_start = start;
            }
            continue;
        }

        if (fs.is_bow_draw) {
            if (!fs.suppressed) {
                b |= 1ull << TB_ZR;
                bow_idx = i;
                if (touch_cam_live()) cam_hold = true;
            }
            continue;
        }
        if (fs.is_throw_hold) {
            if (!fs.suppressed) {
                b |= 1ull << TB_R;
                bow_idx = i;
                if (touch_cam_live()) cam_hold = true;
            }
            continue;
        }
        if (fs.is_throw_main || fs.is_rune_cast_main) {
            if (!fs.suppressed) {
                // Hold & drag aims camera smoothly; release throws (TB_R) or casts rune (TB_A)
                bow_idx = i;
                if (touch_cam_live()) cam_hold = true;
            }
            continue;
        }
        if (fs.is_stance_swap) {
            if (!fs.suppressed && !g_bow_mode && !g_rune_active_mode &&
                !g_game.holding_round_bomb && !g_game.holding_cube_bomb && !g_game.is_carrying &&
                !fs.is_bow_draw && (now - fs.t0 >= 160)) {
                fs.is_bow_draw = true;
                fs.cam = true;
                g_bow_mode = true;
                g_bow_drag_dx = g_bow_drag_dy = 0.0f;
            }
            if (fs.is_bow_draw && !fs.suppressed) {
                b |= 1ull << TB_ZR;
                bow_idx = i;
                if (touch_cam_live()) cam_hold = true;
            }
            continue;
        }

        if (fs.is_melee_picker) {
            b |= 1ull << TB_RIGHT;
            pick_idx = i;
            continue;
        }
        if (fs.is_bow_picker) {
            b |= (1ull << TB_ZR) | (1ull << TB_RIGHT);
            pick_idx = i;
            continue;
        }
        if (fs.is_shield_picker) {
            b |= (1ull << TB_LEFT);
            pick_idx = i;
            continue;
        }
        if (fs.is_arrow_picker) {
            b |= (1ull << TB_ZR) | (1ull << TB_LEFT);
            pick_idx = i;
            continue;
        }

        /* mag_push_frame_guard */
        if (s == SLOT_JUMP && fs.bit == TB_UP && (framepace_paused() || !g_game.magnesis_grabbing)) {
            fs.suppressed = true; fs.bit = -1; continue;
        }
        if (s == SLOT_CROUCH && !fs.is_ride_gas && fs.bit == TB_DOWN &&
            !g_game.magnesis_grabbing && !(g_rune_active_mode && g_rune_active_idx == 4)) {
            fs.suppressed = true; fs.bit = -1; continue;
        }
        if (s == SLOT_CROUCH && fs.is_ride_gas && !g_game.is_riding) {
            fs.suppressed = true; continue;
        }
        if (s == SLOT_BIKE_BRAKE && !g_game.is_riding_bike) {
            fs.suppressed = true; continue;
        }
        if (fs.bit >= 0 && fs.bit < 16) b |= 1ull << fs.bit;
    }

    if (!sprint_lock_allowed_locked()) {
        g_sprint_locked = false;
        g_sprint_zone_enter_ms = 0;
    }
    if (g_sprint_locked) b |= 1ull << TB_B;
    if (now < g_bow_cancel_zr_until || now < g_picker_cancel_zr_until) b |= 1ull << TB_ZR;
    if (now < g_throw_cancel_r_until) b |= 1ull << TB_R;
    if (g_surf_a_at && now >= g_surf_a_at) {
        pulse_button_locked(TB_A, now, PULSE_MS);
        g_surf_a_at = 0;
    }
    tick_rune_fan_sequencer_locked(now);
    for (int i = 0; i < 16; i++) {
        if (now >= g_pulse_start[i] && now < g_pulse_until[i]) b |= 1ull << i;
    }

    bool goal_active = false;
    if (g_rune_goal >= 0) {
        if (now - g_goal_start > 4000) {
            g_rune_goal = -1;
            g_rune_auto_cast = false;
        } else if (g_goal_steps == 0) {
            if (!g_goal_done) g_goal_done = now + 150;
            if (now >= g_goal_done) {
                int finished_rune = g_rune_goal;
                bool do_cast = g_rune_auto_cast;
                g_rune_goal = -1;
                g_rune_auto_cast = false;
                *rx_inout = 0;
                if (do_cast && finished_rune >= 0 && finished_rune < 8) {
                    rune_fan_auto_activate_locked(finished_rune, -1, now);
                }
            } else {
                goal_active = true;
            }
        } else {
            goal_active = true;
            if (now - g_goal_start > 150 && now >= g_flick_gap_until) {
                g_flick_dir = g_goal_steps > 0 ? 1 : -1;
                g_goal_steps -= g_flick_dir;
                g_flick_until = now + FLICK_MS;
                g_flick_gap_until = g_flick_until + FLICK_MS;
            }
        }
    }
    __atomic_store_n(&g_wheel_commit_hide_atomic, (g_wheel_commit_rune >= 0 || g_rune_goal >= 0), __ATOMIC_RELEASE);
    bool wheel_commit_active = false;
    if (g_wheel_commit_rune >= 0) {
        int synced = __atomic_load_n(&g_wheel_synced_rune, __ATOMIC_ACQUIRE);
        if (synced == g_wheel_commit_rune) {
            if (g_wheel_commit_synced_at == 0) g_wheel_commit_synced_at = now;
            if (g_cycle_cast_after_sync && (now - g_wheel_commit_synced_at) < 65) {
                wheel_commit_active = true;
                __atomic_store_n(&g_wheel_want_rune, g_wheel_commit_rune, __ATOMIC_RELEASE);
            } else {
                if (g_cycle_cast_after_sync) {
                    g_cycle_cast_wait_unpause = true;
                    g_cycle_cast_t0 = now;
                    g_cycle_cast_ready_at = 0;
                    g_cycle_cast_target = g_wheel_commit_rune;
                }
                g_wheel_commit_rune = -1;
                g_wheel_commit_until = 0;
                g_wheel_commit_synced_at = 0;
                g_cycle_cast_after_sync = false;
                __atomic_store_n(&g_wheel_want_rune, -1, __ATOMIC_RELEASE);
            }
        } else if (now >= g_wheel_commit_until) {
            g_wheel_commit_rune = -1;
            g_wheel_commit_until = 0;
            g_wheel_commit_synced_at = 0;
            g_cycle_cast_after_sync = false;
            __atomic_store_n(&g_wheel_want_rune, -1, __ATOMIC_RELEASE);
        } else {
            wheel_commit_active = true;
            __atomic_store_n(&g_wheel_want_rune, g_wheel_commit_rune, __ATOMIC_RELEASE);
        }
    }
    if (g_cycle_cast_wait_unpause) {
        uint32_t tmp_owned = 0; int live_rune = gdt_rune(&tmp_owned);
        if (live_rune >= 0 && live_rune < 8) g_rune_now = live_rune;
        if (now - g_cycle_cast_t0 > 1400) {
            g_cycle_cast_wait_unpause = false;
            g_cycle_cast_ready_at = 0;
            g_cycle_cast_target = -1;
        } else if (!framepace_paused() && g_cycle_cast_target >= 0 && g_rune_now == g_cycle_cast_target) {
            if (g_cycle_cast_ready_at == 0) g_cycle_cast_ready_at = now;
            if (now - g_cycle_cast_ready_at >= 110) {
                g_cycle_cast_wait_unpause = false;
                g_cycle_cast_ready_at = 0;
                g_cycle_cast_target = -1;
                pulse_button_locked(TB_L, now, 140);
            }
        }
    }
    if (goal_active || wheel_commit_active) b |= 1ull << TB_UP;

    // Permanent Shield Lock (ZL Toggle) state machine & safe auto-unlock conditions
    {
        bool slock_picker_or_wheel = g_fan_open || (pick_idx >= 0) || (wheel_idx >= 0) ||
                                     goal_active || wheel_commit_active;
        if (g_sprint_locked) {
            g_shield_locked = false;  // Pushing into Sprint Lock immediately breaks ZL strafe
        } else if (framepace_paused() && !slock_picker_or_wheel) {
            g_shield_locked = false;  // Real Pause / Map / System menu clears lock
        } else if (!shield_lock_allowed_locked()) {
            g_shield_locked = false;  // Climb / Glide / Swim / Carry / Bomb / Slate Rune aim
        }
        if (g_shield_locked && !slock_picker_or_wheel && !framepace_paused()) {
            b |= 1ull << TB_ZL;
        }
    }
    *buttons_inout = b;

    if (g_stick_on) {
        float dx = g_stick_kx - g_stick_cx;
        float dy = g_stick_ky - g_stick_cy;
        float d = sqrtf(dx * dx + dy * dy);
        if (d > 1e-4f) {
            float norm = clampf(d / jR, 0.0f, 1.0f);
            float curved = (norm < 0.06f) ? 0.0f : powf((norm - 0.06f) / 0.94f, 1.48f);
            float ux = dx / d, uy = dy / d;
            int32_t lx = (int32_t)(ux * curved * 32767.0f);
            int32_t ly = (int32_t)(-uy * curved * 32767.0f);
            if (g_sprint_locked && ly < (int32_t)(32767.0f * 0.88f)) ly = (int32_t)(32767.0f * 0.88f);
            *lx_inout = lx;
            *ly_inout = ly;
        } else {
            *lx_inout = 0;
            *ly_inout = 0;
        }
    } else {
        *lx_inout = 0;
        *ly_inout = 0;
    }

    // Right Stick / Direct Camera output (single-finger bow draw ALWAYS drives camera)
    static uint64_t s_fan_open_since = 0;
    (void)s_fan_open_since;
    if (g_fan_open && !prev_fan_open) {
        s_fan_open_since = now;
        g_fan_start_rune = g_rune_now;
        g_fan_cursor_place = -1;
        g_wheel_commit_rune = -1;
        g_wheel_commit_until = 0;
        __atomic_store_n(&g_wheel_synced_rune, -1, __ATOMIC_RELEASE);
        __atomic_store_n(&g_wheel_want_rune, -1, __ATOMIC_RELEASE);
        g_flick_until = g_flick_gap_until = 0;
    } else if (!g_fan_open) {
        s_fan_open_since = 0;
        g_fan_drag_active = false;
        if (g_wheel_commit_rune < 0) {
            __atomic_store_n(&g_wheel_want_rune, -1, __ATOMIC_RELEASE);
        }
    }

    bool fan_sync_step = false;
    if (g_fan_open) {
        int desired = (g_fan_sel >= 0 && g_fan_sel < 8 && g_fan_items[g_fan_sel] >= 0)
                      ? g_fan_items[g_fan_sel] : -1;
        __atomic_store_n(&g_wheel_want_rune, desired, __ATOMIC_RELEASE);
    }

    __atomic_store_n(&g_fan_open_atomic, g_fan_open || goal_active || wheel_commit_active, __ATOMIC_RELEASE);

    if (pick_idx < 0) g_pick_detent_on = false;
    if (g_fan_open || goal_active) g_picker_grace_until = now + 320;
    bool cam_busy = (bow_idx < 0) && (g_aiming || g_fan_open || goal_active || pick_idx >= 0 || wheel_idx >= 0);
    touch_cam_hold(cam_hold && !cam_busy);

    if (goal_active || fan_sync_step) {
        *rx_inout = (now < g_flick_until) ? g_flick_dir * 32767 : 0;
        *ry_inout = 0;
        g_aiming = true;
    } else if (wheel_idx >= 0) {
        wheel_steps_locked(g_fingers[wheel_idx].x, wheel_start, now);
        *rx_inout = (now < g_flick_until) ? g_flick_dir * 32767 : 0;
        *ry_inout = 0;
        g_aiming = true;
    } else if (now < g_quick_weap_flick_until && now + 80 >= g_quick_weap_flick_until) {
        *rx_inout = 32767;
        *ry_inout = 0;
    } else if (pick_idx >= 0) {
        g_picker_grace_until = now + 320;
        const FingerState &pfs = g_fingers[pick_idx];
        if (!g_pick_detent_on || fabsf(pfs.sx - g_pick_detent_sx) > 2.0f) {
            g_pick_detent_on = true;
            g_pick_detent_sx = pfs.sx;
            g_pick_sent_step = 0;
            g_flick_until = g_flick_gap_until = 0;
        }
        float cur_x = g_cam_on ? g_cam_kx : pfs.x;
        float ox = cur_x - pfs.sx;
        // Discrete magnetic detents (~1 thumb-notch per item with hysteresis -> stops dead on each item!)
        float step_px = fmaxf(56.0f, disp_h * 0.068f);
        float raw_steps = ox / step_px;
        int desired_step = g_pick_sent_step;
        if (raw_steps > (float)g_pick_sent_step + 0.55f) desired_step = (int)floorf(raw_steps + 0.45f);
        else if (raw_steps < (float)g_pick_sent_step - 0.55f) desired_step = (int)ceilf(raw_steps - 0.45f);
        if (desired_step != g_pick_sent_step && now >= g_flick_gap_until) {
            g_flick_dir = (desired_step > g_pick_sent_step) ? 1 : -1;
            g_flick_until = now + 65;
            g_flick_gap_until = g_flick_until + 75;
            g_pick_sent_step += g_flick_dir;
        }
        *rx_inout = (now < g_flick_until) ? g_flick_dir * 32767 : 0;
        *ry_inout = 0;
        g_aiming = true;
    } else if (bow_idx >= 0 && !touch_cam_live()) {
        // Fallback right-stick aiming for Bow Mode when direct-camera hook is inactive
        if (g_bow_drag_dx != 0.0f || g_bow_drag_dy != 0.0f) {
            float sens = g_settings.touch_aim_sens > 0.1f ? g_settings.touch_aim_sens : 1.0f;
            float full = disp_h * 0.65f / sens;
            float vx = (float)(g_bow_drag_dx / dt) / full;
            float vy = (float)(-g_bow_drag_dy / dt) / full;
            g_bow_drag_dx = g_bow_drag_dy = 0.0f;
            float m = sqrtf(vx * vx + vy * vy);
            float out = m < 0.01f ? 0.0f : fminf(1.0f, 0.18f + 0.82f * m);
            float k = m > 0.0f ? out / m : 0.0f;
            *rx_inout = (int32_t)(vx * k * 32767.0f);
            *ry_inout = (int32_t)(vy * k * 32767.0f);
        } else {
            *rx_inout = 0;
            *ry_inout = 0;
        }
        g_aiming = true;
    } else {
        g_bow_drag_dx = g_bow_drag_dy = 0.0f;
        if (!g_cam_on) {
            g_drag_dx = g_drag_dy = 0.0f;
            g_drag_vx = g_drag_vy = 0.0f;
            g_drag_last_input_ns = 0;
            g_drag_first_motion = false;
            *rx_inout = 0;
            *ry_inout = 0;
        } else {
            double dt_cam = dt;
            if (dt_cam < 0.008) dt_cam = 0.008;
            if (dt_cam > 0.05) dt_cam = 0.05;
            if (g_drag_dx != 0.0f || g_drag_dy != 0.0f) {
                float fov_scale = widescreen_fov_sens_scale();
                float sens = (g_settings.touch_drag_sens > 0.1f ? g_settings.touch_drag_sens : 1.0f) * fov_scale;
                float full = disp_h * 0.90f / sens;
                float tx = (float)(g_drag_dx / dt_cam) / full;
                float ty = (float)(-g_drag_dy / dt_cam) / full;
                g_drag_dx = g_drag_dy = 0.0f;
                // Snap immediately on direction reversal so swiping back has zero hesitation lag
                if (tx * g_drag_vx < 0.0f) g_drag_vx = 0.0f;
                if (ty * g_drag_vy < 0.0f) g_drag_vy = 0.0f;
                float alpha = 1.0f - expf(-(float)dt_cam / 0.016f);
                g_drag_vx += (tx - g_drag_vx) * alpha;
                g_drag_vy += (ty - g_drag_vy) * alpha;
                g_drag_last_input_ns = now_ns;
            } else if (g_drag_last_input_ns != 0 && (now_ns - g_drag_last_input_ns) <= 80000000ULL) {
                // Bridge missed Android touch polls while finger stays down (80 ms covers 30 FPS frames cleanly)
                float hold_decay = expf(-(float)dt_cam / 0.045f);
                g_drag_vx *= hold_decay;
                g_drag_vy *= hold_decay;
            } else {
                g_drag_vx = g_drag_vy = 0.0f;
            }
            float m = sqrtf(g_drag_vx * g_drag_vx + g_drag_vy * g_drag_vy);
            // Smooth soft-knee curve: immediate linear response on gentle drags, no 0.15 step jump or premature ±32767 whip
            float out = m < 0.004f ? 0.0f : fminf(1.0f, m / (1.0f + 0.55f * m));
            float k = m > 0.0f ? out / m : 0.0f;
            *rx_inout = (int32_t)(g_drag_vx * k * 32767.0f);
            *ry_inout = (int32_t)(g_drag_vy * k * 32767.0f);
        }
        g_aiming = false;
    }

    pthread_mutex_unlock(&g_lock);
}

void custom_hud_draw(ImDrawList *dl, ImFont *font, ImVec2 display, float alpha, float op) {
    (void)alpha;  // Disable stock inactivity auto-fade so gameplay HUD stays 100% crisp at all times
    load_atlases_once();
    uint64_t now_ms = SDL_GetTicks();
    uint64_t gap_ms = g_prev_draw_ms ? (now_ms - g_prev_draw_ms) : 1000;
    float dt = g_prev_draw_ms ? clampf((float)gap_ms / 1000.0f, 0.001f, 0.05f) : (1.0f / 60.0f);
    g_prev_draw_ms = now_ms;

    theme_reload_if_needed(now_ms);
    inspect_live_game(now_ms);
    inspect_fast_combat_state(now_ms);
    xp_update(now_ms);

    float vis_op = clampf(op * g_theme.hud_opacity, 0.05f, 1.0f);
    float base_vis_op = vis_op;

    float tgt[3];
    target_accent_rgb(tgt);
    float k_lerp = clampf(dt * 4.5f, 0.0f, 1.0f);
    for (int i = 0; i < 3; i++) g_accent_rgb[i] = lerpf(g_accent_rgb[i], tgt[i], k_lerp);

    // Half-heart (<= 2 quarter-hearts) slow red blink synced to Link's 2.0s blink & beep SFX
    static bool s_prev_low_hp = false;
    static float s_low_hp_phase = 0.0f;
    if (g_game.combat_danger) {
        if (!s_prev_low_hp || gap_ms > 350) {
            s_low_hp_phase = 0.0f;
        } else {
            s_low_hp_phase += dt;
            if (s_low_hp_phase >= 2.0f) s_low_hp_phase = fmodf(s_low_hp_phase, 2.0f);
        }
        float blink = 0.0f;
        if (s_low_hp_phase < 0.12f) {
            blink = sinf((s_low_hp_phase / 0.12f) * (PI_F * 0.5f));
        } else if (s_low_hp_phase < 0.72f) {
            blink = 0.5f * (1.0f + cosf(((s_low_hp_phase - 0.12f) / 0.60f) * PI_F));
        }
        g_accent_rgb[0] = lerpf(150.0f, 255.0f, blink);
        g_accent_rgb[1] = lerpf(26.0f,  58.0f,  blink);
        g_accent_rgb[2] = lerpf(34.0f,  66.0f,  blink);
        vis_op *= lerpf(0.66f, 1.0f, blink);
        s_prev_low_hp = true;
    } else {
        if (s_prev_low_hp) {
            for (int i = 0; i < 3; i++) g_accent_rgb[i] = tgt[i];
        }
        s_prev_low_hp = false;
        s_low_hp_phase = 0.0f;
    }

    uint32_t pressed_mask = 0;
    bool stick_on, sprint_locked, sprint_allowed, fan_open, bow_mode, melee_held, bow_drawing;
    bool throw_held, melee_throw_held, rune_active_mode, bomb_in_hand, bomb_armed, cancel_was_drop;
    int rune_now = -1, last_combat_rune = -1, rune_active_idx = -1;
    float stick_cx, stick_cy, stick_kx, stick_ky;
    uint64_t sword_t0, cancel_flash_until;
    InteractRipple ripples[6];
    pthread_mutex_lock(&g_lock);
    melee_held = false;
    bow_drawing = false;
    throw_held = false;
    melee_throw_held = false;
    for (int i = 0; i < g_nfingers; i++) {
        const FingerState &fs = g_fingers[i];
        if (fs.slot >= 0 && fs.slot < SLOT_COUNT) pressed_mask |= (1u << fs.slot);
        if (fs.is_melee_main) melee_held = true;
        if (fs.is_bow_draw && !fs.suppressed) bow_drawing = true;
        if ((fs.is_throw_main || fs.is_throw_hold) && !fs.suppressed) throw_held = true;
        if (fs.is_throw_hold && !fs.suppressed) melee_throw_held = true;
    }
    stick_on = g_stick_on;
    sprint_locked = g_sprint_locked;
    sprint_allowed = sprint_lock_allowed_locked();
    stick_cx = g_stick_cx; stick_cy = g_stick_cy;
    stick_kx = g_stick_kx; stick_ky = g_stick_ky;
    fan_open = g_fan_open;
    bow_mode = g_bow_mode;
    rune_now = g_rune_now;
    last_combat_rune = g_last_combat_rune;
    rune_active_mode = g_rune_active_mode;
    rune_active_idx = g_rune_active_idx;
    bomb_in_hand = g_bomb_in_hand;
    bomb_armed = g_bomb_armed;
    cancel_was_drop = g_cancel_was_drop;
    sword_t0 = g_sword_hold_start_ms;
    cancel_flash_until = g_cancel_flash_until;
    memcpy(ripples, g_ripples, sizeof ripples);
    pthread_mutex_unlock(&g_lock);

    // Real-truth contextual visibility:
    //  - SLOT_CANCEL (X): Bow aim / Throw aim / Active Slate Rune / Held Bomb (despawn via B)
    //  - SLOT_DROP: Glide / Climb / Carry / Held Bomb (gently place on ground via A)
    //  - SLOT_THROW: Grounded Melee Mode with equipped melee weapon & free hands
    bool slate_rune_aim = rune_active_mode && rune_active_idx >= 2 && rune_active_idx <= 7;
    bool cancel_active = bow_drawing || throw_held || slate_rune_aim || bomb_in_hand || (now_ms < cancel_flash_until);
    bool drop_active = (!bow_drawing && !throw_held &&
                        (bomb_in_hand || g_game.is_carrying || g_game.is_climbing || g_game.is_gliding)) ||
                       (now_ms < g_drop_flash_until);
    bool carry_or_bomb = bomb_in_hand || g_game.is_carrying;
    bool can_throw_carry = carry_or_bomb && !g_game.is_climbing && !g_game.is_gliding &&
                           !g_game.is_swimming && !g_game.is_riding;
    bool can_throw_melee = !bow_mode && !bow_drawing && g_game.has_melee_weapon && !slate_rune_aim &&
                           !g_game.is_climbing && !g_game.is_gliding &&
                           !g_game.is_swimming && !g_game.is_riding && !g_game.is_airborne;
    bool throw_btn_active = throw_held || melee_throw_held || can_throw_carry || can_throw_melee;
    (void)cancel_was_drop;
    g_bow_stance_t = lerpf(g_bow_stance_t, bow_mode ? 1.0f : 0.0f, clampf(dt * 11.0f, 0.0f, 1.0f));
    g_cancel_vis_t = lerpf(g_cancel_vis_t, cancel_active ? 1.0f : 0.0f, clampf(dt * 12.0f, 0.0f, 1.0f));
    g_drop_vis_t   = lerpf(g_drop_vis_t,   drop_active   ? 1.0f : 0.0f, clampf(dt * 12.0f, 0.0f, 1.0f));
    g_throw_vis_t  = lerpf(g_throw_vis_t,  throw_btn_active ? 1.0f : 0.0f, clampf(dt * 12.0f, 0.0f, 1.0f));
    g_sprint_lock_t = lerpf(g_sprint_lock_t, sprint_locked ? 1.0f : 0.0f, clampf(dt * 12.0f, 0.0f, 1.0f));

    float target_charge = 0.0f;
    if (melee_held && sword_t0 > 0 && now_ms > sword_t0 + 200) {
        float hold_s = (float)(now_ms - sword_t0) / 1000.0f;
        target_charge = clampf((hold_s - 0.20f) / 2.30f, 0.0f, 1.0f);
    }
    g_sword_charge_t = melee_held ? lerpf(g_sword_charge_t, target_charge, clampf(dt * 10.0f, 0.0f, 1.0f))
                                  : lerpf(g_sword_charge_t, 0.0f, clampf(dt * 8.0f, 0.0f, 1.0f));

    // Elemental color strictly on SLOT_MAIN and ONLY while actively drawing or attacking
    ElementAffinity active_elem = ELEM_NONE;
    if (melee_held && !bow_mode) {
        active_elem = g_game.sword_elem;
    } else if (bow_drawing && bow_mode) {
        active_elem = (g_game.arrow_elem != ELEM_NONE) ? g_game.arrow_elem : g_game.bow_elem;
    }
    bool elem_active = (active_elem != ELEM_NONE);
    if (elem_active) {
        float etgt[3];
        element_tint_rgb(active_elem, g_accent_rgb, etgt);
        float erate = clampf(dt * 11.0f, 0.0f, 1.0f);
        for (int i = 0; i < 3; i++) g_main_elem_rgb[i] = lerpf(g_main_elem_rgb[i], etgt[i], erate);
        g_main_elem_t = lerpf(g_main_elem_t, 1.0f, erate);
    } else {
        g_main_elem_t = lerpf(g_main_elem_t, 0.0f, clampf(dt * 7.0f, 0.0f, 1.0f));
    }

    for (int s = 0; s < SLOT_COUNT; s++) {
        float tgt_p = ((pressed_mask >> s) & 1u) ? 1.0f : 0.0f;
        if (s == SLOT_CANCEL && now_ms < cancel_flash_until) tgt_p = 1.0f;
        float rate = (tgt_p > g_press_anim[s]) ? 18.0f : 9.0f;
        g_press_anim[s] = lerpf(g_press_anim[s], tgt_p, clampf(dt * rate, 0.0f, 1.0f));
    }

    // Urgent ~2.8 Hz vivid crimson durability warning flash following whichever slot holds damaged Sword/Bow/Shield
    float dur_flash = powf(0.5f - 0.5f * cosf((float)now_ms * (2.0f * PI_F / 920.0f)), 0.85f);
    bool talk = g_settings.touch_talk && widescreen_talk();
    HudBtnGeom btns[SLOT_COUNT];
    compute_buttons(display.x, display.y, btns, talk);

    // 1. Redesigned Left Virtual Joystick (ultra-transparent interior, light-cone wedge, frosted grey knob, crescent arrow)
    float jx0, jy0, jR;
    compute_joystick_rest(display.x, display.y, &jx0, &jy0, &jR);
    if (!g_settings.touch_sticks_hidden || stick_on) {
        float cx = stick_on ? stick_cx : jx0;
        float cy = stick_on ? stick_cy : jy0;
        float kx = stick_on ? stick_kx : cx;
        float ky = stick_on ? stick_ky : cy;
        float dx = kx - cx, dy = ky - cy;
        float d = sqrtf(dx * dx + dy * dy);
        float stick_act = stick_on ? 1.0f : 0.0f;

        float jr = lerpf(g_accent_rgb[0], fminf(255.0f, g_accent_rgb[0] * 1.15f + 22.0f), stick_act);
        float jg = lerpf(g_accent_rgb[1], fminf(255.0f, g_accent_rgb[1] * 1.15f + 22.0f), stick_act);
        float jb = lerpf(g_accent_rgb[2], fminf(255.0f, g_accent_rgb[2] * 1.15f + 22.0f), stick_act);

        // Soft translucent radial light-cone wedge fanning outward toward active angle & glowing rim arc
        if (stick_on && d > jR * 0.12f) {
            float ang = atan2f(dy, dx);
            float str = clampf(d / jR, 0.25f, 1.0f);
            const int seg = 14;
            const float half_cone = 0.58f;
            float r_mid = jR * 0.62f;
            float r_rim = jR * 0.98f;
            ImU32 c_center = col32(jr, jg, jb, 10.0f * str * vis_op);
            ImU32 c_mid    = col32(jr, jg, jb, 42.0f * str * vis_op);
            ImU32 c_rim    = col32(jr, jg, jb, 118.0f * str * vis_op);
            for (int i = 0; i < seg; i++) {
                float a0 = ang + lerpf(-half_cone, half_cone, (float)i / (float)seg);
                float a1 = ang + lerpf(-half_cone, half_cone, (float)(i + 1) / (float)seg);
                // Fade sideways at cone edges
                float w0 = 1.0f - powf(fabsf(((float)i / (float)seg) * 2.0f - 1.0f), 1.6f);
                float w1 = 1.0f - powf(fabsf(((float)(i + 1) / (float)seg) * 2.0f - 1.0f), 1.6f);
                ImVec2 p_c(cx, cy);
                ImVec2 m0(cx + cosf(a0) * r_mid, cy + sinf(a0) * r_mid);
                ImVec2 m1(cx + cosf(a1) * r_mid, cy + sinf(a1) * r_mid);
                ImVec2 o0(cx + cosf(a0) * r_rim, cy + sinf(a0) * r_rim);
                ImVec2 o1(cx + cosf(a1) * r_rim, cy + sinf(a1) * r_rim);
                dl->AddTriangleFilled(p_c, m0, m1, c_center);
                dl->AddQuadFilled(m0, o0, o1, m1,
                                  col32(jr, jg, jb, (24.0f + 78.0f * 0.5f * (w0 + w1)) * str * vis_op));
                (void)c_mid;
                (void)c_rim;
            }
            dl->PathArcTo(ImVec2(cx, cy), jR * 0.99f, ang - 0.50f, ang + 0.50f, 16);
            dl->PathStroke(col32(jr, jg, jb, 235.0f * str * vis_op), 0, fmaxf(2.6f, jR * 0.045f));
        }

        if (g_atlas_hires && g_uv_hires[HI_BORDER_JOYSTICK_GLOW].valid) {
            float ga = (0.08f + 0.28f * stick_act + 0.26f * g_sprint_lock_t) * vis_op;
            draw_atlas_quad(dl, g_atlas_hires, g_uv_hires[HI_BORDER_JOYSTICK_GLOW], cx, cy, jR * 1.15f,
                            col32(jr, jg, jb, 255.0f * ga));
        }
        if (g_atlas_hires && g_uv_hires[HI_BORDER_JOYSTICK].valid) {
            draw_atlas_quad(dl, g_atlas_hires, g_uv_hires[HI_BORDER_JOYSTICK], cx, cy, jR * 1.12f,
                            col32(jr, jg, jb, (206.0f + 49.0f * stick_act) * vis_op));
        } else {
            dl->AddCircle(ImVec2(cx, cy), jR, col32(jr, jg, jb, 208.0f * vis_op), 48, 1.8f);
        }

        // Resistive Sprint-Lock indicator well above top rim (strictly disabled while gliding/climbing/swimming/etc.)
        bool approaching_lock = sprint_allowed && stick_on && dy < -jR * 1.15f && fabsf(dx) <= jR * 0.55f;
        if (approaching_lock || g_sprint_lock_t > 0.04f) {
            float lock_a = fmaxf(g_sprint_lock_t, approaching_lock ? 0.42f : 0.0f) * vis_op;
            float top_y = cy - jR * 1.48f;
            dl->PathArcTo(ImVec2(cx, cy), jR * 1.02f, -PI_F * 0.5f - 0.34f, -PI_F * 0.5f + 0.34f, 12);
            dl->PathStroke(col32(jr, jg, jb, 235.0f * lock_a), 0, fmaxf(2.6f, jR * (0.036f + 0.026f * g_sprint_lock_t)));
            float br = jR * 0.22f;
            float by = top_y - br * 0.70f;
            if (g_uv_glow[AST_ACTION_DASH].valid && g_sprint_lock_t > 0.1f) {
                draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[AST_ACTION_DASH], cx, by, br * 1.32f,
                                col32(jr, jg, jb, 145.0f * g_sprint_lock_t * vis_op));
            }
            if (g_uv_sprite[AST_ACTION_DASH].valid) {
                draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[AST_ACTION_DASH], cx, by, br * 0.85f,
                                col32(255, 255, 255, 240.0f * lock_a));
            }
        }

        // High-res 256px sharp frosted light-grey disc with textured Japanese ink-brush rim (no bullseye/dot)
        float kr = fmaxf(12.0f, jR * 0.30f);
        float clamp_d = (d > jR * 0.90f && d > 1e-4f) ? (jR * 0.90f / d) : 1.0f;
        float draw_kx = cx + dx * clamp_d;
        float draw_ky = cy + dy * clamp_d;
        if (g_atlas_cutout && g_uv_cutout[CUT_KNOB].valid) {
            draw_atlas_quad(dl, g_atlas_cutout, g_uv_cutout[CUT_KNOB], draw_kx, draw_ky, kr * 1.25f,
                            col32(236.0f, 240.0f, 244.0f, (186.0f + 54.0f * stick_act) * vis_op));
        } else {
            dl->AddCircleFilled(ImVec2(draw_kx, draw_ky), kr,
                                col32(220, 226, 230, (96.0f + 44.0f * stick_act) * vis_op), 32);
        }
    }

    // 2. Large Primary Button (SLOT_MAIN): Melee Sword (default) <-> Bow Draw/Aim (Bow Mode)
    {
        const HudBtnGeom &mg = btns[SLOT_MAIN];
        float mp = fmaxf(g_press_anim[SLOT_MAIN], bow_drawing ? 0.85f : 0.0f);
        bool main_low_dur = (!bow_mode && g_game.low_durability_melee) || (bow_mode && g_game.low_durability_bow);

        float main_border_rgb[3], main_icon_glow_rgb[3];
        for (int i = 0; i < 3; i++) {
            main_border_rgb[i] = lerpf(g_accent_rgb[i], g_main_elem_rgb[i], g_main_elem_t);
            main_icon_glow_rgb[i] = main_border_rgb[i];
        }
        if (!bow_mode && g_sword_charge_t > 0.02f) {
            // Vivid deep crimson-red (#FF1E32 / #DC1428) intensification during 0.2s..2.5s Sword spin-attack charge
            main_border_rgb[0] = lerpf(main_border_rgb[0], 236.0f, g_sword_charge_t * 0.90f);
            main_border_rgb[1] = lerpf(main_border_rgb[1], 20.0f,  g_sword_charge_t * 0.90f);
            main_border_rgb[2] = lerpf(main_border_rgb[2], 40.0f,  g_sword_charge_t * 0.90f);
            main_icon_glow_rgb[0] = lerpf(main_icon_glow_rgb[0], 255.0f, g_sword_charge_t * 0.94f);
            main_icon_glow_rgb[1] = lerpf(main_icon_glow_rgb[1], 30.0f,  g_sword_charge_t * 0.94f);
            main_icon_glow_rgb[2] = lerpf(main_icon_glow_rgb[2], 50.0f,  g_sword_charge_t * 0.94f);
        }

        if (main_low_dur) {
            float mwt = 0.88f * dur_flash;
            main_icon_glow_rgb[0] = lerpf(main_icon_glow_rgb[0], 212.0f, mwt);
            main_icon_glow_rgb[1] = lerpf(main_icon_glow_rgb[1], 65.0f,  mwt);
            main_icon_glow_rgb[2] = lerpf(main_icon_glow_rgb[2], 22.0f,  mwt);
        }

        float extra_main = (!bow_mode) ? g_sword_charge_t : 0.0f;
        draw_organic_button(dl, mg, g_atlas_hires, g_uv_hires[HI_BORDER_ACTION],
                            g_atlas_hires, g_uv_hires[HI_BORDER_ACTION_GLOW],
                            -1, mp, vis_op, main_border_rgb, main_icon_glow_rgb,
                            main_low_dur, dur_flash, true, 1.0f, extra_main);

        float r_main = mg.r * mg.scale * (1.0f + 0.05f * mp);
        float icon_r = r_main * 0.74f;
        float a_melee = 1.0f - g_bow_stance_t;
        float a_bow = g_bow_stance_t;
        float ig_str = fmaxf(mp * 0.55f, fmaxf(g_main_elem_t * 0.82f, extra_main * 0.80f));
        if (main_low_dur) ig_str = fmaxf(ig_str, 0.78f * dur_flash);
        float m_ir = main_low_dur ? lerpf(255.0f, 212.0f, 0.88f * dur_flash) : 255.0f;
        float m_ig = main_low_dur ? lerpf(255.0f, 65.0f,  0.88f * dur_flash) : 255.0f;
        float m_ib = main_low_dur ? lerpf(255.0f, 22.0f,  0.88f * dur_flash) : 255.0f;

        bool show_throw_main = false;
        bool show_detonate_main = false;
        bool show_rune_main = false;
        int det_ast = AST_RUNE_0;
        int active_rune_ast = -1;
        if (show_throw_main) {
            float tg = fmaxf(0.45f, fmaxf(mp * 0.70f, throw_held ? 0.78f : 0.0f));
            if (g_uv_glow[AST_ACTION_THROW].valid) {
                draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[AST_ACTION_THROW], mg.x, mg.y, icon_r * 1.14f,
                                col32(main_icon_glow_rgb[0], main_icon_glow_rgb[1], main_icon_glow_rgb[2],
                                      255.0f * tg * vis_op));
            }
            draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[AST_ACTION_THROW], mg.x, mg.y, icon_r,
                            col32(255.0f, 255.0f, 255.0f, 255.0f * vis_op));
        } else if (show_detonate_main) {
            float pulse_det = 0.55f + 0.35f * (0.5f - 0.5f * cosf((float)now_ms * (2.0f * PI_F / 950.0f)));
            if (g_uv_glow[det_ast].valid) {
                draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[det_ast], mg.x, mg.y, icon_r * 1.20f,
                                col32(255.0f, 84.0f, 44.0f, 255.0f * pulse_det * vis_op));
            }
            draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[det_ast], mg.x, mg.y, icon_r * 0.96f,
                            col32(255.0f, 255.0f, 255.0f, 255.0f * vis_op));
        } else if (show_rune_main) {
            float rg = fmaxf(0.48f, mp * 0.80f);
            if (g_uv_glow[active_rune_ast].valid) {
                draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[active_rune_ast], mg.x, mg.y, icon_r * 1.18f,
                                col32(main_icon_glow_rgb[0], main_icon_glow_rgb[1], main_icon_glow_rgb[2],
                                      255.0f * rg * vis_op));
            }
            draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[active_rune_ast], mg.x, mg.y, icon_r * 0.96f,
                            col32(255.0f, 255.0f, 255.0f, 255.0f * vis_op));
        } else {
            // Dual glow directly behind pure-white (#FFFFFF) inner icon + pure-white core
            if (a_melee > 0.04f && g_uv_sprite[AST_ACTION_SWORD].valid) {
                if (ig_str > 0.03f && g_uv_glow[AST_ACTION_SWORD].valid) {
                    draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[AST_ACTION_SWORD], mg.x, mg.y, icon_r * 1.14f,
                                    col32(main_icon_glow_rgb[0], main_icon_glow_rgb[1], main_icon_glow_rgb[2],
                                          255.0f * clampf(ig_str, 0.0f, 0.85f) * a_melee * vis_op));
                }
                draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[AST_ACTION_SWORD], mg.x, mg.y,
                                icon_r * (0.86f + 0.14f * a_melee),
                                col32(m_ir, m_ig, m_ib, (238.0f + 17.0f * mp) * vis_op * a_melee));
            }
            if (a_bow > 0.04f && g_uv_sprite[AST_ACTION_BOW].valid) {
                if (ig_str > 0.03f && g_uv_glow[AST_ACTION_BOW].valid) {
                    draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[AST_ACTION_BOW], mg.x, mg.y, icon_r * 1.14f,
                                    col32(main_icon_glow_rgb[0], main_icon_glow_rgb[1], main_icon_glow_rgb[2],
                                          255.0f * clampf(ig_str, 0.0f, 0.85f) * a_bow * vis_op));
                }
                draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[AST_ACTION_BOW], mg.x, mg.y,
                                icon_r * (0.86f + 0.14f * a_bow),
                                col32(m_ir, m_ig, m_ib, (238.0f + 17.0f * mp) * vis_op * a_bow));
            }
        }
        if (!bow_mode && g_sword_charge_t > 0.03f) {
            dl->PathArcTo(ImVec2(mg.x, mg.y), r_main * 0.96f, -PI_F * 0.5f,
                          -PI_F * 0.5f + 2.0f * PI_F * g_sword_charge_t, 36);
            dl->PathStroke(col32(main_icon_glow_rgb[0], main_icon_glow_rgb[1], main_icon_glow_rgb[2], 235.0f * vis_op),
                           0, fmaxf(2.4f, r_main * 0.05f));
        }
    }

    // Helper choosing cutout ring (or fallback ring_small)
    auto ring_for = [&](int cut_id) -> std::pair<ImTextureID, AtlasRect> {
        if (g_atlas_cutout && cut_id >= 0 && cut_id < CUT_COUNT && g_uv_cutout[cut_id].valid)
            return {g_atlas_cutout, g_uv_cutout[cut_id]};
        return {g_atlas_sprite, g_uv_sprite[AST_RING_SMALL]};
    };

    // 3. Upper-Left Stance Swap (action_bow in Default <-> action_sword in Bow Mode)
    //    Low-durability crimson pulse follows damaged bow (in Default) or damaged sword (in Bow Mode) on ring, glow & icon
    {
        const HudBtnGeom &sg = btns[SLOT_STANCE_SWAP];
        if (sg.visible) {
            float sp = g_press_anim[SLOT_STANCE_SWAP];
            bool swap_shows_sword = bow_mode;
            bool swap_low_dur = (swap_shows_sword && g_game.low_durability_melee) ||
                                (!swap_shows_sword && g_game.low_durability_bow);
            auto r_bow_cut = ring_for(CUT_BOW);
            auto r_swd_cut = ring_for(CUT_SWORD);
            draw_organic_button(dl, sg, swap_shows_sword ? r_swd_cut.first : r_bow_cut.first,
                                swap_shows_sword ? r_swd_cut.second : r_bow_cut.second,
                                g_atlas_glow, g_uv_glow[AST_RING_SMALL],
                                -1, sp, vis_op, g_accent_rgb, g_accent_rgb,
                                swap_low_dur, dur_flash, false, 1.0f, swap_shows_sword ? 0.25f : 0.0f);
            float ir = sg.r * sg.scale * (1.0f + 0.05f * sp) * 0.98f;
            float s_ir = swap_low_dur ? lerpf(255.0f, 212.0f, 0.88f * dur_flash) : 255.0f;
            float s_ig = swap_low_dur ? lerpf(255.0f, 65.0f,  0.88f * dur_flash) : 255.0f;
            float s_ib = swap_low_dur ? lerpf(255.0f, 22.0f,  0.88f * dur_flash) : 255.0f;
            if (false) {
                if (swap_low_dur && dur_flash > 0.05f && g_uv_glow[AST_ACTION_SWORD].valid) {
                    draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[AST_ACTION_SWORD], sg.x, sg.y, ir * 1.14f,
                                    col32(212.0f, 65.0f, 22.0f, 255.0f * 0.72f * dur_flash * vis_op));
                }
                if (g_uv_sprite[AST_ACTION_SWORD].valid) {
                    draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[AST_ACTION_SWORD], sg.x, sg.y, ir,
                                    col32(s_ir, s_ig, s_ib, (238.0f + 17.0f * sp) * vis_op));
                }
            } else {
                float a_bow = 1.0f - g_bow_stance_t;
                float a_swd = g_bow_stance_t;
                if (a_bow > 0.04f && g_uv_sprite[AST_ACTION_BOW].valid) {
                    if (swap_low_dur && dur_flash > 0.05f && g_uv_glow[AST_ACTION_BOW].valid) {
                        draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[AST_ACTION_BOW], sg.x, sg.y, ir * 1.14f,
                                        col32(212.0f, 65.0f, 22.0f, 255.0f * 0.72f * dur_flash * a_bow * vis_op));
                    }
                    draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[AST_ACTION_BOW], sg.x, sg.y, ir * (0.88f + 0.12f * a_bow),
                                    col32(s_ir, s_ig, s_ib, (238.0f + 17.0f * sp) * vis_op * a_bow));
                }
                if (a_swd > 0.04f && g_uv_sprite[AST_ACTION_SWORD].valid) {
                    if (swap_low_dur && dur_flash > 0.05f && g_uv_glow[AST_ACTION_SWORD].valid) {
                        draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[AST_ACTION_SWORD], sg.x, sg.y, ir * 1.14f,
                                        col32(212.0f, 65.0f, 22.0f, 255.0f * 0.72f * dur_flash * a_swd * vis_op));
                    }
                    draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[AST_ACTION_SWORD], sg.x, sg.y, ir * (0.88f + 0.12f * a_swd),
                                    col32(s_ir, s_ig, s_ib, (238.0f + 17.0f * sp) * vis_op * a_swd));
                }
            }
        }
    }

    // 4. Right-Side Arc Buttons with pre-masked cutout rings + pure white inner icons
    {
        bool is_ride = g_game.is_riding;
        bool is_bike = g_game.is_riding_bike;
        bool mag_pull = !is_ride && g_game.magnesis_grabbing && g_uv_sprite[AST_ACTION_PULL].valid;
        bool cryo_uf  = !is_ride && !mag_pull && (rune_active_mode && rune_active_idx == 4 && g_uv_sprite[AST_ACTION_UNDERFOOT].valid);
        int c_cut = is_ride ? (is_bike ? CUT_BIKE_GAS : CUT_HORSE_DASH) : (mag_pull ? CUT_PULL : (cryo_uf ? CUT_UNDERFOOT : CUT_CROUCH));
        int c_ast = is_ride ? (is_bike ? AST_BIKE_GAS : AST_HORSE_DASH) : (mag_pull ? AST_ACTION_PULL : (cryo_uf ? AST_ACTION_UNDERFOOT : AST_CROUCH));
        float cp_t = g_press_anim[SLOT_CROUCH];
        auto rc = ring_for(c_cut);
        draw_organic_button(dl, btns[SLOT_CROUCH], rc.first, rc.second,
                            g_atlas_glow, g_uv_glow[AST_RING_SMALL], c_ast,
                            cp_t, vis_op, g_accent_rgb, g_accent_rgb,
                            false, 0.0f, false, is_ride ? 0.96f : ((mag_pull || cryo_uf) ? 1.0f : 1.02f),
                            (mag_pull || cryo_uf) ? 0.30f : (is_ride && cp_t > 0.05f ? 0.35f : 0.0f),
                            is_ride && cp_t > 0.05f, cp_t * 0.50f);
    }
    {
        bool mag_push = g_game.magnesis_grabbing && g_uv_sprite[AST_ACTION_PUSH].valid;
        auto rj = ring_for(mag_push ? CUT_PUSH : CUT_JUMP);
        draw_organic_button(dl, btns[SLOT_JUMP], rj.first, rj.second,
                            g_atlas_glow, g_uv_glow[AST_RING_SMALL], mag_push ? AST_ACTION_PUSH : AST_JUMP,
                            g_press_anim[SLOT_JUMP], vis_op, g_accent_rgb, g_accent_rgb,
                            false, 0.0f, false, 1.0f, mag_push ? 0.30f : 0.0f);
    }
    {
        bool riding_bike = g_game.is_riding_bike;
        int ab_rune = is_combat_rune(last_combat_rune) ? last_combat_rune
                                                       : (is_combat_rune(rune_now) ? rune_now : -1);
        bool show_soothe = g_game.is_riding && !riding_bike && !fan_open && g_uv_sprite[AST_ACTION_SOOTHE].valid;
        bool show_det = !show_soothe && !riding_bike && !fan_open && bomb_armed && (ab_rune == 0 || ab_rune == 1);
        bool valid_rune = (is_combat_rune(ab_rune) &&
                           ((g_runes_owned >> ab_rune) & 1u) != 0 &&
                           g_uv_sprite[AST_RUNE_0 + ab_rune].valid);
        int det_ico = (valid_rune ? (AST_RUNE_0 + ab_rune) : -1);
        int ability_ast = show_soothe ? AST_ACTION_SOOTHE :
                          (show_det && det_ico >= 0 && g_uv_sprite[det_ico].valid) ? det_ico :
                          (valid_rune ? (AST_RUNE_0 + ab_rune) : AST_ACTION_ABILITY);
        int ability_cut = show_soothe ? CUT_SOOTHE : (valid_rune ? (CUT_RUNE_0 + ab_rune) : CUT_ABILITY);
        float ab_rgb[3] = {
            show_det ? 255.0f : g_accent_rgb[0],
            show_det ? 104.0f : g_accent_rgb[1],
            show_det ? 48.0f  : g_accent_rgb[2]
        };
        float ab_vis = riding_bike ? (vis_op * 0.55f) : vis_op;
        auto ra = ring_for(ability_cut);
        draw_organic_button(dl, btns[SLOT_ABILITY], ra.first, ra.second,
                            g_atlas_glow, g_uv_glow[AST_RING_SMALL], ability_ast,
                            g_press_anim[SLOT_ABILITY], ab_vis, ab_rgb, ab_rgb,
                            false, 0.0f, false, (show_soothe || valid_rune) ? 0.96f : 1.0f,
                            (fan_open || show_soothe || show_det) ? 0.42f : 0.0f);
    }
    {
        auto rar = ring_for(CUT_SWITCH_ARROW);
        g_swap_arrow_to_shield_icon = !bow_mode;
        draw_organic_button(dl, btns[SLOT_QUICK_ARROW], rar.first, rar.second,
                            g_atlas_glow, g_uv_glow[AST_RING_SMALL], AST_SWITCH_ARROW,
                            g_press_anim[SLOT_QUICK_ARROW], vis_op, g_accent_rgb, g_accent_rgb,
                            false, 0.0f, false, 1.0f, bow_mode ? 0.16f : 0.0f);
        g_swap_arrow_to_shield_icon = false;
    }
    {
        static const float kShieldActiveRgb[3] = {255.0f, 92.0f, 44.0f};
        auto rs = ring_for(CUT_SHIELD);
        float sh_p = g_press_anim[SLOT_SHIELD];
        float sh_rgb[3] = {
            lerpf(g_accent_rgb[0], kShieldActiveRgb[0], sh_p),
            lerpf(g_accent_rgb[1], kShieldActiveRgb[1], sh_p),
            lerpf(g_accent_rgb[2], kShieldActiveRgb[2], sh_p),
        };
        draw_organic_button(dl, btns[SLOT_SHIELD], rs.first, rs.second,
                            g_atlas_glow, g_uv_glow[AST_RING_SMALL], AST_ACTION_SHIELD,
                            sh_p, vis_op, sh_rgb, sh_rgb,
                            g_game.low_durability_shield, dur_flash, false, 1.0f,
                            0.24f * sh_p, sh_p > 0.05f, 0.38f * sh_p, sh_p);
    }
    // Permanent Shield Lock (ZL Toggle) via draw_organic_button & warm orangish-red when locked
    {
        static const float kShieldActiveRgb[3] = {255.0f, 92.0f, 44.0f};
        auto rsl = ring_for(CUT_ABILITY);
        bool sl_act = g_shield_locked;
        float sl_p = g_press_anim[SLOT_SHIELD_LOCK];
        const float *sl_rgb = sl_act ? kShieldActiveRgb : g_accent_rgb;
        draw_organic_button(dl, btns[SLOT_SHIELD_LOCK], rsl.first, rsl.second,
                            g_atlas_glow, g_uv_glow[AST_RING_SMALL], AST_ACTION_ABILITY,
                            sl_p, vis_op, sl_rgb, sl_rgb,
                            false, 0.0f, false, 0.94f,
                            sl_act ? 0.42f : 0.0f,
                            sl_act, sl_act ? 0.45f : 0.0f,
                            sl_act ? 1.0f : 0.0f);
    }
    // Dedicated Right-Side Master Cycle Zero Brake / Reverse / Drift (only while riding bike)
    {
        auto rbk = ring_for(CUT_BIKE_BRAKE);
        float bp = g_press_anim[SLOT_BIKE_BRAKE];
        draw_organic_button(dl, btns[SLOT_BIKE_BRAKE], rbk.first, rbk.second,
                            g_atlas_glow, g_uv_glow[AST_RING_SMALL], AST_BIKE_BRAKE,
                            bp, vis_op, g_accent_rgb, g_accent_rgb,
                            false, 0.0f, false, 0.96f,
                            bp > 0.05f ? 0.35f : 0.0f,
                            bp > 0.05f, bp * 0.50f);
    }
    {
        const HudBtnGeom &wg = btns[SLOT_QUICK_WEAP];
        if (wg.visible) {
            float wp = g_press_anim[SLOT_QUICK_WEAP];
            bool weap_low_dur = (!bow_mode && g_game.low_durability_melee) || (bow_mode && g_game.low_durability_bow);
            auto r_mw = ring_for(CUT_QUICK_WEAP);
            auto r_bw = ring_for(CUT_SWITCH_BOW);
            draw_organic_button(dl, wg, bow_mode ? r_bw.first : r_mw.first,
                                bow_mode ? r_bw.second : r_mw.second,
                                g_atlas_glow, g_uv_glow[AST_RING_SMALL],
                                -1, wp, vis_op, g_accent_rgb, g_accent_rgb,
                                weap_low_dur, dur_flash, false);
            float ir = wg.r * wg.scale * (1.0f + 0.05f * wp) * 0.98f;
            float w_ir = weap_low_dur ? lerpf(255.0f, 212.0f, 0.88f * dur_flash) : 255.0f;
            float w_ig = weap_low_dur ? lerpf(255.0f, 65.0f,  0.88f * dur_flash) : 255.0f;
            float w_ib = weap_low_dur ? lerpf(255.0f, 22.0f,  0.88f * dur_flash) : 255.0f;
            float a_melee = 1.0f - g_bow_stance_t;
            float a_bow = g_bow_stance_t;
            if (a_melee > 0.04f && g_uv_sprite[AST_RES_063].valid) {
                if (weap_low_dur && dur_flash > 0.05f && g_uv_glow[AST_RES_063].valid) {
                    draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[AST_RES_063], wg.x, wg.y, ir * 1.14f,
                                    col32(212.0f, 65.0f, 22.0f, 255.0f * 0.72f * dur_flash * a_melee * vis_op));
                }
                draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[AST_RES_063], wg.x, wg.y, ir,
                                col32(w_ir, w_ig, w_ib, (238.0f + 17.0f * wp) * vis_op * a_melee));
            }
            if (a_bow > 0.04f && g_uv_sprite[AST_SWITCH_BOW].valid) {
                if (weap_low_dur && dur_flash > 0.05f && g_uv_glow[AST_SWITCH_BOW].valid) {
                    draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[AST_SWITCH_BOW], wg.x, wg.y, ir * 1.14f,
                                    col32(212.0f, 65.0f, 22.0f, 255.0f * 0.72f * dur_flash * a_bow * vis_op));
                }
                draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[AST_SWITCH_BOW], wg.x, wg.y, ir,
                                col32(w_ir, w_ig, w_ib, (238.0f + 17.0f * wp) * vis_op * a_bow));
            }
        }
    }

    // Borderless Master Cycle Zero floating to the left of Horse Whistle (visible only when DLC rune bit 6 unlocked)
    {
        bool cy_sel = (rune_now == 6);
        draw_organic_button(dl, btns[SLOT_CYCLE], 0, AtlasRect{}, 0, AtlasRect{}, AST_BIKE_BTN,
                            g_press_anim[SLOT_CYCLE], vis_op, g_accent_rgb, g_accent_rgb,
                            false, 0.0f, false, 0.96f, 0.0f,
                            (g_press_anim[SLOT_CYCLE] > 0.05f) || cy_sel,
                            fmaxf(g_press_anim[SLOT_CYCLE] * 0.55f, cy_sel ? 0.35f : 0.0f));
    }

    // Borderless Horse Whistle (strictly Horse-only; Magnesis Pull & Cryonis Underfoot live on SLOT_CROUCH)
    {
        draw_organic_button(dl, btns[SLOT_HORSE], 0, AtlasRect{}, 0, AtlasRect{}, AST_ACTION_HORSE,
                            g_press_anim[SLOT_HORSE], vis_op, g_accent_rgb, g_accent_rgb,
                            false, 0.0f, false, 0.90f, 0.0f,
                            g_press_anim[SLOT_HORSE] > 0.05f, g_press_anim[SLOT_HORSE] * 0.50f);
    }

    // 5a. Contextual Cancel (cross.png) strictly for Bow Draw / Weapon Throw / Slate Rune Aim
    {
        bool flash_red = (now_ms < cancel_flash_until);
        float cp = g_press_anim[SLOT_CANCEL];
        float cancel_rgb[3] = {
            flash_red ? 255.0f : g_accent_rgb[0],
            flash_red ? 58.0f  : g_accent_rgb[1],
            flash_red ? 66.0f  : g_accent_rgb[2]
        };
        auto rcn = ring_for(CUT_CANCEL);
        draw_organic_button(dl, btns[SLOT_CANCEL], rcn.first, rcn.second,
                            g_atlas_glow, g_uv_glow[AST_RING_SMALL], AST_CROSS,
                            flash_red ? fmaxf(cp, 0.85f) : cp, vis_op, cancel_rgb, cancel_rgb,
                            false, 0.0f, false, 0.92f, flash_red ? 0.55f : 0.0f,
                            flash_red, flash_red ? 0.60f : 0.0f);
    }
    // 5b. Contextual Drop (action_pull.png) strictly for Paragliding / Climbing / Carrying / Bomb
    {
        bool dflash = (now_ms < g_drop_flash_until);
        float dp = g_press_anim[SLOT_DROP];
        auto rdr = ring_for(CUT_PULL);
        draw_organic_button(dl, btns[SLOT_DROP], rdr.first, rdr.second,
                            g_atlas_glow, g_uv_glow[AST_RING_SMALL], AST_ACTION_PULL,
                            dflash ? fmaxf(dp, 0.85f) : dp, vis_op, g_accent_rgb, g_accent_rgb,
                            false, 0.0f, false, 0.94f, dflash ? 0.45f : 0.0f,
                            dflash, dflash ? 0.45f : 0.0f);
    }
    // 5c. Contextual Melee Throw (action_throw.png) for Weapons, Boomerangs & Master Sword Beam
    {
        float tp = fmaxf(g_press_anim[SLOT_THROW], melee_throw_held ? 0.85f : 0.0f);
        auto rth = ring_for(CUT_THROW);
        draw_organic_button(dl, btns[SLOT_THROW], rth.first, rth.second,
                            g_atlas_glow, g_uv_glow[AST_RING_SMALL], AST_ACTION_THROW,
                            tp, vis_op, g_accent_rgb, g_accent_rgb,
                            false, 0.0f, false, 0.96f, melee_throw_held ? 0.48f : 0.0f);
    }

    // 6. Top-Right Menu Shortcut Row:
    //    - Zero dark circle backgrounds on the 5 pure-white menu_settings_* icons at rest
    //    - Borderless bright Sheikah cyan-emerald scope.png with subtle cyan scope_glow.png behind it
    const struct { int slot; int ast; } kMenuIcons[5] = {
        {SLOT_MENU_HELMET,  AST_MENU_HELMET},
        {SLOT_MENU_CLOTH,   AST_MENU_CLOTH},
        {SLOT_MENU_WEAPON,  AST_MENU_WEAPON},
        {SLOT_MENU_BAG,     AST_MENU_BAG},
        {SLOT_MENU_SETTING, AST_MENU_SETTING},
    };
    for (int i = 0; i < 5; i++) {
        int s = kMenuIcons[i].slot;
        const HudBtnGeom &mg = btns[s];
        if (!mg.visible) continue;
        float p = g_press_anim[s];
        float r = mg.r * (1.0f + 0.05f * p);
        if (p > 0.02f) {
            dl->AddCircleFilled(ImVec2(mg.x, mg.y), r * 0.95f, col32(8, 12, 16, 84.0f * p * base_vis_op), 28);
            if (g_uv_glow[kMenuIcons[i].ast].valid) {
                draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[kMenuIcons[i].ast], mg.x, mg.y, r * 1.18f,
                                col32(g_accent_rgb[0], g_accent_rgb[1], g_accent_rgb[2], 130.0f * p * base_vis_op));
            }
        }
        if (g_uv_sprite[kMenuIcons[i].ast].valid) {
            draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[kMenuIcons[i].ast], mg.x, mg.y, r * 1.12f,
                            col32(255.0f, 255.0f, 255.0f, (232.0f + 23.0f * p) * base_vis_op));
        }
    }
    // Borderless Sheikah cyan-emerald scope.png + subtle matching cyan scope_glow.png
    {
        const HudBtnGeom &sg = btns[SLOT_MENU_SCOPE];
        if (sg.visible) {
            float p = g_press_anim[SLOT_MENU_SCOPE];
            float r = sg.r * (1.0f + 0.06f * p);
            if (p > 0.02f) {
                dl->AddCircleFilled(ImVec2(sg.x, sg.y), r * 0.92f, col32(8, 12, 16, 76.0f * p * base_vis_op), 24);
            }
            if (g_uv_glow[AST_SCOPE].valid) {
                draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[AST_SCOPE], sg.x, sg.y, r * 1.18f,
                                col32(68.0f, 232.0f, 206.0f, (72.0f + 125.0f * p) * base_vis_op));
            }
            if (g_uv_sprite[AST_SCOPE].valid) {
                draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[AST_SCOPE], sg.x, sg.y, r * 1.02f,
                                col32(68.0f, 232.0f, 206.0f, (232.0f + 23.0f * p) * base_vis_op));
            }
        }
    }

    // Dynamic Map button (Divine Beasts / Hyrule Castle / Dungeons / Pro HUD): clean white thin-ring aesthetic
    {
        const float map_white[3] = {255.0f, 255.0f, 255.0f};
        float mp = g_press_anim[SLOT_DYNAMIC_MAP];
        auto rmp = ring_for(CUT_MAP_BTN);
        draw_organic_button(dl, btns[SLOT_DYNAMIC_MAP], rmp.first, rmp.second,
                            (mp > 0.02f) ? g_atlas_glow : 0, g_uv_glow[AST_RING_SMALL], AST_MAP_BTN,
                            mp, base_vis_op, map_white, g_accent_rgb,
                            false, 0.0f, false, 0.96f, 0.0f,
                            mp > 0.02f, mp * 0.55f);
    }

    // 6b. Native Flurry Rush DoCommand_00 Prompt Icon (action_sword.png + pulsing action_sword_glow.png)
    {
        float flx, fly, flsz, ix, iy, ir;
        if (!talk && flurry_prompt_screen_rect(display.x, display.y, &flx, &fly, &flsz,
                                               &ix, &iy, &ir, nullptr, nullptr, nullptr, nullptr)) {
            bool fp_hit = (now_ms < g_flurry_press_until);
            float f_op = fmaxf(base_vis_op, 0.92f);
            float pulse = 0.5f + 0.5f * sinf((float)now_ms * (2.0f * PI_F / 420.0f));
            float sz_draw = ir * (fp_hit ? 1.12f : 1.0f);
            if (g_uv_glow[AST_ACTION_SWORD].valid) {
                float g_r = sz_draw * (1.28f + 0.14f * pulse);
                float gr = fp_hit ? 255.0f : lerpf(g_accent_rgb[0], 255.0f, 0.35f * pulse);
                float gg = fp_hit ? 235.0f : lerpf(g_accent_rgb[1], 245.0f, 0.35f * pulse);
                float gb = fp_hit ? 140.0f : lerpf(g_accent_rgb[2], 255.0f, 0.35f * pulse);
                draw_atlas_quad(dl, g_atlas_glow, g_uv_glow[AST_ACTION_SWORD], ix, iy, g_r,
                                col32(gr, gg, gb, (150.0f + 95.0f * pulse) * f_op));
            }
            if (g_uv_sprite[AST_ACTION_SWORD].valid) {
                draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[AST_ACTION_SWORD], ix, iy, sz_draw,
                                col32(255.0f, 255.0f, 255.0f, 255.0f * f_op));
            }
        }
    }

    // 7. Expanding Cyan Touch-Ring Ripple for Anti-Misfire Tap-to-Interact
    float u = display.y / 100.0f;
    for (int i = 0; i < (int)(sizeof(ripples) / sizeof(ripples[0])); i++) {
        if (!ripples[i].active || now_ms < ripples[i].start_ms) continue;
        uint64_t age = now_ms - ripples[i].start_ms;
        if (age >= RIPPLE_DUR_MS) continue;
        float t = (float)age / (float)RIPPLE_DUR_MS;
        float ease = 1.0f - (1.0f - t) * (1.0f - t);
        float rr = (0.8f + 2.8f * ease) * u;
        float ra = (1.0f - t) * 235.0f * vis_op;
        dl->AddCircle(ImVec2(ripples[i].x, ripples[i].y), rr,
                      col32(72, 238, 255, ra), 28, fmaxf(1.5f, 0.28f * u * (1.0f - 0.5f * t)));
    }

    // 8. 360-deg TOTK Segmented Radial Rune Wheel centered on screen (unblinked base_vis_op)
    draw_rune_fan(dl, font, display.x, display.y, dt, base_vis_op, now_ms);

    // 9. Textured ~5px painterly brush-stroke real-GDT XP bar flush along bottom screen edge
    draw_xp_bottom_brush_bar(dl, display.x, display.y, vis_op, g_accent_rgb);

    // 10. Whisper-subtle Cloud Sync indicator (active only while syncing, 2.5s checkmark, or offline-queued)
    custom_hud_draw_cloud_indicator(dl, display);
}

bool custom_hud_cloud_indicator_visible(void) {
    if (!cloud_auth_is_signed_in()) return false;
    CloudSyncStatus sst;
    cloud_sync_get_status(&sst);
    if (sst.busy || sst.state == CLOUD_SYNC_OFFLINE_QUEUED) return true;
    if (sst.last_sync_ok_ns > 0) {
        uint64_t age = plat_now_ns() - sst.last_sync_ok_ns;
        if (age <= 2500000000ull) return true;
    }
    return false;
}

void custom_hud_draw_cloud_indicator(ImDrawList *dl, ImVec2 display) {
    if (!dl || !cloud_auth_is_signed_in()) return;
    int cur_frame = ImGui::GetFrameCount();
    if (cur_frame == g_cloud_hud_last_frame) return;
    g_cloud_hud_last_frame = cur_frame;

    CloudSyncStatus sst;
    cloud_sync_get_status(&sst);
    uint64_t now_ns = plat_now_ns();

    bool active = sst.busy;
    bool queued = (!active && sst.state == CLOUD_SYNC_OFFLINE_QUEUED);
    uint64_t ok_age = (sst.last_sync_ok_ns > 0 && now_ns >= sst.last_sync_ok_ns) ? (now_ns - sst.last_sync_ok_ns) : UINT64_MAX;
    bool done_flash = (!active && !queued && ok_age <= 2500000000ull);
    if (!active && !queued && !done_flash) return;

    float fade = 1.0f;
    if (done_flash && ok_age > 1700000000ull) {
        fade = 1.0f - (float)(ok_age - 1700000000ull) / 800000000.0f;
        if (fade < 0.0f) fade = 0.0f;
    }

    float u = display.y / 100.0f;
    float cx = 2.5f * u;
    float cy = 2.4f * u;
    float r = 1.15f * u;
    float t = (float)ImGui::GetTime();

    if (active) {
        float pulse = 0.55f + 0.45f * sinf(t * 5.2f);
        dl->AddCircleFilled(ImVec2(cx, cy), r * 1.45f, IM_COL32(88, 255, 184, (int)(36.0f * pulse)), 20);
        ImU32 cc = IM_COL32(130, 255, 206, (int)(180.0f + 70.0f * pulse));
        dl->AddCircleFilled(ImVec2(cx - r * 0.42f, cy + r * 0.12f), r * 0.40f, cc, 14);
        dl->AddCircleFilled(ImVec2(cx + r * 0.02f, cy - r * 0.16f), r * 0.52f, cc, 16);
        dl->AddCircleFilled(ImVec2(cx + r * 0.48f, cy + r * 0.14f), r * 0.36f, cc, 14);
        dl->AddRectFilled(ImVec2(cx - r * 0.42f, cy + r * 0.10f), ImVec2(cx + r * 0.48f, cy + r * 0.50f), cc);
    } else if (done_flash) {
        int a_bg = (int)(135.0f * fade);
        int a_fg = (int)(245.0f * fade);
        dl->AddCircleFilled(ImVec2(cx, cy), r * 1.15f, IM_COL32(12, 34, 26, a_bg), 20);
        dl->AddCircle(ImVec2(cx, cy), r * 1.15f, IM_COL32(88, 255, 184, (int)(160.0f * fade)), 20, fmaxf(1.0f, 0.14f * u));
        dl->AddLine(ImVec2(cx - r * 0.46f, cy + r * 0.04f), ImVec2(cx - r * 0.10f, cy + r * 0.38f),
                    IM_COL32(88, 255, 184, a_fg), fmaxf(1.5f, 0.20f * u));
        dl->AddLine(ImVec2(cx - r * 0.10f, cy + r * 0.38f), ImVec2(cx + r * 0.50f, cy - r * 0.32f),
                    IM_COL32(88, 255, 184, a_fg), fmaxf(1.5f, 0.20f * u));
    } else if (queued) {
        ImU32 mc = IM_COL32(180, 192, 188, 125);
        dl->AddCircleFilled(ImVec2(cx - r * 0.40f, cy + r * 0.12f), r * 0.36f, mc, 12);
        dl->AddCircleFilled(ImVec2(cx + r * 0.02f, cy - r * 0.14f), r * 0.46f, mc, 14);
        dl->AddCircleFilled(ImVec2(cx + r * 0.44f, cy + r * 0.14f), r * 0.32f, mc, 12);
        dl->AddRectFilled(ImVec2(cx - r * 0.40f, cy + r * 0.10f), ImVec2(cx + r * 0.44f, cy + r * 0.46f), mc);
        dl->AddCircleFilled(ImVec2(cx + r * 0.72f, cy - r * 0.42f), r * 0.30f, IM_COL32(245, 185, 78, 225), 12);
    }
}
// ---------------- Interactive Custom Action Layout Editor ----------------
static const char *const kEditLabels[EDIT_COUNT] = {
    "MAIN", "CROUCH/RIDE", "JUMP/PUSH", "RUNE/DETONATE",
    "BOW/SWORD", "ARROWS", "SHIELD", "WEAP/BOW",
    "HORSE", "CANCEL (X)", "LOG", "ALBUM",
    "SYS", "BAG", "OPT", "SCOPE",
    "DROP", "CYCLE", "THROW", "SHIELD LOCK",
    "BIKE BRAKE", "MAP", "JOYSTICK"
};

struct EditBarBtn { float x, y, w, h; int id; const char *lbl; };

static int compute_edit_bar(float w, float h, EditBarBtn out[5]) {
    float u = h / 100.0f;
    float bw = 13.5f * u, bh = 6.2f * u, y = 14.5f * u, gap = 1.6f * u;
    int n = 0;
    float cx = w * 0.5f;
    out[n++] = {cx - (bw + gap), y, bw, bh, 1, "Done"};
    out[n++] = {cx,              y, bw, bh, 2, "Default"};
    out[n++] = {cx + (bw + gap), y, bw, bh, 3, "Cancel"};
    if (g_ed_sel >= 0 && g_ed_sel < EDIT_COUNT) {
        float sy = y + bh + 1.8f * u;
        float sbw = 8.5f * u;
        out[n++] = {cx - sbw * 0.9f, sy, sbw, bh * 0.92f, 4, "-"};
        out[n++] = {cx + sbw * 0.9f, sy, sbw, bh * 0.92f, 5, "+"};
    }
    return n;
}

bool custom_hud_layout_is_default(void) {
    layout_load_once();
    for (int i = 0; i < EDIT_COUNT; i++) {
        if (g_lay_x[i] >= 0.0f || g_lay_y[i] >= 0.0f || fabsf(g_lay_s[i] - 1.0f) > 0.01f)
            return false;
    }
    return true;
}

void custom_hud_layout_reset(void) {
    layout_load_once();
    layout_set_defaults(g_lay_x, g_lay_y, g_lay_s);
    layout_set_defaults(g_ed_x, g_ed_y, g_ed_s);
    layout_save_disk();
}

void custom_hud_edit_begin(void) {
    layout_load_once();
    memcpy(g_ed_x, g_lay_x, sizeof g_ed_x);
    memcpy(g_ed_y, g_lay_y, sizeof g_ed_y);
    memcpy(g_ed_s, g_lay_s, sizeof g_ed_s);
    g_edit_active = true;
    g_ed_sel = -1;
    g_ed_drag_idx = -1;
}

bool custom_hud_edit_handle_event(const SDL_Event *e, float disp_w, float disp_h, int *out_exit) {
    *out_exit = 0;
    if (!e || disp_w <= 1.0f || disp_h <= 1.0f) return false;
    if (e->type != SDL_EVENT_FINGER_DOWN && e->type != SDL_EVENT_FINGER_MOTION &&
        e->type != SDL_EVENT_FINGER_UP && e->type != SDL_EVENT_FINGER_CANCELED) {
        return false;
    }
    if (!g_edit_active) custom_hud_edit_begin();

    float x = e->tfinger.x * disp_w;
    float y = e->tfinger.y * disp_h;

    if (e->type == SDL_EVENT_FINGER_DOWN) {
        EditBarBtn bar[5];
        int bn = compute_edit_bar(disp_w, disp_h, bar);
        for (int i = 0; i < bn; i++) {
            if (fabsf(x - bar[i].x) <= bar[i].w * 0.5f && fabsf(y - bar[i].y) <= bar[i].h * 0.5f) {
                if (bar[i].id == 1) {  // Done -> Save
                    memcpy(g_lay_x, g_ed_x, sizeof g_lay_x);
                    memcpy(g_lay_y, g_ed_y, sizeof g_lay_y);
                    memcpy(g_lay_s, g_ed_s, sizeof g_lay_s);
                    layout_save_disk();
                    g_edit_active = false;
                    g_ed_drag_idx = -1;
                    *out_exit = 1;
                } else if (bar[i].id == 2) {  // Default
                    layout_set_defaults(g_ed_x, g_ed_y, g_ed_s);
                    g_ed_sel = -1;
                    g_ed_drag_idx = -1;
                } else if (bar[i].id == 3) {  // Cancel
                    g_edit_active = false;
                    g_ed_drag_idx = -1;
                    *out_exit = 2;
                } else if (bar[i].id == 4 && g_ed_sel >= 0) {
                    g_ed_s[g_ed_sel] = clampf(g_ed_s[g_ed_sel] - 0.10f, 0.50f, 2.00f);
                } else if (bar[i].id == 5 && g_ed_sel >= 0) {
                    g_ed_s[g_ed_sel] = clampf(g_ed_s[g_ed_sel] + 0.10f, 0.50f, 2.00f);
                }
                return true;
            }
        }

        // Hit-test all 17 buttons + joystick
        HudBtnGeom btns[SLOT_COUNT];
        compute_buttons(disp_w, disp_h, btns, false);
        int best = -1;
        float best_d2 = 1e30f;
        for (int s = 0; s < SLOT_COUNT; s++) {
            float hr = fmaxf(btns[s].r * 1.25f, 32.0f);
            float dx = x - btns[s].x, dy = y - btns[s].y;
            float d2 = (dx * dx + dy * dy) / (hr * hr);
            if (d2 <= 1.0f && d2 < best_d2) { best_d2 = d2; best = s; }
        }
        if (best < 0) {
            float jx, jy, jR;
            compute_joystick_rest(disp_w, disp_h, &jx, &jy, &jR);
            float dx = x - jx, dy = y - jy;
            if (dx * dx + dy * dy <= jR * jR * 1.15f) best = EDIT_JOYSTICK;
        }
        g_ed_sel = best;
        if (best >= 0) {
            float cx = 0.0f, cy = 0.0f, jr_tmp = 0.0f;
            if (best == EDIT_JOYSTICK) compute_joystick_rest(disp_w, disp_h, &cx, &cy, &jr_tmp);
            else { cx = btns[best].x; cy = btns[best].y; }
            g_ed_drag_idx = best;
            g_ed_drag_fid = e->tfinger.fingerID;
            g_ed_drag_ox = cx - x;
            g_ed_drag_oy = cy - y;
        }
        return true;
    } else if (e->type == SDL_EVENT_FINGER_MOTION) {
        if (g_ed_drag_idx >= 0 && e->tfinger.fingerID == g_ed_drag_fid) {
            float rx, ry, rw, rh, u_ed;
            hud_vp_rect(disp_w, disp_h, &rx, &ry, &rw, &rh, &u_ed);
            float nx = clampf((x + g_ed_drag_ox - rx) / rw, 0.03f, 0.97f);
            float ny = clampf((y + g_ed_drag_oy - ry) / rh, 0.04f, 0.96f);
            g_ed_x[g_ed_drag_idx] = nx;
            g_ed_y[g_ed_drag_idx] = ny;
        }
        return true;
    } else if (e->type == SDL_EVENT_FINGER_UP || e->type == SDL_EVENT_FINGER_CANCELED) {
        if (g_ed_drag_idx >= 0 && e->tfinger.fingerID == g_ed_drag_fid) {
            g_ed_drag_idx = -1;
        }
        return true;
    }
    return true;
}

void custom_hud_edit_draw(ImDrawList *dl, ImFont *font, ImVec2 display) {
    load_atlases_once();
    if (!g_edit_active) custom_hud_edit_begin();
    float w = display.x, h = display.y, u = h / 100.0f;

    // Subtle dark scrim so every editable button & conditional slot is unmistakable
    dl->AddRectFilled(ImVec2(0, 0), display, IM_COL32(6, 10, 14, 128));

    HudBtnGeom btns[SLOT_COUNT];
    compute_buttons(w, h, btns, false);
    for (int s = 0; s < SLOT_COUNT; s++) {
        btns[s].visible = true;
        btns[s].alpha_mul = 1.0f;
        btns[s].scale = 1.0f;
    }

    auto ring_for = [&](int cut_id) -> std::pair<ImTextureID, AtlasRect> {
        if (g_atlas_cutout && cut_id >= 0 && cut_id < CUT_COUNT && g_uv_cutout[cut_id].valid)
            return {g_atlas_cutout, g_uv_cutout[cut_id]};
        return {g_atlas_sprite, g_uv_sprite[AST_RING_SMALL]};
    };
    const float accent[3] = {68.0f, 232.0f, 206.0f};

    // 1. Joystick preview
    float jx, jy, jR;
    compute_joystick_rest(w, h, &jx, &jy, &jR);
    if (g_atlas_hires && g_uv_hires[HI_BORDER_JOYSTICK].valid) {
        draw_atlas_quad(dl, g_atlas_hires, g_uv_hires[HI_BORDER_JOYSTICK], jx, jy, jR * 1.12f,
                        col32(accent[0], accent[1], accent[2], 235.0f));
    } else {
        dl->AddCircle(ImVec2(jx, jy), jR, col32(accent[0], accent[1], accent[2], 235.0f), 48, 2.0f);
    }
    if (g_atlas_cutout && g_uv_cutout[CUT_KNOB].valid) {
        draw_atlas_quad(dl, g_atlas_cutout, g_uv_cutout[CUT_KNOB], jx, jy, fmaxf(12.0f, jR * 0.30f) * 1.25f,
                        col32(236, 240, 244, 210));
    }
    if (g_ed_sel == EDIT_JOYSTICK) {
        dl->AddCircle(ImVec2(jx, jy), jR * 1.08f, IM_COL32(255, 232, 92, 245), 48, fmaxf(2.6f, 0.32f * u));
    }

    // 2. All 17 interactive & conditional HUD buttons
    draw_organic_button(dl, btns[SLOT_MAIN], g_atlas_hires, g_uv_hires[HI_BORDER_ACTION],
                        g_atlas_hires, g_uv_hires[HI_BORDER_ACTION_GLOW], AST_ACTION_SWORD,
                        0.0f, 1.0f, accent, accent, false, 0.0f, true);
    const struct { int slot; int cut; int ast; } kEditArc[] = {
        {SLOT_CROUCH,      CUT_CROUCH,       AST_CROUCH},
        {SLOT_JUMP,        CUT_JUMP,         AST_JUMP},
        {SLOT_ABILITY,     CUT_RUNE_0,       AST_RUNE_0},
        {SLOT_STANCE_SWAP, CUT_BOW,          AST_ACTION_BOW},
        {SLOT_QUICK_ARROW, CUT_SWITCH_ARROW, AST_SWITCH_ARROW},
        {SLOT_SHIELD,      CUT_SHIELD,       AST_ACTION_SHIELD},
        {SLOT_QUICK_WEAP,  CUT_QUICK_WEAP,   AST_RES_063},
        {SLOT_CANCEL,      CUT_CANCEL,       AST_CROSS},
        {SLOT_DROP,        CUT_PULL,         AST_ACTION_PULL},
        {SLOT_THROW,       CUT_THROW,        AST_ACTION_THROW},
        {SLOT_SHIELD_LOCK, CUT_ABILITY,      AST_ACTION_ABILITY},
        {SLOT_BIKE_BRAKE,  CUT_BIKE_BRAKE,   AST_BIKE_BRAKE},
    };
    for (const auto &it : kEditArc) {
        auto rg = ring_for(it.cut);
        draw_organic_button(dl, btns[it.slot], rg.first, rg.second,
                            g_atlas_glow, g_uv_glow[AST_RING_SMALL], it.ast,
                            0.0f, 1.0f, accent, accent, false, 0.0f, false);
    }
    {
        const float map_white[3] = {255.0f, 255.0f, 255.0f};
        auto rmp = ring_for(CUT_MAP_BTN);
        draw_organic_button(dl, btns[SLOT_DYNAMIC_MAP], rmp.first, rmp.second,
                            0, AtlasRect{}, AST_MAP_BTN,
                            0.0f, 1.0f, map_white, accent, false, 0.0f, false, 0.96f);
    }
    draw_organic_button(dl, btns[SLOT_CYCLE], 0, AtlasRect{}, 0, AtlasRect{}, AST_BIKE_BTN,
                        0.0f, 1.0f, accent, accent, false, 0.0f, false, 0.96f);
    draw_organic_button(dl, btns[SLOT_HORSE], 0, AtlasRect{}, 0, AtlasRect{}, AST_ACTION_HORSE,
                        0.0f, 1.0f, accent, accent, false, 0.0f, false, 0.90f);

    const struct { int slot; int ast; bool cyan; } kEditMenu[] = {
        {SLOT_MENU_HELMET,  AST_MENU_HELMET,  false},
        {SLOT_MENU_CLOTH,   AST_MENU_CLOTH,   false},
        {SLOT_MENU_WEAPON,  AST_MENU_WEAPON,  false},
        {SLOT_MENU_BAG,     AST_MENU_BAG,     false},
        {SLOT_MENU_SETTING, AST_MENU_SETTING, false},
        {SLOT_MENU_SCOPE,   AST_SCOPE,        true},
    };
    for (const auto &m : kEditMenu) {
        const HudBtnGeom &g = btns[m.slot];
        if (g_uv_sprite[m.ast].valid) {
            draw_atlas_quad(dl, g_atlas_sprite, g_uv_sprite[m.ast], g.x, g.y, g.r * (m.cyan ? 1.02f : 1.12f),
                            m.cyan ? col32(accent[0], accent[1], accent[2], 245) : IM_COL32(255, 255, 255, 245));
        }
    }

    // 3. Selection highlight + crisp pill labels on all 18 controls
    float lfs = fmaxf(10.0f, 1.35f * u);
    for (int i = 0; i < EDIT_COUNT; i++) {
        float cx = (i == EDIT_JOYSTICK) ? jx : btns[i].x;
        float cy = (i == EDIT_JOYSTICK) ? jy : btns[i].y;
        float r  = (i == EDIT_JOYSTICK) ? jR : btns[i].r;
        bool sel = (i == g_ed_sel);
        if (sel && i != EDIT_JOYSTICK) {
            dl->AddCircle(ImVec2(cx, cy), r * 1.18f, IM_COL32(255, 232, 92, 245), 36, fmaxf(2.4f, 0.30f * u));
        }
        if (font) {
            const char *lbl = kEditLabels[i];
            ImVec2 ts = font->CalcTextSizeA(lfs, FLT_MAX, 0, lbl);
            float ly = cy + r + 0.5f * u;
            if (ly + ts.y > h - 0.5f * u) ly = cy - r - ts.y - 0.5f * u;
            dl->AddRectFilled(ImVec2(cx - ts.x * 0.5f - 4.0f, ly - 1.0f),
                              ImVec2(cx + ts.x * 0.5f + 4.0f, ly + ts.y + 1.0f),
                              sel ? IM_COL32(42, 34, 8, 225) : IM_COL32(8, 14, 18, 195), 4.0f);
            dl->AddText(font, lfs, ImVec2(cx - ts.x * 0.5f, ly),
                        sel ? IM_COL32(255, 236, 120, 255) : IM_COL32(230, 245, 242, 235), lbl);
        }
    }

    // 4. Floating Editor Bar (Done / Default / Cancel + -/+ scale for selected button)
    EditBarBtn bar[5];
    int bn = compute_edit_bar(w, h, bar);
    float bfs = fmaxf(14.0f, 2.0f * u);
    for (int i = 0; i < bn; i++) {
        ImVec2 p0(bar[i].x - bar[i].w * 0.5f, bar[i].y - bar[i].h * 0.5f);
        ImVec2 p1(bar[i].x + bar[i].w * 0.5f, bar[i].y + bar[i].h * 0.5f);
        ImU32 fill = (bar[i].id == 1) ? IM_COL32(18, 92, 78, 235)
                   : (bar[i].id == 3) ? IM_COL32(92, 28, 34, 235)
                   : IM_COL32(22, 30, 38, 230);
        dl->AddRectFilled(p0, p1, fill, 0.8f * u);
        dl->AddRect(p0, p1, IM_COL32(110, 235, 215, 220), 0.8f * u, 0, fmaxf(1.5f, 0.16f * u));
        if (font) {
            ImVec2 ts = font->CalcTextSizeA(bfs, FLT_MAX, 0, bar[i].lbl);
            dl->AddText(font, bfs, ImVec2(bar[i].x - ts.x * 0.5f, bar[i].y - ts.y * 0.5f),
                        IM_COL32(248, 252, 250, 255), bar[i].lbl);
        }
    }
    if (font && g_ed_sel >= 0 && g_ed_sel < EDIT_COUNT) {
        char info[64];
        snprintf(info, sizeof info, "%s  (%d%%)", kEditLabels[g_ed_sel], (int)roundf(g_ed_s[g_ed_sel] * 100.0f));
        ImVec2 ts = font->CalcTextSizeA(bfs * 0.85f, FLT_MAX, 0, info);
        float ty = bar[0].y - bar[0].h * 0.5f - ts.y - 1.2f * u;
        dl->AddRectFilled(ImVec2(w * 0.5f - ts.x * 0.5f - 10.0f, ty - 3.0f),
                          ImVec2(w * 0.5f + ts.x * 0.5f + 10.0f, ty + ts.y + 3.0f),
                          IM_COL32(10, 18, 22, 220), 6.0f);
        dl->AddText(font, bfs * 0.85f, ImVec2(w * 0.5f - ts.x * 0.5f, ty),
                    IM_COL32(255, 236, 120, 255), info);
    }
}
#endif


extern "C" void custom_hud_draw_system_controls(void *dl_ptr, float rx, float ry, float rw, float rh) {
    ImDrawList *dl = (ImDrawList *)dl_ptr;
    if (!dl || rw < 40.0f || rh < 40.0f) return;
    static ImTextureID s_tex = 0;
    static int s_w = 0, s_h = 0;
    static bool s_tried = false;
    if (!s_tried) {
        s_tried = true;
        FILE *fp = open_ui_asset_file("system_basic_controls.rgba");
        if (fp) {
            uint32_t wh[2] = {0, 0};
            if (fread(wh, 4, 2, fp) == 2 && wh[0] > 0 && wh[0] <= 2048 && wh[1] > 0 && wh[1] <= 2048) {
                size_t nbytes = (size_t)wh[0] * (size_t)wh[1] * 4u;
                void *buf = malloc(nbytes);
                if (buf) {
                    if (fread(buf, 1, nbytes, fp) == nbytes) {
                        s_tex = (ImTextureID)vk_imgui_texture_rgba(buf, (int)wh[0], (int)wh[1]);
                        s_w = (int)wh[0];
                        s_h = (int)wh[1];
                    }
                    free(buf);
                }
            }
            fclose(fp);
        }
    }
    if (!s_tex || s_w <= 0 || s_h <= 0) return;
    float bx0 = rx + 0.305f * rw, bx1 = rx + 0.985f * rw;
    float by0 = ry + 0.145f * rh, by1 = ry + 0.875f * rh;
    float bw = bx1 - bx0, bh = by1 - by0;
    float aspect = (float)s_w / (float)s_h;
    float dw = bw, dh = bw / aspect;
    if (dh > bh) { dh = bh; dw = bh * aspect; }
    float cx = 0.5f * (bx0 + bx1), cy = 0.5f * (by0 + by1);
    static uint64_t s_last_ms = 0, s_enter_ms = 0;
    uint64_t now_ms = SDL_GetTicks();
    if (s_last_ms == 0 || now_ms - s_last_ms > 80) s_enter_ms = now_ms;
    s_last_ms = now_ms;
    float ft = (float)(now_ms - s_enter_ms) / 120.0f;
    if (ft < 0.0f) ft = 0.0f; else if (ft > 1.0f) ft = 1.0f;
    float ease = ft * ft * (3.0f - 2.0f * ft);
    int alpha_i = (int)(252.0f * ease);
    if (alpha_i <= 2) return;
    dl->AddImage(s_tex, ImVec2(cx - 0.5f * dw, cy - 0.5f * dh),
                 ImVec2(cx + 0.5f * dw, cy + 0.5f * dh),
                 ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), IM_COL32(255, 255, 255, alpha_i));
}

extern "C" int custom_hud_poll_direct_rune(void) {
    pthread_mutex_lock(&g_lock);
    int r = -1;
    if (g_direct_rune_target >= 0 && g_direct_rune_frames > 0) {
        r = g_direct_rune_target;
        g_direct_rune_frames--;
        if (g_direct_rune_frames == 0) g_direct_rune_target = -1;
    }
    pthread_mutex_unlock(&g_lock);
    return r;
}

extern "C" int custom_hud_wheel_want_rune(void) {
    return __atomic_load_n(&g_wheel_want_rune, __ATOMIC_ACQUIRE);
}
extern "C" void custom_hud_wheel_mark_synced(int rune) {
    __atomic_store_n(&g_wheel_synced_rune, rune, __ATOMIC_RELEASE);
}

// ---------------- Shared Sheikah Cyan Glass Design System & Responsive Aspect Math ----------------
extern "C" void widescreen_ui_rect(float disp_w, float disp_h, float *rx, float *ry, float *rw, float *rh);
static volatile uint32_t g_hub_hdr_frac_bits = 0x3debae14u;  // 0.115f IEEE-754

extern "C" float custom_hud_get_header_frac(void) {
    uint32_t u = __atomic_load_n(&g_hub_hdr_frac_bits, __ATOMIC_RELAXED);
    float f = 0.115f;
    memcpy(&f, &u, sizeof f);
    return (isfinite(f) && f > 0.04f && f < 0.25f) ? f : 0.115f;
}

void ui_compute_responsive_basis(float disp_w, float disp_h, UiResponsiveBasis *out) {
    if (!out) return;
    float dw = disp_w > 1.0f ? disp_w : 1280.0f;
    float dh = disp_h > 1.0f ? disp_h : 720.0f;
    float vx = 0.0f, vy = 0.0f, vw = dw, vh = dh;
    widescreen_ui_rect(dw, dh, &vx, &vy, &vw, &vh);
    if (!isfinite(vx) || !isfinite(vy) || !isfinite(vw) || !isfinite(vh) || vw < 16.0f || vh < 16.0f) {
        vx = 0.0f; vy = 0.0f; vw = dw; vh = dh;
    }
    float ar = vw / vh;
    float ui_s = vh / 720.0f;
    float fit_s = fminf(ui_s, vw / 1080.0f);
    float margin_x = clampf(vw * 0.032f, 18.0f * fit_s, 64.0f * ui_s);
    float margin_y = clampf(vh * 0.028f, 14.0f * fit_s, 32.0f * ui_s);
    float header_h = clampf(vh * 0.115f, 64.0f * fit_s, 96.0f * ui_s);
    float pad = 8.0f * fit_s;
    out->disp_w = dw;
    out->disp_h = dh;
    out->vp_x = vx;
    out->vp_y = vy;
    out->vp_w = vw;
    out->vp_h = vh;
    out->ar = ar;
    out->ui_s = ui_s;
    out->fit_s = fit_s;
    out->margin_x = margin_x;
    out->margin_y = margin_y;
    out->header_h = header_h;
    out->work_x0 = vx + margin_x;
    out->work_y0 = vy + header_h + pad;
    out->work_x1 = vx + vw - margin_x;
    out->work_y1 = vy + vh - margin_y;
    out->min_hit = fmaxf(44.0f, 44.0f * fit_s);
    out->breakpoint = (ar >= 1.95f) ? UI_BP_ULTRAWIDE : (ar >= 1.60f) ? UI_BP_WIDE : UI_BP_TALL;
    float hfrac = clampf(header_h / vh, 0.06f, 0.22f);
    uint32_t hbits = 0;
    memcpy(&hbits, &hfrac, sizeof hbits);
    __atomic_store_n(&g_hub_hdr_frac_bits, hbits, __ATOMIC_RELAXED);
}

void custom_hud_draw_radial_bloom(ImDrawList *dl, float cx, float cy, float rx, float ry,
                                  ImU32 inner_col, ImU32 mid_col, ImU32 outer_col) {
    if (!dl || rx <= 1.0f || ry <= 1.0f) return;
    constexpr int SEG = 36;
    const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
    dl->PrimReserve(SEG * 9, 1 + 2 * SEG);
    const ImDrawIdx base = (ImDrawIdx)dl->_VtxCurrentIdx;

    dl->_VtxWritePtr[0].pos = ImVec2(cx, cy);
    dl->_VtxWritePtr[0].uv = uv;
    dl->_VtxWritePtr[0].col = inner_col;
    dl->_VtxWritePtr++;

    for (int i = 0; i < SEG; i++) {
        float a = (2.0f * PI_F * (float)i) / (float)SEG;
        float cs = cosf(a), sn = sinf(a);
        dl->_VtxWritePtr[0].pos = ImVec2(cx + cs * rx * 0.45f, cy + sn * ry * 0.45f);
        dl->_VtxWritePtr[0].uv = uv;
        dl->_VtxWritePtr[0].col = mid_col;
        dl->_VtxWritePtr++;
    }
    for (int i = 0; i < SEG; i++) {
        float a = (2.0f * PI_F * (float)i) / (float)SEG;
        float cs = cosf(a), sn = sinf(a);
        dl->_VtxWritePtr[0].pos = ImVec2(cx + cs * rx, cy + sn * ry);
        dl->_VtxWritePtr[0].uv = uv;
        dl->_VtxWritePtr[0].col = outer_col;
        dl->_VtxWritePtr++;
    }
    for (int i = 0; i < SEG; i++) {
        int j = (i + 1) % SEG;
        ImDrawIdx m0 = (ImDrawIdx)(base + 1 + i);
        ImDrawIdx m1 = (ImDrawIdx)(base + 1 + j);
        ImDrawIdx o0 = (ImDrawIdx)(base + 1 + SEG + i);
        ImDrawIdx o1 = (ImDrawIdx)(base + 1 + SEG + j);
        dl->_IdxWritePtr[0] = base; dl->_IdxWritePtr[1] = m0; dl->_IdxWritePtr[2] = m1;
        dl->_IdxWritePtr[3] = m0;   dl->_IdxWritePtr[4] = o0; dl->_IdxWritePtr[5] = o1;
        dl->_IdxWritePtr[6] = m0;   dl->_IdxWritePtr[7] = o1; dl->_IdxWritePtr[8] = m1;
        dl->_IdxWritePtr += 9;
    }
    dl->_VtxCurrentIdx += (ImDrawIdx)(1 + 2 * SEG);
}

void custom_hud_draw_sheikah_emblem(ImDrawList *dl, float cx, float cy, float r, float alpha) {
    if (!dl || r <= 2.0f || alpha <= 0.01f) return;
    int a_halo = (int)clampf(41.0f * alpha, 0.0f, 255.0f);  // <= 0.16 * 255
    int a_mid  = (int)clampf(22.0f * alpha, 0.0f, 255.0f);
    int a_core = (int)clampf(245.0f * alpha, 0.0f, 255.0f);
    int a_cyan = (int)clampf(228.0f * alpha, 0.0f, 255.0f);
    float halo_r = r * 1.25f;
    custom_hud_draw_radial_bloom(dl, cx, cy, halo_r, halo_r,
                                 IM_COL32(76, 228, 255, a_halo),
                                 IM_COL32(36, 205, 255, a_mid),
                                 IM_COL32(28, 195, 255, 0));

    float lw = fmaxf(1.4f, r * 0.10f);
    ImU32 col_rim = IM_COL32(76, 228, 255, a_cyan);
    ImU32 col_hi  = IM_COL32(184, 246, 255, a_core);
    dl->AddCircle(ImVec2(cx, cy), r * 0.88f, col_rim, 32, lw);
    dl->AddQuad(ImVec2(cx, cy - r * 0.60f), ImVec2(cx + r * 0.68f, cy),
                ImVec2(cx, cy + r * 0.60f), ImVec2(cx - r * 0.68f, cy), col_hi, lw * 0.95f);
    dl->AddCircleFilled(ImVec2(cx, cy), fmaxf(2.0f, r * 0.21f), IM_COL32(255, 255, 255, a_core), 16);
    for (int k = -1; k <= 1; k++) {
        float ang = -PI_F * 0.5f + (float)k * 0.44f;
        float x0 = cx + cosf(ang) * r * 0.88f, y0 = cy + sinf(ang) * r * 0.88f;
        float x1 = cx + cosf(ang) * r * 1.18f, y1 = cy + sinf(ang) * r * 1.18f;
        dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), col_hi, lw);
    }
    dl->AddTriangleFilled(ImVec2(cx, cy + r * 1.24f),
                          ImVec2(cx - r * 0.12f, cy + r * 0.94f),
                          ImVec2(cx + r * 0.12f, cy + r * 0.94f), col_rim);
}

void custom_hud_draw_tapered_glow_bar(ImDrawList *dl, float x0, float x1, float y,
                                      float thickness, ImU32 core_col, ImU32 glow_col) {
    if (!dl || x1 <= x0 + 2.0f) return;
    float mid = 0.5f * (x0 + x1);
    ImU32 g_edge = glow_col & 0x00FFFFFFu;
    float gh = fmaxf(3.0f, thickness * 2.1f);
    dl->AddRectFilledMultiColor(ImVec2(x0 - 8.0f, y - gh), ImVec2(mid, y + gh), g_edge, glow_col, glow_col, g_edge);
    dl->AddRectFilledMultiColor(ImVec2(mid, y - gh), ImVec2(x1 + 8.0f, y + gh), glow_col, g_edge, g_edge, glow_col);
    constexpr int STEPS = 12;
    for (int i = 0; i < STEPS; i++) {
        float t0 = (float)i / (float)STEPS;
        float t1 = (float)(i + 1) / (float)STEPS;
        float sx0 = x0 + (x1 - x0) * t0;
        float sx1 = x0 + (x1 - x0) * t1;
        float u0 = (t0 - 0.5f) * 2.0f;
        float u1 = (t1 - 0.5f) * 2.0f;
        float w0 = thickness * 0.5f * sqrtf(fmaxf(0.08f, 1.0f - u0 * u0 * 0.88f));
        float w1 = thickness * 0.5f * sqrtf(fmaxf(0.08f, 1.0f - u1 * u1 * 0.88f));
        dl->AddQuadFilled(ImVec2(sx0, y - w0), ImVec2(sx1, y - w1),
                          ImVec2(sx1, y + w1), ImVec2(sx0, y + w0), core_col);
    }
}

void custom_hud_draw_tab_underline_and_upglow(ImDrawList *dl, float cx, float half_w, float uy,
                                              float thickness, float glow_h, float alpha) {
    if (!dl || half_w <= 2.0f || alpha <= 0.01f) return;
    float a = clampf(alpha, 0.0f, 1.0f);
    float inner_w = half_w * 0.58f;
    float outer_w = half_w * 1.04f;
    float top_y = uy - fmaxf(4.0f, glow_h);
    ImU32 top_zero  = IM_COL32(28, 198, 255, 0);
    ImU32 bot_zero  = IM_COL32(56, 218, 255, 0);
    ImU32 bot_peak  = IM_COL32(56, 218, 255, (int)(56.0f * a));
    dl->AddRectFilledMultiColor(ImVec2(cx - outer_w, top_y), ImVec2(cx - inner_w, uy),
                                top_zero, top_zero, bot_peak, bot_zero);
    dl->AddRectFilledMultiColor(ImVec2(cx - inner_w, top_y), ImVec2(cx + inner_w, uy),
                                top_zero, top_zero, bot_peak, bot_peak);
    dl->AddRectFilledMultiColor(ImVec2(cx + inner_w, top_y), ImVec2(cx + outer_w, uy),
                                top_zero, top_zero, bot_zero, bot_peak);

    float half_t = fmaxf(0.75f, thickness * 0.5f);
    float y0 = uy - half_t, y1 = uy + half_t;
    ImU32 line_core = IM_COL32(108, 238, 255, (int)(255.0f * a));
    ImU32 line_edge = IM_COL32(108, 238, 255, 0);
    dl->AddRectFilledMultiColor(ImVec2(cx - outer_w, y0), ImVec2(cx - inner_w, y1),
                                line_edge, line_core, line_core, line_edge);
    dl->AddRectFilled(ImVec2(cx - inner_w, y0), ImVec2(cx + inner_w, y1), line_core);
    dl->AddRectFilledMultiColor(ImVec2(cx + inner_w, y0), ImVec2(cx + outer_w, y1),
                                line_core, line_edge, line_edge, line_core);
    dl->AddRectFilled(ImVec2(cx - inner_w * 0.65f, uy - 0.5f),
                      ImVec2(cx + inner_w * 0.65f, uy + 0.5f),
                      IM_COL32(184, 246, 255, (int)(225.0f * a)));
}

// ---- Universal authentic Sheikah brown frame & Map Sensor/Sensor+ button icons (extracted from stock Bootup.pack)
static ImTextureID load_raw_rgba_asset(const char *filename, int *out_w, int *out_h) {
    FILE *fp = open_ui_asset_file(filename);
    if (!fp) return 0;
    uint32_t wh[2] = {0, 0};
    if (fread(wh, 4, 2, fp) != 2 || wh[0] == 0 || wh[1] == 0 || wh[0] > 4096 || wh[1] > 4096) {
        fclose(fp);
        return 0;
    }
    size_t nb = (size_t)wh[0] * (size_t)wh[1] * 4u;
    uint8_t *buf = (uint8_t *)malloc(nb);
    if (!buf) { fclose(fp); return 0; }
    size_t got = fread(buf, 1, nb, fp);
    fclose(fp);
    ImTextureID tid = 0;
    if (got == nb) {
        tid = (ImTextureID)vk_imgui_texture_rgba(buf, (int)wh[0], (int)wh[1]);
        if (out_w) *out_w = (int)wh[0];
        if (out_h) *out_h = (int)wh[1];
    }
    free(buf);
    return tid;
}

void custom_hud_draw_sheikah_frame(void *dl_ptr, float rx, float ry, float rw, float rh) {
    if (!dl_ptr || rw < 64.0f || rh < 64.0f) return;
    static bool s_tried = false;
    static ImTextureID s_tl = 0, s_tr = 0, s_bl = 0, s_br = 0, s_top = 0, s_bot = 0;
    static ImTextureID g_tl = 0, g_tr = 0, g_bl = 0, g_br = 0, g_top = 0, g_bot = 0;
    if (!s_tried) {
        s_tried = true;
        s_tl  = load_raw_rgba_asset("sheikah_border_tl.rgba", NULL, NULL);
        s_tr  = load_raw_rgba_asset("sheikah_border_tr.rgba", NULL, NULL);
        s_bl  = load_raw_rgba_asset("sheikah_border_bl.rgba", NULL, NULL);
        s_br  = load_raw_rgba_asset("sheikah_border_br.rgba", NULL, NULL);
        s_top = load_raw_rgba_asset("sheikah_border_top.rgba", NULL, NULL);
        s_bot = load_raw_rgba_asset("sheikah_border_bot.rgba", NULL, NULL);
        g_tl  = load_raw_rgba_asset("sheikah_glow_tl.rgba", NULL, NULL);
        g_tr  = load_raw_rgba_asset("sheikah_glow_tr.rgba", NULL, NULL);
        g_bl  = load_raw_rgba_asset("sheikah_glow_bl.rgba", NULL, NULL);
        g_br  = load_raw_rgba_asset("sheikah_glow_br.rgba", NULL, NULL);
        g_top = load_raw_rgba_asset("sheikah_glow_top.rgba", NULL, NULL);
        g_bot = load_raw_rgba_asset("sheikah_glow_bot.rgba", NULL, NULL);
    }
    if (!s_tl || !s_tr || !s_bl || !s_br || !s_top || !s_bot) return;
    ImDrawList *dl = (ImDrawList *)dl_ptr;
    float s = fminf(rw / 1280.0f, rh / 720.0f);
    if (430.0f * s > rw * 0.72f) s = (rw * 0.72f) / 430.0f;
    if (340.0f * s > rh * 0.72f) s = (rh * 0.72f) / 340.0f;

    // Exact unified 1280x720 slice dimensions (matching sheikah_border_* & sheikah_glow_* pixel-for-pixel)
    if (650.0f * s > rw * 0.85f) s = (rw * 0.85f) / 650.0f;
    float tl_w = 186.0f * s, tl_h = 206.0f * s;
    float tr_w = 451.0f * s, tr_h = 326.0f * s;
    float bl_w = 284.0f * s, bl_h = 86.0f * s;
    float br_w = 130.0f * s, br_h = 172.0f * s;
    float top_h = 52.0f * s, bot_h = 48.0f * s;

    float top_x0 = rx + tl_w - 1.0f, top_x1 = rx + rw - tr_w + 1.0f;
    float bot_x0 = rx + bl_w - 1.0f, bot_x1 = rx + rw - br_w + 1.0f;

    // 1. Soft electric Sheikah cyan outer halo hugging the stonework & glowing blue runes (zero straight y=58 bars)
    float pulse = 0.82f + 0.18f * sinf((float)SDL_GetTicks() * 0.0024f);
    if (g_tl && g_tr && g_bl && g_br && g_top && g_bot) {
        ImU32 gcol = IM_COL32(255, 255, 255, (int)(245.0f * pulse));
        if (top_x1 > top_x0)
            dl->AddImage(g_top, ImVec2(top_x0, ry), ImVec2(top_x1, ry + top_h), ImVec2(0, 0), ImVec2(1, 1), gcol);
        if (bot_x1 > bot_x0)
            dl->AddImage(g_bot, ImVec2(bot_x0, ry + rh - bot_h), ImVec2(bot_x1, ry + rh), ImVec2(0, 0), ImVec2(1, 1), gcol);

        dl->AddImage(g_tl, ImVec2(rx, ry), ImVec2(rx + tl_w, ry + tl_h), ImVec2(0, 0), ImVec2(1, 1), gcol);
        dl->AddImage(g_tr, ImVec2(rx + rw - tr_w, ry), ImVec2(rx + rw, ry + tr_h), ImVec2(0, 0), ImVec2(1, 1), gcol);
        dl->AddImage(g_bl, ImVec2(rx, ry + rh - bl_h), ImVec2(rx + bl_w, ry + rh), ImVec2(0, 0), ImVec2(1, 1), gcol);
        dl->AddImage(g_br, ImVec2(rx + rw - br_w, ry + rh - br_h), ImVec2(rx + rw, ry + rh), ImVec2(0, 0), ImVec2(1, 1), gcol);
    }

    // 2. Authentic Sheikah brown scrollwork with vivid electric blue-cyan carved runes
    ImU32 col = IM_COL32(255, 255, 255, 250);
    if (top_x1 > top_x0)
        dl->AddImage(s_top, ImVec2(top_x0, ry), ImVec2(top_x1, ry + top_h), ImVec2(0, 0), ImVec2(1, 1), col);
    if (bot_x1 > bot_x0)
        dl->AddImage(s_bot, ImVec2(bot_x0, ry + rh - bot_h), ImVec2(bot_x1, ry + rh), ImVec2(0, 0), ImVec2(1, 1), col);

    dl->AddImage(s_tl, ImVec2(rx, ry), ImVec2(rx + tl_w, ry + tl_h), ImVec2(0, 0), ImVec2(1, 1), col);
    dl->AddImage(s_tr, ImVec2(rx + rw - tr_w, ry), ImVec2(rx + rw, ry + tr_h), ImVec2(0, 0), ImVec2(1, 1), col);
    dl->AddImage(s_bl, ImVec2(rx, ry + rh - bl_h), ImVec2(rx + bl_w, ry + rh), ImVec2(0, 0), ImVec2(1, 1), col);
    dl->AddImage(s_br, ImVec2(rx + rw - br_w, ry + rh - br_h), ImVec2(rx + rw, ry + rh), ImVec2(0, 0), ImVec2(1, 1), col);
}

bool custom_hud_draw_map_sensor_icon(void *dl_ptr, float cx, float cy, float r,
                                                int sen_st, bool pressed, float alpha, float op) {
    if (!dl_ptr || r < 4.0f) return false;
    static bool s_tried = false;
    static ImTextureID s_lv1 = 0, s_lv2 = 0, s_off = 0;
    if (!s_tried) {
        s_tried = true;
        s_lv1 = load_raw_rgba_asset("map_sensor_lv1.rgba", NULL, NULL);
        s_lv2 = load_raw_rgba_asset("map_sensor_lv2.rgba", NULL, NULL);
        s_off = load_raw_rgba_asset("map_sensor_off.rgba", NULL, NULL);
    }
    bool is_lv2 = (sen_st == 3 || sen_st == 4);
    bool is_on  = (sen_st == 2 || sen_st == 4);
    ImTextureID tex = !is_on ? s_off : (is_lv2 ? s_lv2 : s_lv1);
    if (!tex) return false;

    ImDrawList *dl = (ImDrawList *)dl_ptr;
    ImVec2 ctr(cx, cy);
    float st = fmaxf(1.5f, r * 0.065f);
    ImU32 ring_col = pressed ? IM_COL32(110, 240, 255, (int)(250 * op)) :
                     (is_on && is_lv2) ? IM_COL32(82, 244, 146, (int)(225 * op)) :
                     is_on ? IM_COL32(72, 224, 255, (int)(225 * op)) :
                     IM_COL32(185, 192, 190, (int)(145 * alpha));
    ImU32 bg_fill = pressed ? IM_COL32(30, 120, 145, (int)(165 * op)) :
                    (is_on && is_lv2) ? IM_COL32(14, 52, 32, (int)(155 * op)) :
                    is_on ? IM_COL32(12, 42, 58, (int)(155 * op)) :
                    IM_COL32(16, 22, 26, (int)(135 * alpha));
    dl->AddCircleFilled(ctr, r, bg_fill, 32);
    dl->AddCircle(ctr, r, ring_col, 32, st * 1.1f);
    float half = r * 0.78f;
    ImU32 tint = is_on ? IM_COL32(255, 255, 255, (int)(248 * op)) : IM_COL32(220, 225, 225, (int)(195 * alpha));
    dl->AddImage(tex, ImVec2(cx - half, cy - half), ImVec2(cx + half, cy + half), ImVec2(0, 0), ImVec2(1, 1), tint);
    return true;
}
