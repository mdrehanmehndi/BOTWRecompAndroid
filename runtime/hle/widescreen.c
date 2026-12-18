// Widescreen: what the renderers ask about the output's shape. With Video > Aspect ratio "Unlocked", 1.6.0, 1.8.2 and
// 1.9.0 fill a window of another shape: its cameras' sead::PerspectiveProjection objects take the output's aspect where the game
// rebuilds their matrix and where it asks for their aspect (rt_persp_update / rt_persp_aspect below, hooked into its
// game code by tools/patches.py), so a wider view widens horizontally and a narrower landscape view opens vertically
// (Vert+, expanding fovy in rt_persp_update while fitting the 16:9 UI layout to the width). The HUD's panes nearer
// the edges move out to the screen's edges (widescreen_hud_shift / widescreen_hud_anchor in vulkan/exec.c; not on 1.6.0: the menus are told apart only on
// 1.8.2 and 1.9.0, so its HUD stays in the centred 16:9 part). 1.0.0 has no hooks: 16:9 with bars
// (LARECOMP_WIDESCREEN=1 forces the wide targets there for tests); 1.6.0's two hooks are at tools/patches.py
// PATCHES_160 (getAspect 0x7001271870, doUpdateMatrix 0x70012718b0; no frustum hook there: the shadow cascades of a
// narrow Vert+ view keep the 16:9 frustum);
// LARECOMP_NO_WIDESCREEN=1: never; LARECOMP_NARROW_HOR_MINUS=1: keep original vertical FOV in narrow mode.
// How the main camera was found (2026-10-23): LARECOMP_FIND_PROJ (vulkan/exec.c) found its projection in the G-buffer
// vertex shaders' first constant buffer (0x920 bytes, P at +0x70: fovy 50 degrees, 16:9, near 1, far 25000), from a
// sead::PerspectiveProjection (vtable 0x101ba4438): +8 mDirty, +9 mDeviceDirty, +0xC mMatrix, +0x4C mDeviceMatrix,
// +0x98 near, far, fovy, sin, cos, tan, +0xB0 mAspect. The game sets 16:9 again before every rebuild (writing the field
// from the render thread, LARECOMP_CAM_PROJ, didn't hold), and the lighting asks for the aspect in between (with the
// matrix alone, trees came out dark with black specks). 1.8.2's one 16:9 constant (main 0x158afc8, read at
// 0x7001381c34: rt_aspect_bits) is some other cameras', not the main one's.
// Loading screens keep 16:9 proportions via fitted layout scaling; title and scope use 16:9 crop with bars
// (widescreen_present_crop).
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "../config_hot.h"
#include "../framepace.h"
#include "../hle.h"
#include "../rt.h"
#include "../settings.h"

#define NARROW_MIN (9.0f / 16.0f)

static _Atomic float g_wide = 1.0f;   // the output's shape the renderers use: its aspect divided by 16:9 (1 = normal)
static _Atomic float g_shape = 1.0f;  // the window's, whether widened or not (widescreen_set_shape: the cameras from the start)

static float load_wide(void) { return atomic_load_explicit(&g_wide, memory_order_relaxed); }
static float load_shape(void) { return atomic_load_explicit(&g_shape, memory_order_relaxed); }

void widescreen_set_factor(float f) { atomic_store_explicit(&g_wide, f, memory_order_relaxed); }
float widescreen_factor(void) { return load_wide(); }
void widescreen_set_shape(float f) { atomic_store_explicit(&g_shape, f, memory_order_relaxed); }

static bool hor_minus_env(void) { return ENV("LARECOMP_NARROW_HOR_MINUS"); }
static bool shape_vert_plus(float shape) {
    return isfinite(shape) && shape >= NARROW_MIN && shape < 0.999f && !hor_minus_env();
}
static bool shape_reshaped(float shape) {
    return isfinite(shape) && ((shape >= NARROW_MIN && shape < 0.999f) || shape > 1.001f);
}

static bool frame_recent(uint64_t now, uint64_t seen, uint64_t max_age) {
    return seen && (now <= seen || now - seen <= max_age);
}

static bool g_allowed;              // (widescreen_set_allowed: tests)
static _Atomic bool g_hooked;       // (the game code calls rt_persp_update: built with the hooks)
static _Atomic int g_boot_aspect = -1;  // (the setting this boot of the game started with)
bool widescreen_allowed(void) {
    // 1.6.0 and 1.8.2 on, once their game code shows the hooks (one built before them would stretch the image: it stays 16:9), with
    // the setting the game started with: the layouts' camera takes its aspect once, early on (a copy of a projection
    // built on the stack, never rebuilt), so a change applies when the game starts again (a reboot: widescreen_reset)
    int boot_aspect = atomic_load_explicit(&g_boot_aspect, memory_order_acquire);
    bool hooked = atomic_load_explicit(&g_hooked, memory_order_acquire);
    if (boot_aspect < 0 && hooked) {
        int want = g_settings.aspect;
        if (atomic_compare_exchange_strong_explicit(&g_boot_aspect, &boot_aspect, want, memory_order_acq_rel,
                                                    memory_order_acquire))
            boot_aspect = want;
    }
    bool game = g_game_version >= 160 && hooked && boot_aspect != ASPECT_ORIGINAL;
    bool test = (g_allowed || ENV("LARECOMP_WIDESCREEN")) && g_settings.aspect != ASPECT_ORIGINAL;
    return (game || test) && !ENV("LARECOMP_NO_WIDESCREEN");
}

float widescreen_target_aspect(void) {
    int a = atomic_load_explicit(&g_boot_aspect, memory_order_acquire);
    if (a < 0) a = g_settings.aspect;
    switch (a) {
    case ASPECT_ORIGINAL: return 16.0f / 9.0f;
    case ASPECT_4_3:      return 4.0f / 3.0f;
    case ASPECT_7_5:      return 7.0f / 5.0f;
    case ASPECT_3_2:      return 3.0f / 2.0f;
    case ASPECT_16_10:    return 16.0f / 10.0f;
    case ASPECT_18_9:     return 18.0f / 9.0f;
    case ASPECT_195_9:    return 19.5f / 9.0f;
    case ASPECT_20_9:     return 20.0f / 9.0f;
    case ASPECT_21_9:     return 21.0f / 9.0f;
    default:              return 0.0f;  // ASPECT_UNLOCKED: fill physical display
    }
}

void widescreen_fit_box(float disp_w, float disp_h, float target_ar,
                        float *fx, float *fy, float *fw, float *fh) {
    if (!(disp_w > 0.0f && disp_h > 0.0f) || !(target_ar > 0.1f)) {
        *fx = 0.0f; *fy = 0.0f; *fw = disp_w; *fh = disp_h;
        return;
    }
    float disp_ar = disp_w / disp_h;
    if (disp_ar > target_ar + 0.001f) {
        *fh = disp_h;
        *fw = disp_h * target_ar;
        *fx = (disp_w - *fw) * 0.5f;
        *fy = 0.0f;
    } else if (disp_ar < target_ar - 0.001f) {
        *fw = disp_w;
        *fh = disp_w / target_ar;
        *fx = 0.0f;
        *fy = (disp_h - *fh) * 0.5f;
    } else {
        *fx = 0.0f; *fy = 0.0f; *fw = disp_w; *fh = disp_h;
    }
}
void widescreen_set_allowed(bool on) { g_allowed = on; }
bool widescreen_narrow_vert_plus(void) { return widescreen_allowed() && shape_vert_plus(load_wide()); }

// In the world: the 3D scene was drawn a moment ago (vulkan/exec.c vk_scene_frame), or the game is paused over it
// (pause menu, map). Not on the title screen - its artwork reaches past the 16:9 part while the darker layer over it
// doesn't, an edge on each side - nor on loading screens: those keep 16:9 proportions via layout scaling and the HUD
// stays put (widescreen_hud_shift / widescreen_hud_anchor).
static bool in_world(void) {
    extern uint64_t vk_scene_frame(void);
    extern uint64_t renderer_present_count(void);
    extern bool framepace_paused(void), framepace_fade_active_190(void);
    if (framepace_on_title()) return false;
    uint64_t seen = vk_scene_frame(), now = renderer_present_count();
    return seen && ((now <= seen || now - seen < 20) || framepace_in_menu() ||
                    (g_game_version >= 190 && framepace_paused() && !framepace_fade_active_190()));
}

// A camera aspect at a patched site: 16:9 times the output's shape (g_wide: 1 unless widened)
uint32_t rt_aspect_bits(int site) {
    float a = 16.0f / 9.0f * (widescreen_allowed() ? load_wide() : 1.0f);
    if (ENV("LARECOMP_LOG_ASPECT")) LOG("[widescreen] camera aspect %.4f (site %d)\n", a, site);
    uint32_t u;
    memcpy(&u, &a, 4);
    return u;
}

// sead::PerspectiveProjection::doUpdateMatrix (1.8.2: 0x7000da13f4, tools/patches.py; x0 = projection, vtable entry 11):
// before near/far/tan/aspect are read, apply output shape. Narrow Vert+ scales tan(fovy/2) by 1/g_shape so horizontal
// FOV matches 16:9 while LRU-tracking orig_fovy / scaled_fovy / scaled_tan per object to prevent double-scaling and
// restore cleanly on dynamic resize back to 16:9 or ultrawide.
static _Atomic bool g_widened;  // (rt_persp_update has reshaped a camera)
static bool is_16_9(float a) { return a > 1.7767f && a < 1.7789f; }

enum { VERT_SLOTS = 256 };
typedef struct {
    uint64_t proj, last_use;
    float near_z, far_z, orig_fovy, scaled_sin, scaled_cos, scaled_tan, scaled_aspect;
} VertProj;
static pthread_mutex_t vert_mu = PTHREAD_MUTEX_INITIALIZER;
static VertProj seen_vert[VERT_SLOTS];
static float seen_vert_zoom[VERT_SLOTS];
static float seen_vert_fov[VERT_SLOTS];
#define CAMERA_FOV_MAX_HALF 1.04719755f  // 60 deg half = 120 deg max vertical FOV when user Camera FOV is active

static float camera_fov_setting(void) {
    float f = g_settings.camera_fov;
    if (!isfinite(f) || f <= 0.0f) return 1.0f;
    if (f < 0.75f) f = 0.75f;
    if (f > 1.55f) f = 1.55f;
    return fabsf(f - 1.0f) <= 0.002f ? 1.0f : f;
}

static float camera_dist_setting(void) {
    float d = g_settings.camera_dist;
    if (!isfinite(d) || d <= 0.0f) return 1.0f;
    if (d < 0.45f) d = 0.45f;
    if (d > 1.60f) d = 1.60f;
    return fabsf(d - 1.0f) <= 0.002f ? 1.0f : d;
}

static float camera_shoulder_setting(void) {
    float s = g_settings.camera_shoulder;
    if (!isfinite(s)) return 0.0f;
    if (s < -1.00f) s = -1.00f;
    if (s > 1.00f) s = 1.00f;
    return fabsf(s) <= 0.002f ? 0.0f : s;
}

static float camera_height_setting(void) {
    float h = g_settings.camera_height;
    if (!isfinite(h)) return 0.0f;
    if (h < -0.80f) h = -0.80f;
    if (h > 0.60f) h = 0.60f;
    return fabsf(h) <= 0.002f ? 0.0f : h;
}

static float camera_pitch_setting(void) {
    float p = g_settings.camera_pitch_offset;
    if (!isfinite(p)) return 0.0f;
    if (p < -0.60f) p = -0.60f;
    if (p > 0.60f) p = 0.60f;
    return fabsf(p) <= 0.002f ? 0.0f : p;
}

static int camera_bow_setting(void) {
    int b = g_settings.camera_bow_fov;
    return (b >= 0 && b < CAM_BOW_COUNT) ? b : CAM_BOW_VANILLA;
}

static int camera_dyn_setting(void) {
    int d = g_settings.camera_dyn_fov;
    return (d >= 0 && d < CAM_DYN_COUNT) ? d : CAM_DYN_OFF;
}

static int camera_cutscene_setting(void) {
    int c = g_settings.camera_cutscene_fov;
    return (c >= 0 && c < CAM_CUTSCENE_COUNT) ? c : CAM_CUTSCENE_VANILLA;
}

static float cam_smoothstep(float lo, float hi, float x) {
    if (x <= lo) return 0.0f;
    if (x >= hi) return 1.0f;
    float t = (x - lo) / (hi - lo);
    return t * t * (3.0f - 2.0f * t);
}

static double cam_now_sec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint64_t cam_mgr_lookat_ptrs(uint64_t out_buf[2]) {
    if (out_buf) { out_buf[0] = 0; out_buf[1] = 0; }
    if (g_game_version != 190 || !GUEST_LO) return 0;
    uint64_t slot = (uint64_t)(0x7001e39d10ull - 0x7000000000ull + GUEST_LO);
    if (slot + 8 >= GUEST_HI) return 0;
    uint64_t cm = *(const uint64_t *)(uintptr_t)slot;
    if (cm < GUEST_LO || (cm & 7) || cm + 0x120 >= GUEST_HI) return 0;
    uint64_t b = cm + 0x28 + 0xd0;
    if (b + 0x20 >= GUEST_HI) return 0;
    uint64_t b0 = *(const uint64_t *)(uintptr_t)(b + 0x10);
    uint64_t b1 = *(const uint64_t *)(uintptr_t)(b + 0x18);
    if (b0 < GUEST_LO || (b0 & 7) || b0 + 0x5c > GUEST_HI) b0 = 0;
    if (b1 < GUEST_LO || (b1 & 7) || b1 + 0x5c > GUEST_HI) b1 = 0;
    if (out_buf) { out_buf[0] = b0; out_buf[1] = b1; }
    uint32_t idx = *(const uint32_t *)(uintptr_t)(b + 0xc);
    if (idx == 0xffffffffu) return 0;
    return (idx == 1) ? b1 : b0;
}

static bool cam_matches_pose(uint64_t ref_cam, const float eye[3], const float at[3], const float up[3]) {
    if (!ref_cam || ref_cam < GUEST_LO || ref_cam + 0x5c > GUEST_HI) return false;
    float r[9];
    memcpy(r, (const void *)(uintptr_t)(ref_cam + 0x38), sizeof r);
    for (int i = 0; i < 9; i++) {
        if (!isfinite(r[i])) return false;
    }
    float de_x = r[0] - eye[0], de_y = r[1] - eye[1], de_z = r[2] - eye[2];
    float da_x = r[3] - at[0],  da_y = r[4] - at[1],  da_z = r[5] - at[2];
    if ((de_x * de_x + de_y * de_y + de_z * de_z) > (0.35f * 0.35f)) return false;
    if ((da_x * da_x + da_y * da_y + da_z * da_z) > (0.35f * 0.35f)) return false;
    float ru_len = sqrtf(r[6] * r[6] + r[7] * r[7] + r[8] * r[8]);
    float u_len = sqrtf(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
    if (!(ru_len > 1e-4f && u_len > 1e-4f)) return false;
    float dot = (r[6] * up[0] + r[7] * up[1] + r[8] * up[2]) / (ru_len * u_len);
    return dot > 0.95f;
}

bool widescreen_in_cutscene(void);
bool widescreen_is_scope_active(void);
bool widescreen_is_pause_menu_active(void);
bool widescreen_is_map_active(void);
bool widescreen_is_title_active(void);
bool widescreen_talk(void);

// Active 3D scene gate (world gameplay / optionally cutscenes; never title, HUD/UI, menus, map, or Scope/Camera Rune).
static bool fov_scene_active(bool map3d_open, bool *out_cutscene) {
    if (out_cutscene) *out_cutscene = false;
    if (map3d_open) return false;
    extern uint64_t vk_scene_frame(void), renderer_present_count(void);
    extern uint32_t framepace_pause_mask(void);
    extern bool framepace_on_title(void), framepace_is_movie_state(void);
    if (framepace_on_title() || widescreen_is_title_active() || framepace_is_movie_state()) return false;
    uint32_t pmask = framepace_pause_mask();
    if ((pmask != 0u && pmask != 4u) || widescreen_is_map_active() || widescreen_is_pause_menu_active()) return false;
    if (g_game_version >= 190) {
        extern bool framepace_screen_active_190(int);
        if (framepace_screen_active_190(44) || framepace_screen_active_190(4)) return false;
    }
    if (widescreen_is_scope_active()) return false;
    uint64_t seen = vk_scene_frame(), now = renderer_present_count();
    if (!(seen && (now <= seen || now - seen < 20))) return false;
    bool in_cut = widescreen_in_cutscene();
    if (out_cutscene) *out_cutscene = in_cut;
    if (in_cut && camera_cutscene_setting() != CAM_CUTSCENE_CUSTOM) return false;
    return true;
}

static bool camera_third_person_active(void) {
    bool in_cut = false;
    extern bool framepace_screen_active_190(int);
    bool map3d_open = g_game_version >= 190 && framepace_screen_active_190(34) && framepace_screen_active_190(44);
    if (!fov_scene_active(map3d_open, &in_cut)) return false;
    return !in_cut && !widescreen_talk();
}

// Smooth per-frame state for Dynamic Motion FOV, Bow Aiming blend & OTS ZL lock-on attenuation.
static pthread_mutex_t g_cam_state_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    bool cam_at_valid;
    uint64_t cam_at_cam;
    uint64_t cam_at_seq;
    float cam_at[3];
    bool prev_at_valid;
    uint64_t prev_at_cam;
    uint64_t prev_at_seq;
    double prev_at_sec;
    float prev_at[3];
    double last_sec;
    uint64_t last_scene_frame;
    uint64_t fallback_cam;
    uint64_t fallback_scene_frame;
    float speed_smooth;
    float dyn_boost;
    float dyn_vel;
    float bow_blend;
    bool bow_latched;
    float shoulder_blend;
    float shoulder_target;
    float last_main_fovy;
    bool view_valid;
    uint64_t view_scene_frame;
    float view_mat[12];
    float link_pos[3];
    bool have_link;
    float dist_mul;
    float shoulder_off;
    float pitch_off;
    float height_off;
    float forward_y;
    float proj_tan_half;
    float proj_aspect;
    bool proj_valid;
} g_cam_state = { .shoulder_blend = 1.0f, .shoulder_target = 1.0f, .last_main_fovy = 0.87266f,
                  .dist_mul = 1.0f, .proj_tan_half = 0.46630766f, .proj_aspect = 16.0f / 9.0f };

static void camera_state_reset_locked(void) {
    g_cam_state.cam_at_valid = false;
    g_cam_state.cam_at_cam = 0;
    g_cam_state.cam_at_seq = 0;
    g_cam_state.prev_at_valid = false;
    g_cam_state.prev_at_cam = 0;
    g_cam_state.prev_at_seq = 0;
    g_cam_state.prev_at_sec = 0.0;
    g_cam_state.last_sec = 0.0;
    g_cam_state.last_scene_frame = 0;
    g_cam_state.fallback_cam = 0;
    g_cam_state.fallback_scene_frame = 0;
    g_cam_state.speed_smooth = 0.0f;
    g_cam_state.dyn_boost = 0.0f;
    g_cam_state.dyn_vel = 0.0f;
    g_cam_state.bow_blend = 0.0f;
    g_cam_state.bow_latched = false;
    g_cam_state.shoulder_blend = 1.0f;
    g_cam_state.shoulder_target = 1.0f;
    g_cam_state.last_main_fovy = 0.87266f;
    g_cam_state.view_valid = false;
    g_cam_state.view_scene_frame = 0;
    g_cam_state.have_link = false;
    g_cam_state.dist_mul = 1.0f;
    g_cam_state.shoulder_off = 0.0f;
    g_cam_state.pitch_off = 0.0f;
    g_cam_state.height_off = 0.0f;
    g_cam_state.forward_y = 0.0f;
    g_cam_state.proj_tan_half = 0.46630766f;
    g_cam_state.proj_aspect = 16.0f / 9.0f;
    g_cam_state.proj_valid = false;
}

static void camera_state_tick(bool active_3p, float main_fovy_opt, bool is_main_fovy) {
    extern uint64_t vk_scene_frame(void);
    uint64_t sf = vk_scene_frame();
    double now = cam_now_sec();
    pthread_mutex_lock(&g_cam_state_mu);
    if (is_main_fovy && main_fovy_opt > 0.01f && main_fovy_opt < 3.0f) {
        g_cam_state.last_main_fovy = main_fovy_opt;
    }
    // Advance movement speed & blends at most once per rendered 3D scene frame (never per-call or timer-driven).
    if (sf != 0 && sf != g_cam_state.last_scene_frame) {
        double dt = (g_cam_state.last_sec > 0.0 && now > g_cam_state.last_sec) ? (now - g_cam_state.last_sec) : (1.0 / 30.0);
        if (dt < 0.008) dt = 0.008;
        if (dt > 0.05) dt = 0.05;
        g_cam_state.last_sec = now;
        g_cam_state.last_scene_frame = sf;

        // Bow-aiming detection with hysteresis [0.72, 0.76] rad and monotonic ramp (lo < hi).
        if (!active_3p) {
            g_cam_state.bow_latched = false;
        } else if (g_cam_state.last_main_fovy < 0.72f) {
            g_cam_state.bow_latched = true;
        } else if (g_cam_state.last_main_fovy > 0.76f) {
            g_cam_state.bow_latched = false;
        }
        float bow_raw = (active_3p && g_cam_state.bow_latched)
                            ? (1.0f - cam_smoothstep(0.58f, 0.77f, g_cam_state.last_main_fovy))
                            : 0.0f;
        if (!active_3p && bow_raw == 0.0f) {
            g_cam_state.bow_blend = 0.0f;
        } else {
            g_cam_state.bow_blend += (bow_raw - g_cam_state.bow_blend) * (1.0f - expf(-(float)dt * 18.0f));
            if (bow_raw == 0.0f && fabsf(g_cam_state.bow_blend) < 0.001f) g_cam_state.bow_blend = 0.0f;
        }

        float stgt = active_3p ? g_cam_state.shoulder_target : 0.0f;
        g_cam_state.shoulder_blend += (stgt - g_cam_state.shoulder_blend) * (1.0f - expf(-(float)dt * 12.0f));

        int dyn_mode = camera_dyn_setting();
        if (dyn_mode == CAM_DYN_OFF || !active_3p) {
            g_cam_state.prev_at_valid = false;
            g_cam_state.speed_smooth = 0.0f;
            if (dyn_mode == CAM_DYN_OFF) {
                g_cam_state.dyn_boost = 0.0f;
                g_cam_state.dyn_vel = 0.0f;
            } else {
                float omega = 2.0f / 0.35f;
                float f = omega * (float)dt;
                float e = expf(-f);
                float temp = (g_cam_state.dyn_vel + omega * g_cam_state.dyn_boost) * (float)dt;
                g_cam_state.dyn_vel = (g_cam_state.dyn_vel - omega * temp) * e;
                g_cam_state.dyn_boost = (g_cam_state.dyn_boost + temp) * e;
                if (fabsf(g_cam_state.dyn_boost) < 0.0005f && fabsf(g_cam_state.dyn_vel) < 0.0005f) {
                    g_cam_state.dyn_boost = 0.0f;
                    g_cam_state.dyn_vel = 0.0f;
                }
            }
        } else {
            // Horizontal (XZ) speed from ONLY the single main gameplay camera's unmodified mAt.
            if (g_cam_state.cam_at_valid && g_cam_state.cam_at_seq != g_cam_state.prev_at_seq) {
                float inst_speed = 0.0f;
                bool reset_sample = false;
                if (g_cam_state.prev_at_valid && g_cam_state.prev_at_cam == g_cam_state.cam_at_cam) {
                    double dt_at = (g_cam_state.prev_at_sec > 0.0 && now > g_cam_state.prev_at_sec)
                                       ? (now - g_cam_state.prev_at_sec)
                                       : dt;
                    if (dt_at < 0.008) dt_at = 0.008;
                    if (dt_at > 0.05) dt_at = 0.05;
                    float dx = g_cam_state.cam_at[0] - g_cam_state.prev_at[0];
                    float dz = g_cam_state.cam_at[2] - g_cam_state.prev_at[2];
                    float dist_xz = hypotf(dx, dz);
                    if (dist_xz > 2.5f) {
                        g_cam_state.speed_smooth = 0.0f;
                        reset_sample = true;
                    } else {
                        inst_speed = dist_xz / (float)dt_at;
                    }
                }
                g_cam_state.prev_at[0] = g_cam_state.cam_at[0];
                g_cam_state.prev_at[1] = g_cam_state.cam_at[1];
                g_cam_state.prev_at[2] = g_cam_state.cam_at[2];
                g_cam_state.prev_at_cam = g_cam_state.cam_at_cam;
                g_cam_state.prev_at_seq = g_cam_state.cam_at_seq;
                g_cam_state.prev_at_sec = now;
                g_cam_state.prev_at_valid = true;

                if (!reset_sample) {
                    if (inst_speed < 1.5f) inst_speed = 0.0f;
                    g_cam_state.speed_smooth += (inst_speed - g_cam_state.speed_smooth) * (1.0f - expf(-(float)dt / 0.12f));
                    if (inst_speed == 0.0f && g_cam_state.speed_smooth < 0.05f) g_cam_state.speed_smooth = 0.0f;
                }
            } else if (!g_cam_state.cam_at_valid) {
                g_cam_state.prev_at_valid = false;
                g_cam_state.speed_smooth = 0.0f;
            }

            float max_boost = (dyn_mode == CAM_DYN_SUBTLE) ? 0.06f : 0.14f;
            float target_boost = (g_cam_state.bow_blend > 0.45f || g_cam_state.speed_smooth <= 6.2f)
                                     ? 0.0f
                                     : max_boost * cam_smoothstep(6.2f, 14.5f, g_cam_state.speed_smooth);
            float tau = (target_boost > g_cam_state.dyn_boost) ? 0.25f : 0.35f;
            float omega = 2.0f / tau;
            float f = omega * (float)dt;
            float e = expf(-f);
            float d = g_cam_state.dyn_boost - target_boost;
            float temp = (g_cam_state.dyn_vel + omega * d) * (float)dt;
            g_cam_state.dyn_vel = (g_cam_state.dyn_vel - omega * temp) * e;
            g_cam_state.dyn_boost = target_boost + (d + temp) * e;
            if (target_boost == 0.0f && fabsf(g_cam_state.dyn_boost) < 0.0005f && fabsf(g_cam_state.dyn_vel) < 0.0005f) {
                g_cam_state.dyn_boost = 0.0f;
                g_cam_state.dyn_vel = 0.0f;
            }
        }
    }
    pthread_mutex_unlock(&g_cam_state_mu);
}

static float camera_effective_fov_mul(float orig_fovy, bool is_169_proj, float far_z, bool map3d_open, bool advance_tick) {
    bool in_cut = false;
    bool active = fov_scene_active(map3d_open, &in_cut);
    float base_fov = camera_fov_setting();
    bool is_main_world = is_169_proj && far_z > 1000.0f;
    if (advance_tick && is_main_world) camera_state_tick(active && !in_cut, orig_fovy, true);
    if (!active || !is_169_proj) return 1.0f;
    if (in_cut) return camera_cutscene_setting() == CAM_CUTSCENE_CUSTOM ? base_fov : 1.0f;

    pthread_mutex_lock(&g_cam_state_mu);
    float dyn_boost = g_cam_state.dyn_boost;
    float bow_t = g_cam_state.bow_blend;
    pthread_mutex_unlock(&g_cam_state_mu);

    float explore_mul = base_fov * (1.0f + dyn_boost);
    if (explore_mul < 0.75f) explore_mul = 0.75f;
    int bow_mode = camera_bow_setting();
    float aim_mul = (bow_mode == CAM_BOW_VANILLA) ? 1.0f : (bow_mode == CAM_BOW_KEEP) ? base_fov : 0.85f;
    return explore_mul * (1.0f - bow_t) + aim_mul * bow_t;
}

static bool camera_any_fov_feature_enabled(void) {
    return fabsf(camera_fov_setting() - 1.0f) > 0.002f ||
           camera_bow_setting() != CAM_BOW_VANILLA ||
           camera_dyn_setting() != CAM_DYN_OFF;
}

static bool camera_any_pose_feature_enabled(void) {
    return fabsf(camera_dist_setting() - 1.0f) > 0.002f ||
           fabsf(camera_shoulder_setting()) > 0.002f ||
           fabsf(camera_height_setting()) > 0.002f ||
           fabsf(camera_pitch_setting()) > 0.002f;
}

// ---- Output-matrix-only third-person LookAtCamera pullback, OTS shoulder shift, height & vertical framing
// Never mutates guest mPos (+0x38), mAt (+0x44), or mUp (+0x50) so BOTW's spring-damper solver cannot fight/oscillate,
// and writes only the deterministic 3x4 view matrix to dst (x1) so multiple passes per frame are 100% idempotent.
static bool cam_read_player_pos_checked(float out[3]) {
    if (g_game_version != 190 || !GUEST_LO) return false;
    uint64_t slot = (uint64_t)(0x7001e13ed0ull - 0x7000000000ull + GUEST_LO);
    if (slot + 8 >= GUEST_HI) return false;
    uint64_t pinfo = *(const uint64_t *)(uintptr_t)slot;
    if (pinfo < GUEST_LO || (pinfo & 7) || pinfo + 0x98 >= GUEST_HI) return false;
    float p[3];
    memcpy(p, (const void *)(uintptr_t)(pinfo + 0x88), sizeof p);
    if (!isfinite(p[0]) || !isfinite(p[1]) || !isfinite(p[2])) return false;
    if (p[0] == 0.0f && p[1] == 0.0f && p[2] == 0.0f) return false;
    out[0] = p[0]; out[1] = p[1]; out[2] = p[2];
    return true;
}

bool widescreen_camera_lookat(uint64_t cam, uint64_t dst, float out_eye[3], float out_at[3]) {
    if (!cam) return false;
    if (g_game_version >= 182 && GUEST_LO && (cam < GUEST_LO || cam + 0x5c > GUEST_HI)) return false;

    bool user_wants_offset = camera_any_pose_feature_enabled();
    bool want_dyn_track = camera_dyn_setting() != CAM_DYN_OFF;
    if (!user_wants_offset && !want_dyn_track) return false;

    float f[9];
    memcpy(f, (const void *)(uintptr_t)(cam + 0x38), sizeof f);
    for (int i = 0; i < 9; i++) {
        if (!isfinite(f[i])) return false;
    }

    float orig_eye[3] = {f[0], f[1], f[2]};
    float orig_at[3] = {f[3], f[4], f[5]};
    float orig_up[3] = {f[6], f[7], f[8]};

    // Sync active CameraMgr buffers (double-buffered slots) AND pose-matching copies used by world-to-screen HUD projection.
    uint64_t mgr_bufs[2] = {0, 0};
    uint64_t main_cam = cam_mgr_lookat_ptrs(mgr_bufs);
    bool is_mgr_cam = (main_cam == 0) || (cam == mgr_bufs[0]) || (cam == mgr_bufs[1]);
    if (main_cam != 0 && !is_mgr_cam) {
        uint64_t alt_cam = (mgr_bufs[0] == main_cam) ? mgr_bufs[1] : mgr_bufs[0];
        if (!cam_matches_pose(main_cam, orig_eye, orig_at, orig_up) &&
            !cam_matches_pose(alt_cam, orig_eye, orig_at, orig_up)) {
            return false;
        }
    }

    float dx = orig_eye[0] - orig_at[0], dy = orig_eye[1] - orig_at[1], dz = orig_eye[2] - orig_at[2];
    float orig_dist = sqrtf(dx * dx + dy * dy + dz * dz);

    bool is_world_cam = (fabsf(orig_eye[0]) + fabsf(orig_eye[1]) + fabsf(orig_eye[2])) > 1.0f &&
                        orig_up[1] > 0.35f && orig_dist >= 0.85f && orig_dist <= 30.0f;
    if (!is_world_cam) return false;

    float link_pos[3] = {0.0f, 0.0f, 0.0f};
    bool have_link = cam_read_player_pos_checked(link_pos);
    bool link_near = !have_link;
    float hz_at_link = 0.0f;
    if (have_link) {
        float ax = orig_at[0] - link_pos[0], ay = orig_at[1] - link_pos[1], az = orig_at[2] - link_pos[2];
        float ex = orig_eye[0] - link_pos[0], ey = orig_eye[1] - link_pos[1], ez = orig_eye[2] - link_pos[2];
        hz_at_link = hypotf(ax, az);
        link_near = (ax * ax + ay * ay + az * az) <= (7.5f * 7.5f) &&
                    (ex * ex + ey * ey + ez * ez) <= (35.0f * 35.0f);
    }
    if (main_cam == 0 && !link_near) return false;

    bool active_3p = camera_third_person_active();
    if (!active_3p) return false;

    // If CameraMgr pointer is unavailable (non-1.9.0 / unit tests), lock to a single camera pointer per scene frame.
    if (main_cam == 0) {
        extern uint64_t vk_scene_frame(void);
        uint64_t sf = vk_scene_frame();
        pthread_mutex_lock(&g_cam_state_mu);
        if (sf != g_cam_state.fallback_scene_frame || g_cam_state.fallback_cam == 0) {
            g_cam_state.fallback_cam = cam;
            g_cam_state.fallback_scene_frame = sf;
        }
        bool same_cam = (g_cam_state.fallback_cam == cam);
        pthread_mutex_unlock(&g_cam_state_mu);
        if (!same_cam) return false;
    }

    // Record unmodified mAt of only the active main gameplay camera for Dynamic Motion FOV.
    if (main_cam == 0 || cam == main_cam) {
        pthread_mutex_lock(&g_cam_state_mu);
        g_cam_state.cam_at[0] = orig_at[0];
        g_cam_state.cam_at[1] = orig_at[1];
        g_cam_state.cam_at[2] = orig_at[2];
        g_cam_state.cam_at_cam = cam;
        g_cam_state.cam_at_seq++;
        g_cam_state.cam_at_valid = true;
        pthread_mutex_unlock(&g_cam_state_mu);
    }

    if (!user_wants_offset || !link_near) return false;

    uint64_t target_dst = (dst && !(dst & 3) && dst >= 0x10000ull) ? dst : (cam + 0x08ull);

    float dist_mul = camera_dist_setting();
    float shoulder_off = camera_shoulder_setting();
    float height_off = camera_height_setting();
    float pitch_off = camera_pitch_setting();

    // Smoothly taper OTS shoulder offset during ZL lock-on (at shifts toward target), tight walls, and bow aiming.
    float lock_t = have_link ? (1.0f - cam_smoothstep(1.25f, 2.50f, hz_at_link)) : 1.0f;
    float sh_wall_t = cam_smoothstep(1.35f, 3.20f, orig_dist);
    pthread_mutex_lock(&g_cam_state_mu);
    if (is_mgr_cam) g_cam_state.shoulder_target = lock_t * sh_wall_t;
    float bow_t = g_cam_state.bow_blend;
    float sh_scale = g_cam_state.shoulder_blend;
    pthread_mutex_unlock(&g_cam_state_mu);

    float eff_shoulder = shoulder_off * sh_scale * (1.0f - 0.50f * bow_t);

    // Local camera right vector: forward = normalize(at - eye), right = normalize(cross(forward, up)).
    // Positive shoulder shifts camera right -> frames Link on the left side of the screen (OTS).
    float inv_d = (orig_dist > 1e-4f) ? (1.0f / orig_dist) : 0.0f;
    float fx = -dx * inv_d, fy = -dy * inv_d, fz = -dz * inv_d;
    float ux = orig_up[0], uy = orig_up[1], uz = orig_up[2];
    float ulen = sqrtf(ux * ux + uy * uy + uz * uz);
    if (ulen > 1e-4f) { ux /= ulen; uy /= ulen; uz /= ulen; }
    else { ux = 0.0f; uy = 1.0f; uz = 0.0f; }
    float rx = fy * uz - fz * uy;
    float ry = fz * ux - fx * uz;
    float rz = fx * uy - fy * ux;
    float rlen = sqrtf(rx * rx + ry * ry + rz * rz);
    if (rlen > 1e-4f) { rx /= rlen; ry /= rlen; rz /= rlen; }
    else { rx = ry = rz = 0.0f; }

    float new_dist = orig_dist;
    if (dist_mul >= 1.0f) {
        float wall_t = cam_smoothstep(1.35f, 3.60f, orig_dist);
        float aim_atten = 1.0f - bow_t * 0.65f;
        float extra = orig_dist * (dist_mul - 1.0f) * wall_t * aim_atten;
        float max_extra = fmaxf(0.0f, (orig_dist - 1.25f) * 0.85f);
        new_dist = orig_dist + fminf(extra, max_extra);
    } else {
        float ots_clear = 0.20f * fminf(1.0f, fabsf(eff_shoulder) / 0.35f);
        float safe_min = fminf(orig_dist, 1.05f - ots_clear);
        new_dist = fmaxf(safe_min, orig_dist * dist_mul);
    }

    float ceil_t = cam_smoothstep(1.20f, 3.00f, orig_dist);
    float max_h = orig_dist * 0.30f;
    float eff_h = height_off * ceil_t;
    if (eff_h > max_h) eff_h = max_h;
    if (eff_h < -max_h) eff_h = -max_h;

    float bow_pitch_atten = (camera_bow_setting() != CAM_BOW_KEEP) ? (1.0f - bow_t) : 1.0f;
    float max_pitch = orig_dist * 0.45f;
    float eff_pitch = pitch_off * ceil_t * bow_pitch_atten;
    if (eff_pitch > max_pitch) eff_pitch = max_pitch;
    if (eff_pitch < -max_pitch) eff_pitch = -max_pitch;

    float s = orig_dist > 1e-4f ? (new_dist / orig_dist) : 1.0f;
    float new_at[3] = {
        orig_at[0] + rx * eff_shoulder,
        orig_at[1] + ry * eff_shoulder + eff_h + eff_pitch,
        orig_at[2] + rz * eff_shoulder
    };
    float new_eye[3] = {
        orig_at[0] + rx * eff_shoulder + dx * s,
        orig_at[1] + ry * eff_shoulder + eff_h + dy * s,
        orig_at[2] + rz * eff_shoulder + dz * s
    };

    // Safe floor clamp relative to Link's mAt.y (and feet when known) so lowering height never clips under ground.
    float floor_y = have_link ? fmaxf(link_pos[1] + 0.30f, orig_at[1] - 1.15f) : (orig_at[1] - 1.05f);
    floor_y = fminf(floor_y, orig_eye[1]);
    if (new_eye[1] < floor_y) new_eye[1] = floor_y;

    // Build sead::Matrix34f view matrix directly in double precision (mPos/mAt/mUp remain 100% untouched).
    double zx = (double)new_eye[0] - (double)new_at[0];
    double zy = (double)new_eye[1] - (double)new_at[1];
    double zz = (double)new_eye[2] - (double)new_at[2];
    double zlen = sqrt(zx * zx + zy * zy + zz * zz);
    if (!(zlen > 1e-5)) return false;
    zx /= zlen; zy /= zlen; zz /= zlen;

    double xx = (double)uy * zz - (double)uz * zy;
    double xy = (double)uz * zx - (double)ux * zz;
    double xz = (double)ux * zy - (double)uy * zx;
    double xlen = sqrt(xx * xx + xy * xy + xz * xz);
    if (!(xlen > 1e-5)) return false;
    xx /= xlen; xy /= xlen; xz /= xlen;

    double yx = zy * xz - zz * xy;
    double yy = zz * xx - zx * xz;
    double yz = zx * xy - zy * xx;
    double ylen = sqrt(yx * yx + yy * yy + yz * yz);
    if (!(ylen > 1e-5)) return false;
    yx /= ylen; yy /= ylen; yz /= ylen;

    double tx = -(xx * (double)new_eye[0] + xy * (double)new_eye[1] + xz * (double)new_eye[2]);
    double ty = -(yx * (double)new_eye[0] + yy * (double)new_eye[1] + yz * (double)new_eye[2]);
    double tz = -(zx * (double)new_eye[0] + zy * (double)new_eye[1] + zz * (double)new_eye[2]);

    float mat[12] = {
        (float)xx, (float)xy, (float)xz, (float)tx,
        (float)yx, (float)yy, (float)yz, (float)ty,
        (float)zx, (float)zy, (float)zz, (float)tz,
    };
    for (int i = 0; i < 12; i++) {
        if (!isfinite(mat[i])) return false;
    }

    memcpy((void *)(uintptr_t)target_dst, mat, sizeof mat);
    uint64_t cam_mtx = cam + 0x08ull;
    if (cam_mtx != target_dst && !(cam & 3ull)) {
        // Keep LookAtCamera::mMatrix (+0x08) in sync with dst (x1) so world-to-screen HUD projections
        // (e.g. Stamina Wheel / sead::Camera::projectByMatrix) use the exact modified camera matrix.
        memcpy((void *)(uintptr_t)cam_mtx, mat, sizeof mat);
    }
    if (is_mgr_cam) {
        extern uint64_t vk_scene_frame(void);
        uint64_t sf_snap = vk_scene_frame();
        pthread_mutex_lock(&g_cam_state_mu);
        memcpy(g_cam_state.view_mat, mat, sizeof mat);
        if (have_link) memcpy(g_cam_state.link_pos, link_pos, sizeof link_pos);
        g_cam_state.have_link = have_link;
        g_cam_state.dist_mul = dist_mul;
        g_cam_state.shoulder_off = shoulder_off;
        g_cam_state.pitch_off = pitch_off;
        g_cam_state.height_off = height_off;
        g_cam_state.forward_y = (float)(-zy);
        g_cam_state.view_scene_frame = sf_snap;
        g_cam_state.view_valid = true;
        pthread_mutex_unlock(&g_cam_state_mu);
    }
    if (out_eye) { out_eye[0] = new_eye[0]; out_eye[1] = new_eye[1]; out_eye[2] = new_eye[2]; }
    if (out_at)  { out_at[0]  = new_at[0];  out_at[1]  = new_at[1];  out_at[2]  = new_at[2];  }
    return true;
}

bool widescreen_stamina_clearance_wanted(void) {
    if (!camera_third_person_active()) return false;
    return fabsf(camera_dist_setting() - 1.0f) > 0.002f ||
           fabsf(camera_fov_setting() - 1.0f) > 0.002f ||
           fabsf(camera_shoulder_setting()) > 0.002f ||
           fabsf(camera_height_setting()) > 0.002f ||
           fabsf(camera_pitch_setting()) > 0.002f;
}

bool widescreen_stamina_clearance(float gauge_lx, float gauge_ly, float *out_dx, float *out_dy) {
    if (!out_dx || !out_dy) return false;
    *out_dx = 0.0f;
    *out_dy = 0.0f;
    if (!isfinite(gauge_lx) || !isfinite(gauge_ly)) return false;
    if (!camera_third_person_active()) return false;

    float fov_user = camera_fov_setting();
    float dist_cfg = camera_dist_setting();
    float sh_cfg = camera_shoulder_setting();
    float h_cfg = camera_height_setting();
    float p_cfg = camera_pitch_setting();
    if (fabsf(dist_cfg - 1.0f) <= 0.002f && fabsf(fov_user - 1.0f) <= 0.002f &&
        fabsf(sh_cfg) <= 0.002f && fabsf(h_cfg) <= 0.002f && fabsf(p_cfg) <= 0.002f) {
        return false;
    }

    float vm[12], lp[3], tan_half, proj_asp, dist_mul, sh_off, h_off, p_off, fwd_y;
    bool view_ok, link_ok, proj_ok;
    uint64_t view_sf;
    pthread_mutex_lock(&g_cam_state_mu);
    view_ok = g_cam_state.view_valid;
    link_ok = g_cam_state.have_link;
    proj_ok = g_cam_state.proj_valid;
    view_sf = g_cam_state.view_scene_frame;
    memcpy(vm, g_cam_state.view_mat, sizeof vm);
    memcpy(lp, g_cam_state.link_pos, sizeof lp);
    dist_mul = g_cam_state.dist_mul;
    sh_off = g_cam_state.shoulder_off;
    h_off = g_cam_state.height_off;
    p_off = g_cam_state.pitch_off;
    fwd_y = g_cam_state.forward_y;
    tan_half = g_cam_state.proj_tan_half;
    proj_asp = g_cam_state.proj_aspect;
    pthread_mutex_unlock(&g_cam_state_mu);

    if (!view_ok || !link_ok || !proj_ok || !(tan_half > 0.05f) || !(proj_asp > 0.40f)) return false;
    extern uint64_t vk_scene_frame(void);
    uint64_t sf_now = vk_scene_frame();
    if (sf_now > view_sf + 6ull) return false;

    float close_dist = fmaxf(0.0f, (1.0f - dist_mul) / 0.55f);
    float close_fov = fmaxf(0.0f, (1.0f - fov_user) / 0.25f);
    float upward_pose = fmaxf(0.0f, p_off / 0.40f) * 0.55f + fmaxf(0.0f, h_off / 0.40f) * 0.45f;
    float custom_close = fminf(1.35f, close_dist + close_fov * 0.65f + upward_pose * 0.55f);
    if (custom_close <= 0.01f) return false;

    float low_angle = cam_smoothstep(-0.34f, 0.22f, fwd_y);
    float angle_w = fminf(1.0f, 0.12f * close_dist + 0.88f * low_angle);
    float blend = fminf(1.0f, custom_close) * angle_w;
    if (blend <= 0.01f) return false;

    // Project Link's upper head world position into isotropic UI layout units (720p vertical reference).
    float px = lp[0], py = lp[1] + 1.66f, pz = lp[2];
    float vx = vm[0] * px + vm[1] * py + vm[2] * pz + vm[3];
    float vy = vm[4] * px + vm[5] * py + vm[6] * pz + vm[7];
    float vz = vm[8] * px + vm[9] * py + vm[10] * pz + vm[11];
    float depth = -vz;
    if (!(depth > 0.30f && depth < 25.0f)) return false;

    float inv_tan_d = 360.0f / (depth * tan_half);
    float head_lx = vx * inv_tan_d;
    float head_ly = vy * inv_tan_d;
    if (!isfinite(head_lx) || !isfinite(head_ly)) return false;

    float head_rad = 0.44f * inv_tan_d;
    if (head_rad < 32.0f) head_rad = 32.0f;
    if (head_rad > 155.0f) head_rad = 155.0f;
    float safe_r = head_rad + 44.0f;

    float dlx = gauge_lx - head_lx;
    float dly = gauge_ly - head_ly;
    float ell_dist = hypotf(dlx, dly * 0.90f);
    if (ell_dist >= safe_r * 1.25f) return false;

    // Smooth non-jittering clearance toward top-right (or top-left for left-shoulder OTS / far-left gauge).
    float pref_dir = (sh_off < -0.15f) ? -1.0f : 1.0f;
    float ux = dlx * 0.045f + pref_dir * 0.72f;
    float uy = fmaxf(0.55f, (dly > 0.0f ? dly * 0.035f : 0.0f) + 0.85f);
    float ulen = hypotf(ux, uy);
    if (!(ulen > 1e-4f)) return false;
    ux /= ulen;
    uy /= ulen;

    float prox = cam_smoothstep(safe_r * 1.25f, safe_r * 0.25f, ell_dist);
    float push = fmaxf(0.0f, safe_r - ell_dist * 0.70f) * prox * blend;
    if (push > 160.0f) push = 160.0f;
    if (push <= 0.25f) return false;

    float dx_out = ux * push;
    float dy_out = uy * push;
    float half_w_safe = 540.0f * fmaxf(0.75f, proj_asp / (16.0f / 9.0f));
    if (gauge_lx + dx_out > half_w_safe) dx_out = fmaxf(0.0f, half_w_safe - gauge_lx);
    if (gauge_lx + dx_out < -half_w_safe) dx_out = fminf(0.0f, -half_w_safe - gauge_lx);
    if (gauge_ly + dy_out > 290.0f) dy_out = fmaxf(0.0f, 290.0f - gauge_ly);

    *out_dx = dx_out;
    *out_dy = dy_out;
    return true;
}
static _Atomic float g_map3d_zoom = 1.0f;
void widescreen_set_map3d_zoom(float z) {
    if (!isfinite(z) || z < 0.70f) z = 0.70f;
    if (z > 1.65f) z = 1.65f;
    atomic_store_explicit(&g_map3d_zoom, z, memory_order_release);
}
float widescreen_get_map3d_zoom(void) {
    return atomic_load_explicit(&g_map3d_zoom, memory_order_acquire);
}
static _Atomic int g_map_sensor_state = 0;
void widescreen_set_map_sensor_state(int st) {
    atomic_store_explicit(&g_map_sensor_state, st, memory_order_release);
}
int widescreen_get_map_sensor_state(void) {
    return atomic_load_explicit(&g_map_sensor_state, memory_order_acquire);
}
static uint64_t vert_tick;
static int vert_count;
static _Atomic bool vert_used;
#define PERSP_VTABLES 4
static _Atomic uintptr_t g_persp_vtables[PERSP_VTABLES];
static uint64_t log_seen[256];
static int log_nseen, log_vert_n, log_wide_n;

static _Atomic uint64_t minimap_frame, talk_frame, band_frame, fade_load_frame, scope_frame, map_frame, menu_last, title_sub_frame, pause_inv_frame;

RT_ON_RESET(widescreen_reset) {
    atomic_store_explicit(&g_wide, 1.0f, memory_order_relaxed);
    atomic_store_explicit(&g_boot_aspect, -1, memory_order_release);
    atomic_store_explicit(&g_hooked, false, memory_order_release);
    atomic_store_explicit(&g_widened, false, memory_order_release);
    for (int i = 0; i < PERSP_VTABLES; i++) atomic_store_explicit(&g_persp_vtables[i], 0, memory_order_release);
    atomic_store_explicit(&minimap_frame, 0, memory_order_release);
    atomic_store_explicit(&talk_frame, 0, memory_order_release);
    atomic_store_explicit(&band_frame, 0, memory_order_release);
    atomic_store_explicit(&fade_load_frame, 0, memory_order_release);
    atomic_store_explicit(&scope_frame, 0, memory_order_release);
    atomic_store_explicit(&map_frame, 0, memory_order_release);
    atomic_store_explicit(&menu_last, 0, memory_order_release);
    atomic_store_explicit(&title_sub_frame, 0, memory_order_release);
    atomic_store_explicit(&pause_inv_frame, 0, memory_order_release);
    pthread_mutex_lock(&vert_mu);
    memset(seen_vert, 0, sizeof seen_vert);
    for (int i = 0; i < VERT_SLOTS; i++) {
        seen_vert_zoom[i] = 1.0f;
        seen_vert_fov[i] = 1.0f;
    }
    vert_tick = 0;
    vert_count = 0;
    memset(log_seen, 0, sizeof log_seen);
    log_nseen = log_vert_n = log_wide_n = 0;
    atomic_store_explicit(&vert_used, false, memory_order_release);
    pthread_mutex_unlock(&vert_mu);
    pthread_mutex_lock(&g_cam_state_mu);
    camera_state_reset_locked();
    pthread_mutex_unlock(&g_cam_state_mu);
}

static bool trig_scaled_match(const VertProj *e, const float *p) {
    return fabsf(p[3] - e->scaled_sin) < 1e-4f && fabsf(p[4] - e->scaled_cos) < 1e-4f &&
           fabsf(p[5] - e->scaled_tan) < 1e-4f;
}

static void persp_vtable_record(uintptr_t vt) {
    if (!vt) return;
    for (int i = 0; i < PERSP_VTABLES; i++) {
        uintptr_t cur = atomic_load_explicit(&g_persp_vtables[i], memory_order_acquire);
        if (cur == vt) return;
        if (cur == 0) {
            if (atomic_compare_exchange_strong_explicit(&g_persp_vtables[i], &cur, vt,
                                                        memory_order_acq_rel, memory_order_acquire) ||
                cur == vt)
                return;
        }
    }
}

static bool persp_vtable_match(uintptr_t vt_obj) {
    if (!vt_obj) return false;
    for (int i = 0; i < PERSP_VTABLES; i++) {
        uintptr_t cur = atomic_load_explicit(&g_persp_vtables[i], memory_order_acquire);
        if (cur == vt_obj) return true;
        if (cur == 0) break;
    }
    return false;
}

void rt_persp_update(uint64_t proj) {
    atomic_store_explicit(&g_hooked, true, memory_order_release);
    extern void rt_coop_persp(uint64_t proj);  // (coop_looks.inc: the world projection, for names over heads)
    rt_coop_persp(proj);
    if (!proj) return;
    uintptr_t vt = 0;
    memcpy(&vt, (const void *)(uintptr_t)proj, sizeof vt);
    persp_vtable_record(vt);
    extern bool framepace_screen_active_190(int);
    bool map3d_open = g_game_version >= 190 && framepace_screen_active_190(34) && framepace_screen_active_190(44);
    bool ws_ok = widescreen_allowed();
    float shape = ws_ok ? load_shape() : 1.0f;
    float map3d_max = (shape > 1.05f) ? 1.45f : 1.65f;
    float map3d_z = map3d_open ? atomic_load_explicit(&g_map3d_zoom, memory_order_acquire) : 1.0f;
    if (!isfinite(map3d_z) || map3d_z < 0.70f) map3d_z = 0.70f;
    if (map3d_z > map3d_max) map3d_z = map3d_max;
    bool map3d_zooming = fabsf(map3d_z - 1.0f) > 0.002f;
    float *p = (float *)(uintptr_t)(proj + 0x98);  // near, far, fovy, sin, cos, tan, aspect (+0xB0)
    bool do_vert = ws_ok && shape_vert_plus(shape);
    bool reshaped = ws_ok && shape_reshaped(shape);
    bool want_cam_state = camera_any_fov_feature_enabled() || camera_any_pose_feature_enabled();
    bool is_169_proj = is_16_9(p[6]) || (reshaped && (is_16_9(p[6] / shape) || fabsf(p[6] - 16.0f / 9.0f * shape) < 0.002f));
    float fov_user = want_cam_state ? camera_effective_fov_mul(p[2], is_169_proj, p[1], map3d_open, true) : 1.0f;
    bool fov_active = fabsf(fov_user - 1.0f) > 0.002f;

    if (!do_vert && !map3d_zooming && !fov_active && atomic_load_explicit(&vert_used, memory_order_acquire)) {
        pthread_mutex_lock(&vert_mu);
        for (int i = 0; i < VERT_SLOTS; i++) {
            if (seen_vert[i].proj == proj) {
                bool trig_match = trig_scaled_match(&seen_vert[i], p);
                bool nf_match = seen_vert[i].near_z == p[0] && seen_vert[i].far_z == p[1];
                if (trig_match) {
                    float orig = (isfinite(p[2]) && p[2] > 0.01f && p[2] < 3.0f) ? p[2] : seen_vert[i].orig_fovy;
                    float half = orig * 0.5f;
                    p[3] = sinf(half);
                    p[4] = cosf(half);
                    p[5] = tanf(half);
                }
                if ((nf_match || trig_match) && fabsf(p[6] - seen_vert[i].scaled_aspect) < 0.002f &&
                    fabsf(seen_vert[i].scaled_aspect - 16.0f / 9.0f) > 0.002f)
                    p[6] = 16.0f / 9.0f;
                seen_vert[i].proj = 0;
                seen_vert_zoom[i] = 1.0f;
                seen_vert_fov[i] = 1.0f;
                if (vert_count > 0) vert_count--;
                if (vert_count == 0) atomic_store_explicit(&vert_used, false, memory_order_release);
                break;
            }
        }
        pthread_mutex_unlock(&vert_mu);
    }
    if (!reshaped && !map3d_zooming && !fov_active) return;
    if (ENV("LARECOMP_LOG_ASPECT")) {  // (each projection rebuilt, once: near, far, fovy, aspect)
        bool log_new = false;
        float nz = 0, fz = 0, deg = 0, asp = 0;
        pthread_mutex_lock(&vert_mu);
        bool found = false;
        for (int i = 0; i < log_nseen && !found; i++) found = log_seen[i] == proj;
        if (!found && log_nseen < 256) {
            log_seen[log_nseen++] = proj;
            log_new = true;
            nz = p[0], fz = p[1], deg = p[2] * 57.29578f, asp = p[6];
        }
        pthread_mutex_unlock(&vert_mu);
        if (log_new) {
            extern uint64_t renderer_present_count(void);
            LOG("[widescreen] frame %llu: projection %llx near %.2f far %.0f fovy %.1f deg aspect %.4f\n",
                (unsigned long long)renderer_present_count(), (unsigned long long)proj, nz, fz, deg, asp);
        }
    }
    if (do_vert || map3d_zooming || fov_active) {
        bool is169 = is_16_9(p[6]);
        float want_aspect = (reshaped && is169) ? (16.0f / 9.0f * shape) : p[6];
        pthread_mutex_lock(&vert_mu);
        int idx = -1;
        for (int i = 0; i < VERT_SLOTS; i++) {
            if (seen_vert[i].proj == proj) { idx = i; break; }
        }
        bool tracked_wide = (idx >= 0) && reshaped &&
                            (fabsf(p[6] - 16.0f / 9.0f * shape) < 0.002f ||
                             fabsf(p[6] - seen_vert[idx].scaled_aspect) < 0.002f) &&
                            (is169 || fabsf(seen_vert[idx].scaled_aspect - 16.0f / 9.0f * shape) < 0.002f);
        if (tracked_wide) want_aspect = 16.0f / 9.0f * shape;
        bool uw_already_wide = (idx < 0) && reshaped && is_16_9(p[6] / shape);
        bool is_target_169 = is169 || tracked_wide || uw_already_wide;
        bool is_world_proj = p[1] > 1000.0f;
        float fov_mul = (fov_active && is_target_169 && is_world_proj) ? fov_user : 1.0f;
        float orig_fovy = p[2];
        bool apply = false;
        float snap_tan = 0.0f, snap_asp = 0.0f;
        bool snap_proj = false;
        if (map3d_zooming) {
            bool same_zoom = (idx >= 0) && fabsf(seen_vert_zoom[idx] - map3d_z) < 0.001f;
            bool same_fov = (idx >= 0) && fabsf(seen_vert_fov[idx] - 1.0f) < 0.001f;
            bool trig_ok = (idx >= 0) && same_zoom && same_fov && trig_scaled_match(&seen_vert[idx], p) &&
                           fabsf(p[2] - seen_vert[idx].orig_fovy) <= 1e-4f &&
                           fabsf(p[6] - want_aspect) < 0.002f;
            apply = !trig_ok;
        } else if (is169 || uw_already_wide) {
            apply = true;
        } else if (idx >= 0) {
            bool same_zoom = fabsf(seen_vert_zoom[idx] - 1.0f) < 0.001f;
            bool same_fov = fabsf(seen_vert_fov[idx] - fov_mul) < 0.001f;
            if (fabsf(p[6] - want_aspect) < 0.002f) {
                bool same_nf = seen_vert[idx].near_z == p[0] && seen_vert[idx].far_z == p[1];
                bool trig_ok = same_zoom && same_fov && trig_scaled_match(&seen_vert[idx], p) &&
                               fabsf(p[2] - seen_vert[idx].orig_fovy) <= 1e-4f;
                if (trig_ok && same_nf) {
                    seen_vert[idx].last_use = ++vert_tick;
                    if (is_target_169 && is_world_proj && !map3d_open && orig_fovy > 0.30f && orig_fovy < 1.65f) {
                        snap_tan = p[5];
                        snap_asp = p[6];
                        snap_proj = true;
                    }
                } else if (trig_scaled_match(&seen_vert[idx], p) || same_nf) {
                    apply = true;
                } else {
                    seen_vert[idx].proj = 0;
                    seen_vert_zoom[idx] = 1.0f;
                    seen_vert_fov[idx] = 1.0f;
                    if (vert_count > 0) vert_count--;
                    if (vert_count == 0) atomic_store_explicit(&vert_used, false, memory_order_release);
                }
            } else if (fabsf(p[6] - seen_vert[idx].scaled_aspect) < 0.002f) {
                apply = true;
            } else {
                seen_vert[idx].proj = 0;
                seen_vert_zoom[idx] = 1.0f;
                seen_vert_fov[idx] = 1.0f;
                if (vert_count > 0) vert_count--;
                if (vert_count == 0) atomic_store_explicit(&vert_used, false, memory_order_release);
            }
        }
        if (!apply || !isfinite(orig_fovy) || orig_fovy <= 0.01f || orig_fovy >= 3.0f) {
            pthread_mutex_unlock(&vert_mu);
            if (snap_proj) {
                pthread_mutex_lock(&g_cam_state_mu);
                g_cam_state.proj_tan_half = snap_tan;
                g_cam_state.proj_aspect = snap_asp;
                g_cam_state.proj_valid = true;
                pthread_mutex_unlock(&g_cam_state_mu);
            }
            return;
        }
        float vert_div = (do_vert && is_target_169) ? shape : 1.0f;
        float tan_new = (tanf(orig_fovy * 0.5f) * fov_mul) / (vert_div * map3d_z);
        float half_new = atanf(tan_new);
        float half_max = (fov_mul > 1.0f) ? CAMERA_FOV_MAX_HALF : 1.49f;
        if (half_new > half_max) {
            half_new = half_max;
            tan_new = tanf(half_new);
        }
        float sin_new = sinf(half_new);
        float cos_new = cosf(half_new);
        float fovy_new = 2.0f * half_new;
        float nz = p[0], fz = p[1];
        // Leave stored fovy/mAngle (p[2]) untouched so game zoom/paraglider/cutscene blends reading fovy cannot creep.
        p[3] = sin_new;
        p[4] = cos_new;
        p[5] = tan_new;
        p[6] = want_aspect;
        if (is_target_169 && is_world_proj && !map3d_open && orig_fovy > 0.30f && orig_fovy < 1.65f) {
            snap_tan = tan_new;
            snap_asp = want_aspect;
            snap_proj = true;
        }
        if (reshaped && is_target_169) atomic_store_explicit(&g_widened, true, memory_order_release);
        if (idx < 0) {
            int free_idx = -1, lru_idx = 0;
            uint64_t lru_tick = UINT64_MAX;
            for (int i = 0; i < VERT_SLOTS; i++) {
                if (!seen_vert[i].proj) { free_idx = i; break; }
                if (seen_vert[i].last_use < lru_tick) lru_tick = seen_vert[i].last_use, lru_idx = i;
            }
            if (free_idx >= 0) { idx = free_idx; vert_count++; }
            else idx = lru_idx;
        }
        seen_vert[idx] = (VertProj){proj, ++vert_tick, nz, fz, orig_fovy, sin_new, cos_new, tan_new, want_aspect};
        seen_vert_zoom[idx] = map3d_z;
        seen_vert_fov[idx] = fov_mul;
        atomic_store_explicit(&vert_used, true, memory_order_release);
        bool do_log = ENV("LARECOMP_LOG_ASPECT") && log_vert_n < 20 && (++log_vert_n, true);
        pthread_mutex_unlock(&vert_mu);
        if (snap_proj) {
            pthread_mutex_lock(&g_cam_state_mu);
            g_cam_state.proj_tan_half = snap_tan;
            g_cam_state.proj_aspect = snap_asp;
            g_cam_state.proj_valid = true;
            pthread_mutex_unlock(&g_cam_state_mu);
        }
        if (do_log)
            LOG("[widescreen] projection %llx: aspect %.4f fovy %.1f -> %.1f deg (mAngle preserved)\n",
                (unsigned long long)proj, want_aspect, orig_fovy * 57.29578f, fovy_new * 57.29578f);
        return;
    }
    if (!is_16_9(p[6])) return;
    float want = 16.0f / 9.0f * shape;
    p[6] = want;
    atomic_store_explicit(&g_widened, true, memory_order_release);
    if (p[1] > 1000.0f && !map3d_open && p[2] > 0.30f && p[2] < 1.65f && p[5] > 0.05f) {
        pthread_mutex_lock(&g_cam_state_mu);
        g_cam_state.proj_tan_half = p[5];
        g_cam_state.proj_aspect = want;
        g_cam_state.proj_valid = true;
        pthread_mutex_unlock(&g_cam_state_mu);
    }
    if (ENV("LARECOMP_LOG_ASPECT")) {
        pthread_mutex_lock(&vert_mu);
        bool do_log = log_wide_n < 20 && (++log_wide_n, true);
        pthread_mutex_unlock(&vert_mu);
        if (do_log) LOG("[widescreen] projection %llx: aspect %.4f\n", (unsigned long long)proj, want);
    }
}

// sead::PerspectiveProjection::getAspect (1.8.2: 0x7000da13d8, tools/patches.py): the reshaped aspect for a 16:9 one,
// also between the game setting 16:9 again and the next rebuild (rt_persp_update), so what asks the projection for its
// aspect agrees with its matrix. The float's bits.
uint32_t rt_persp_aspect(uint64_t proj) {
    if (!proj) return 0;
    float a = *(const float *)(uintptr_t)(proj + 0xB0);
    float shape = load_shape();
    if (widescreen_allowed()) {
        float want = shape_reshaped(shape) ? 16.0f / 9.0f * shape : 16.0f / 9.0f;
        if (is_16_9(a)) {
            if (shape_reshaped(shape)) a = want;
        } else if (fabsf(a - want) >= 0.002f && atomic_load_explicit(&vert_used, memory_order_acquire)) {
            pthread_mutex_lock(&vert_mu);
            for (int i = 0; i < VERT_SLOTS; i++) {
                if (seen_vert[i].proj == proj && fabsf(a - seen_vert[i].scaled_aspect) < 0.002f) {
                    a = want;
                    break;
                }
            }
            pthread_mutex_unlock(&vert_mu);
        }
    }
    uint32_t u;
    memcpy(&u, &a, 4);
    return u;
}

// Effective vertical FOV (radians) matching the reshaped projection matrix (mFovyTan at +0xAC), while leaving
// stored mAngle (+0xA0) untouched so camera blends reading getFovy() cannot creep. Called after the virtual
// getFovy() call in the view-frustum builder (1.8.2: 0x7000e7d0b4, 1.9.0: 0x7000f90da4); non-PerspectiveProjection
// subclasses keep orig_s0.
uint32_t rt_persp_fovy(uint64_t proj, uint32_t orig_s0) {
    float shape = load_shape();
    bool ws_ok = widescreen_allowed();
    bool do_vert = ws_ok && shape_vert_plus(shape);
    if (!proj) return orig_s0;
    uintptr_t vt_obj = 0;
    memcpy(&vt_obj, (const void *)(uintptr_t)proj, sizeof vt_obj);
    if (!persp_vtable_match(vt_obj)) return orig_s0;
    float fovy = 0.0f;
    memcpy(&fovy, &orig_s0, 4);
    if (!isfinite(fovy) || fovy <= 0.01f || fovy >= 3.0f) return orig_s0;
    const float *p = (const float *)(uintptr_t)(proj + 0x98);  // near, far, fovy, sin, cos, tan, aspect
    extern bool framepace_screen_active_190(int);
    bool map3d_open = g_game_version >= 190 && framepace_screen_active_190(34) && framepace_screen_active_190(44);
    bool is_world_proj = isfinite(p[1]) && p[1] > 1000.0f;
    bool is_169_proj = is_16_9(p[6]) || (ws_ok && shape_reshaped(shape) && is_16_9(p[6] / shape));
    float fov_user = (camera_any_fov_feature_enabled() && is_world_proj && is_169_proj)
                         ? camera_effective_fov_mul(fovy, true, p[1], map3d_open, false)
                         : 1.0f;
    bool fov_active = fabsf(fov_user - 1.0f) > 0.002f;
    if (!fov_active) {
        if (!widescreen_allowed() || !shape_vert_plus(shape)) return orig_s0;
    }
    float eff_shape = ws_ok ? shape : 1.0f;
    float vert_div = do_vert ? eff_shape : 1.0f;
    if (is_16_9(p[6])) {
        float half = atanf((tanf(fovy * 0.5f) * fov_user) / vert_div);
        float half_max = (fov_user > 1.0f) ? CAMERA_FOV_MAX_HALF : 1.49f;
        if (half > half_max) half = half_max;
        fovy = 2.0f * half;
    } else if (ws_ok && shape_reshaped(eff_shape) && is_16_9(p[6] / eff_shape) &&
               isfinite(p[5]) && p[5] > 0.0f && fabsf(p[5] - tanf(fovy * 0.5f)) > 1e-4f) {
        float half = atanf(p[5]);
        if (fov_user > 1.0f && half > CAMERA_FOV_MAX_HALF) half = CAMERA_FOV_MAX_HALF;
        float eff = 2.0f * half;
        if (isfinite(eff) && eff > 0.01f && eff < 3.0f) fovy = eff;
    }
    uint32_t u;
    memcpy(&u, &fovy, 4);
    return u;
}

// The game's cameras are reshaped (the 1.8.2 hooks above): its HUD, drawn through one, lands in the centred 16:9 part
// of a wide final image (or fitted to width in a narrow landscape one).
static bool ui_centred_wide(float wide) {
    return widescreen_allowed() && isfinite(wide) && wide != 1.0f &&
           atomic_load_explicit(&g_widened, memory_order_acquire);
}
bool widescreen_ui_centred(void) { return ui_centred_wide(load_wide()); }

// The HUD out to the screen's edges: how far a pane of the game's 1280x720 layouts moves, from its centre x in
// layout units (-640..640). The widened layout camera draws the layout in the middle 16:9 part; panes nearer its sides
// than its middle (the hearts, the location name, the minimap and its gauges) move out by that part's distance to the
// screen edge, the middle ones (dialogs, prompts) stay, a blend in between. Only in the world, not in its menus
// (pause, map), whose panes make up grids across the middle. Panes placed over things in the world (an enemy's health
// bar) move the same way.
// A menu open, or until 30 frames after: turning from one of its pages to another the game says it isn't for some
// frames - the hearts and rupees moved out to the screen's edges and the pages past its sides showed (2026-10-28;
// 8 frames weren't enough)
bool widescreen_in_menu(void) {
    extern uint64_t renderer_present_count(void);
    extern uint64_t vk_scene_frame(void);
    extern bool framepace_paused(void);
    uint64_t now = renderer_present_count();
    extern bool framepace_menu_screens_only(void);
    uint64_t sf = vk_scene_frame();
    if (g_game_version >= 190 && !framepace_on_title()) {
        extern bool framepace_screen_active_190(int);
        bool full_menu = framepace_screen_active_190(44) || framepace_screen_active_190(46) ||
                         framepace_screen_active_190(47) || framepace_screen_active_190(52) ||
                         framepace_screen_active_190(56) || framepace_screen_active_190(57) ||
                         framepace_screen_active_190(31) || framepace_screen_active_190(32) ||
                         framepace_screen_active_190(33) || framepace_screen_active_190(19) ||
                         framepace_screen_active_190(20) || framepace_screen_active_190(21) ||
                         framepace_screen_active_190(23);
        if (!full_menu && framepace_screen_active_190(37) &&
            (framepace_screen_active_190(42) || framepace_screen_active_190(34)))
            return false;
    }
    bool live_scene = !framepace_paused() && !framepace_on_title() && sf + 1 >= now;
    if (live_scene && !ENV("LARECOMP_MENU_WAIT_FULL")) return false;
    bool popup = framepace_menu_screens_only() && !framepace_on_title() && sf + 1 >= now && !ENV("LARECOMP_MENU_POPUP_IS_MENU");
    if ((framepace_in_menu() && !popup) || framepace_paused()) atomic_store_explicit(&menu_last, now + 1, memory_order_release);
    if (ENV("LARECOMP_LOG_MENU")) {  // (a test: per frame, the game's menu flag and whether the world was drawn)
        static _Atomic uint64_t logged;
        uint64_t prev = atomic_load_explicit(&logged, memory_order_relaxed);
        if (now != prev && atomic_compare_exchange_strong_explicit(&logged, &prev, now, memory_order_relaxed,
                                                                   memory_order_relaxed))
            LOG("[widescreen] frame %llu: menu %d, world drawn at %llu\n", (unsigned long long)now, framepace_in_menu(),
                (unsigned long long)sf);
    }
    uint64_t last = atomic_load_explicit(&menu_last, memory_order_acquire);
    if (!last || now >= last + 15) return false;
    if (!framepace_paused() && (!framepace_in_menu() || popup) && !ENV("LARECOMP_MENU_WAIT_FULL"))
        return false;
    return true;
}

// Playing in the world: not the title or a loading screen, no menu of the game's up (pause, map) - the touch controls'
// icon layout (ui/touch_controls.mm); the classic one stays in the menus
bool widescreen_world_play(void) { return in_world() && !widescreen_in_menu(); }

// The minimap's disc (vulkan/exec.c: its pane's shader) was drawn this frame or in the last few: the minimap is on screen.
// A talk's answers sit where it would be (x 450, y -133 to -237) while it's hidden; moved up with it, they split (#200).
void widescreen_minimap_seen(void) {
    extern uint64_t renderer_present_count(void);
    atomic_store_explicit(&minimap_frame, renderer_present_count(), memory_order_release);
}

// A talk's box (vulkan/exec.c: its pane, about 0, -235) was drawn this frame or in the last few: its rounded ends
// (x +-284) and the speaker's name stay with it instead of moving out to the screen's edges (widescreen_hud_shift; #200)
void widescreen_talk_seen(void) {
    extern uint64_t renderer_present_count(void);
    atomic_store_explicit(&talk_frame, renderer_present_count(), memory_order_release);
}

// The minimap group up at the top right while the on-screen controls are up (ui/touch_controls.mm touch_hud_top: their
// buttons sat over it) and the player is in the world with the minimap on screen: a pane of the game's 1280x720 layouts in
// its lower right (x > 290, y -140 to -315: the minimap, the time, temperature and noise meters, the Sheikah Sensor;
// 2026-11-02, LARECOMP_LOG_PANES) goes up this many layout units (y up); 0 elsewhere. vulkan/exec.c moves those panes,
// their texts and scissors. Not lower: the scope's and the camera's frames have pieces along the screen's bottom edge
// (y about -345), which went up with the minimap - a bar across the scope's view (#230, #226), the camera frame's corner
// cut in half (#220). Right after a menu (the pause, the inventory) too: widescreen_world_play waits 30 frames, and the
// minimap showed down in its usual place for a second, then jumped up (#229, #220); its own disc tells it's back.
float widescreen_hud_top(float x, float y) {
    extern bool touch_hud_top(void);
    extern uint64_t renderer_present_count(void);
    extern uint64_t vk_scene_frame(void);
    extern bool framepace_paused(void);
    extern bool framepace_hud_active_190(void), framepace_fade_active_190(void), framepace_screen_active_190(int), framepace_screen_visible_190(int);
    extern bool widescreen_is_scope_active(void), widescreen_is_title_active(void), widescreen_is_modal_eui_active(void);
    if (x < 290.0f || y > -140.0f || y < -316.0f || !touch_hud_top()) return 0;
    if (g_game_version < 182) return 0;
    uint64_t now = renderer_present_count();
    uint64_t mf = atomic_load_explicit(&minimap_frame, memory_order_acquire);
    int why = 0;
    if (g_game_version >= 190) {
        // Use live engine screen state so Overworld, Divine Beast, and Hyrule Castle minimaps stay locked
        // to top-right with zero 1-frame snap-back when closing the Map or Pause Menu.
        extern bool framepace_in_event(void);
        extern bool framepace_is_movie_state(void);
        bool covering = framepace_is_movie_state() ||
                        (framepace_screen_active_190(4) && !framepace_screen_visible_190(42)) || framepace_screen_active_190(11) ||
                        framepace_screen_active_190(17) || framepace_screen_active_190(18) ||
                        framepace_screen_active_190(19) || framepace_screen_active_190(20) ||
                        framepace_screen_active_190(21) || framepace_screen_active_190(23) ||
                        framepace_screen_active_190(44) || framepace_screen_active_190(46) ||
                        framepace_screen_active_190(47) || framepace_screen_active_190(51) ||
                        framepace_screen_active_190(52) || framepace_screen_active_190(56) ||
                        framepace_screen_active_190(57) || framepace_screen_active_190(62) ||
                        (framepace_paused() && framepace_screen_active_190(68)) || framepace_screen_active_190(69) ||
                        framepace_screen_active_190(74) || framepace_screen_active_190(75) ||
                        framepace_screen_active_190(76) || framepace_screen_active_190(86) ||
                        framepace_screen_active_190(89) ||
                        framepace_fade_active_190() ||
                        widescreen_is_title_active() || widescreen_is_modal_eui_active();
        bool hud_on = framepace_hud_active_190() || framepace_screen_active_190(34) || framepace_screen_active_190(45);
        why = !in_world() ? 1 : covering ? 2 : !hud_on ? 3 : 0;
    } else {
        bool menu_covering = framepace_paused() && (frame_recent(now, atomic_load_explicit(&map_frame, memory_order_acquire), 3) ||
                                                    (int64_t)now - (int64_t)vk_scene_frame() > 2);
        why = !in_world() ? 1 : menu_covering ? 2 : !frame_recent(now, mf, 5) ? 3 : 0;
    }
    if (ENV("LARECOMP_LOG_HUDTOP")) {  // (a test: each change of the group's place, and why)
        static int last = -1;
        if (why != last) {
            static const char *const name[] = {"up", "down: not in the world", "down: a menu", "down: no minimap disc"};
            LOG("[widescreen] frame %llu: minimap group %s (pane %.0f, %.0f; disc last at frame %llu)\n",
                (unsigned long long)now, name[why], x, y, (unsigned long long)mf);
            last = why;
        }
    }
    if (why) return 0;
    if (g_game_version >= 190 && !framepace_screen_active_190(44) && framepace_screen_active_190(34)) {
        // Hyrule Castle 3D hologram (pane xy=(410,-218) + its sub-scissor): keep 55 units lower so top spires never clip
        if (x >= 370.0f && x <= 455.0f && y >= -260.0f && y <= -175.0f) return 435.0f;
        // Companion UI (clock, weather, temp, sound, sensor at x=502..602): align cleanly beside Castle
        if (x >= 460.0f) return 480.0f;
    }
    return 490.0f;
}

float widescreen_hud_top_dx(float x, float y) {
    extern bool framepace_paused(void), framepace_screen_active_190(int);
    if (g_game_version < 190 || framepace_screen_active_190(44) || !framepace_screen_active_190(34)) return 0;
    if (widescreen_hud_top(x, y) == 0) return 0;
    // Nudge Castle 3D hologram right into the corner, and shift Companion UI left of it (matching Overworld layout)
    if (x >= 370.0f && x <= 455.0f && y >= -260.0f && y <= -175.0f) return 70.0f;
    if (x >= 460.0f) return -250.0f;
    return 0;
}

// A pane as wide as the screen (vulkan/exec.c full_width_pane: a loading screen's band and its black, the Game Over's
// black) was drawn this frame or in the last few: a screen of its own is up, nothing moves out. As a load ends the world
// is drawn again under the loading screen (in_world): its title and tip went out to the left edge, cut, and "Next tip"
// off the right one, for its last second (#195).
void widescreen_band_seen(void) {
    extern uint64_t renderer_present_count(void);
    atomic_store_explicit(&band_frame, renderer_present_count(), memory_order_release);
}

void widescreen_loading_or_fade_seen(void) {
    extern uint64_t renderer_present_count(void);
    atomic_store_explicit(&fade_load_frame, renderer_present_count(), memory_order_release);
}

bool widescreen_is_modal_eui_active(void);
bool widescreen_is_closable_menu_active(void);
bool widescreen_hud_suppressed(void) {
    extern uint64_t vk_scene_frame(void);
    extern uint64_t renderer_present_count(void);
    extern bool framepace_paused(void), framepace_hud_active_190(void), framepace_fade_active_190(void);
    extern bool widescreen_is_title_active(void);
    extern bool widescreen_is_map_active(void);
    extern bool widescreen_is_pause_menu_active(void);
    extern bool widescreen_is_scope_active(void);
    if (g_game_version == 0) return true;
    if (g_game_version >= 190) {
        if (framepace_fade_active_190() && !widescreen_is_title_active()) return true;
        if (framepace_hud_active_190() || widescreen_is_scope_active() || widescreen_is_modal_eui_active()) return false;
        uint64_t scene = vk_scene_frame();
        if (!scene && !framepace_on_title()) return true;
        if (!in_world() && !widescreen_is_title_active() && !widescreen_is_map_active() && !widescreen_is_pause_menu_active())
            return true;
        return false;
    }
    uint64_t now = renderer_present_count();
    uint64_t scene = vk_scene_frame();
    if (!scene && !framepace_on_title()) return true;
    uint64_t fl = atomic_load_explicit(&fade_load_frame, memory_order_acquire);
    if (!framepace_paused() && frame_recent(now, fl, 4)) return true;
    if (!in_world() && !widescreen_is_title_active() && !widescreen_is_map_active() && !widescreen_is_pause_menu_active())
        return true;
    return false;
}

// Vertical edge anchor for narrow landscape screens (g < 1): fitted 16:9 UI edge groups sit 360*(1/g - 1) layout
// units inside the top/bottom edges; push perimeter world HUD groups out while keeping menus, dialogs, talks,
// loading bands, and scope intact.
bool widescreen_talk(void);
static float hud_anchor_wide(float x, float y, float row, float wide) {
    extern uint64_t renderer_present_count(void);
    if (g_game_version < 182) return 0;  // (1.6.0: no menu detection, the HUD stays where the layout camera puts it)
    extern uint64_t vk_scene_frame(void);
    extern bool framepace_paused(void);
    if (!isfinite(wide) || wide < NARROW_MIN || wide >= 0.999f || !ui_centred_wide(wide) || !in_world()) return 0;
    uint64_t now = renderer_present_count();
    if (g_game_version >= 190) {
        extern bool framepace_screen_active_190(int);
        extern bool framepace_is_movie_state(void);
        bool cam4 = framepace_screen_active_190(4);
        bool scope_now = frame_recent(now, atomic_load_explicit(&scope_frame, memory_order_acquire), 3);
        if (cam4 || scope_now) {
            if (framepace_is_movie_state() || framepace_screen_active_190(11) ||
                framepace_screen_active_190(44) || framepace_screen_active_190(46) ||
                framepace_screen_active_190(47) || framepace_screen_active_190(74)) return 0;
            float e = 360.0f * (1.0f / wide - 1.0f);
            if (y < -370.0f || y > 370.0f) return 0;
            // Scope/Camera perimeter bezel & corner scrollwork only (never move center viewfinder/reticle/circle mask)
            if (y >= 260.0f || (x >= 580.0f && y >= 195.0f)) return e;
            if (y <= -260.0f) return -e;
            return 0;
        }
        {
            extern bool widescreen_is_inventory_tab(void);
            float e_top = 360.0f * (1.0f / wide - 1.0f);
            bool inv_top = framepace_screen_active_190(47) && widescreen_is_inventory_tab() && !framepace_screen_active_190(44);
            bool shop_top = framepace_screen_active_190(19) || framepace_screen_active_190(20) ||
                            framepace_screen_active_190(21) || framepace_screen_active_190(23);
            if (inv_top && y >= 260.0f && y <= 360.0f) return e_top;
            if (shop_top && x >= 340.0f && y >= 255.0f && y <= 360.0f) return e_top;
            // Universal Sheikah brown borders render directly in viewport space via custom_hud
        }
        if (framepace_is_movie_state() || framepace_screen_active_190(11) ||
            framepace_screen_active_190(44) || framepace_screen_active_190(46) ||
            framepace_screen_active_190(47) ||
            framepace_screen_active_190(51) || framepace_screen_active_190(52) ||
            framepace_screen_active_190(56) || framepace_screen_active_190(57) ||
            framepace_screen_active_190(62) ||
            framepace_screen_active_190(17) || framepace_screen_active_190(74) ||
            framepace_screen_active_190(76) || (framepace_paused() && framepace_screen_active_190(68)) ||
            framepace_screen_active_190(19) || framepace_screen_active_190(20) ||
            framepace_screen_active_190(21) || framepace_screen_active_190(23) ||
            framepace_screen_active_190(69) || framepace_screen_active_190(75) ||
            framepace_screen_active_190(86) || framepace_screen_active_190(89)) return 0;
    } else {
        bool map_covering = frame_recent(now, atomic_load_explicit(&map_frame, memory_order_acquire), 1);
        if (framepace_paused() && (map_covering || (int64_t)now - (int64_t)vk_scene_frame() > 1)) return 0;
    }
    {
        bool band_block = frame_recent(now, atomic_load_explicit(&band_frame, memory_order_acquire), 3);
        if (g_game_version >= 190) {
            extern bool framepace_fade_active_190(void), framepace_hud_active_190(void), framepace_screen_active_190(int);
            if (framepace_fade_active_190() || framepace_screen_active_190(85)) return 0;
            if (band_block && !framepace_hud_active_190() && !framepace_screen_active_190(34)) return 0;
        } else if (band_block) {
            return 0;
        }
    }
    if (widescreen_talk()) return 0;
    if (frame_recent(now, atomic_load_explicit(&scope_frame, memory_order_acquire), 3)) return 0;
    float e = 360.0f * (1.0f / wide - 1.0f);
    if (y < -360.5f || y > 360.5f || fabsf(x) >= 640.0f) return 0;
    if (x >= 290.0f && y >= -315.0f && y <= -140.0f) return widescreen_hud_top(x, y) != 0 ? e : -e;
    if (y >= 260.0f && (x < -120.0f || x > 290.0f)) return e;
    if (y >= -30.0f && x < -460.0f) return e;
    if (y < -316.5f || (y < row && x > -440.0f && x < 440.0f)) return -e;
    return 0;
}
float widescreen_hud_anchor(float x, float y) { return hud_anchor_wide(x, y, -316.5f, load_wide()); }
float widescreen_hud_anchor_text(float x, float y) { return hud_anchor_wide(x, y, -290.0f, load_wide()); }

// (row: below this y the prompts' row - a pane's centre or a text's origin, widescreen_hud_shift / _text)
bool widescreen_is_real_loading(void) {
    extern bool widescreen_is_title_active(void), widescreen_is_loading_tip_active(void);
    extern bool framepace_screen_active_190(int), framepace_screen_visible_190(int);
    if (g_game_version >= 190 && framepace_screen_visible_190(78) && !framepace_screen_active_190(56) && !framepace_screen_active_190(55) && (framepace_screen_active_190(84) || !framepace_screen_visible_190(1))) return true;
    if (widescreen_is_title_active()) return false;
    return !in_world() && widescreen_is_loading_tip_active();
}

static float hud_shift_wide(float x, float y, float row, float wide) {
    extern uint64_t renderer_present_count(void);
    if (g_game_version < 182) return 0;  // (as hud_anchor_wide)
    if (!ui_centred_wide(wide) || wide < 0.999f) return 0;
    {
        extern bool widescreen_is_title_active(void), widescreen_is_title_subscreen_active(void);
        extern bool widescreen_is_loading_tip_active(void), framepace_screen_active_190(int), framepace_screen_visible_190(int);
        float d = 640.0f * (wide - 1.0f);
        bool load_now = (g_game_version >= 190 && framepace_screen_visible_190(78) && !framepace_screen_active_190(56) && !framepace_screen_active_190(55) && (framepace_screen_active_190(84) || !framepace_screen_visible_190(1))) ||
                        (!in_world() && !widescreen_is_title_active() && widescreen_is_loading_tip_active());
        if (load_now) {
            float ax = x < 0 ? -x : x;
            if (ax >= 40.0f && ax < 639.0f) return x < 0 ? -d : d;
            return 0;
        }
        if (widescreen_is_title_active()) {
            bool sub = widescreen_is_title_subscreen_active();
            if (!sub) {
                if ((x <= -150.0f && x >= -430.0f && y >= -140.0f && y <= 80.0f) || (x <= -150.0f && y >= 150.0f)) return -d;
                if (x >= 150.0f && x <= 675.0f) return d;
            } else {
                // Keep outer Title art/logo/cliff anchored behind Save/Options without shifting [-244..+244] save slots;
                // once loading (sid=84) starts behind Fade (78), anchor bottom-left loading circle/tips to widescreen immediately!
                if (framepace_screen_active_190(84) && x <= -300.0f && x > -639.0f && y <= -150.0f) return -d;
                if (x >= 340.0f && x <= 675.0f) return d;
            }
            return 0;
        }
    }
    if (!in_world()) return 0;
    uint64_t now = renderer_present_count();
    if (g_game_version >= 190) {
        extern bool framepace_paused(void), framepace_is_movie_state(void), framepace_fade_active_190(void), framepace_hud_active_190(void), framepace_screen_active_190(int), framepace_screen_visible_190(int);
        extern bool widescreen_is_scope_active(void), widescreen_is_title_active(void), widescreen_is_modal_eui_active(void);
        bool cam4 = framepace_screen_active_190(4);
        bool scope_now = widescreen_is_scope_active();
        bool widescreen_map_open(float wide);
        bool slate_nonmap = !widescreen_map_open(wide) &&
                            (framepace_screen_active_190(44) || framepace_screen_active_190(31) ||
                             framepace_screen_active_190(32) || framepace_screen_active_190(33));
        if (slate_nonmap) return 0;
        if (cam4 || scope_now) {
            if (framepace_is_movie_state() || framepace_fade_active_190() ||
                widescreen_is_title_active() || widescreen_is_modal_eui_active() ||
                framepace_screen_active_190(11) || framepace_screen_active_190(44) ||
                framepace_screen_active_190(46) || framepace_screen_active_190(47)) return 0;
            float ax = x < 0 ? -x : x;
            // Shift outer bezel corners, side scrollwork, full 30-heart bar, and Scope Minimap (keep viewfinder/reticle/pins centered)
            bool perim = (fabsf(y) >= 260.0f && ax >= 360.0f) || ax >= 520.0f ||
                         ((cam4 || scope_now) && x <= -120.0f && y >= 220.0f) ||
                         ((scope_now || (cam4 && framepace_screen_visible_190(42))) && x >= 290.0f && ((y <= -140.0f && y >= -316.0f) || y >= 140.0f));
            if (!perim) return 0;
            float d = 640.0f * (wide - 1.0f);
            return x < 0 ? -d : d;
        }
        extern uint32_t framepace_pause_mask(void);
                static _Atomic uint64_t g_last_shortcut_fr = 0;
        static _Atomic uint64_t g_last_talk_fr = 0;
        uint32_t pmask = framepace_pause_mask();
        bool shortcut_p4 = (pmask == 4u);
        bool full_menu_now = (pmask != 0u && !shortcut_p4) ||
                             framepace_screen_active_190(44) || framepace_screen_active_190(46) ||
                             framepace_screen_active_190(47) || framepace_screen_active_190(52) ||
                             framepace_screen_active_190(55) || framepace_screen_active_190(56);
        bool talk_now = widescreen_talk() || framepace_screen_active_190(17) ||
                        framepace_screen_active_190(74) || framepace_screen_active_190(76);
                if (shortcut_p4)   atomic_store_explicit(&g_last_shortcut_fr, now, memory_order_release);
        if (talk_now)      atomic_store_explicit(&g_last_talk_fr, now, memory_order_release);

        // Async render-thread grace windows: prevent Inventory closing split, Talk-end name jump, and Quick-Switch close tear
                bool talk_or_grace       = talk_now      || frame_recent(now, atomic_load_explicit(&g_last_talk_fr, memory_order_acquire), 8);
        bool shortcut_or_grace   = shortcut_p4   || frame_recent(now, atomic_load_explicit(&g_last_shortcut_fr, memory_order_acquire), 10);
        if (full_menu_now || talk_or_grace) return 0;

        // During Weapon/Bow/Arrow/Shield Quick-Switch (pause=4 + close animation), lock the entire middle carousel
        // (y in -135..+245, any x) to dx=0 while keeping top-left Hearts (y>=245) & Minimap (y<=-135) pinned to edges.
        if (shortcut_or_grace && x > -505.0f && x < 505.0f && y > -135.0f && y < 245.0f) return 0;

        bool band_block = frame_recent(now, atomic_load_explicit(&band_frame, memory_order_acquire), 3);
        bool loc_banner = !framepace_is_movie_state() && !framepace_paused() && !shortcut_or_grace &&
                          !widescreen_is_title_active() && !widescreen_is_modal_eui_active() &&
                          !framepace_screen_active_190(19) && !framepace_screen_active_190(20) &&
                          !framepace_screen_active_190(21) && !framepace_screen_active_190(23) &&
                          (x <= -230.0f && y <= -180.0f && y >= -315.0f);
        if (loc_banner) return -640.0f * (wide - 1.0f);
        if (framepace_is_movie_state() || framepace_fade_active_190() ||
            widescreen_is_title_active() || widescreen_is_modal_eui_active() ||
            framepace_screen_active_190(11) || framepace_screen_active_190(18) ||
            framepace_screen_active_190(19) || framepace_screen_active_190(20) ||
            framepace_screen_active_190(21) || framepace_screen_active_190(23) ||
            framepace_screen_active_190(51) || framepace_screen_active_190(57) ||
            framepace_screen_active_190(62) || (framepace_paused() && framepace_screen_active_190(68)) ||
            framepace_screen_active_190(69) || framepace_screen_active_190(75) ||
            framepace_screen_active_190(85) || framepace_screen_active_190(86) ||
            framepace_screen_active_190(89) ||
            (band_block && !framepace_hud_active_190() && !framepace_screen_active_190(34)))
            return 0;
    } else {
        if (widescreen_in_menu()) return 0;
        if (frame_recent(now, atomic_load_explicit(&band_frame, memory_order_acquire), 3)) return 0;
    }
    if (widescreen_talk()) return 0;
    // Never shift mid-screen floating world callouts/speech bubbles (e.g. sid=12 "Oh no! Please!!"), whose box center
    // and left-aligned text origin straddle the 180..260 ramp and separate. Perimeter HUD (Hearts y>=240, Minimap y<=-135,
    // Champion icons x<=-510) remains edge-anchored.
    if (y > -135.0f && y < 240.0f && x > -510.0f && x < 510.0f) return 0;
    if (y < row && x > -440.0f && x < 440.0f) return 0;
    float ax = x < 0 ? -x : x, t = (ax - 180.0f) / (260.0f - 180.0f);
    if (t <= 0) return 0;
    if (t > 1) t = 1;
    t = t * t * (3 - 2 * t);
    float d = 640.0f * (wide - 1.0f) * t;
    return x < 0 ? -d : d;
}
float widescreen_hud_shift(float x, float y) { return hud_shift_wide(x, y, -316.5f, load_wide()); }       // (a pane's centre, a scissor's)
float widescreen_hud_shift_text(float x, float y) { return hud_shift_wide(x, y, -290.0f, load_wide()); }  // (a text's origin)

// Where the minimap is on a w x h screen, moved up as above (its centre at layout 515, -245; about 100 units across):
// a touch there opens the map (ui/touch_controls.mm). false: not up there now.
bool widescreen_minimap_at(float w, float h, float *x, float *y, float *r) {
    extern bool widescreen_is_scope_active(void);
    void widescreen_ui_rect(float disp_w, float disp_h, float *rx, float *ry, float *rw, float *rh);
    if (widescreen_is_scope_active() || !widescreen_world_play()) return false;
    if (widescreen_hud_top(515.0f, -245.0f) == 0) return false;
    float rx, ry, rw, rh;
    widescreen_ui_rect(w, h, &rx, &ry, &rw, &rh);
    float wide = load_wide();
    bool centred = ui_centred_wide(wide);
    extern bool framepace_screen_active_190(int);
    bool castle = g_game_version >= 190 && framepace_screen_active_190(34);
    float mx0 = castle ? 480.0f : 515.0f, my0 = castle ? 217.0f : 245.0f;
    float k = rh / 720.0f, lx = mx0 + (centred ? hud_shift_wide(515.0f, -245.0f, -316.5f, wide) : 0),
          ly = my0 + hud_anchor_wide(515.0f, -245.0f, -316.5f, wide);
    if (centred && isfinite(wide) && wide >= NARROW_MIN && wide < 0.999f)
        k *= wide;  // follow fitted width scaling on narrow screens
    *x = rx + rw * 0.5f + lx * k, *y = ry + rh * 0.5f - ly * k, *r = 105.0f * k;
    return true;
}

// A talk's box is on screen (in the world): the touch controls give way to it (ui/touch_controls.mm)
bool widescreen_talk(void) {
    if (g_game_version >= 190) {
        extern bool framepace_screen_active_190(int);
        return framepace_screen_active_190(17) ||
               framepace_screen_active_190(74) ||
               framepace_screen_active_190(76);
    }
    extern uint64_t renderer_present_count(void);
    uint64_t tf = atomic_load_explicit(&talk_frame, memory_order_acquire);
    return frame_recent(renderer_present_count(), tf, 3) && widescreen_world_play();
}

void widescreen_frame_end(uint64_t frame) { (void)frame; }

// Draws to stretch with the wide view (identified by fragment shader hash): none.
float widescreen_effect_stretch(uint64_t fs_hash) { (void)fs_hash; return 1.0f; }

void widescreen_backdrop_seen(uint64_t hash) { (void)hash; }
void widescreen_scene_ubo(const float *u, uint64_t size) { (void)u, (void)size; }

// Presented part of the image (crop: uv origin and size) and its place in the window: the whole image. On the title
// screen, in the middle 16:9 part of the window with bars (pillarboxed if wider, letterboxed if narrower): the image's
// 16:9 part. Loading screens keep 16:9 proportions via layout scaling; the scope's view uses the same 16:9 crop with bars (#262, #349).
void widescreen_scope_seen(void) {
    extern uint64_t renderer_present_count(void);
    extern bool framepace_paused(void);
    if (!ENV("LARECOMP_NO_SCOPE_BARS") && !framepace_paused() && !framepace_on_title())
        atomic_store_explicit(&scope_frame, renderer_present_count(), memory_order_release);
}

// The map terrain pane was drawn recently while a game menu is up. Share that signal between
// the terrain, markers, scissors and final presentation so they agree on the map's proportions.
void widescreen_map_seen(void) {
    extern uint64_t renderer_present_count(void);
    atomic_store_explicit(&map_frame, renderer_present_count(), memory_order_release);
}

bool widescreen_map_open(float wide) {
    extern uint64_t renderer_present_count(void);
    extern bool framepace_paused(void), framepace_map_screen_active_190(void), framepace_screen_active_190(int);
    extern int framepace_slate_tab_190(void);
    if (g_game_version >= 190 && framepace_screen_active_190(34)) return false;
    if (g_game_version >= 190) {
        bool slate_up = framepace_screen_active_190(44);
        bool map_vis = framepace_screen_active_190(42) || framepace_screen_active_190(34);
        bool other_tab = framepace_screen_active_190(31) || framepace_screen_active_190(32) || framepace_screen_active_190(33);
        if (!slate_up) return false;
        if (map_vis) {
            if (other_tab && framepace_slate_tab_190() != 1) return false;
            return framepace_paused() || framepace_slate_tab_190() == 1;
        }
        uint64_t seen = atomic_load_explicit(&map_frame, memory_order_acquire);
        return framepace_paused() && !other_tab && frame_recent(renderer_present_count(), seen, 10);
    }
    int sl = framepace_slate_tab_190();
    if (sl >= 0 && sl != 1) return false;
    uint64_t seen = atomic_load_explicit(&map_frame, memory_order_acquire);
    bool map_now = frame_recent(renderer_present_count(), seen, 3) || framepace_map_screen_active_190();
    return framepace_paused() && shape_reshaped(wide) && map_now && widescreen_in_menu();
}

bool widescreen_is_map_active(void) {
    extern uint64_t renderer_present_count(void);
    extern bool framepace_paused(void), framepace_map_screen_active_190(void);
    extern int framepace_slate_tab_190(void);
    int sl = framepace_slate_tab_190();
    if (sl >= 0 && sl != 1) return false;
    uint64_t seen = atomic_load_explicit(&map_frame, memory_order_acquire);
    if (g_game_version >= 190) {
        extern bool framepace_fade_active_190(void), framepace_screen_active_190(int sid);
        if (framepace_fade_active_190() || framepace_screen_active_190(69)) return false;
    }
    bool map_now = frame_recent(renderer_present_count(), seen, 1) || framepace_map_screen_active_190();
    return framepace_paused() && map_now && widescreen_in_menu();
}

static _Atomic uint64_t title_seen_frame;

void widescreen_title_seen(void) {
    extern uint64_t renderer_present_count(void);
    atomic_store_explicit(&title_seen_frame, renderer_present_count(), memory_order_release);
}

bool widescreen_is_title_active(void) {
    extern uint64_t renderer_present_count(void);
    extern bool framepace_paused(void);
    extern bool framepace_screen_active_190(int sid), framepace_screen_visible_190(int sid), framepace_title_has_subscreen(void);
    if (g_game_version >= 190 && framepace_screen_visible_190(78) && !framepace_screen_active_190(56) && !framepace_screen_active_190(55) && (framepace_screen_active_190(84) || !framepace_screen_visible_190(1))) return false;
    if (framepace_on_title()) return true;
    if (g_game_version >= 190 && (framepace_screen_active_190(1) || framepace_title_has_subscreen())) return true;
    if (g_game_version < 182 || framepace_paused() || in_world()) return false;
    uint64_t tf = atomic_load_explicit(&title_seen_frame, memory_order_acquire);
    return frame_recent(renderer_present_count(), tf, 6);
}

void widescreen_title_subscreen_seen(void) {
    extern uint64_t renderer_present_count(void);
    atomic_store_explicit(&title_sub_frame, renderer_present_count(), memory_order_release);
}

bool widescreen_is_title_subscreen_active(void) {
    extern uint64_t renderer_present_count(void);
    extern bool framepace_title_has_subscreen(void);
    if (!widescreen_is_title_active()) return false;
    if (framepace_title_has_subscreen()) {
        atomic_store_explicit(&title_sub_frame, renderer_present_count(), memory_order_release);
        return true;
    }
    uint64_t sf = atomic_load_explicit(&title_sub_frame, memory_order_acquire);
    return frame_recent(renderer_present_count(), sf, 12);
}

void widescreen_pause_inventory_seen(void) {
    extern uint64_t renderer_present_count(void);
    atomic_store_explicit(&pause_inv_frame, renderer_present_count(), memory_order_release);
}

bool widescreen_is_inventory_tab(void) {
    extern uint64_t renderer_present_count(void);
    extern bool framepace_paused(void);
    extern bool framepace_screen_active_190(int sid);
    extern int dt_native_get_pause_tab(void);
    if (!framepace_paused() || widescreen_is_map_active() || widescreen_is_title_active()) return false;
    if (g_game_version >= 190) return framepace_screen_active_190(46) && dt_native_get_pause_tab() == 1;
    uint64_t pf = atomic_load_explicit(&pause_inv_frame, memory_order_acquire);
    return frame_recent(renderer_present_count(), pf, 3);
}

bool widescreen_is_scope_active(void) {
    extern uint64_t renderer_present_count(void);
    extern bool framepace_paused(void);
    if (g_game_version < 182 || framepace_paused() || widescreen_is_title_active() ||
        widescreen_is_map_active() || widescreen_in_menu() || widescreen_is_modal_eui_active()) {
        atomic_store_explicit(&scope_frame, 0, memory_order_release);
        return false;
    }
    uint64_t sf = atomic_load_explicit(&scope_frame, memory_order_acquire);
    return frame_recent(renderer_present_count(), sf, 3);
}

bool widescreen_is_loading_tip_active(void) {
    extern uint64_t renderer_present_count(void);
    extern bool framepace_paused(void), framepace_is_movie_state(void);
    if (g_game_version < 182 || framepace_paused() || framepace_is_movie_state() ||
        widescreen_is_title_active() || widescreen_is_title_subscreen_active() || in_world()) return false;
    uint64_t now = renderer_present_count();
    uint64_t bf = atomic_load_explicit(&band_frame, memory_order_acquire);
    return frame_recent(now, bf, 4);
}

bool widescreen_is_pause_menu_active(void) {
    extern bool framepace_paused(void);
    if (!widescreen_in_menu() || !framepace_paused() || widescreen_is_map_active() || widescreen_is_title_active())
        return false;
    if (g_game_version >= 190) {
        extern bool framepace_fade_active_190(void), framepace_screen_active_190(int sid);
        extern int framepace_slate_tab_190(void);
        if (framepace_fade_active_190() || framepace_screen_active_190(69))
            return false;
        bool real_menu = framepace_screen_active_190(46) || framepace_screen_active_190(47) ||
                         framepace_screen_active_190(44) || framepace_slate_tab_190() >= 0 ||
                         framepace_screen_active_190(31) || framepace_screen_active_190(32) ||
                         framepace_screen_active_190(33) || framepace_screen_active_190(34) ||
                         framepace_screen_active_190(52) || framepace_screen_active_190(53) ||
                         framepace_screen_active_190(55) || framepace_screen_active_190(56) ||
                         framepace_screen_active_190(57) || framepace_screen_active_190(59) ||
                         framepace_screen_active_190(60) || framepace_screen_active_190(61) ||
                         framepace_screen_active_190(62) || framepace_screen_active_190(63);
        if (!real_menu) return false;
    }
    return true;
}

// In-engine cutscene / event where Link lacks free control (not interactive Talk dialogue).
// Uses BOTW v1.9.0 UIMgr (+0x64c30 bit 11 = 0xe89aa0()), Demo/Cutscene UI screens (69/75/86/89),
// and EventMgr active event (framepace_in_event()) gated against active Talk boxes.
bool widescreen_in_cutscene(void) {
    extern bool framepace_paused(void), framepace_on_title(void), framepace_in_event(void);
    if (g_game_version < 182 || framepace_paused() || framepace_on_title() || widescreen_is_title_active())
        return false;
    bool talk_ui = widescreen_talk();
    if (g_game_version >= 190) {
        extern bool framepace_screen_active_190(int sid);
        if (framepace_screen_active_190(69) ||  // FadeDemo_00
            framepace_screen_active_190(75) ||  // DemoMessage (cutscene subtitles)
            framepace_screen_active_190(86) ||  // Skip_00
            framepace_screen_active_190(89))    // DemoStart_00
            return true;
        if (framepace_screen_active_190(17) || framepace_screen_active_190(74) ||
            framepace_screen_active_190(76) || framepace_screen_active_190(3) ||
            widescreen_is_closable_menu_active())
            talk_ui = true;
        // If the live gameplay HUD (MainScreen 42 or Castle 3D minimap 34) is active and no Demo screen is up,
        // ignore transient background micro-events so the touch HUD and minimap never blink out mid-gameplay.
        if (framepace_screen_active_190(42) || framepace_screen_active_190(34)) return false;
        if (GUEST_LO) {
            uint64_t uimgr_p = (uint64_t)(0x7001e328d8ull - 0x7000000000ull + GUEST_LO);
            if (uimgr_p + 8 < GUEST_HI) {
                uint64_t uimgr = *(const uint64_t *)(uintptr_t)uimgr_p;
                if (uimgr >= GUEST_LO && !(uimgr & 7) && uimgr + 0x64c40 < GUEST_HI) {
                    uint64_t uflags = *(const uint64_t *)(uintptr_t)(uimgr + 0x64c30);
                    if ((uflags & 0x800ull) != 0 && !talk_ui) return true;
                }
            }
        }
    }
    return framepace_in_event() && !talk_ui;
}

bool widescreen_cropped(void);
bool widescreen_center_map(void);

void widescreen_ui_scale(float disp_w, float disp_h, float *kx, float *ky) {
    float bx = 0.0f, by = 0.0f, bw = disp_w, bh = disp_h;
    float target_ar = widescreen_target_aspect();
    if (target_ar > 0.1f) {
        widescreen_fit_box(disp_w, disp_h, target_ar, &bx, &by, &bw, &bh);
    }
    float k0 = (bw > 0.0f && bh > 0.0f) ? fminf(bw / 1280.0f, bh / 720.0f) : 1.0f;
    if (k0 < 0.001f) k0 = 1.0f;
    extern bool framepace_screen_active_190(int);
    if (widescreen_is_map_active() && !(g_game_version >= 190 && framepace_screen_active_190(34)) &&
        !widescreen_center_map() && widescreen_allowed() && bw > 0.0f && bh > 0.0f) {
        float g = (bw / bh) / (16.0f / 9.0f);
        if (g < 0.999f) {
            // Tall cover-fill (4:3, 7:5, 3:2, 16:10): matches exec.c tall-map-pane (bh/720 on both axes)
            *kx = *ky = bh / 720.0f;
            return;
        } else if (g > 1.001f) {
            // Ultrawide map (18:9, 19.5:9, 20:9, 21:9): matches exec.c wide-map (X across bw, Y = bh/720)
            *kx = bw / 1280.0f;
            *ky = bh / 720.0f;
            return;
        }
    }
    *kx = *ky = k0;
}

void widescreen_ui_rect(float disp_w, float disp_h, float *rx, float *ry, float *rw, float *rh) {
    float bx = 0.0f, by = 0.0f, bw = disp_w, bh = disp_h;
    float target_ar = widescreen_target_aspect();
    if (target_ar > 0.1f) {
        widescreen_fit_box(disp_w, disp_h, target_ar, &bx, &by, &bw, &bh);
    }
    float g = (bw > 0 && bh > 0) ? (bw / bh) / (16.0f / 9.0f) : 1.0f;
    bool tall_full = widescreen_ui_centred() && widescreen_factor() < 0.999f && !widescreen_cropped();
    if (g < 0.999f && !tall_full) {
        *rw = bw;
        *rh = bw * (9.0f / 16.0f);
        *rx = bx;
        *ry = by + (bh - *rh) * 0.5f;
    } else if (g > 1.001f && (!widescreen_ui_centred() || widescreen_cropped())) {
        *rh = bh;
        *rw = bh * (16.0f / 9.0f);
        *rx = bx + (bw - *rw) * 0.5f;
        *ry = by;
    } else {
        *rx = bx; *ry = by; *rw = bw; *rh = bh;
    }
}

// "Center world map at 16:9" on a wide screen (g > 1): the map isn't stretched across the screen, the present crops the
// middle 16:9 part (widescreen_cropped). (It only did so on narrow screens, g < 1: on a phone wider than 16:9 the option
// did nothing and the map filled the screen, #620.)
// (LARECOMP_CENTER_WORLD_MAP=1: on whatever the settings file says - a test switch, #620)
bool widescreen_center_map(void) { return g_settings.center_world_map || ENV("LARECOMP_CENTER_WORLD_MAP"); }

bool widescreen_map_centred(float wide) {
    return widescreen_center_map() && wide > 1.001f && widescreen_map_open(wide);
}

// LARECOMP_LOG_MAP=1 (#620: the centred map not showing on a wide screen): once a second in a menu, the inputs of
// widescreen_map_open / widescreen_cropped - which of them is false says where it stops
static void log_map_inputs(float wide, bool cropped) {
    extern uint64_t renderer_present_count(void);
    static int on = -1;
    static uint64_t last;
    if (on < 0) on = ENV("LARECOMP_LOG_MAP") != NULL;
    uint64_t now = renderer_present_count();
    if (!on || !widescreen_in_menu() || (now - last < 30 && now >= last)) return;
    last = now;
    uint64_t seen = atomic_load_explicit(&map_frame, memory_order_acquire);
    LOG("[widescreen] map frame %llu: wide %.3f reshaped %d map seen at %llu (recent %d) in_menu %d center_world_map %d allowed %d cropped %d\n",
        (unsigned long long)now, wide, shape_reshaped(wide), (unsigned long long)seen, frame_recent(now, seen, 2),
        widescreen_in_menu(), g_settings.center_world_map, widescreen_allowed(), cropped);
}

bool widescreen_cropped(void) {
    extern uint64_t renderer_present_count(void);
    extern volatile int g_movie_playing;
    if (!widescreen_allowed()) return false;
    if (__atomic_load_n(&g_movie_playing, __ATOMIC_RELAXED) > 0) return true;
    uint64_t sf = atomic_load_explicit(&scope_frame, memory_order_acquire);
    bool scope = frame_recent(renderer_present_count(), sf, 3);
    float wide = load_wide();
    bool r = (scope && ENV("LARECOMP_FORCE_SCOPE_BARS")) ||
             (widescreen_center_map() && widescreen_map_open(wide));
    log_map_inputs(wide, r);
    return r;
}

bool widescreen_movie_ambient_active(double shape, float *out_intensity) {
    extern bool framepace_is_movie_state(void);
    if (!isfinite(shape) || shape <= (1.0 + 0.01 / (16.0 / 9.0))) return false;
    if (!widescreen_cropped() || !framepace_is_movie_state()) return false;
    const WidescreenConfig *cfg = config_widescreen();
    if (!cfg || !cfg->movie_ambient_fill) return false;
    if (out_intensity) *out_intensity = cfg->movie_ambient_intensity;
    return true;
}

void widescreen_present_crop(uint64_t frame, double shape, float crop[4], double *vx, double *vy, double *vw, double *vh) {
    (void)frame;
    extern bool framepace_is_movie_state(void);
    crop[0] = crop[1] = 0, crop[2] = crop[3] = 1;
    if (!isfinite(shape) || (shape >= 0.999 && shape <= 1.001) || !widescreen_cropped()) return;
    bool is_movie = framepace_is_movie_state();
    if (shape > 1.001) {
        if (!is_movie) { crop[2] = (float)(1.0 / shape); crop[0] = (1.0f - crop[2]) * 0.5f; }
        if (!widescreen_movie_ambient_active(shape, NULL)) {
            double w = *vw / shape;
            *vx += (*vw - w) * 0.5, *vw = w;
        }
    } else if (shape >= 9.0 / 16.0 && shape < 0.999) {
        if (!is_movie) { crop[3] = (float)shape; crop[1] = (1.0f - crop[3]) * 0.5f; }
        double h = *vh * shape;
        *vy += (*vh - h) * 0.5, *vh = h;
    }
}


// ---- Direct-Touch live UI pane collector & Hub tab tracker (direct_touch.h)
#include "ui/direct_touch.h"

static DirectUiBox g_dt_buf[2][DIRECT_UI_MAX_BOXES];
static int g_dt_cnt[2];
static _Atomic int g_dt_read_idx;
static uint64_t g_dt_write_frame;
static _Atomic int g_dt_menu_group = 0;  // 0=none, 1=Plus(+), 2=Minus(-)
static _Atomic uint64_t g_dt_menu_group_frame = 0;
static _Atomic int g_dt_pause_tab = -1;  // 0=Adventure Log, 1=Inventory, 2=System
static _Atomic uint64_t g_dt_pause_tab_frame = 0;
static _Atomic int g_dt_slate_tab = -1;  // 0=Runes, 1=Map, 2=Compendium, 3=Album
static _Atomic uint64_t g_dt_slate_tab_frame = 0;

void direct_touch_record_pane(float x0, float y0, float x1, float y1,
                              float w, float h, uint64_t fs_hash, uint8_t kind) {
    extern uint64_t renderer_present_count(void);
    uint64_t pf = renderer_present_count();
    int ridx = atomic_load_explicit(&g_dt_read_idx, memory_order_relaxed);
    int widx = ridx ^ 1;
    if (pf != g_dt_write_frame) {
        atomic_store_explicit(&g_dt_read_idx, widx, memory_order_release);
        ridx = widx;
        widx = ridx ^ 1;
        g_dt_cnt[widx] = 0;
        g_dt_write_frame = pf;
    }
    int n = g_dt_cnt[widx];
    if (n >= DIRECT_UI_MAX_BOXES) return;
    for (int i = 0; i < n; i++) {
        DirectUiBox *b = &g_dt_buf[widx][i];
        if (b->kind == kind && fabsf((b->x0 + b->x1) - (x0 + x1)) < 16.0f &&
            fabsf((b->y0 + b->y1) - (y0 + y1)) < 16.0f) {
            return;
        }
    }
    g_dt_buf[widx][n] = (DirectUiBox){x0, y0, x1, y1, w, h, fs_hash, kind};
    g_dt_cnt[widx] = n + 1;
}

int direct_touch_snapshot(DirectUiBox *out, int max_n) {
    int ridx = atomic_load_explicit(&g_dt_read_idx, memory_order_acquire);
    int n = g_dt_cnt[ridx];
    if (n < 0) n = 0;
    if (n > DIRECT_UI_MAX_BOXES) n = DIRECT_UI_MAX_BOXES;
    if (n > max_n) n = max_n;
    for (int i = 0; i < n; i++) out[i] = g_dt_buf[ridx][i];
    return n;
}

void direct_touch_set_menu_group(int grp) {
    extern uint64_t renderer_present_count(void);
    if (grp >= 0 && grp <= 2) {
        atomic_store_explicit(&g_dt_menu_group, grp, memory_order_release);
        atomic_store_explicit(&g_dt_menu_group_frame, renderer_present_count(), memory_order_release);
    }
}
int direct_touch_get_menu_group(void) {
    extern uint64_t renderer_present_count(void);
    extern bool framepace_paused(void);
    if (!framepace_paused()) return 0;
    uint64_t mf = atomic_load_explicit(&g_dt_menu_group_frame, memory_order_acquire);
    if (!frame_recent(renderer_present_count(), mf, 4)) return 0;
    return atomic_load_explicit(&g_dt_menu_group, memory_order_acquire);
}
void direct_touch_set_pause_tab(int tab) {
    extern uint64_t renderer_present_count(void);
    if (tab >= 0 && tab <= 2) {
        atomic_store_explicit(&g_dt_pause_tab, tab, memory_order_release);
        atomic_store_explicit(&g_dt_pause_tab_frame, renderer_present_count(), memory_order_release);
    }
}
int direct_touch_get_pause_tab(void) {
    extern uint64_t renderer_present_count(void);
    uint64_t f = atomic_load_explicit(&g_dt_pause_tab_frame, memory_order_acquire);
    if (!frame_recent(renderer_present_count(), f, 4)) return -1;
    return atomic_load_explicit(&g_dt_pause_tab, memory_order_acquire);
}
void direct_touch_set_slate_tab(int tab) {
    extern uint64_t renderer_present_count(void);
    if (tab >= 0 && tab <= 3) {
        atomic_store_explicit(&g_dt_slate_tab, tab, memory_order_release);
        atomic_store_explicit(&g_dt_slate_tab_frame, renderer_present_count(), memory_order_release);
    }
}
int direct_touch_get_slate_tab(void) {
    extern uint64_t renderer_present_count(void);
    uint64_t f = atomic_load_explicit(&g_dt_slate_tab_frame, memory_order_acquire);
    if (!frame_recent(renderer_present_count(), f, 4)) return -1;
    return atomic_load_explicit(&g_dt_slate_tab, memory_order_acquire);
}


// ---- 1-Tap [CAP] Frame Draw (idle/safe)
void dt_cap_request(void) {}
bool dt_cap_active(void) { return false; }
void dt_cap_record_draw(const char *tag, int pass_w, int pass_h, uint64_t fs_hash,
                        int flags, float g_val, const float *f, const float *m, const float *fc) {
    (void)tag; (void)pass_w; (void)pass_h; (void)fs_hash; (void)flags; (void)g_val; (void)f; (void)m; (void)fc;
}
void dt_cap_poll(void) {}
bool dt_cap_toast(char *buf, int buflen) { (void)buf; (void)buflen; return false; }


// ---- Native eui::HitMgr::calcHit Direct-Touch Bridge (frame-latched, aspect-ratio independent)
static pthread_mutex_t g_eui_mu = PTHREAD_MUTEX_INITIALIZER;
static float g_eui_ux = 0.0f, g_eui_uy = 0.0f;
static bool g_eui_hold_live = false;
static bool g_eui_trig_pend = false;
static bool g_eui_rel_pend = false;
static uint64_t g_eui_frame_id = 0;
static float g_eui_f_ux = 0.0f, g_eui_f_uy = 0.0f;
static int g_eui_f_hold = 0, g_eui_f_trig = 0, g_eui_f_rel = 0;

void dt_native_eui_input(float ux, float uy, bool down, bool move, bool up) {
    (void)move;
    pthread_mutex_lock(&g_eui_mu);
    g_eui_ux = ux;
    g_eui_uy = uy;
    if (down) {
        extern void dt_native_set_down_hit(bool hit);
        dt_native_set_down_hit(false);
        g_eui_hold_live = true;
        g_eui_trig_pend = true;
        g_eui_rel_pend = false;
    } else if (up) {
        g_eui_hold_live = false;
        g_eui_rel_pend = true;
    }
    pthread_mutex_unlock(&g_eui_mu);
}

void dt_native_eui_cancel(void) {
    extern void dt_native_set_down_hit(bool hit);
    pthread_mutex_lock(&g_eui_mu);
    dt_native_set_down_hit(false);
    g_eui_hold_live = false;
    g_eui_trig_pend = false;
    g_eui_rel_pend = false;
    g_eui_ux = -9999.0f;
    g_eui_uy = -9999.0f;
    pthread_mutex_unlock(&g_eui_mu);
}

bool dt_native_eui_poll(float *ux, float *uy, int *hold, int *trig, int *rel) {
    extern uint64_t renderer_present_count(void);
    uint64_t pf = renderer_present_count() + 1;
    pthread_mutex_lock(&g_eui_mu);
    if (pf != g_eui_frame_id) {
        g_eui_frame_id = pf;
        g_eui_f_ux = g_eui_ux;
        g_eui_f_uy = g_eui_uy;
        if (g_eui_trig_pend) {
            // Fast tap (<33ms): guarantee Trigger+Hold on frame N, Release on frame N+1
            g_eui_f_trig = 1;
            g_eui_f_hold = 1;
            g_eui_f_rel = 0;
            g_eui_trig_pend = false;
        } else if (g_eui_rel_pend) {
            g_eui_f_trig = 0;
            g_eui_f_hold = 0;
            g_eui_f_rel = 1;
            g_eui_rel_pend = false;
        } else {
            g_eui_f_trig = 0;
            g_eui_f_hold = g_eui_hold_live ? 1 : 0;
            g_eui_f_rel = 0;
        }
    }
    bool active = (g_eui_f_hold || g_eui_f_trig || g_eui_f_rel);
    *ux = g_eui_f_ux; *uy = g_eui_f_uy;
    *hold = g_eui_f_hold; *trig = g_eui_f_trig; *rel = g_eui_f_rel;
    pthread_mutex_unlock(&g_eui_mu);
    return active;
}


// ---- Native Hub tab jump, Options < / > step, and last-hit feedback bridge
static _Atomic int g_nat_slate_target = -1;
static _Atomic int g_nat_opt_step = 0;
static _Atomic uint64_t g_nat_last_hit_ms = 0;

void dt_native_set_slate_target(int tab) {
    atomic_store_explicit(&g_nat_slate_target, tab, memory_order_release);
}
int dt_native_peek_slate_target(void) {
    return atomic_load_explicit(&g_nat_slate_target, memory_order_acquire);
}
int dt_native_take_slate_target(void) {
    return atomic_exchange_explicit(&g_nat_slate_target, -1, memory_order_acq_rel);
}
static _Atomic uint64_t g_nat_opt_step_at = 0;
void dt_native_queue_opt_step(int dir) {
    extern uint64_t SDL_GetTicks(void);
    atomic_store_explicit(&g_nat_opt_step_at, SDL_GetTicks() + 60ull, memory_order_release);
    atomic_store_explicit(&g_nat_opt_step, dir, memory_order_release);
}
int dt_native_take_opt_step(void) {
    extern uint64_t SDL_GetTicks(void);
    extern bool framepace_screen_active_190(int sid);
    int v = atomic_load_explicit(&g_nat_opt_step, memory_order_acquire);
    if (!v) return 0;
    uint64_t due = atomic_load_explicit(&g_nat_opt_step_at, memory_order_acquire);
    if (SDL_GetTicks() < due) return 0;
    v = atomic_exchange_explicit(&g_nat_opt_step, 0, memory_order_acq_rel);
    if (framepace_screen_active_190(53) || framepace_screen_active_190(57)) return 0;
    return v;
}
void dt_native_note_eui_hit(uint64_t ms) {
    atomic_store_explicit(&g_nat_last_hit_ms, ms, memory_order_release);
}
uint64_t dt_native_last_eui_hit_ms(void) {
    return atomic_load_explicit(&g_nat_last_hit_ms, memory_order_acquire);
}


// ---- Native PauseMenu tab jump, live Pause/Category RAM state, Modal EUI (Talk/Shop/GameOver), and 360 Link Yaw
static _Atomic int g_nat_pause_target = -1;     // engine id: 0=Inventory, 1=Log, 2=System
static _Atomic int g_nat_pause_vis_tab = -1;    // visual order: 0=Log, 1=Inventory, 2=System
static _Atomic int g_nat_inv_cat = -1;          // PauseMenu_00 + 0x3a10 (0..6)
static _Atomic int g_nat_inv_page = -1;         // PauseMenu_00 + 0x365c (page index)
static _Atomic bool g_nat_down_hit = false;
static _Atomic uint64_t g_nat_modal_frame = 0;
static _Atomic uint32_t g_nat_modal_sid = 0;
static pthread_mutex_t g_link_rot_mu = PTHREAD_MUTEX_INITIALIZER;
static float g_link_rot_deg = 0.0f;
static bool g_link_rot_active = false;

void dt_native_set_pause_target(int eng_tab) {
    atomic_store_explicit(&g_nat_pause_target, eng_tab, memory_order_release);
}
int dt_native_peek_pause_target(void) {
    return atomic_load_explicit(&g_nat_pause_target, memory_order_acquire);
}
int dt_native_take_pause_target(void) {
    return atomic_exchange_explicit(&g_nat_pause_target, -1, memory_order_acq_rel);
}
void dt_native_set_pause_live(int vis_tab, int inv_cat, int inv_page) {
    atomic_store_explicit(&g_nat_pause_vis_tab, vis_tab, memory_order_release);
    if (inv_cat >= 0 && inv_cat <= 6) atomic_store_explicit(&g_nat_inv_cat, inv_cat, memory_order_release);
    if (inv_page >= 0 && inv_page < 64) atomic_store_explicit(&g_nat_inv_page, inv_page, memory_order_release);
}
int dt_native_get_pause_tab(void) {
    return atomic_load_explicit(&g_nat_pause_vis_tab, memory_order_acquire);
}
int dt_native_get_inv_cat(void) {
    return atomic_load_explicit(&g_nat_inv_cat, memory_order_acquire);
}
int dt_native_get_inv_page(void) {
    return atomic_load_explicit(&g_nat_inv_page, memory_order_acquire);
}
static _Atomic int g_nat_log_tab = -1;
void dt_native_set_log_tab(int tab) { atomic_store_explicit(&g_nat_log_tab, tab, memory_order_release); }
int dt_native_get_log_tab(void) { return atomic_load_explicit(&g_nat_log_tab, memory_order_acquire); }
static _Atomic int g_nat_comp_cat = -1;
void dt_native_set_comp_cat(int cat) { atomic_store_explicit(&g_nat_comp_cat, cat, memory_order_release); }
int dt_native_get_comp_cat(void) { return atomic_load_explicit(&g_nat_comp_cat, memory_order_acquire); }
static _Atomic int g_nat_comp_tgt = -1;
void dt_native_set_comp_target(int cat) { atomic_store_explicit(&g_nat_comp_tgt, cat, memory_order_release); }
int dt_native_take_comp_target(void) { return atomic_exchange_explicit(&g_nat_comp_tgt, -1, memory_order_acq_rel); }
static _Atomic int g_nat_log_tgt = -1;
void dt_native_set_log_target(int tab) { atomic_store_explicit(&g_nat_log_tgt, tab, memory_order_release); }
int dt_native_take_log_target(void) { return atomic_exchange_explicit(&g_nat_log_tgt, -1, memory_order_acq_rel); }
static _Atomic int g_nat_inv_cat_tgt = -1;
void dt_native_set_inv_cat_target(int cat) { atomic_store_explicit(&g_nat_inv_cat_tgt, cat, memory_order_release); }
int dt_native_take_inv_cat_target(void) { return atomic_exchange_explicit(&g_nat_inv_cat_tgt, -1, memory_order_acq_rel); }
void dt_native_set_down_hit(bool hit) {
    atomic_store_explicit(&g_nat_down_hit, hit, memory_order_release);
}
bool dt_native_had_down_hit(void) {
    return atomic_load_explicit(&g_nat_down_hit, memory_order_acquire);
}
void dt_native_mark_modal_eui(uint64_t frame, uint32_t sid) {
    atomic_store_explicit(&g_nat_modal_sid, sid, memory_order_release);
    atomic_store_explicit(&g_nat_modal_frame, frame, memory_order_release);
}
bool widescreen_is_modal_eui_active(void) {
    extern uint64_t renderer_present_count(void);
    extern bool framepace_paused(void);
    if (g_game_version < 190 || framepace_paused() || widescreen_is_title_active() || widescreen_is_map_active())
        return false;
    uint64_t mf = atomic_load_explicit(&g_nat_modal_frame, memory_order_acquire);
    return frame_recent(renderer_present_count() + 1, mf, 4);
}
uint32_t widescreen_modal_eui_sid(void) {
    return atomic_load_explicit(&g_nat_modal_sid, memory_order_acquire);
}
static _Atomic uint64_t g_nat_closable_frame;
static _Atomic uint32_t g_nat_closable_sid;
void dt_native_mark_closable_menu(uint64_t frame, uint32_t sid) {
    atomic_store_explicit(&g_nat_closable_sid, sid, memory_order_release);
    atomic_store_explicit(&g_nat_closable_frame, frame, memory_order_release);
}
bool widescreen_is_closable_menu_active(void) {
    extern uint64_t renderer_present_count(void);
    extern bool framepace_paused(void), framepace_screen_active_190(int sid);
    if (g_game_version < 190 || framepace_paused() || widescreen_is_title_active() ||
        widescreen_is_map_active() || widescreen_is_scope_active() || widescreen_is_loading_tip_active())
        return false;
    if (framepace_screen_active_190(69) || framepace_screen_active_190(75) ||
        framepace_screen_active_190(86) || framepace_screen_active_190(89))
        return false;
    uint64_t cf = atomic_load_explicit(&g_nat_closable_frame, memory_order_acquire);
    return frame_recent(renderer_present_count() + 1, cf, 4);
}
void dt_native_add_link_rot(float ddeg) {
    pthread_mutex_lock(&g_link_rot_mu);
    g_link_rot_deg += ddeg;
    while (g_link_rot_deg > 360.0f) g_link_rot_deg -= 360.0f;
    while (g_link_rot_deg < -360.0f) g_link_rot_deg += 360.0f;
    g_link_rot_active = true;
    pthread_mutex_unlock(&g_link_rot_mu);
}
bool dt_native_get_link_rot(float *out_deg) {
    pthread_mutex_lock(&g_link_rot_mu);
    bool a = g_link_rot_active;
    *out_deg = g_link_rot_deg;
    pthread_mutex_unlock(&g_link_rot_mu);
    return a;
}
void dt_native_reset_link_rot(void) {
    pthread_mutex_lock(&g_link_rot_mu);
    g_link_rot_deg = 0.0f;
    g_link_rot_active = false;
    pthread_mutex_unlock(&g_link_rot_mu);
}


// ---- Floating CAP screen-capture trigger & toast bridge
static _Atomic bool g_scr_cap_req = false;
static pthread_mutex_t g_scr_cap_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_scr_cap_msg[64] = "";
static uint64_t g_scr_cap_until = 0;

void dt_screen_cap_request(void) { atomic_store_explicit(&g_scr_cap_req, true, memory_order_release); }
bool dt_screen_cap_take(void) { return atomic_exchange_explicit(&g_scr_cap_req, false, memory_order_acq_rel); }
void dt_screen_cap_set_toast(const char *msg) {
    extern uint64_t SDL_GetTicks(void);
    pthread_mutex_lock(&g_scr_cap_mu);
    snprintf(g_scr_cap_msg, sizeof g_scr_cap_msg, "%s", msg ? msg : "CAPTURED");
    g_scr_cap_until = SDL_GetTicks() + 2600;
    pthread_mutex_unlock(&g_scr_cap_mu);
}
bool dt_screen_cap_toast(char *out, size_t n) {
    extern uint64_t SDL_GetTicks(void);
    pthread_mutex_lock(&g_scr_cap_mu);
    bool active = g_scr_cap_msg[0] && SDL_GetTicks() < g_scr_cap_until;
    if (active) snprintf(out, n, "%s", g_scr_cap_msg);
    pthread_mutex_unlock(&g_scr_cap_mu);
    return active;
}
