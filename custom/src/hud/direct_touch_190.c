#include "direct_touch.h"
#include "custom_hud.h"
#include "bps_patcher.h"
#include "cpu.h"
#include "hle.h"
#include "rt.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

extern uint64_t renderer_present_count(void);
extern uint64_t SDL_GetTicks(void);
extern bool framepace_paused(void);
extern bool framepace_screen_active_190(int sid);
extern bool framepace_screen_visible_190(int sid);
extern int framepace_slate_tab_190(void);
extern bool framepace_title_has_subscreen(void);
extern bool framepace_fade_active_190(void);
extern bool widescreen_is_title_active(void);
extern bool widescreen_is_map_active(void);
extern bool widescreen_is_scope_active(void);
extern bool widescreen_is_loading_tip_active(void);
extern float widescreen_factor(void);
extern void widescreen_set_map_sensor_state(int st);

static bool dt_frame_recent(uint64_t now, uint64_t seen, uint64_t max_age) {
    return seen && (now <= seen || now - seen <= max_age);
}

// ============================================================================
// 1. Direct-Touch UI Pane Collector, Hub Tab State, and Native EUI Bridges
// ============================================================================

static DirectUiBox g_dt_buf[2][DIRECT_UI_MAX_BOXES];
static int g_dt_cnt[2];
static _Atomic int g_dt_read_idx;
static uint64_t g_dt_write_frame;
static _Atomic int g_dt_menu_group = 0;  // 0=none, 1=Plus(+), 2=Minus(-)
static _Atomic uint64_t g_dt_menu_group_frame = 0;
static _Atomic int g_dt_pause_tab = -1;  // 0=Adventure Log, 1=Inventory, 2=System
static _Atomic uint64_t g_dt_pause_tab_frame = 0;
static _Atomic int g_dt_slate_tab = -1;  // 0=Runes, 1=Map, 2=Album, 3=Compendium
static _Atomic uint64_t g_dt_slate_tab_frame = 0;

void direct_touch_record_pane(float x0, float y0, float x1, float y1,
                              float w, float h, uint64_t fs_hash, uint8_t kind) {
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
    if (grp >= 0 && grp <= 2) {
        atomic_store_explicit(&g_dt_menu_group, grp, memory_order_release);
        atomic_store_explicit(&g_dt_menu_group_frame, renderer_present_count(), memory_order_release);
    }
}

int direct_touch_get_menu_group(void) {
    if (!framepace_paused()) return 0;
    uint64_t mf = atomic_load_explicit(&g_dt_menu_group_frame, memory_order_acquire);
    if (!dt_frame_recent(renderer_present_count(), mf, 4)) return 0;
    return atomic_load_explicit(&g_dt_menu_group, memory_order_acquire);
}

void direct_touch_set_pause_tab(int tab) {
    if (tab >= 0 && tab <= 2) {
        atomic_store_explicit(&g_dt_pause_tab, tab, memory_order_release);
        atomic_store_explicit(&g_dt_pause_tab_frame, renderer_present_count(), memory_order_release);
    }
}

int direct_touch_get_pause_tab(void) {
    uint64_t f = atomic_load_explicit(&g_dt_pause_tab_frame, memory_order_acquire);
    if (!dt_frame_recent(renderer_present_count(), f, 4)) return -1;
    return atomic_load_explicit(&g_dt_pause_tab, memory_order_acquire);
}

void direct_touch_set_slate_tab(int tab) {
    if (tab >= 0 && tab <= 3) {
        atomic_store_explicit(&g_dt_slate_tab, tab, memory_order_release);
        atomic_store_explicit(&g_dt_slate_tab_frame, renderer_present_count(), memory_order_release);
    }
}

int direct_touch_get_slate_tab(void) {
    uint64_t f = atomic_load_explicit(&g_dt_slate_tab_frame, memory_order_acquire);
    if (!dt_frame_recent(renderer_present_count(), f, 4)) return -1;
    return atomic_load_explicit(&g_dt_slate_tab, memory_order_acquire);
}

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
    *ux = g_eui_f_ux;
    *uy = g_eui_f_uy;
    *hold = g_eui_f_hold;
    *trig = g_eui_f_trig;
    *rel = g_eui_f_rel;
    pthread_mutex_unlock(&g_eui_mu);
    return active;
}

static _Atomic int g_nat_slate_target = -1;
static _Atomic int g_nat_opt_step = 0;
static _Atomic uint64_t g_nat_last_hit_ms = 0;
static _Atomic uint64_t g_nat_opt_step_at = 0;

void dt_native_set_slate_target(int tab) {
    atomic_store_explicit(&g_nat_slate_target, tab, memory_order_release);
}
int dt_native_peek_slate_target(void) {
    return atomic_load_explicit(&g_nat_slate_target, memory_order_acquire);
}
int dt_native_take_slate_target(void) {
    return atomic_exchange_explicit(&g_nat_slate_target, -1, memory_order_acq_rel);
}
void dt_native_queue_opt_step(int dir) {
    atomic_store_explicit(&g_nat_opt_step_at, SDL_GetTicks() + 60ull, memory_order_release);
    atomic_store_explicit(&g_nat_opt_step, dir, memory_order_release);
}
int dt_native_take_opt_step(void) {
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

static _Atomic int g_nat_pause_target = -1;
static _Atomic int g_nat_pause_vis_tab = -1;
static _Atomic int g_nat_inv_cat = -1;
static _Atomic int g_nat_inv_page = -1;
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
    if (g_game_version < 190 || framepace_paused() || widescreen_is_title_active() || widescreen_is_map_active())
        return false;
    uint64_t mf = atomic_load_explicit(&g_nat_modal_frame, memory_order_acquire);
    return dt_frame_recent(renderer_present_count() + 1, mf, 4);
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
    if (g_game_version < 190 || framepace_paused() || widescreen_is_title_active() ||
        widescreen_is_map_active() || widescreen_is_scope_active() || widescreen_is_loading_tip_active())
        return false;
    if (framepace_screen_active_190(69) || framepace_screen_active_190(75) ||
        framepace_screen_active_190(86) || framepace_screen_active_190(89))
        return false;
    uint64_t cf = atomic_load_explicit(&g_nat_closable_frame, memory_order_acquire);
    return dt_frame_recent(renderer_present_count() + 1, cf, 4);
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

static _Atomic bool g_scr_cap_req = false;
static pthread_mutex_t g_scr_cap_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_scr_cap_msg[64] = "";
static uint64_t g_scr_cap_until = 0;

void dt_screen_cap_request(void) { atomic_store_explicit(&g_scr_cap_req, true, memory_order_release); }
bool dt_screen_cap_take(void) { return atomic_exchange_explicit(&g_scr_cap_req, false, memory_order_acq_rel); }
void dt_screen_cap_set_toast(const char *msg) {
    pthread_mutex_lock(&g_scr_cap_mu);
    snprintf(g_scr_cap_msg, sizeof g_scr_cap_msg, "%s", msg ? msg : "CAPTURED");
    g_scr_cap_until = SDL_GetTicks() + 2600;
    pthread_mutex_unlock(&g_scr_cap_mu);
}
bool dt_screen_cap_toast(char *out, size_t n) {
    pthread_mutex_lock(&g_scr_cap_mu);
    bool active = g_scr_cap_msg[0] && SDL_GetTicks() < g_scr_cap_until;
    if (active) snprintf(out, n, "%s", g_scr_cap_msg);
    pthread_mutex_unlock(&g_scr_cap_mu);
    return active;
}

// ============================================================================
// 2. BOTW v1.9.0 Direct-Touch, EUI Pane Walk, Pause/Capture & HUD Truth Hooks
// ============================================================================

static _Alignas(16) float g_eui_hit_pos[2];
static uint64_t g_eui_logged_scrs[48];
static int g_eui_logged_n = 0;
static uint64_t g_eui_down_hm = 0;
static uint64_t g_eui_down_hb = 0;
static float g_eui_down_bx0 = 0.0f, g_eui_down_bx1 = 0.0f;
static uint64_t g_eui_rel_done_frame = 0;
static uint64_t g_pause_scr_190 = 0;
static uint64_t g_last_sync_frame = 0;
static bool g_link_yaw_saved = false;
static float g_link_yaw_orig0 = 0.0f, g_link_yaw_orig1 = 0.0f;
static uint64_t g_bg_logged_scrs[8];
static int g_bg_logged_n = 0;

static uint64_t g_rguide_logged_scrs[8];
static int g_rguide_logged_n = 0;

typedef struct { uint64_t pane; uint8_t fl, al, ga; } ScPaneBak;
static ScPaneBak        g_sc_bak[1024];
static int              g_sc_bak_n = 0;
static bool             g_sc_logged = false;
static pthread_mutex_t  g_sc_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint64_t         g_sc_skip_children_scr = 0;
static bool             g_sc_latch_hide = false;
static int              g_sc_unhide_delay = 0;

static uint64_t g_sid30_root_cache = 0;
static int g_sid30_latch_pause_eng = -1;

static volatile int g_pause_snap_once      = 0;
static volatile int g_native_pause_settled = 0;
static volatile int g_native_riding_bike  = 0;
static volatile int g_native_minimap_vis  = 1;
static volatile int g_native_scope_on     = 0;
static volatile int g_native_flurry_on    = 0;
static volatile uint32_t g_native_flurry_lx_bits  = 0x42580000u; // 54.0f
static volatile uint32_t g_native_flurry_ly_bits  = 0xc35c0000u; // -220.0f
static volatile uint32_t g_native_flurry_lsz_bits = 0x42100000u; // 36.0f

static uint64_t g_opt_pending_scr = 0;
static uint32_t g_opt_pending_op = 3;
static uint64_t g_opt_pending_frame = 0;

static int32_t  g_catgrid_pending_cat = -1;
static uint64_t g_catgrid_pending_frame = 0;
static uint64_t g_catgrid_last_trig_pf = 0;
static float    g_catgrid_pending_ux = 0.0f, g_catgrid_pending_uy = 0.0f;
static bool     g_catgrid_pending_xy = false;
static uint64_t g_msg74_choices_frame = 0;

static _Atomic float    g_map_near_x = 0.0f;
static _Atomic float    g_map_near_y = 0.0f;
static _Atomic float    g_map_near_dist = 9999.0f;
static _Atomic uint64_t g_map_near_pf = 0;

static _Atomic int      g_map_tap_pending = 0;
static _Atomic float    g_map_tap_ux = 0.0f;
static _Atomic float    g_map_tap_uy = 0.0f;
static _Atomic int      g_map_tap_a_ready = 0;
static uint64_t         g_map_tap_a_due_pf = 0;
static _Atomic int      g_map_magnet_active = 0;
static _Atomic int      g_map_cursor_free_flag = 0;

static _Atomic int      g_comp_sensor_mode_flag = 0;
static _Atomic int      g_comp_detail_open_flag = 0;
static _Atomic int      g_album_detail_open_flag = 0;
static _Atomic int      g_slate_tabs_locked_flag = 0;
static _Atomic int      g_has_sensor_plus_flag = 0;
static _Atomic int      g_comp_can_target_flag = 0;
static _Atomic int      g_comp_page_step_req = 0;
static _Atomic int      g_album_page_step_req = 0;

bool native_pause_tab_settled(void) {
    return __atomic_load_n(&g_native_pause_settled, __ATOMIC_ACQUIRE) != 0;
}

static void sid30_latch_pause_eng_190(int eng) {
    g_sid30_latch_pause_eng = eng;
}

static bool eui_pane_rect(uint64_t pane, float *x0, float *y0, float *x1, float *y1, float *cx_out, float *cy_out) {
    if (pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return false;
    float w  = *(const float *)(uintptr_t)(pane + 0x50);
    float h  = *(const float *)(uintptr_t)(pane + 0x54);
    float sx = *(const float *)(uintptr_t)(pane + 0x70);
    float tx = *(const float *)(uintptr_t)(pane + 0x7c);
    float sy = *(const float *)(uintptr_t)(pane + 0x84);
    float ty = *(const float *)(uintptr_t)(pane + 0x8c);
    if (!isfinite(w) || !isfinite(h) || !isfinite(sx) || !isfinite(sy) || !isfinite(tx) || !isfinite(ty)) return false;
    float hw = fabsf(w * sx) * 0.5f;
    float hh = fabsf(h * sy) * 0.5f;
    uint8_t bp = *(const uint8_t *)(uintptr_t)(pane + 0x5b);
    uint8_t bx = bp & 3u, by = (bp >> 2) & 3u;
    float cx = (bx == 1) ? (tx + hw) : (bx == 2) ? (tx - hw) : tx;
    float cy = (by == 1) ? (ty - hh) : (by == 2) ? (ty + hh) : ty;
    *x0 = cx - hw; *x1 = cx + hw;
    *y0 = cy - hh; *y1 = cy + hh;
    if (cx_out) *cx_out = cx;
    if (cy_out) *cy_out = cy;
    return true;
}

static const char *eui_find_pane_name(uint64_t pane, char out[32]) {
    out[0] = 0;
    if (pane < GUEST_LO || pane + 0x100 >= GUEST_HI) return "?";
    for (int off = 0x98; off <= 0xd0; off += 4) {
        const char *p = (const char *)(uintptr_t)(pane + off);
        if ((p[0] >= 'A' && p[0] <= 'Z') && (p[1] == '_' || (p[1] >= 'a' && p[1] <= 'z'))) {
            int len = 0;
            while (len < 24 && p[len] >= 0x20 && p[len] < 0x7f) len++;
            if (len >= 3 && p[len] == 0) {
                memcpy(out, p, len);
                out[len] = 0;
                return out;
            }
        }
    }
    return "?";
}

static int native_live_pause_eng_190(void) {
    if (g_game_version != 190 || !MAIN_BASE) return -1;
    uint64_t scr = 0;
    uint64_t sm_ptr = MAIN_BASE + 0x1d66d58ull;
    if (sm_ptr >= GUEST_LO && sm_ptr + 8 < GUEST_HI) {
        uint64_t holder = *(const uint64_t *)(uintptr_t)sm_ptr;
        if (holder >= GUEST_LO && holder + 8 < GUEST_HI) {
            uint64_t sm = *(const uint64_t *)(uintptr_t)holder;
            if (sm >= GUEST_LO && sm + 0x38 < GUEST_HI) {
                uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
                uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
                if (cnt > 46 && arr >= GUEST_LO && arr + 47 * 8ull < GUEST_HI) {
                    uint64_t s46 = *(const uint64_t *)(uintptr_t)(arr + 46 * 8ull);
                    if (s46 >= GUEST_LO && s46 + 0x3a60 < GUEST_HI) {
                        uint8_t st = *(const uint8_t *)(uintptr_t)(s46 + 0xfe);
                        if (st == 1 || st == 2) scr = s46;
                    }
                }
            }
        }
    }
    if (!scr && g_pause_scr_190 >= GUEST_LO && g_pause_scr_190 + 0x3a60 < GUEST_HI) {
        uint8_t st = *(const uint8_t *)(uintptr_t)(g_pause_scr_190 + 0xfe);
        if (st == 1 || st == 2) scr = g_pause_scr_190;
    }
    if (!scr) return -1;
    uint32_t eng = *(const uint32_t *)(uintptr_t)(scr + 0x3a48);
    uint32_t nxt = *(const uint32_t *)(uintptr_t)(scr + 0x3a4c);
    if (eng <= 2) return (int)eng;
    if (nxt <= 2) return (int)nxt;
    return -1;
}

static bool native_want_sid30_sheikah_bg_190(void) {
    if (!framepace_paused() || widescreen_is_title_active() || framepace_screen_active_190(4)) {
        g_sid30_latch_pause_eng = -1;
        return false;
    }
    int stgt = dt_native_peek_slate_target();
    int ptgt = dt_native_peek_pause_target();
    if (ptgt >= 0 && ptgt <= 2) g_sid30_latch_pause_eng = ptgt;
    if (stgt >= 0) g_sid30_latch_pause_eng = -1;

    if (ptgt == 1 || ptgt == 2) return true;
    if (ptgt == 0) return false;

    if (framepace_screen_active_190(34) && framepace_screen_active_190(44)) return true;
    if (framepace_screen_active_190(42)) return (stgt == 0 || stgt == 2 || stgt == 3);
    if (framepace_screen_active_190(31) || framepace_screen_active_190(32) || framepace_screen_active_190(33))
        return true;
    if (framepace_screen_active_190(44)) {
        if (stgt == 1) return false;
        if (stgt == 0 || stgt == 2 || stgt == 3) return true;
        return framepace_slate_tab_190() != 1;
    }
    if (framepace_screen_active_190(55) || framepace_screen_active_190(56) ||
        framepace_screen_active_190(52) || framepace_screen_active_190(53) ||
        framepace_screen_active_190(23))
        return true;
    if (framepace_screen_active_190(46) || framepace_screen_active_190(47)) {
        int live_eng = native_live_pause_eng_190();
        if (live_eng >= 0) {
            g_sid30_latch_pause_eng = live_eng;
            return (live_eng == 1 || live_eng == 2);
        }
        if (g_sid30_latch_pause_eng >= 0) return (g_sid30_latch_pause_eng == 1 || g_sid30_latch_pause_eng == 2);
        int ptab = dt_native_get_pause_tab();
        return (ptab == 0 || ptab == 2);
    }
    if (g_sid30_latch_pause_eng == 1 || g_sid30_latch_pause_eng == 2) return true;
    return false;
}

static bool sid30_is_bg_or_border_name(const char *pnm) {
    return !strcmp(pnm, "W_Shadow_00") || !strcmp(pnm, "N_InOut_00") || !strcmp(pnm, "N_Bg_00") ||
           !strcmp(pnm, "P_BG_02") || !strcmp(pnm, "P_BG_03") || !strcmp(pnm, "P_Abstract_05") ||
           !strcmp(pnm, "Pa_ScanningLine_00") || !strcmp(pnm, "P_ScanningLine_00") ||
           !strncmp(pnm, "P_Wall", 6) || !strncmp(pnm, "P_Moya", 6) ||
           !strcmp(pnm, "T_DecoU_00") || !strcmp(pnm, "T_DecoD_00");
}

static void sid30_force_hide_walk(uint64_t pane, uint64_t root, int depth) {
    if (depth > 8 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return;
    if (pane != root) {
        char pnm[32];
        eui_find_pane_name(pane, pnm);
        if (sid30_is_bg_or_border_name(pnm)) {
            *(uint8_t *)(uintptr_t)(pane + 0x58) &= (uint8_t)~1u;
            *(uint8_t *)(uintptr_t)(pane + 0x59) = 0;
            *(uint8_t *)(uintptr_t)(pane + 0x5a) = 0;
            return;
        }
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        sid30_force_hide_walk(link - 0x08, root, depth + 1);
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
}

static void sid30_force_hide_cached(void) {
    if (g_sid30_root_cache >= GUEST_LO && g_sid30_root_cache + 0x98 < GUEST_HI) {
        sid30_force_hide_walk(g_sid30_root_cache, g_sid30_root_cache, 0);
    }
}

static void sid30_apply_sheikah_bg_walk(uint64_t pane, uint64_t root, int depth, bool in_scan) {
    if (depth > 10 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return;
    if (pane == root) {
        g_sid30_root_cache = root;
        *(uint8_t *)(uintptr_t)(root + 0x58) |= 1u;
        if (*(uint8_t *)(uintptr_t)(root + 0x59) == 0) *(uint8_t *)(uintptr_t)(root + 0x59) = 255;
        if (*(uint8_t *)(uintptr_t)(root + 0x5a) == 0) *(uint8_t *)(uintptr_t)(root + 0x5a) = 255;
    } else {
        char pnm[32];
        eui_find_pane_name(pane, pnm);
        uint8_t *fl = (uint8_t *)(uintptr_t)(pane + 0x58);
        uint8_t *al = (uint8_t *)(uintptr_t)(pane + 0x59);
        uint8_t *ga = (uint8_t *)(uintptr_t)(pane + 0x5a);
        if (!strcmp(pnm, "W_Shadow_00")) {
            *fl &= (uint8_t)~1u;
            *al = 0;
            *ga = 0;
            return;
        }
        if (!strcmp(pnm, "Pa_ScanningLine_00")) {
            *fl &= (uint8_t)~1u;
            *al = 0;
            *ga = 0;
            return;
        } else if (in_scan) {
            if (!strcmp(pnm, "N_CaptureText_01") || !strcmp(pnm, "N_Capture_01") ||
                !strcmp(pnm, "P_Sh_00") || !strcmp(pnm, "P_Text_00") ||
                !strcmp(pnm, "T_Title_00") || !strcmp(pnm, "T_LeftText_00") || !strcmp(pnm, "T_RightText_00") ||
                !strcmp(pnm, "Pa_BtnZL_00") || !strcmp(pnm, "Pa_BtnZR_00")) {
                *fl &= (uint8_t)~1u;
                *al = 0;
                *ga = 0;
                return;
            }
            float g = widescreen_factor();
            float dx2 = (isfinite(g) && g > 1.001f && g < 2.2f) ? (1280.0f * (g - 1.0f)) : 0.0f;
            float orig_w = 0.0f;
            if      (!strcmp(pnm, "P_Alb_02"))    orig_w = 855.0f;
            else if (!strcmp(pnm, "P_Alb_09"))    orig_w = 908.0f;
            else if (!strcmp(pnm, "P_Core_01"))   orig_w = 997.0f;
            else if (!strcmp(pnm, "P_Core_06"))   orig_w = 1098.0f;
            else if (!strcmp(pnm, "P_BlurSh_01")) orig_w = 979.0f;
            else if (!strcmp(pnm, "P_BlurSh_06")) orig_w = 1082.0f;
            else if (!strcmp(pnm, "P_Abst_01"))   orig_w = 979.0f;
            else if (!strcmp(pnm, "P_Abst_06"))   orig_w = 1082.0f;
            else if (!strcmp(pnm, "P_Ind_02"))    orig_w = 832.0f;
            else if (!strcmp(pnm, "P_Ind_08"))    orig_w = 1086.0f;
            if (orig_w > 0.0f) {
                *(float *)(uintptr_t)(pane + 0x50) = orig_w + dx2;
            } else if (dx2 > 0.0f &&
                       (!strcmp(pnm, "P_ScanningLine_00") || !strcmp(pnm, "P_WallU_00") || !strcmp(pnm, "P_WallD_00") ||
                        !strcmp(pnm, "P_MoyaU_00") || !strcmp(pnm, "P_MoyaD_00") ||
                        !strcmp(pnm, "P_MoyaU_01") || !strcmp(pnm, "P_MoyaD_01") ||
                        !strcmp(pnm, "T_DecoU_00") || !strcmp(pnm, "T_DecoD_00"))) {
                *(float *)(uintptr_t)(pane + 0x50) = 1280.0f + dx2 + 64.0f;
            } else if (isfinite(g) && g >= 0.55f && g < 0.999f &&
                       (!strcmp(pnm, "P_WallL_00") || !strcmp(pnm, "P_WallR_00") ||
                        !strcmp(pnm, "P_MoyaL_00") || !strcmp(pnm, "P_MoyaR_00"))) {
                *(float *)(uintptr_t)(pane + 0x54) = fmaxf(720.0f, 720.0f / g + 64.0f);
            }
            if (!strncmp(pnm, "P_Wall", 6) || !strncmp(pnm, "P_Moya", 6) ||
                !strcmp(pnm, "P_ScanningLine_00") || !strcmp(pnm, "T_DecoU_00") || !strcmp(pnm, "T_DecoD_00") ||
                !strncmp(pnm, "N_Wall", 6) || !strncmp(pnm, "N_Moya", 6) || !strncmp(pnm, "N_InOut", 7)) {
                *fl |= 1u;
                if (*al == 0) *al = 255;
                if (*ga == 0) *ga = 255;
            }
        } else if (!strcmp(pnm, "N_InOut_00") || !strcmp(pnm, "N_Bg_00")) {
            *fl |= 1u;
            *al = 255;
            *ga = 255;
            *(float *)(uintptr_t)(pane + 0x30) = 0.0f;
            *(float *)(uintptr_t)(pane + 0x34) = 0.0f;
            *(float *)(uintptr_t)(pane + 0x48) = 1.0f;
            *(float *)(uintptr_t)(pane + 0x4c) = 1.0f;
        } else if (!strcmp(pnm, "P_BG_02") || !strcmp(pnm, "P_BG_03") || !strcmp(pnm, "P_Abstract_05")) {
            float g = widescreen_factor();
            if (!isfinite(g) || g < 0.55f) g = 0.55f;
            if (g > 2.2f) g = 2.2f;
            *(float *)(uintptr_t)(pane + 0x50) = fmaxf(1500.0f, 1280.0f * fmaxf(1.0f, g) + 240.0f);
            *(float *)(uintptr_t)(pane + 0x54) = fmaxf(960.0f, 720.0f / fminf(1.0f, g) + 240.0f);
            uint8_t tgt_a = !strcmp(pnm, "P_BG_03") ? 125u : !strcmp(pnm, "P_Abstract_05") ? 80u : 255u;
            *fl |= 1u;
            *al = tgt_a;
            *ga = tgt_a;
        }
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        sid30_apply_sheikah_bg_walk(link - 0x08, root, depth + 1, in_scan);
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
}

static void eui_hide_rstick_guides_walk(uint32_t sid, uint64_t pane, uint64_t parent, uint64_t root, int depth, int *visited,
                                        bool do_log, bool map_open, int pause_tab,
                                        bool in_sensor, bool in_scanline, int *sensor_state) {
    if (depth > 14 || *visited >= 8000 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return;
    (*visited)++;
    if (pane != root) {
        char pnm[32];
        eui_find_pane_name(pane, pnm);
        uint8_t *fl = (uint8_t *)(uintptr_t)(pane + 0x58);
        uint8_t *al = (uint8_t *)(uintptr_t)(pane + 0x59);
        uint8_t *ga = (uint8_t *)(uintptr_t)(pane + 0x5a);

        // 1. AppMapDungeon_00 (sid 34): widen N_Scissor_00 (1100x720 -> 1920x1080) while full 3D map is open
        if (sid == 34 && !strcmp(pnm, "N_Scissor_00")) {
            float *pw = (float *)(uintptr_t)(pane + 0x50);
            float *ph = (float *)(uintptr_t)(pane + 0x54);
            if (map_open) {
                *pw = 1920.0f;
                *ph = 1080.0f;
            } else if (*pw > 1200.0f) {
                *pw = 1100.0f;
                *ph = 720.0f;
            }
        }

        // Skip massive 100%-save AppMap_00 pin/korok/shrine/name subtrees so Pa_SensorIcon_00 is always reached
        if (sid == 42 && !in_sensor &&
            (!strncmp(pnm, "Pa_MapIcon", 10) || !strncmp(pnm, "Pa_Pin", 6) || !strncmp(pnm, "Pa_Stamp", 8) ||
             !strncmp(pnm, "Pa_Name", 7) || !strncmp(pnm, "N_MapIcon", 9) || !strncmp(pnm, "N_Pin", 5) ||
             !strncmp(pnm, "N_Stamp", 7) || !strncmp(pnm, "N_PlaceName", 11) || !strncmp(pnm, "N_Korok", 7))) {
            return;
        }

        // 2. Map Sheikah Sensor (Pa_SensorIcon_00): read live Lv1/Lv2 ON/OFF state & hide corner icon on Map
        bool is_map_sid = (sid == 34 || sid == 42);
        if (is_map_sid && !strcmp(pnm, "Pa_SensorIcon_00")) {
            if (map_open && ((*fl & 1u) != 0) && *al > 0) {
                in_sensor = true;
                if (*sensor_state < 1) *sensor_state = 1;
            } else if (!map_open) {
                in_sensor = true;
            }
        } else if (in_sensor) {
            if (map_open) {
                bool loc_vis = ((*fl & 1u) != 0) && (*al > 0);
                if (loc_vis) {
                    if (!strcmp(pnm, "N_Icon2_00") || !strcmp(pnm, "N_Icon2_01")) *sensor_state = 4;
                    else if (!strcmp(pnm, "N_Icon1_00") || !strcmp(pnm, "N_Icon1_01")) {
                        if (*sensor_state != 4) *sensor_state = 2;
                    } else if (!strcmp(pnm, "N_Icon2Off_00") || !strcmp(pnm, "N_Icon2Off_01") ||
                               !strcmp(pnm, "N_Icon2Off_02") || !strcmp(pnm, "N_Icon2Off_03")) {
                        if (*sensor_state < 2) *sensor_state = 3;
                    } else if (!strcmp(pnm, "N_Icon1Off_00") || !strcmp(pnm, "N_Icon1Off_01")) {
                        if (*sensor_state < 2) *sensor_state = 1;
                    }
                }
                if (!strcmp(pnm, "N_InOut_00") || !strcmp(pnm, "N_Capture_00")) {
                    *fl &= (uint8_t)~1u;
                    *al = 0;
                    *ga = 0;
                }
            } else {
                if (!strcmp(pnm, "N_InOut_00") || !strcmp(pnm, "N_Capture_00")) {
                    *fl |= 1u;
                    if (*al == 0) *al = 255;
                }
            }
        }

        // 2b. DoCommand_00 (sid 12): keep W_BaseY_00 + T_GuideY_* ("Flurry Rush" pill & text) unhidden during act==19,
        //     while suppressing ONLY vanilla Nt_KeyTexY_00/01 quads for custom_hud sword glow overlay
        if (sid == 12) {
            static uint64_t s_flurry_hid_p[2] = {0, 0};
            bool flurry_now = __atomic_load_n(&g_native_flurry_on, __ATOMIC_ACQUIRE) != 0;
            if (!strcmp(pnm, "Nt_KeyTexY_00") || !strcmp(pnm, "Nt_KeyTexY_01")) {
                int yi = !strcmp(pnm, "Nt_KeyTexY_01") ? 1 : 0;
                if (flurry_now) {
                    s_flurry_hid_p[yi] = pane;
                    *fl &= (uint8_t)~1u;
                    *al = 0;
                    *ga = 0;
                } else if (s_flurry_hid_p[yi] == pane) {
                    s_flurry_hid_p[yi] = 0;
                    *fl |= 1u;
                    *al = 255;
                    *ga = 255;
                }
            } else if (flurry_now && (!strcmp(pnm, "N_Y_00") || !strcmp(pnm, "Pa_Y_00") ||
                                      !strcmp(pnm, "N_BtnX_00") || !strcmp(pnm, "W_BaseY_00") ||
                                      !strcmp(pnm, "T_GuideY_01") || !strcmp(pnm, "T_GuideY_00"))) {
                *fl |= 1u;
                if (*al == 0) *al = (!strcmp(pnm, "W_BaseY_00")) ? 200 : 255;
            }
        }
        // 2c. Suppress orphaned cyan/blue glow/blur/light/grad backdrop panes in sid=12/13 when no sibling text is visible
        if ((sid == 12 || sid == 13) && parent >= GUEST_LO && parent + 0x30 < GUEST_HI &&
            (!strncmp(pnm, "P_Glow", 6) || !strncmp(pnm, "P_Light", 7) || !strncmp(pnm, "P_Blur", 6) ||
             !strncmp(pnm, "P_Flash", 7) || !strncmp(pnm, "P_Effect", 8) || !strncmp(pnm, "P_Grad", 6))) {
            bool flurry_keep = (sid == 12 && __atomic_load_n(&g_native_flurry_on, __ATOMIC_ACQUIRE) != 0);
            if (!flurry_keep) {
                bool has_vis_text = false;
                uint64_t psent = parent + 0x20;
                uint64_t plnk = *(const uint64_t *)(uintptr_t)(parent + 0x28);
                for (int k = 0; k < 24 && plnk && plnk != psent; k++) {
                    if (plnk < GUEST_LO + 8 || plnk + 0x10 >= GUEST_HI) break;
                    uint64_t sib = plnk - 0x08;
                    if (sib >= GUEST_LO && sib + 0x60 < GUEST_HI) {
                        char snm[32];
                        eui_find_pane_name(sib, snm);
                        if (snm[0] == 'T' && snm[1] == '_' &&
                            (*(const uint8_t *)(uintptr_t)(sib + 0x58) & 1u) &&
                            *(const uint8_t *)(uintptr_t)(sib + 0x59) > 0) {
                            has_vis_text = true;
                            break;
                        }
                    }
                    plnk = *(const uint64_t *)(uintptr_t)(plnk + 0x08);
                }
                if (!has_vis_text) {
                    *fl &= (uint8_t)~1u;
                    *al = 0;
                    *ga = 0;
                    return;
                }
            }
        }

        // 3. Slate/Scope/Capture cleanups
        bool is_slate_sid = (sid == 30 || sid == 44);
        if (is_slate_sid && !strcmp(pnm, "W_Shadow_00")) {
            float g = widescreen_factor();
            if (!isfinite(g) || g < 0.55f) g = 0.55f;
            if (g > 2.2f) g = 2.2f;
            float *pw = (float *)(uintptr_t)(pane + 0x50);
            float *ph = (float *)(uintptr_t)(pane + 0x54);
            *pw = (g > 1.001f) ? (1280.0f * g + 24.0f) : 1280.0f;
            *ph = (g < 0.999f) ? fmaxf(744.0f, 720.0f / g + 24.0f) : 744.0f;
        }
        if (sid == 37) {
            if (depth == 1 && strcmp(pnm, "N_All_00")) return;
            if (depth == 2 && strcmp(pnm, "Pa_CameraPointer_00")) return;
            if (!strcmp(pnm, "W_Shadow_00")) {
                float g = widescreen_factor();
                if (!isfinite(g) || g < 0.55f) g = 0.55f;
                if (g > 2.2f) g = 2.2f;
                *(float *)(uintptr_t)(pane + 0x50) = (g > 1.001f) ? (1280.0f * g + 120.0f) : 1280.0f;
                *(float *)(uintptr_t)(pane + 0x54) = (g < 0.999f) ? fmaxf(760.0f, 720.0f / g + 80.0f) : 760.0f;
            }
        }
        if (sid == 4 && !strncmp(pnm, "Nt_CameraShotPart_", 18)) {
            float g = widescreen_factor();
            if (isfinite(g) && g > 1.001f && g < 2.2f) {
                float s = 960.0f * g + 160.0f;
                *(float *)(uintptr_t)(pane + 0x50) = s;
                *(float *)(uintptr_t)(pane + 0x54) = s;
            }
        }
        if (sid == 42 && (!strcmp(pnm, "N_Cut_00") || !strcmp(pnm, "N_Cut_01"))) {
            static uint64_t s_ncut_p[2] = {0, 0};
            static float s_ncut_w[2] = {0.0f, 0.0f}, s_ncut_h[2] = {0.0f, 0.0f};
            int ci = !strcmp(pnm, "N_Cut_01") ? 1 : 0;
            float *pw = (float *)(uintptr_t)(pane + 0x50);
            float *ph = (float *)(uintptr_t)(pane + 0x54);
            bool keep_map_cut = map_open || (framepace_paused() && framepace_screen_active_190(44));
            if (keep_map_cut) {
                if (s_ncut_p[ci] != pane && *pw > 1.0f && *pw < 1450.0f) {
                    s_ncut_p[ci] = pane;
                    s_ncut_w[ci] = *pw;
                    s_ncut_h[ci] = *ph;
                }
                float g = widescreen_factor();
                if (!isfinite(g) || g < 0.55f) g = 0.55f;
                if (g > 2.2f) g = 2.2f;
                float base_h = ci ? 1500.0f : 960.0f;
                *pw = fmaxf(1500.0f, 1280.0f * fmaxf(1.0f, g) + 240.0f);
                *ph = fmaxf(base_h, 720.0f / fminf(1.0f, g) + 240.0f);
            } else if (s_ncut_p[ci] == pane && s_ncut_w[ci] > 1.0f) {
                *pw = s_ncut_w[ci];
                *ph = s_ncut_h[ci];
            }
        } else if (sid == 42 && !strcmp(pnm, "W_Shadow_00")) {
            float g = widescreen_factor();
            if (!isfinite(g) || g < 0.55f) g = 0.55f;
            if (g > 2.2f) g = 2.2f;
            *(float *)(uintptr_t)(pane + 0x50) = fmaxf(1500.0f, 1280.0f * fmaxf(1.0f, g) + 240.0f);
            *(float *)(uintptr_t)(pane + 0x54) = (g < 0.999f) ? fmaxf(960.0f, 720.0f / g + 240.0f) : 960.0f;
        }
        if ((sid == 4 && (!strcmp(pnm, "W_Shadow_00") || !strcmp(pnm, "N_Scissor_00"))) ||
            (sid == 44 && (!strcmp(pnm, "P_BG_02") || !strcmp(pnm, "P_BG_03") || !strcmp(pnm, "P_Abstract_05"))) ||
            ((sid == 52 || sid == 55 || sid == 56) &&
             (!strcmp(pnm, "W_Shadow_00") || !strcmp(pnm, "W_BlackBG_00") || !strcmp(pnm, "P_BlackBG_00") ||
              !strcmp(pnm, "W_Bg_00") || !strcmp(pnm, "P_Bg_00") || !strcmp(pnm, "P_Base_00")))) {
            float g = widescreen_factor();
            if (!isfinite(g) || g < 0.55f) g = 0.55f;
            if (g > 2.2f) g = 2.2f;
            float *pw = (float *)(uintptr_t)(pane + 0x50);
            float *ph = (float *)(uintptr_t)(pane + 0x54);
            if (sid == 4 || sid == 44 || (*pw >= 1200.0f && *ph >= 600.0f)) {
                *pw = fmaxf(1500.0f, 1280.0f * fmaxf(1.0f, g) + 240.0f);
                *ph = fmaxf(960.0f, 720.0f / fminf(1.0f, g) + 240.0f);
            }
        } else if (sid == 44 && !strcmp(pnm, "W_Shadow_00")) {
            *fl &= (uint8_t)~1u;
            *al = 0;
            *ga = 0;
            return;
        }

        if ((is_slate_sid || sid == 4 || sid == 37) && !strcmp(pnm, "Pa_ScanningLine_00")) {
            in_scanline = true;
        } else if (in_scanline) {
            if (sid == 4 || sid == 37 || is_slate_sid) {
                float g = widescreen_factor();
                float dx2 = (isfinite(g) && g > 1.001f && g < 2.2f) ? (1280.0f * (g - 1.0f)) : 0.0f;
                float orig_w = 0.0f;
                if      (!strcmp(pnm, "P_Alb_02"))    orig_w = 855.0f;
                else if (!strcmp(pnm, "P_Alb_09"))    orig_w = 908.0f;
                else if (!strcmp(pnm, "P_Core_01"))   orig_w = 997.0f;
                else if (!strcmp(pnm, "P_Core_06"))   orig_w = 1098.0f;
                else if (!strcmp(pnm, "P_BlurSh_01")) orig_w = 979.0f;
                else if (!strcmp(pnm, "P_BlurSh_06")) orig_w = 1082.0f;
                else if (!strcmp(pnm, "P_Abst_01"))   orig_w = 979.0f;
                else if (!strcmp(pnm, "P_Abst_06"))   orig_w = 1082.0f;
                else if (!strcmp(pnm, "P_Ind_02"))    orig_w = 832.0f;
                else if (!strcmp(pnm, "P_Ind_08"))    orig_w = 1086.0f;
                if (orig_w > 0.0f) {
                    *(float *)(uintptr_t)(pane + 0x50) = orig_w + dx2;
                } else if (is_slate_sid && !strcmp(pnm, "P_ScanningLine_00")) {
                    float gw = (isfinite(g) && g >= 0.55f && g <= 2.2f) ? g : 1.0f;
                    *(float *)(uintptr_t)(pane + 0x50) = fmaxf(1500.0f, 1280.0f * fmaxf(1.0f, gw) + 240.0f);
                    *(float *)(uintptr_t)(pane + 0x54) = fmaxf(960.0f, 720.0f / fminf(1.0f, gw) + 240.0f);
                } else if ((sid == 4 || sid == 37 || is_slate_sid) && dx2 > 0.0f &&
                           (!strcmp(pnm, "P_ScanningLine_00") || !strcmp(pnm, "P_WallU_00") || !strcmp(pnm, "P_WallD_00") ||
                            !strcmp(pnm, "P_MoyaU_00") || !strcmp(pnm, "P_MoyaD_00") ||
                            !strcmp(pnm, "P_MoyaU_01") || !strcmp(pnm, "P_MoyaD_01") ||
                            !strcmp(pnm, "T_DecoU_00") || !strcmp(pnm, "T_DecoD_00"))) {
                    *(float *)(uintptr_t)(pane + 0x50) = 1280.0f + dx2 + 64.0f;
                } else if (is_slate_sid && isfinite(g) && g >= 0.55f && g < 0.999f &&
                           (!strcmp(pnm, "P_WallL_00") || !strcmp(pnm, "P_WallR_00") ||
                            !strcmp(pnm, "P_MoyaL_00") || !strcmp(pnm, "P_MoyaR_00"))) {
                    *(float *)(uintptr_t)(pane + 0x54) = fmaxf(720.0f, 720.0f / g + 64.0f);
                }
            }
            if (is_slate_sid &&
                (!strcmp(pnm, "N_CaptureText_01") || !strcmp(pnm, "N_Capture_01") ||
                 !strcmp(pnm, "P_Sh_00") || !strcmp(pnm, "P_Text_00") ||
                 !strcmp(pnm, "T_Title_00") || !strcmp(pnm, "T_LeftText_00") || !strcmp(pnm, "T_RightText_00") ||
                 !strcmp(pnm, "Pa_BtnZL_00") || !strcmp(pnm, "Pa_BtnZR_00") ||
                 !strcmp(pnm, "N_Deco_00") || !strcmp(pnm, "P_WallU_00") || !strcmp(pnm, "P_WallD_00") ||
                 !strcmp(pnm, "P_MoyaU_00") || !strcmp(pnm, "P_MoyaD_00") ||
                 !strcmp(pnm, "P_MoyaU_01") || !strcmp(pnm, "P_MoyaD_01"))) {
                *fl &= (uint8_t)~1u;
                *al = 0;
                *ga = 0;
                return;
            }
        }
        if ((sid == 31 || sid == 32 || sid == 44) &&
            (!strcmp(pnm, "N_Scissor_00") || !strcmp(pnm, "N_Cut_00") || !strcmp(pnm, "N_Cut_01"))) {
            float *pw = (float *)(uintptr_t)(pane + 0x50);
            float *ph = (float *)(uintptr_t)(pane + 0x54);
            if (*pw >= 1200.0f && *ph >= 600.0f) {
                float g = widescreen_factor();
                if (!isfinite(g) || g < 0.55f) g = 0.55f;
                if (g > 2.2f) g = 2.2f;
                *pw = fmaxf(1500.0f, 1280.0f * fmaxf(1.0f, g) + 240.0f);
                *ph = fmaxf(960.0f, 720.0f / fminf(1.0f, g) + 240.0f);
            }
        }
        if (sid == 33 || sid == 32) {
            if (sid == 33 && (!strcmp(pnm, "N_MapPos_00") || !strcmp(pnm, "Pa_SensorIcon_00"))) {
                *fl &= (uint8_t)~1u;
                *al = 0;
                *ga = 0;
                return;
            }
            if (!strcmp(pnm, "Pa_ArrowL_00") || !strcmp(pnm, "Pa_ArrowR_00")) {
                *(float *)(uintptr_t)(pane + 0x30) = (pnm[8] == 'L') ? -598.0f : 598.0f;
            }
        }
        if (sid == 45 && !strcmp(pnm, "P_Grad_00")) {
            float g = widescreen_factor();
            if (!isfinite(g) || g < 0.55f) g = 1.0f;
            if (g > 2.2f) g = 2.2f;
            float span = fmaxf(1500.0f, fmaxf(1280.0f * fmaxf(1.0f, g), 720.0f / fminf(1.0f, g)) + 320.0f);
            *(float *)(uintptr_t)(pane + 0x50) = span;
            *(float *)(uintptr_t)(pane + 0x54) = span;
        }
        if (sid == 46 && (!strcmp(pnm, "N_CaptureSlideR_00") || !strcmp(pnm, "N_CaptureSlideR_01") ||
                          !strcmp(pnm, "P_CaptureSlideR_00") || !strcmp(pnm, "P_CaptureSlideR_01"))) {
            *fl &= (uint8_t)~1u;
            *al = 0;
            *ga = 0;
            return;
        }
        if (sid == 47) {
            if (!strcmp(pnm, "T_Title_01") ||
                !strcmp(pnm, "N_CaptureSlideInfoR_00") || !strcmp(pnm, "N_CaptureSlideInfoR_01") ||
                !strcmp(pnm, "P_CaptureSlideR_00") || !strcmp(pnm, "P_CaptureSlideR_01") ||
                ((!strcmp(pnm, "W_Base_01") || !strcmp(pnm, "W_Base_02")) && *(const float *)(uintptr_t)(pane + 0x50) >= 650.0f)) {
                *fl &= (uint8_t)~1u;
                *al = 0;
                *ga = 0;
                return;
            }
            bool is_info_chrome = (!strcmp(pnm, "N_InOut_01") || !strcmp(pnm, "N_Align_01") ||
                                   !strcmp(pnm, "P_Icon_00") || !strcmp(pnm, "T_Rupee_00") ||
                                   !strcmp(pnm, "T_Title_00") || !strcmp(pnm, "N_TitleBar_00") ||
                                   !strncmp(pnm, "Pa_Heart", 8));
            if (is_info_chrome) {
                int pt = dt_native_peek_pause_target();
                bool hide_info = (pt == 1 || pt == 2) || (pt < 0 && (pause_tab == 0 || pause_tab == 2));
                if (hide_info) {
                    *fl &= (uint8_t)~1u;
                    *al = 0;
                    *ga = 0;
                    return;
                } else if (pt == 0 || pause_tab == 1) {
                    *fl |= 1u;
                    if (*al == 0) *al = (!strcmp(pnm, "T_Title_00") ? 200 : 255);
                }
            }
        }

        // 4. Right-stick / L-R / Back button guide suppression
        bool is_rguide = (!strncmp(pnm, "N_RGuide", 8) ||
                          !strncmp(pnm, "Sd_RstickArrow", 14) ||
                          !strncmp(pnm, "Pa_RGuide", 9) ||
                          !strncmp(pnm, "Pa_RotateGuide", 14) ||
                          !strncmp(pnm, "N_RStick", 8) ||
                          !strncmp(pnm, "P_RStick", 8) ||
                          !strncmp(pnm, "Pa_RStick", 9) ||
                          !strncmp(pnm, "Pa_Rstick", 9) ||
                          ((sid == 46 || sid == 47) &&
                           (!strncmp(pnm, "Pa_BtnL_", 8) || !strncmp(pnm, "Pa_BtnR_", 8) ||
                            !strncmp(pnm, "Pa_BtnZL", 8) || !strncmp(pnm, "Pa_BtnZR", 8) ||
                            !strncmp(pnm, "T_BtnL_", 7)  || !strncmp(pnm, "T_BtnR_", 7)  ||
                            !strncmp(pnm, "T_LeftText", 10) || !strncmp(pnm, "T_RightText", 11) ||
                            (sid == 47 && (!strncmp(pnm, "P_ScrollBar_00", 14) || !strncmp(pnm, "P_Shadow_0", 10))))) ||
                          ((sid == 19 || sid == 20 || sid == 21 || sid == 23) && !strncmp(pnm, "Pa_BackBtn", 10)));
        if (do_log && sid == 33 && (strstr(pnm, "Guide") || strstr(pnm, "Stick") || strstr(pnm, "Arw"))) {
            LOG("[rguide-probe] sid=33 name=%s pane=%llx\n", pnm, (unsigned long long)pane);
        }
        if (is_rguide) {
            *fl &= (uint8_t)~1u;
            *al = 0;
            *ga = 0;
            return;
        }
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        eui_hide_rstick_guides_walk(sid, link - 0x08, pane, root, depth + 1, visited, do_log,
                                    map_open, pause_tab, in_sensor, in_scanline, sensor_state);
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
}

static uint64_t eui_parts_subroot_190(uint64_t pane);
static int s_bg_hide_log_n = 0;
static int s_pause_pane_diag_n = 0;

static void eui_hide_fullscreen_bg_walk(uint32_t sid, uint64_t pane, uint64_t root, int depth, int *visited) {
    if (depth > 12 || *visited >= 800 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return;
    (*visited)++;
    char pnm[32];
    eui_find_pane_name(pane, pnm);
    if (pane != root) {
        // Skip massive item-slot subtrees so we always reach backdrop panes
        if (!strncmp(pnm, "Pa_Item", 7) || !strncmp(pnm, "N_Item", 6) || !strncmp(pnm, "Pa_Slot", 7) ||
            !strncmp(pnm, "Pa_Tab", 6) || !strncmp(pnm, "Pa_Icon", 7))
            return;
        float w = *(const float *)(uintptr_t)(pane + 0x50);
        float h = *(const float *)(uintptr_t)(pane + 0x54);
        float m00 = *(const float *)(uintptr_t)(pane + 0x70);
        float m01 = *(const float *)(uintptr_t)(pane + 0x74);
        float m10 = *(const float *)(uintptr_t)(pane + 0x80);
        float m11 = *(const float *)(uintptr_t)(pane + 0x84);
        bool dims_ok = isfinite(w) && isfinite(h) && isfinite(m00) && isfinite(m01) && isfinite(m10) && isfinite(m11);
        float aw = dims_ok ? fabsf(w) * hypotf(m00, m01) : 0.0f;
        float ah = dims_ok ? fabsf(h) * hypotf(m10, m11) : 0.0f;
        bool bg_name = (strstr(pnm, "BG") || strstr(pnm, "Bg") || strstr(pnm, "Base") ||
                        strstr(pnm, "Paper") || strstr(pnm, "White") || strstr(pnm, "Cream"));
        bool is_container = (pnm[0] == 'N' && pnm[1] == '_') || (pnm[0] == 'T' && pnm[1] == '_') ||
                            (pnm[0] == 'P' && pnm[1] == 'a' && pnm[2] == '_');
        uint8_t *fl = (uint8_t *)(uintptr_t)(pane + 0x58);
        uint8_t *al = (uint8_t *)(uintptr_t)(pane + 0x59);
        uint8_t *ga = (uint8_t *)(uintptr_t)(pane + 0x5a);
        if (dims_ok && !is_container && s_pause_pane_diag_n < 15 &&
            ((aw >= 500.0f && ah >= 300.0f) || (bg_name && aw >= 300.0f && ah >= 200.0f)) &&
            ((*fl & 1u) != 0 && *al > 0)) {
            s_pause_pane_diag_n++;
            LOG("[pause-pane-diag] sid=%u name=%s pane=%llx wh=(%.0f,%.0f) gwh=(%.0f,%.0f) fl=%u al=%u ga=%u\n",
                sid, pnm, (unsigned long long)pane, w, h, aw, ah, *fl, *al, *ga);
        }
        bool can_hide_type = (pnm[0] == 'P' && pnm[1] == '_') || (pnm[0] == 'W' && pnm[1] == '_') ||
                             (!is_container && bg_name);
        if (dims_ok && can_hide_type && (sid == 46 || sid == 47)) {
            if ((aw >= 1000.0f && ah >= 540.0f) || (sid == 47 && aw >= 600.0f && ah >= 400.0f && bg_name)) {
                if ((*fl & 1u) != 0 || *al != 0 || *ga != 0) {
                    *fl &= (uint8_t)~1u;
                    *al = 0;
                    *ga = 0;
                    if (s_bg_hide_log_n < 20) {
                        s_bg_hide_log_n++;
                        LOG("[bg-hide] sid=%u name=%s pane=%llx wh=(%.0f,%.0f) gwh=(%.0f,%.0f)\n",
                            sid, pnm, (unsigned long long)pane, w, h, aw, ah);
                    }
                }
                return;
            }
        }
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        eui_hide_fullscreen_bg_walk(sid, link - 0x08, root, depth + 1, visited);
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
    // Also descend into Pa_* Parts sub-layouts in case the cream-white pane lives inside a Parts layout
    if (pnm[0] == 'P' && pnm[1] == 'a' && pnm[2] == '_') {
        uint64_t sub_root = eui_parts_subroot_190(pane);
        if (sub_root && sub_root != pane && sub_root != root) {
            eui_hide_fullscreen_bg_walk(sid, sub_root, root, depth + 1, visited);
        }
    }
}

static void eui_strip_pause_white_bg_scr(uint32_t sid, uint64_t scr) {
    if ((sid != 29 && sid != 46 && sid != 47) || scr < GUEST_LO || scr + 0x100 >= GUEST_HI) return;
    uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
    if (st != 1 && st != 2) return;
    uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
    if (lyt < GUEST_LO || lyt + 0x20 >= GUEST_HI) return;
    uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
    if (root < GUEST_LO || root + 0x98 >= GUEST_HI) return;
    int visited = 0;
    eui_hide_fullscreen_bg_walk(sid, root, root, 0, &visited);
}

static void eui_strip_pause_white_bg(void) {
    uint64_t sm_ptr = MAIN_BASE + 0x1d66d58ull;
    if (sm_ptr < GUEST_LO || sm_ptr + 8 >= GUEST_HI) return;
    uint64_t holder = *(const uint64_t *)(uintptr_t)sm_ptr;
    if (holder < GUEST_LO || holder + 8 >= GUEST_HI) return;
    uint64_t sm = *(const uint64_t *)(uintptr_t)holder;
    if (sm < GUEST_LO || sm + 0x38 >= GUEST_HI) return;
    uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
    uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
    if (cnt <= 47 || arr < GUEST_LO || arr + 48 * 8ull >= GUEST_HI) return;
    const uint32_t sids[3] = {29, 47, 46};
    for (int k = 0; k < 3; k++) {
        uint64_t scr = *(const uint64_t *)(uintptr_t)(arr + sids[k] * 8ull);
        eui_strip_pause_white_bg_scr(sids[k], scr);
    }
}

static void eui_hide_rstick_guides(void) {
    uint64_t sm_ptr = MAIN_BASE + 0x1d66d58ull;
    if (sm_ptr < GUEST_LO || sm_ptr + 8 >= GUEST_HI) return;
    uint64_t holder = *(const uint64_t *)(uintptr_t)sm_ptr;
    if (holder < GUEST_LO || holder + 8 >= GUEST_HI) return;
    uint64_t sm = *(const uint64_t *)(uintptr_t)holder;
    if (sm < GUEST_LO || sm + 0x38 >= GUEST_HI) return;
    uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
    uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
    if (cnt <= 47 || arr < GUEST_LO || arr + 48 * 8ull >= GUEST_HI) return;

    bool map_open = framepace_paused() && framepace_screen_active_190(44) && (framepace_slate_tab_190() == 1);
    int pause_tab = dt_native_get_pause_tab();
    int sensor_state = 0;

    const uint32_t sids[20] = {4, 12, 19, 20, 21, 23, 30, 31, 32, 33, 34, 37, 42, 44, 45, 46, 47, 52, 55, 56};
    for (int k = 0; k < 20; k++) {
        uint32_t sid = sids[k];
        if (sid >= cnt || arr + (sid + 1) * 8ull >= GUEST_HI) continue;
        uint64_t scr = *(const uint64_t *)(uintptr_t)(arr + sid * 8ull);
        if (scr < GUEST_LO || scr + 0x100 >= GUEST_HI) continue;
        uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
        if (st != 1 && st != 2 && !(sid == 30 && st == 3)) continue;
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt < GUEST_LO || lyt + 0x20 >= GUEST_HI) continue;
        uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
        bool do_log = true;
        for (int i = 0; i < g_rguide_logged_n; i++) if (g_rguide_logged_scrs[i] == scr) { do_log = false; break; }
        if (do_log && g_rguide_logged_n < 8) g_rguide_logged_scrs[g_rguide_logged_n++] = scr;
        if (sid == 30) {
            if (root >= GUEST_LO && root + 0x98 < GUEST_HI) g_sid30_root_cache = root;
            if (native_want_sid30_sheikah_bg_190())
                sid30_apply_sheikah_bg_walk(root, root, 0, false);
            else
                sid30_force_hide_walk(root, root, 0);
            continue;
        }
        int visited = 0;
        eui_hide_rstick_guides_walk(sid, root, 0, root, 0, &visited, do_log, map_open, pause_tab, false, false, &sensor_state);
    }
    widescreen_set_map_sensor_state(map_open ? sensor_state : 0);
}

static int eui_button_rect(uint32_t sid, uint64_t hb, float *bx0, float *by0, float *bx1, float *by1,
                           float *spoof_x, float *spoof_y) {
    uint64_t hit_pane = *(const uint64_t *)(uintptr_t)(hb + 0x58);
    float hx0, hy0, hx1, hy1, hcx, hcy;
    if (!eui_pane_rect(hit_pane, &hx0, &hy0, &hx1, &hy1, &hcx, &hcy)) return 0;
    *spoof_x = hcx;
    *spoof_y = hcy;

    if (hx1 >= -650.0f && hx0 <= 650.0f && hy1 >= -370.0f && hy0 <= 370.0f &&
        (hx1 - hx0) >= 20.0f && (hy1 - hy0) >= 16.0f) {
        *bx0 = hx0; *by0 = hy0; *bx1 = hx1; *by1 = hy1;
        return 1;
    }
    if (sid == 1 && hcx > 650.0f && hcy <= 20.0f && hcy >= -260.0f) {
        *bx0 = 330.0f; *bx1 = 625.0f;
        *by0 = hcy - 19.5f; *by1 = hcy + 19.5f;
        return 3;
    }
    uint64_t layout = *(const uint64_t *)(uintptr_t)(hb + 0x20);
    if (layout >= GUEST_LO && layout + 0x20 < GUEST_HI) {
        uint64_t root = *(const uint64_t *)(uintptr_t)(layout + 0x18);
        float rx0, ry0, rx1, ry1;
        if (eui_pane_rect(root, &rx0, &ry0, &rx1, &ry1, NULL, NULL) &&
            rx1 >= -650.0f && rx0 <= 650.0f && ry1 >= -370.0f && ry0 <= 370.0f &&
            (rx1 - rx0) >= 20.0f && (rx1 - rx0) <= 620.0f &&
            (ry1 - ry0) >= 16.0f && (ry1 - ry0) <= 180.0f) {
            *bx0 = rx0; *by0 = ry0; *bx1 = rx1; *by1 = ry1;
            return 2;
        }
    }
    return 0;
}

static void eui_cap_dump_pane(FILE *f, uint64_t pane, int depth, int *cnt) {
    if (depth > 8 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return;
    float _cw = *(const float *)(uintptr_t)(pane + 0x50);
    float _ch = *(const float *)(uintptr_t)(pane + 0x54);
    bool _big = (isfinite(_cw) && isfinite(_ch) && fabsf(_cw) >= 480.0f && fabsf(_ch) >= 280.0f);
    if (*cnt >= 220 && !_big) return;
    (*cnt)++;
    float w = *(const float *)(uintptr_t)(pane + 0x50);
    float h = *(const float *)(uintptr_t)(pane + 0x54);
    float m00 = *(const float *)(uintptr_t)(pane + 0x70), tx = *(const float *)(uintptr_t)(pane + 0x7c);
    float m11 = *(const float *)(uintptr_t)(pane + 0x84), ty = *(const float *)(uintptr_t)(pane + 0x8c);
    uint8_t fl = *(const uint8_t *)(uintptr_t)(pane + 0x58);
    uint8_t al = *(const uint8_t *)(uintptr_t)(pane + 0x59);
    uint8_t ga = *(const uint8_t *)(uintptr_t)(pane + 0x5a);
    char pnm[32];
    eui_find_pane_name(pane, pnm);
    if ((fl & 1u) && (al > 0 || depth <= 2)) {
        for (int k = 0; k < depth; k++) fputs("  ", f);
        fprintf(f, "pane=%llx name=%-24s wh=(%.0f,%.0f) pos=(%.0f,%.0f) sc=(%.2f,%.2f) fl=0x%02x a=%u/%u\n",
                (unsigned long long)pane, pnm, w, h, tx, ty, m00, m11, fl, al, ga);
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        eui_cap_dump_pane(f, link - 0x08, depth + 1, cnt);
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
}

static void eui_cap_scan_textures(FILE *f, uint64_t scr) {
    uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
    if (lyt < GUEST_LO || lyt + 0x50 >= GUEST_HI) return;
    int found = 0;
    for (int off = 0x10; off <= 0x48 && found < 24; off += 8) {
        uint64_t ptr = *(const uint64_t *)(uintptr_t)(lyt + off);
        if (ptr < GUEST_LO || ptr + 0x400 >= GUEST_HI) continue;
        const uint8_t *p = (const uint8_t *)(uintptr_t)ptr;
        if (memcmp(p, "FLYT", 4) == 0 || memcmp(p, "BNTX", 4) == 0) {
            fprintf(f, "  [res_blob] lyt+0x%x -> %.4s @ %llx\n", off, (const char *)p, (unsigned long long)ptr);
            found++;
        }
    }
}

static void eui_check_capture_dump(uint64_t pf) {
    if (!dt_screen_cap_take()) return;

    const char *root_dir = "/storage/emulated/0/Download/BOTWRecompHotfix/captures";
    mkdir(root_dir, 0755);
    char cap_dir[256], rep_path[300], toast[64];
    time_t ts = time(NULL);
    snprintf(cap_dir, sizeof cap_dir, "%s/cap_%lld", root_dir, (long long)ts);
    mkdir(cap_dir, 0755);
    snprintf(rep_path, sizeof rep_path, "%s/capture_report.txt", cap_dir);
    FILE *f = fopen(rep_path, "w");
    if (!f) { dt_screen_cap_set_toast("CAPTURE FAILED"); return; }

    fprintf(f, "=== BOTWRecompAndroid Screen Capture (pf=%llu, ts=%lld) ===\n",
            (unsigned long long)pf, (long long)ts);
    fprintf(f, "paused=%d slate_tab=%d pause_scr=%llx\n",
            framepace_paused() ? 1 : 0, framepace_slate_tab_190(), (unsigned long long)g_pause_scr_190);
    if (g_pause_scr_190 >= GUEST_LO && g_pause_scr_190 + 0x3c00 < GUEST_HI) {
        fprintf(f, "PauseMenu: tab(0x3a48)=%u cat(0x3a10)=%u page(0x365c)=%u\n",
                *(const uint32_t *)(uintptr_t)(g_pause_scr_190 + 0x3a48),
                *(const uint32_t *)(uintptr_t)(g_pause_scr_190 + 0x3a10),
                *(const uint32_t *)(uintptr_t)(g_pause_scr_190 + 0x365c));
    }

    uint64_t sm_ptr = MAIN_BASE + 0x1e374b8ull;
    uint64_t sm = (sm_ptr >= GUEST_LO && sm_ptr + 8 < GUEST_HI) ? *(const uint64_t *)(uintptr_t)sm_ptr : 0;
    if (sm >= GUEST_LO && sm + 0x38 < GUEST_HI) {
        uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
        uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
        if (cnt > 120) cnt = 120;
        for (uint32_t sid = 0; sid < cnt; sid++) {
            if (arr < GUEST_LO || arr + sid * 8 + 8 >= GUEST_HI) break;
            uint64_t scr = *(const uint64_t *)(uintptr_t)(arr + sid * 8ull);
            if (scr < GUEST_LO || scr + 0x1cf0 >= GUEST_HI) continue;
            uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
            if (st != 1 && st != 2) continue;
            uint8_t f104 = *(const uint8_t *)(uintptr_t)(scr + 0x104);
            uint8_t f1ce0 = *(const uint8_t *)(uintptr_t)(scr + 0x1ce0);
            fprintf(f, "\n--- SCREEN sid=%u state=%u scr=%llx f104=%u f1ce0=%u ---\n",
                    sid, st, (unsigned long long)scr, f104, f1ce0);
            eui_cap_scan_textures(f, scr);
            uint64_t hm = *(const uint64_t *)(uintptr_t)(scr + 0x38);
            if (hm >= GUEST_LO && hm + 0x40 < GUEST_HI) {
                uint64_t head = hm + 0x8, pend = *(const uint64_t *)(uintptr_t)(hm + 0x10);
                if (pend != head && pend >= GUEST_LO && pend < GUEST_HI) {
                    uint64_t cur = head; int bi = 0;
                    for (int g = 0; g < 128; g++) {
                        uint64_t nxt = *(const uint64_t *)(uintptr_t)cur;
                        if (!nxt || nxt == head || nxt < GUEST_LO || nxt + 0x60 >= GUEST_HI) break;
                        uint64_t hb = nxt - 0x8;
                        uint16_t fl = *(const uint16_t *)(uintptr_t)(hb + 0x3a);
                        float bx0, by0, bx1, by1, sx, sy;
                        int md = eui_button_rect(sid, hb, &bx0, &by0, &bx1, &by1, &sx, &sy);
                        if (md > 0 && bi < 48) {
                            fprintf(f, "  [BTN %2d] hb=%llx fl=0x%04x bit4=%d m=%d rect=(%.0f..%.0f, %.0f..%.0f) spoof=(%.0f,%.0f)\n",
                                    bi++, (unsigned long long)hb, fl, (fl & 0x10) ? 1 : 0, md, bx0, bx1, by0, by1, sx, sy);
                        }
                        if (nxt == pend) break;
                        cur = nxt;
                    }
                }
            }
            uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
            if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
                uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
                int pcnt = 0;
                eui_cap_dump_pane(f, root, 0, &pcnt);
            }
        }
    }
    fclose(f);
    snprintf(toast, sizeof toast, "CAPTURED: cap_%lld", (long long)ts);
    dt_screen_cap_set_toast(toast);
    LOG("[capture] saved %s\n", rep_path);
}

static bool eui_is_world_hud_sid(uint32_t sid) {
    return sid == 0 || sid == 2 || sid == 3 || sid == 12 || sid == 13 ||
           sid == 29 || sid == 30 || sid == 37 || sid == 45 ||
           sid == 68 || sid == 78 || sid == 82 || sid == 84;
}

static bool eui_is_non_closable_sid(uint32_t sid) {
    if (eui_is_world_hud_sid(sid)) return true;
    return sid == 1 || sid == 4 ||
           sid == 11 || sid == 17 || sid == 18 || sid == 41 || sid == 51 || sid == 74 || sid == 76 ||
           sid == 31 || sid == 32 || sid == 33 || sid == 34 ||
           sid == 42 || sid == 46 || sid == 47 ||
           sid == 69 || sid == 75 || sid == 86 || sid == 89;
}

static void eui_sync_pause_and_link_yaw(void) {
    {
        int ccat_val = -1;
        if (framepace_screen_active_190(33)) {
            uint64_t holder = *(const uint64_t *)(uintptr_t)(MAIN_BASE + 0x1d66d58ull);
            uint64_t mgr = (holder >= GUEST_LO && holder + 8 < GUEST_HI) ? *(const uint64_t *)(uintptr_t)holder : 0;
            if (mgr >= GUEST_LO && mgr + 0x40 < GUEST_HI) {
                uint32_t cnt = *(const uint32_t *)(uintptr_t)(mgr + 0x28);
                uint64_t arr = *(const uint64_t *)(uintptr_t)(mgr + 0x30);
                if (arr >= GUEST_LO && cnt > 33 && cnt < 128 && arr + 34 * 8 < GUEST_HI) {
                    uint64_t cscr = *(const uint64_t *)(uintptr_t)(arr + 33 * 8);
                    if (cscr >= GUEST_LO && cscr + 0x3680 < GUEST_HI && *(const uint8_t *)(uintptr_t)(cscr + 0xfe) == 2) {
                        uint64_t gctrl = *(const uint64_t *)(uintptr_t)(cscr + 0x3670);
                        if (gctrl >= GUEST_LO && gctrl + 0x2ec < GUEST_HI) {
                            uint32_t cc = *(const uint32_t *)(uintptr_t)(gctrl + 0x2e4);
                            if (cc <= 4) ccat_val = (int)cc;
                        }
                    }
                }
            }
        }
        dt_native_set_comp_cat(ccat_val);
        int c_sensor = 0, c_detail = 0, a_detail = 0, s_lock = 0, has_sp = 0, c_can_tgt = 0;
        if (g_game_version == 190 && MAIN_BASE) {
            uint64_t pb_mode_addr = MAIN_BASE + 0x1e2bc50ull;
            if ((dt_native_peek_slate_target() >= 0 || dt_native_peek_pause_target() >= 0) &&
                pb_mode_addr >= GUEST_LO && pb_mode_addr + 4 < GUEST_HI &&
                *(const uint32_t *)(uintptr_t)pb_mode_addr == 3u) {
                *(uint32_t *)(uintptr_t)pb_mode_addr = 0u;
            }
            if (framepace_screen_active_190(33)) {
                if (pb_mode_addr >= GUEST_LO && pb_mode_addr + 4 < GUEST_HI) {
                    if (*(const uint32_t *)(uintptr_t)pb_mode_addr == 3u) c_sensor = 1;
                }
                uint64_t holder = *(const uint64_t *)(uintptr_t)(MAIN_BASE + 0x1d66d58ull);
                uint64_t mgr = (holder >= GUEST_LO && holder + 8 < GUEST_HI) ? *(const uint64_t *)(uintptr_t)holder : 0;
                if (mgr >= GUEST_LO && mgr + 0x40 < GUEST_HI) {
                    uint32_t cnt = *(const uint32_t *)(uintptr_t)(mgr + 0x28);
                    uint64_t arr = *(const uint64_t *)(uintptr_t)(mgr + 0x30);
                    if (arr >= GUEST_LO && cnt > 33 && cnt < 128 && arr + 34 * 8 < GUEST_HI) {
                        uint64_t cscr = *(const uint64_t *)(uintptr_t)(arr + 33 * 8);
                        if (cscr >= GUEST_LO && cscr + 0x3650 < GUEST_HI) {
                            uint64_t anim = *(const uint64_t *)(uintptr_t)(cscr + 0x3640);
                            if (anim >= GUEST_LO && anim + 0x28 < GUEST_HI) {
                                float af = *(const float *)(uintptr_t)(anim + 0x20);
                                if (isfinite(af) && af > 0.01f) c_detail = 1;
                            }
                            if (c_detail) {
                                c_can_tgt = 1;
                            } else if (cscr + 0x3678 < GUEST_HI) {
                                uint64_t gctrl = *(const uint64_t *)(uintptr_t)(cscr + 0x3670);
                                if (gctrl >= GUEST_LO && gctrl + 0x2f8 < GUEST_HI) {
                                    int32_t gcat = *(const int32_t *)(uintptr_t)(gctrl + 0x2e4);
                                    int32_t git  = *(const int32_t *)(uintptr_t)(gctrl + 0x2ec);
                                    if (gcat >= 0 && gcat < 5 && git >= 0) {
                                        uint64_t base_addr = MAIN_BASE + 0x1e2afc8ull + (uint64_t)gcat * 4ull;
                                        if (base_addr >= GUEST_LO && base_addr + 4 < GUEST_HI) {
                                            uint32_t eidx = *(const uint32_t *)(uintptr_t)base_addr + (uint32_t)git;
                                            uint64_t reg_addr = MAIN_BASE + 0x1e2afe4ull + (uint64_t)eidx;
                                            if (eidx < 500u && reg_addr >= GUEST_LO && reg_addr + 1 < GUEST_HI &&
                                                *(const uint8_t *)(uintptr_t)reg_addr != 0u) {
                                                c_can_tgt = 1;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (framepace_screen_active_190(32)) {
                uint64_t holder = *(const uint64_t *)(uintptr_t)(MAIN_BASE + 0x1d66d58ull);
                uint64_t mgr = (holder >= GUEST_LO && holder + 8 < GUEST_HI) ? *(const uint64_t *)(uintptr_t)holder : 0;
                if (mgr >= GUEST_LO && mgr + 0x40 < GUEST_HI) {
                    uint32_t cnt = *(const uint32_t *)(uintptr_t)(mgr + 0x28);
                    uint64_t arr = *(const uint64_t *)(uintptr_t)(mgr + 0x30);
                    if (arr >= GUEST_LO && cnt > 32 && cnt < 128 && arr + 33 * 8 < GUEST_HI) {
                        uint64_t ascr = *(const uint64_t *)(uintptr_t)(arr + 32 * 8);
                        if (ascr >= GUEST_LO && ascr + 0x3658 < GUEST_HI) {
                            uint64_t anim = *(const uint64_t *)(uintptr_t)(ascr + 0x3648);
                            if (anim >= GUEST_LO && anim + 0x28 < GUEST_HI) {
                                float af = *(const float *)(uintptr_t)(anim + 0x20);
                                if (isfinite(af) && af > 0.01f) a_detail = 1;
                            }
                        }
                    }
                }
            }
            if (framepace_screen_active_190(33) && framepace_screen_active_190(44)) {
                uint64_t holder = *(const uint64_t *)(uintptr_t)(MAIN_BASE + 0x1d66d58ull);
                uint64_t mgr = (holder >= GUEST_LO && holder + 8 < GUEST_HI) ? *(const uint64_t *)(uintptr_t)holder : 0;
                if (mgr >= GUEST_LO && mgr + 0x40 < GUEST_HI) {
                    uint32_t cnt = *(const uint32_t *)(uintptr_t)(mgr + 0x28);
                    uint64_t arr = *(const uint64_t *)(uintptr_t)(mgr + 0x30);
                    if (arr >= GUEST_LO && cnt > 44 && cnt < 128 && arr + 45 * 8 < GUEST_HI) {
                        uint64_t sscr = *(const uint64_t *)(uintptr_t)(arr + 44 * 8);
                        if (sscr >= GUEST_LO && sscr + 0x3828 < GUEST_HI) {
                            uint32_t lk = *(const uint32_t *)(uintptr_t)(sscr + 0x3820);
                            if (lk == 11u) s_lock = 1;
                        }
                    }
                }
            }
            uint64_t mm_ptr = MAIN_BASE + 0x1e17ef8ull;
            if (mm_ptr >= GUEST_LO && mm_ptr + 8 < GUEST_HI) {
                uint64_t mm = *(const uint64_t *)(uintptr_t)mm_ptr;
                if (mm >= GUEST_LO && mm + 0x38b0 < GUEST_HI) {
                    if (*(const int32_t *)(uintptr_t)(mm + 0x38a4) == 1) has_sp = 1;
                }
            }
        }
        atomic_store_explicit(&g_comp_sensor_mode_flag, c_sensor, memory_order_release);
        atomic_store_explicit(&g_comp_detail_open_flag, c_detail, memory_order_release);
        atomic_store_explicit(&g_album_detail_open_flag, a_detail, memory_order_release);
        atomic_store_explicit(&g_slate_tabs_locked_flag, s_lock, memory_order_release);
        atomic_store_explicit(&g_has_sensor_plus_flag, has_sp, memory_order_release);
        atomic_store_explicit(&g_comp_can_target_flag, (has_sp && c_can_tgt) ? 1 : 0, memory_order_release);
    }

    bool pause_up = framepace_screen_active_190(46) || framepace_screen_active_190(47);
    if (pause_up || framepace_screen_active_190(4) || widescreen_is_scope_active() ||
        framepace_screen_active_190(44) || framepace_screen_active_190(45) ||
        framepace_screen_active_190(31) || framepace_screen_active_190(32) || framepace_screen_active_190(33) || framepace_screen_active_190(34) || framepace_screen_active_190(42) ||
        framepace_screen_active_190(19) || framepace_screen_active_190(20) ||
        framepace_screen_active_190(21) || framepace_screen_active_190(23) ||
        framepace_screen_active_190(52) || framepace_screen_active_190(55) || framepace_screen_active_190(56))
        eui_hide_rstick_guides();
    if (pause_up) eui_strip_pause_white_bg();
    if (!native_want_sid30_sheikah_bg_190()) sid30_force_hide_cached();

    if (!pause_up) {
        __atomic_store_n(&g_native_pause_settled, 0, __ATOMIC_RELEASE);
    }
    if (pause_up && g_pause_scr_190 >= GUEST_LO && g_pause_scr_190 + 0x3c00 < GUEST_HI) {
        uint32_t eng  = *(const uint32_t *)(uintptr_t)(g_pause_scr_190 + 0x3a48);
        uint32_t nxt  = *(const uint32_t *)(uintptr_t)(g_pause_scr_190 + 0x3a4c);
        int settled = (eng <= 2 && (nxt > 2 || eng == nxt)) ? 1 : 0;
        __atomic_store_n(&g_native_pause_settled, settled, __ATOMIC_RELEASE);
        uint32_t cat  = *(const uint32_t *)(uintptr_t)(g_pause_scr_190 + 0x3a10);
        uint32_t page = *(const uint32_t *)(uintptr_t)(g_pause_scr_190 + 0x365c);
        int ltab_val = -1;
        uint64_t qctrl = *(const uint64_t *)(uintptr_t)(g_pause_scr_190 + 0x3bb0);
        if (qctrl >= GUEST_LO && qctrl + 0x310 < GUEST_HI) {
            uint64_t qbar = *(const uint64_t *)(uintptr_t)(qctrl + 0x300);
            uint32_t lt = (qbar >= GUEST_LO && qbar + 0x2ec < GUEST_HI)
                          ? *(const uint32_t *)(uintptr_t)(qbar + 0x2e4)
                          : *(const uint32_t *)(uintptr_t)(qctrl + 0x308);
            if (lt <= 3) ltab_val = (int)lt;
        }
        int vis = (eng == 2) ? 0 : (eng == 0) ? 1 : (eng == 1) ? 2 : -1;
        dt_native_set_pause_live(vis, (cat <= 6) ? (int)cat : -1, (page < 64) ? (int)page : -1);
        dt_native_set_log_tab(ltab_val);

        uint64_t yaw_addr = MAIN_BASE + 0x1e15fa8ull;
        if (yaw_addr >= GUEST_LO && yaw_addr + 8 < GUEST_HI) {
            float *y0 = (float *)(uintptr_t)yaw_addr;
            float *y1 = (float *)(uintptr_t)(yaw_addr + 4);
            if (!g_link_yaw_saved && isfinite(*y0) && isfinite(*y1)) {
                g_link_yaw_orig0 = *y0;
                g_link_yaw_orig1 = *y1;
                g_link_yaw_saved = true;
            }
            float ddeg = 0.0f;
            if (g_link_yaw_saved && dt_native_get_link_rot(&ddeg)) {
                *y0 = g_link_yaw_orig0 + ddeg;
                *y1 = g_link_yaw_orig1 + ddeg;
            }
        }
    } else if (!pause_up && g_link_yaw_saved) {
        uint64_t yaw_addr = MAIN_BASE + 0x1e15fa8ull;
        if (yaw_addr >= GUEST_LO && yaw_addr + 8 < GUEST_HI) {
            *(float *)(uintptr_t)yaw_addr = g_link_yaw_orig0;
            *(float *)(uintptr_t)(yaw_addr + 4) = g_link_yaw_orig1;
        }
        g_link_yaw_saved = false;
    }
}

static bool sc_is_capture_pane(uint64_t pane, const char *pnm) {
    (void)pane;
    return (!strncmp(pnm, "N_CaptureBG", 11) || !strncmp(pnm, "P_Capture_", 10));
}

static bool sc_subtree_has_capture(uint64_t pane, int depth, int *vis) {
    if (depth > 8 || *vis >= 260 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return false;
    (*vis)++;
    char pnm[32];
    eui_find_pane_name(pane, pnm);
    if (sc_is_capture_pane(pane, pnm)) return true;
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        if (sc_subtree_has_capture(link - 0x08, depth + 1, vis)) return true;
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
    return false;
}

static void sc_record_and_hide(uint64_t pane) {
    for (int i = 0; i < g_sc_bak_n; i++) {
        if (g_sc_bak[i].pane == pane) {
            *(uint8_t *)(uintptr_t)(pane + 0x58) &= (uint8_t)~1u;
            return;
        }
    }
    if (g_sc_bak_n < (int)(sizeof(g_sc_bak) / sizeof(g_sc_bak[0]))) {
        g_sc_bak[g_sc_bak_n++] = (ScPaneBak){
            pane,
            *(const uint8_t *)(uintptr_t)(pane + 0x58),
            *(const uint8_t *)(uintptr_t)(pane + 0x59),
            *(const uint8_t *)(uintptr_t)(pane + 0x5a)
        };
    }
    *(uint8_t *)(uintptr_t)(pane + 0x58) &= (uint8_t)~1u;
}

static void sc_hide_non_capture_walk(uint64_t pane, uint64_t root, int depth, int *vis, bool do_log) {
    if (depth > 2 || *vis >= 64 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return;
    (*vis)++;
    char pnm[32];
    eui_find_pane_name(pane, pnm);
    if (do_log && depth <= 2) {
        float w = *(const float *)(uintptr_t)(pane + 0x50);
        float h = *(const float *)(uintptr_t)(pane + 0x54);
        LOG("[sc-pane] d=%d name=%s wh=(%.0f,%.0f) fl=0x%02x\n",
            depth, pnm, w, h, *(const uint8_t *)(uintptr_t)(pane + 0x58));
    }
    if (pane != root) {
        if (sc_is_capture_pane(pane, pnm)) return;
        int chk = 0;
        if (!sc_subtree_has_capture(pane, depth, &chk)) {
            sc_record_and_hide(pane);
            return;
        }
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        sc_hide_non_capture_walk(link - 0x08, root, depth + 1, vis, do_log);
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
}

static void sc_restore_all(void) {
    for (int i = 0; i < g_sc_bak_n; i++) {
        uint64_t p = g_sc_bak[i].pane;
        if (p >= GUEST_LO && p + 0x60 < GUEST_HI) {
            char pnm[32];
            eui_find_pane_name(p, pnm);
            if (!strcmp(pnm, "P_Grad_00") || !strcmp(pnm, "N_All_00") ||
                !strcmp(pnm, "N_CaptureText_00") || !strcmp(pnm, "N_CaptureTextBlur_00")) {
                *(uint8_t *)(uintptr_t)(p + 0x58) |= 1u;
            } else {
                *(uint8_t *)(uintptr_t)(p + 0x58) =
                    (*(const uint8_t *)(uintptr_t)(p + 0x58) & (uint8_t)~1u) | (g_sc_bak[i].fl & 1u);
            }
        }
    }
    g_sc_bak_n = 0;
}

static void eui_sync_rune_shortcut_hide(void) {
    if (g_game_version != 190 || !MAIN_BASE) return;
    bool want_hide = custom_hud_rune_fan_open();
    bool paused = framepace_paused();

    uint64_t sc_scr = 0;
    int32_t sc_mode = -1;
    uint64_t sm_ptr = MAIN_BASE + 0x1e374b8ull;
    if (sm_ptr >= GUEST_LO && sm_ptr + 8 < GUEST_HI) {
        uint64_t sm = *(const uint64_t *)(uintptr_t)sm_ptr;
        if (sm >= GUEST_LO && sm + 0x38 < GUEST_HI) {
            uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
            uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
            if (cnt == 0 || cnt > 120) cnt = 120;
            if (arr >= GUEST_LO && arr + cnt * 8ull < GUEST_HI) {
                uint64_t sc_vt = MAIN_BASE + 0x1cf51d8ull;
                for (uint32_t sid = 0; sid < cnt; sid++) {
                    uint64_t scr = *(const uint64_t *)(uintptr_t)(arr + sid * 8ull);
                    if (scr < GUEST_LO || scr + 0x100 >= GUEST_HI) continue;
                    if (*(const uint64_t *)(uintptr_t)scr != sc_vt) continue;
                    uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
                    if (st == 1 || st == 2) {
                        sc_scr = scr;
                        if (scr + 0x3740 < GUEST_HI)
                            sc_mode = *(const int32_t *)(uintptr_t)(scr + 0x3738);
                    }
                    break;
                }
            }
        }
    }

    pthread_mutex_lock(&g_sc_mtx);
    bool non_rune_picker = (sc_scr != 0 && sc_mode >= 0 && sc_mode <= 3);
    bool rune_or_closing = (sc_scr != 0 && paused && (sc_mode == 4 || sc_mode < 0));
    if (want_hide || (g_sc_latch_hide && rune_or_closing)) {
        g_sc_latch_hide = true;
        g_sc_unhide_delay = 18;
    }
    if (!g_sc_latch_hide && g_sc_bak_n == 0) {
        pthread_mutex_unlock(&g_sc_mtx);
        return;
    }
    if (!want_hide && (non_rune_picker || (paused && !rune_or_closing))) {
        if (g_sc_bak_n > 0) sc_restore_all();
        g_sc_latch_hide = false;
        g_sc_unhide_delay = 0;
        g_sc_skip_children_scr = 0;
        pthread_mutex_unlock(&g_sc_mtx);
        return;
    }
    if (!want_hide && !paused && !rune_or_closing) {
        if (g_sc_unhide_delay > 0) {
            g_sc_unhide_delay--;
        } else {
            if (g_sc_bak_n > 0) sc_restore_all();
            g_sc_latch_hide = false;
            g_sc_skip_children_scr = 0;
            pthread_mutex_unlock(&g_sc_mtx);
            return;
        }
    }
    if (rune_or_closing) {
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(sc_scr + 0x30);
        if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
            uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
            if (root >= GUEST_LO && root + 0x60 < GUEST_HI) {
                int vis = 0;
                bool do_log = !g_sc_logged;
                g_sc_logged = true;
                sc_hide_non_capture_walk(root, root, 0, &vis, do_log);
            }
        }
    }
    pthread_mutex_unlock(&g_sc_mtx);
}

static uint64_t find_pane_by_name_190(uint64_t pane, int depth, int *visited, const char *target) {
    if (depth > 8 || *visited >= 120 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return 0;
    (*visited)++;
    if (depth > 0) {
        char pnm[32];
        eui_find_pane_name(pane, pnm);
        if (!strcmp(pnm, target)) return pane;
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 32 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        uint64_t found = find_pane_by_name_190(link - 0x08, depth + 1, visited, target);
        if (found) return found;
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
    return 0;
}

bool native_is_riding_motorcycle(void) {
    return __atomic_load_n(&g_native_riding_bike, __ATOMIC_ACQUIRE) != 0;
}

bool native_minimap_visible(void) {
    return __atomic_load_n(&g_native_minimap_vis, __ATOMIC_ACQUIRE) != 0;
}

bool native_is_scope_active(void) {
    return __atomic_load_n(&g_native_scope_on, __ATOMIC_ACQUIRE) != 0;
}

bool native_flurry_rush_prompt(float *out_lx, float *out_ly, float *out_lsz) {
    bool on = __atomic_load_n(&g_native_flurry_on, __ATOMIC_ACQUIRE) != 0;
    uint32_t bx = __atomic_load_n(&g_native_flurry_lx_bits, __ATOMIC_ACQUIRE);
    uint32_t by = __atomic_load_n(&g_native_flurry_ly_bits, __ATOMIC_ACQUIRE);
    uint32_t bs = __atomic_load_n(&g_native_flurry_lsz_bits, __ATOMIC_ACQUIRE);
    float fx, fy, fs;
    memcpy(&fx, &bx, 4);
    memcpy(&fy, &by, 4);
    memcpy(&fs, &bs, 4);
    if (out_lx) *out_lx = fx;
    if (out_ly) *out_ly = fy;
    if (out_lsz) *out_lsz = fs;
    return on;
}

static bool pane_chain_visible_190(uint64_t pane) {
    uint64_t cur = pane;
    for (int depth = 0; depth < 8; depth++) {
        if (cur < GUEST_LO || cur + 0x60 >= GUEST_HI) break;
        if ((*(const uint8_t *)(uintptr_t)(cur + 0x58) & 1u) == 0) return false;
        uint64_t parent = *(const uint64_t *)(uintptr_t)(cur + 0x18);
        if (parent < GUEST_LO || parent + 0x60 >= GUEST_HI) break;
        uint64_t pvt = *(const uint64_t *)(uintptr_t)parent;
        if (pvt < MAIN_BASE || pvt >= MAIN_BASE + 0x1e80000ull) break;
        cur = parent;
    }
    return true;
}

static void native_hud_truth_tick(Cpu *c) {
    if (g_game_version != 190 || !MAIN_BASE) return;

    int riding_bike = 0;
    uint64_t a_is_mcz = MAIN_BASE + 0xb36ee8ull;
    uint64_t mc_slot  = MAIN_BASE + 0x1e0cec8ull;
    uint64_t pi_slot  = MAIN_BASE + 0x1e13ed0ull;
    if (a_is_mcz >= GUEST_LO && a_is_mcz + 4 < GUEST_HI &&
        *(const uint32_t *)(uintptr_t)a_is_mcz == 0xA9BE7BFDu &&
        mc_slot >= GUEST_LO && mc_slot + 8 < GUEST_HI &&
        pi_slot >= GUEST_LO && pi_slot + 8 < GUEST_HI) {
        uint64_t mc_mgr = *(const uint64_t *)(uintptr_t)mc_slot;
        uint64_t pinfo  = *(const uint64_t *)(uintptr_t)pi_slot;
        if (mc_mgr >= GUEST_LO && mc_mgr + 0x180 < GUEST_HI &&
            pinfo  >= GUEST_LO && pinfo  + 0x68  < GUEST_HI) {
            uint64_t pa = *(const uint64_t *)(uintptr_t)(pinfo + 0x60);
            if (pa >= GUEST_LO && pa + 0x100 < GUEST_HI) {
                uint64_t vt = *(const uint64_t *)(uintptr_t)pa;
                if (vt >= GUEST_LO && vt + 0x418 < GUEST_HI) {
                    uint64_t fn410 = *(const uint64_t *)(uintptr_t)(vt + 0x410);
                    if (fn410 >= GUEST_LO && fn410 < GUEST_HI) {
                        Cpu saved = *c;
                        c->x[0] = mc_mgr;
                        c->x[1] = pa;
                        guest_call(c, a_is_mcz);
                        riding_bike = (int)(c->x[0] & 1u);
                        *c = saved;
                    }
                }
            }
        }
    }
    __atomic_store_n(&g_native_riding_bike, riding_bike, __ATOMIC_RELEASE);

    int scope_on = 0;
    uint64_t rm_got = MAIN_BASE + 0x1d690b0ull;
    if (rm_got >= GUEST_LO && rm_got + 8 < GUEST_HI) {
        uint64_t rm_slot = *(const uint64_t *)(uintptr_t)rm_got;
        if (rm_slot >= GUEST_LO && rm_slot + 8 < GUEST_HI) {
            uint64_t rm = *(const uint64_t *)(uintptr_t)rm_slot;
            if (rm >= GUEST_LO && rm + 0x98 < GUEST_HI) {
                uint32_t rfl = *(const uint32_t *)(uintptr_t)(rm + 0x90);
                if (rfl & 0x20u) scope_on = 1;
            }
        }
    }
    __atomic_store_n(&g_native_scope_on, scope_on, __ATOMIC_RELEASE);

    int ms_active = 0, mm_pane_vis = 0, md_active = 0, flurry_on = 0;
    float flurry_lx = 54.0f, flurry_ly = -220.0f, flurry_lsz = 32.64f;
    const char *flurry_src = "default";
    int flurry_base_vis = 0, flurry_btnx_vis = 0, flurry_ytex_vis = 0;
    uint8_t flurry_base_ga = 0;
    uint64_t sm_ptr = MAIN_BASE + 0x1e374b8ull;
    if (sm_ptr >= GUEST_LO && sm_ptr + 8 < GUEST_HI) {
        uint64_t sm = *(const uint64_t *)(uintptr_t)sm_ptr;
        if (sm >= GUEST_LO && sm + 0x38 < GUEST_HI) {
            uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
            uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
            if (cnt == 0 || cnt > 120) cnt = 120;
            if (arr >= GUEST_LO && arr + cnt * 8ull < GUEST_HI) {
                uint64_t ms_vt = MAIN_BASE + 0x1cf4c20ull;
                uint64_t md_vt = MAIN_BASE + 0x1d4cba0ull;
                uint64_t dc_vt = MAIN_BASE + 0x1cedb48ull;
                for (uint32_t sid = 0; sid < cnt; sid++) {
                    uint64_t scr = *(const uint64_t *)(uintptr_t)(arr + sid * 8ull);
                    if (scr < GUEST_LO || scr + 0x100 >= GUEST_HI) continue;
                    uint64_t vt = *(const uint64_t *)(uintptr_t)scr;
                    if (vt == ms_vt) {
                        uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
                        if (st == 1 || st == 2) {
                            ms_active = 1;
                            if (scr + 0x3660 < GUEST_HI) {
                                uint64_t mm_pane = *(const uint64_t *)(uintptr_t)(scr + 0x3650);
                                if (mm_pane >= GUEST_LO && mm_pane + 0x60 < GUEST_HI)
                                    mm_pane_vis = pane_chain_visible_190(mm_pane) ? 1 : 0;
                                else
                                    mm_pane_vis = 1;
                            } else {
                                mm_pane_vis = 1;
                            }
                        }
                    } else if (vt == md_vt) {
                        uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
                        if (st == 1 || st == 2) md_active = 1;
                    } else if (vt == dc_vt && scr + 0x3680 < GUEST_HI) {
                        uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
                        int32_t act = *(const int32_t *)(uintptr_t)(scr + 0x3678);
                        if ((st == 1 || st == 2) && act == 19) {
                            flurry_on = 1;
                            uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
                            if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
                                uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
                                int v0 = 0, v1 = 0, v2 = 0;
                                uint64_t pkey   = find_pane_by_name_190(root, 0, &v0, "Nt_KeyTexY_00");
                                uint64_t pwbase = find_pane_by_name_190(root, 0, &v1, "W_BaseY_00");
                                uint64_t pbtnx  = find_pane_by_name_190(root, 0, &v2, "N_BtnX_00");
                                if (pwbase && pwbase + 0x60 < GUEST_HI) {
                                    flurry_base_vis = pane_chain_visible_190(pwbase) ? 1 : 0;
                                    flurry_base_ga = *(const uint8_t *)(uintptr_t)(pwbase + 0x5a);
                                }
                                if (pbtnx && pbtnx + 0x60 < GUEST_HI)
                                    flurry_btnx_vis = pane_chain_visible_190(pbtnx) ? 1 : 0;
                                if (pkey && pkey + 0x60 < GUEST_HI)
                                    flurry_ytex_vis = (*(const uint8_t *)(uintptr_t)(pkey + 0x58) & 1u) ? 1 : 0;
                                float x0, y0, x1, y1, cx, cy;
                                bool got_rect = false;
                                if (pkey && eui_pane_rect(pkey, &x0, &y0, &x1, &y1, &cx, &cy) &&
                                    cy > -500.0f && cy < 500.0f && fabsf(cx) < 700.0f) {
                                    float pw = fabsf(x1 - x0), ph = fabsf(y1 - y0);
                                    if (pw >= 12.0f && ph >= 12.0f) {
                                        flurry_lx = cx;
                                        flurry_ly = cy;
                                        flurry_lsz = fmaxf(pw, ph);
                                        flurry_src = "Nt_KeyTexY_00";
                                        got_rect = true;
                                    }
                                }
                                if (!got_rect && pwbase && eui_pane_rect(pwbase, &x0, &y0, &x1, &y1, &cx, &cy) &&
                                    cy > -500.0f && cy < 500.0f && fabsf(cx) < 700.0f) {
                                    float wsx = fabsf(*(const float *)(uintptr_t)(pwbase + 0x70));
                                    if (!isfinite(wsx) || wsx < 0.25f) wsx = 1.0f;
                                    flurry_lx = cx - 33.0f * wsx;
                                    flurry_ly = cy;
                                    flurry_lsz = 32.64f * wsx;
                                    flurry_src = "W_BaseY_00";
                                    got_rect = true;
                                }
                                if (!got_rect && pbtnx && eui_pane_rect(pbtnx, &x0, &y0, &x1, &y1, &cx, &cy) &&
                                    cy > -500.0f && cy < 500.0f && fabsf(cx) < 700.0f) {
                                    flurry_lx = cx;
                                    flurry_ly = cy;
                                    flurry_lsz = 32.64f;
                                    flurry_src = "N_BtnX_00";
                                    got_rect = true;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    int mm_vis = (!md_active && ms_active && mm_pane_vis) ? 1 : 0;
    __atomic_store_n(&g_native_minimap_vis, mm_vis, __ATOMIC_RELEASE);
    {
        uint32_t bx, by, bs;
        memcpy(&bx, &flurry_lx, 4);
        memcpy(&by, &flurry_ly, 4);
        memcpy(&bs, &flurry_lsz, 4);
        __atomic_store_n(&g_native_flurry_lx_bits, bx, __ATOMIC_RELEASE);
        __atomic_store_n(&g_native_flurry_ly_bits, by, __ATOMIC_RELEASE);
        __atomic_store_n(&g_native_flurry_lsz_bits, bs, __ATOMIC_RELEASE);
        __atomic_store_n(&g_native_flurry_on, flurry_on, __ATOMIC_RELEASE);
    }
    static int last_flurry_log = 0;
    if (flurry_on != last_flurry_log) {
        last_flurry_log = flurry_on;
        if (flurry_on) {
            LOG("[flurry-prompt] ON act=19 src=%s layout=(%.1f,%.1f,%.1f) vis=(base=%d btnx=%d ytex=%d ga=%u)\n",
                flurry_src, flurry_lx, flurry_ly, flurry_lsz,
                flurry_base_vis, flurry_btnx_vis, flurry_ytex_vis, (unsigned)flurry_base_ga);
        } else {
            LOG("[flurry-prompt] OFF\n");
        }
    }
    static int last_sig = -1;
    int sig = (scope_on << 4) | (riding_bike << 3) | (mm_vis << 2) | (ms_active << 1) | md_active;
    if (sig != last_sig) {
        last_sig = sig;
        LOG("[c-truth] bike=%d scope=%d mm_vis=%d ms37=%d pane=%d md=%d\n",
            riding_bike, scope_on, mm_vis, ms_active, mm_pane_vis, md_active);
    }
}

static void native_rune_shortcut_sync_tick(Cpu *c) {
    if (g_game_version != 190 || !MAIN_BASE) return;
    int want = custom_hud_wheel_want_rune();
    if (want < 0 || want >= 8) return;

    uint64_t a_on_select = MAIN_BASE + 0xe2785cull;
    if (a_on_select < GUEST_LO || a_on_select + 4 >= GUEST_HI) return;
    if (*(const uint32_t *)(uintptr_t)a_on_select != 0xA9BE7BFDu) return;

    uint64_t sm_ptr = MAIN_BASE + 0x1e374b8ull;
    if (sm_ptr < GUEST_LO || sm_ptr + 8 >= GUEST_HI) return;
    uint64_t sm = *(const uint64_t *)(uintptr_t)sm_ptr;
    if (sm < GUEST_LO || sm + 0x38 >= GUEST_HI) return;
    uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
    uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
    if (cnt == 0 || cnt > 120) cnt = 120;
    if (arr < GUEST_LO || arr + cnt * 8ull >= GUEST_HI) return;

    uint64_t sc_vt = MAIN_BASE + 0x1cf51d8ull;
    for (uint32_t sid = 0; sid < cnt; sid++) {
        uint64_t scr = *(const uint64_t *)(uintptr_t)(arr + sid * 8ull);
        if (scr < GUEST_LO || scr + 0x38f0 >= GUEST_HI) continue;
        if (*(const uint64_t *)(uintptr_t)scr != sc_vt) continue;

        uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
        if (st != 1 && st != 2) return;
        int32_t mode = *(const int32_t *)(uintptr_t)(scr + 0x3738);
        if (mode != 4) return;

        int32_t cap = *(const int32_t *)(uintptr_t)(scr + 0x3868);
        uint64_t rune_arr = *(const uint64_t *)(uintptr_t)(scr + 0x3870);
        int32_t list_cnt = *(const int32_t *)(uintptr_t)(scr + 0x3880);
        if (cap <= 0 || cap > 16 || rune_arr < GUEST_LO || rune_arr + (uint64_t)cap * 4ull >= GUEST_HI) return;
        if (list_cnt <= 0 || list_cnt > 21) list_cnt = 21;

        int target_li = -1, target_ai = -1;
        for (int li = 0; li < list_cnt; li++) {
            int32_t ai = *(const int32_t *)(uintptr_t)(scr + 0x3884 + (uint64_t)li * 4ull);
            if (ai < 0 || ai >= cap) continue;
            int32_t rid = *(const int32_t *)(uintptr_t)(rune_arr + (uint64_t)ai * 4ull);
            if (rid == want) { target_li = li; target_ai = ai; break; }
        }
        if (target_li < 0) return;

        int32_t cur_ai = *(const int32_t *)(uintptr_t)(scr + 0x387c);
        if (cur_ai != target_ai) {
            Cpu saved = *c;
            c->x[0] = scr;
            c->x[1] = (uint64_t)target_li;
            guest_call(c, a_on_select);
            *c = saved;
        }
        custom_hud_wheel_mark_synced(want);
        return;
    }
}

static void native_bow_equip_tick(Cpu *c) {
    if (!custom_hud_take_bow_equip_req()) return;
    if (g_game_version != 190 || framepace_paused() || !MAIN_BASE) return;

    uint64_t a_get_p = MAIN_BASE + 0xcc6fd0ull;
    uint64_t a_can_bow = MAIN_BASE + 0xce709cull;
    uint64_t a_set_slot = MAIN_BASE + 0xcef0a0ull;
    if (a_get_p < GUEST_LO || a_set_slot + 4 >= GUEST_HI) return;
    if (*(const uint32_t *)(uintptr_t)a_get_p != 0xF9403001u ||
        *(const uint32_t *)(uintptr_t)a_can_bow != 0xA9BE7BFDu ||
        *(const uint32_t *)(uintptr_t)a_set_slot != 0xA9BE7BFDu) return;

    uint64_t pinfo_ptr = MAIN_BASE + 0x1e13ed0ull;
    if (pinfo_ptr < GUEST_LO || pinfo_ptr + 8 >= GUEST_HI) return;
    uint64_t pinfo = *(const uint64_t *)(uintptr_t)pinfo_ptr;
    if (pinfo < GUEST_LO || pinfo + 0x98 >= GUEST_HI) return;

    Cpu saved = *c;
    c->x[0] = pinfo;
    guest_call(c, a_get_p);
    uint64_t pa = c->x[0];
    if (pa >= GUEST_LO && pa + 0x2600 < GUEST_HI) {
        c->x[0] = pa;
        guest_call(c, a_can_bow);
        if ((int32_t)c->x[0] != 0) {
            c->x[0] = pa;
            c->x[1] = 3;
            guest_call(c, a_set_slot);
            LOG("[hud-native] Bow-in-hand switch applied cleanly (pa=%llx)\n", (unsigned long long)pa);
        }
    }
    *c = saved;
}

static bool eui_pane_tree_visible(uint64_t pane) {
    uint64_t p = pane;
    for (int hop = 0; hop < 12 && p; hop++) {
        if (p < GUEST_LO || p + 0x60 >= GUEST_HI) return false;
        if ((*(const uint8_t *)(uintptr_t)(p + 0x58) & 1u) == 0) return false;
        if (*(const uint8_t *)(uintptr_t)(p + 0x5a) == 0) return false;
        uint64_t par = *(const uint64_t *)(uintptr_t)(p + 0x18);
        if (par == p) break;
        p = par;
    }
    return pane >= GUEST_LO && pane + 0x60 < GUEST_HI;
}

static int eui_button_rect_ex(uint32_t sid, uint64_t hb, float *x0, float *y0, float *x1, float *y1, float *sx, float *sy) {
    int mode = eui_button_rect(sid, hb, x0, y0, x1, y1, sx, sy);
    if (mode == 0 && (sid == 17 || sid == 74 || sid == 76)) {
        uint64_t hp = *(const uint64_t *)(uintptr_t)(hb + 0x58);
        float hx0, hy0, hx1, hy1, hcx, hcy;
        if (eui_pane_rect(hp, &hx0, &hy0, &hx1, &hy1, &hcx, &hcy) &&
            hcx > 650.0f && hcx < 1200.0f && hcy > -360.0f && hcy < 360.0f) {
            float vcx = hcx - 510.0f;
            *x0 = vcx - 135.0f; *x1 = vcx + 135.0f;
            *y0 = hcy - 32.0f;  *y1 = hcy + 32.0f;
            *sx = hcx; *sy = hcy;
            return 4;
        }
    }
    return mode;
}

bool dt_native_msg74_has_choices(void) {
    if (!framepace_screen_active_190(68)) return false;
    uint64_t pf = renderer_present_count() + 1;
    uint64_t cf = g_msg74_choices_frame;
    return cf != 0 && pf >= cf && (pf - cf) <= 3;
}

bool dt_native_comp_sensor_mode(void)  { return atomic_load_explicit(&g_comp_sensor_mode_flag, memory_order_acquire) != 0; }
bool dt_native_comp_detail_open(void)  { return atomic_load_explicit(&g_comp_detail_open_flag, memory_order_acquire) != 0; }
bool dt_native_album_detail_open(void) { return atomic_load_explicit(&g_album_detail_open_flag, memory_order_acquire) != 0; }
bool dt_native_slate_tabs_locked(void) { return atomic_load_explicit(&g_slate_tabs_locked_flag, memory_order_acquire) != 0; }
bool dt_native_has_sensor_plus(void)   { return atomic_load_explicit(&g_has_sensor_plus_flag, memory_order_acquire) != 0; }
bool dt_native_comp_can_target(void)   { return atomic_load_explicit(&g_comp_can_target_flag, memory_order_acquire) != 0; }
void dt_native_comp_page_step(int dir) {
    if (dir != 0) atomic_store_explicit(&g_comp_page_step_req, dir > 0 ? 1 : -1, memory_order_release);
}
void dt_native_album_page_step(int dir) {
    if (dir != 0) atomic_store_explicit(&g_album_page_step_req, dir > 0 ? 1 : -1, memory_order_release);
}
void dt_native_map_request_tap(float ux, float uy) {
    atomic_store_explicit(&g_map_tap_ux, ux, memory_order_relaxed);
    atomic_store_explicit(&g_map_tap_uy, uy, memory_order_relaxed);
    atomic_store_explicit(&g_map_magnet_active, 0, memory_order_release);
    atomic_store_explicit(&g_map_tap_pending, 1, memory_order_release);
}
bool dt_native_map_take_tap_a_ready(void) {
    return atomic_exchange_explicit(&g_map_tap_a_ready, 0, memory_order_acq_rel) != 0;
}
void dt_native_map_set_magnet_active(bool on) {
    atomic_store_explicit(&g_map_magnet_active, on ? 1 : 0, memory_order_release);
}
bool dt_native_map_cursor_free(void) {
    return atomic_load_explicit(&g_map_cursor_free_flag, memory_order_acquire) != 0;
}
bool dt_native_get_map_nearest_icon(float *out_x, float *out_y, float *out_dist) {
    uint64_t now_pf = renderer_present_count() + 1;
    uint64_t pf = atomic_load_explicit(&g_map_near_pf, memory_order_acquire);
    if (pf == 0 || now_pf < pf || now_pf - pf > 4) return false;
    float d = atomic_load_explicit(&g_map_near_dist, memory_order_relaxed);
    if (!isfinite(d) || d >= 120.0f) return false;
    if (out_x) *out_x = atomic_load_explicit(&g_map_near_x, memory_order_relaxed);
    if (out_y) *out_y = atomic_load_explicit(&g_map_near_y, memory_order_relaxed);
    if (out_dist) *out_dist = d;
    return true;
}

static bool map_jump_to_190(Cpu *c, uint64_t map_mgr, float new_mx, float new_my) {
    if (!c || g_game_version != 190 || !MAIN_BASE) return false;
    if (!isfinite(new_mx) || !isfinite(new_my)) return false;
    uint64_t a_jump = MAIN_BASE + 0xd8c89cull;
    if (a_jump < GUEST_LO || a_jump + 4 >= GUEST_HI) return false;
    if (*(const uint32_t *)(uintptr_t)a_jump != 0xd100c3ffu) return false;
    uint64_t sp_pos = (c->sp - 0x20ull) & ~0xfull;
    if (sp_pos < GUEST_LO || sp_pos + 0x10 >= GUEST_HI) return false;
    Cpu saved = *c;
    *(float *)(uintptr_t)(sp_pos + 0) = new_mx;
    *(float *)(uintptr_t)(sp_pos + 4) = new_my;
    c->sp = sp_pos;
    c->x[0] = map_mgr;
    c->x[1] = sp_pos;
    guest_call(c, a_jump);
    *c = saved;
    return true;
}

static bool map_icon_selectable_190(Cpu *c, uint64_t icon) {
    uint64_t h = *(const uint64_t *)(uintptr_t)(icon + 0x8);
    if (h < GUEST_LO || h + 8 >= GUEST_HI) return false;
    uint64_t vt = *(const uint64_t *)(uintptr_t)h;
    if (vt < GUEST_LO || vt + 8 >= GUEST_HI) return false;
    uint64_t fn = *(const uint64_t *)(uintptr_t)vt;
    if (fn < GUEST_LO || fn + 4 >= GUEST_HI) return false;
    Cpu saved = *c;
    c->x[0] = h;
    c->x[1] = MAIN_BASE + 0x1e19248ull;
    guest_call(c, fn);
    bool sel = (c->x[0] & 1u) != 0;
    *c = saved;
    return sel;
}

static bool map_scan_nearest_icon_190(Cpu *c, uint64_t map_mgr, float ref_x, float ref_y, float max_r,
                                      float *out_ix, float *out_iy, float *out_dist) {
    if (!c || g_game_version != 190 || !MAIN_BASE) return false;
    if (map_mgr < GUEST_LO || map_mgr + 0x680 >= GUEST_HI) return false;
    static const uint32_t kLists[4][2] = {
        { 0x5d8u, 1u },  // Locations (Shrines, Towers, Tech Labs, Divine Beasts, etc.)
        { 0x668u, 0u },  // Stamps
        { 0x620u, 0u },  // Pins
        { 0x280u, 0u },  // Travel Medallion, Horse, etc.
    };
    float best_d = max_r, best_ix = 0.0f, best_iy = 0.0f;
    bool found = false;
    for (int li = 0; li < 4; li++) {
        uint64_t sent = map_mgr + kLists[li][0];
        uint64_t nd = *(const uint64_t *)(uintptr_t)(sent + 8);
        for (int g = 0; g < 512 && nd && nd != sent; g++) {
            if (nd < GUEST_LO + 8 || nd + 0x10 >= GUEST_HI) break;
            uint64_t icon = *(const uint64_t *)(uintptr_t)(nd - 8);
            uint64_t nxt  = *(const uint64_t *)(uintptr_t)(nd + 8);
            if (icon >= GUEST_LO && icon + 0x90 < GUEST_HI) {
                bool ok = true;
                if (kLists[li][1]) {
                    uint32_t st = *(const uint32_t *)(uintptr_t)(icon + 0x80);
                    if (st != 1u && st != 2u) ok = false;
                }
                if (ok) {
                    uint32_t kind = *(const uint32_t *)(uintptr_t)(icon + 0x24);
                    if (kind >= 32u || (((0xFE7FFFFFu >> kind) & 1u) == 0u)) ok = false;
                }
                if (ok && ((*(const uint8_t *)(uintptr_t)(icon + 0x3c) & 0x10u) != 0)) {
                    float ix = *(const float *)(uintptr_t)(icon + 0x34);
                    float iy = *(const float *)(uintptr_t)(icon + 0x38);
                    if (isfinite(ix) && isfinite(iy) && fabsf(ix) < 638.0f && fabsf(iy) < 355.0f) {
                        float d = hypotf(ix - ref_x, iy - ref_y);
                        if (d < best_d && map_icon_selectable_190(c, icon)) {
                            best_d = d;
                            best_ix = ix;
                            best_iy = iy;
                            found = true;
                        }
                    }
                }
            }
            if (nxt == nd) break;
            nd = nxt;
        }
    }
    if (found) {
        if (out_ix) *out_ix = best_ix;
        if (out_iy) *out_iy = best_iy;
        if (out_dist) *out_dist = best_d;
    }
    return found;
}

static void grid_apply_page_step_190(Cpu *c, uint64_t scr, _Atomic int *req_ptr, bool detail_open, uint64_t gctrl_off) {
    int step = atomic_exchange_explicit(req_ptr, 0, memory_order_acq_rel);
    if (step == 0 || !c || g_game_version != 190 || !MAIN_BASE) return;
    if (detail_open) return;
    if (scr < GUEST_LO || scr + gctrl_off + 8 >= GUEST_HI) return;
    if (*(const uint8_t *)(uintptr_t)(scr + 0xfe) != 2u) return;
    uint64_t gctrl = *(const uint64_t *)(uintptr_t)(scr + gctrl_off);
    if (gctrl < GUEST_LO || gctrl + 0x320 >= GUEST_HI) return;
    uint64_t fn = MAIN_BASE + (step > 0 ? 0xd6c624ull : 0xd6c730ull);
    uint32_t exp = (step > 0) ? 0xa9be7bfdu : 0xf9414808u;
    if (fn < GUEST_LO || fn + 4 >= GUEST_HI) return;
    if (*(const uint32_t *)(uintptr_t)fn != exp) return;
    Cpu saved = *c;
    c->x[0] = gctrl;
    guest_call(c, fn);
    *c = saved;
}

int dt_native_hit_inv_cat(float ux, float uy) {
    uint64_t sm_ptr = MAIN_BASE + 0x1d66d58ull;
    if (sm_ptr < GUEST_LO || sm_ptr + 8 >= GUEST_HI) return -1;
    uint64_t holder = *(const uint64_t *)(uintptr_t)sm_ptr;
    if (holder < GUEST_LO || holder + 8 >= GUEST_HI) return -1;
    uint64_t sm = *(const uint64_t *)(uintptr_t)holder;
    if (sm < GUEST_LO || sm + 0x38 >= GUEST_HI) return -1;
    uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
    uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
    if (cnt <= 46 || arr < GUEST_LO || arr + 47 * 8 >= GUEST_HI) return -1;
    uint64_t scr = *(const uint64_t *)(uintptr_t)(arr + 46 * 8ull);
    if (scr < GUEST_LO || scr + 0x3a60 >= GUEST_HI) return -1;
    uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
    if (st != 1 && st != 2) return -1;
    if (*(const int32_t *)(uintptr_t)(scr + 0x3a48) != 0) return -1;

    int best_cat = -1;
    float best_d = 1e9f;
    for (int cat = 0; cat < 7; cat++) {
        uint64_t slot = scr + 0x3690ull + (uint64_t)cat * 0x80ull;
        int32_t start_pg = *(const int32_t *)(uintptr_t)(slot + 0x78ull);
        if (start_pg < 0) continue;
        uint64_t pane = *(const uint64_t *)(uintptr_t)(slot + 0x20ull);
        float x0, y0, x1, y1, cx, cy;
        if (eui_pane_rect(pane, &x0, &y0, &x1, &y1, &cx, &cy)) {
            float hw = fmaxf(32.0f, (x1 - x0) * 0.65f);
            float hh = fmaxf(32.0f, (y1 - y0) * 0.65f);
            if (ux >= cx - hw && ux <= cx + hw && uy >= cy - hh && uy <= cy + hh) {
                float d = (ux - cx) * (ux - cx) + (uy - cy) * (uy - cy);
                if (best_cat < 0 || d < best_d) {
                    best_cat = cat;
                    best_d = d;
                }
            }
        }
    }
    if (best_cat >= 0) {
        LOG("[inv-cat-hit] ux=%.0f uy=%.0f -> unlocked cat=%d\n", ux, uy, best_cat);
    }
    return best_cat;
}

static int eui_parse_cat_pane_idx(const char *pnm) {
    static const char *const pfxs[] = {
        "Pa_CategoryS_", "Pa_Category_", "Pa_ChallengeCategory_", "Pa_QuestCategory_"
    };
    for (int i = 0; i < 4; i++) {
        size_t len = strlen(pfxs[i]);
        if (!strncmp(pnm, pfxs[i], len)) {
            char d0 = pnm[len], d1 = pnm[len + 1];
            if (d0 >= '0' && d0 <= '9') {
                int v = (d1 >= '0' && d1 <= '9') ? ((d0 - '0') * 10 + (d1 - '0')) : (d0 - '0');
                if (v >= 0 && v < 12) return v;
            }
        }
    }
    return -1;
}

static void eui_find_cat_pane_hit_walk(uint64_t pane, uint64_t root, int depth, int *visited,
                                       float ux, float uy, int *out_idx, float *out_dist) {
    if (depth > 14 || *visited >= 2400 || pane < GUEST_LO || pane + 0xa8 >= GUEST_HI) return;
    (*visited)++;
    if (pane != root) {
        uint8_t fl = *(const uint8_t *)(uintptr_t)(pane + 0x58);
        uint8_t ga = *(const uint8_t *)(uintptr_t)(pane + 0x5a);
        if ((fl & 1u) == 0 || ga == 0) return;
        char pnm[32];
        eui_find_pane_name(pane, pnm);
        int idx = eui_parse_cat_pane_idx(pnm);
        if (idx >= 0) {
            float x0, y0, x1, y1, cx, cy;
            if (eui_pane_rect(pane, &x0, &y0, &x1, &y1, &cx, &cy)) {
                if (cy >= 145.0f && cy <= 330.0f) {
                    float hw = 34.0f, hh = 36.0f;
                    if (ux >= cx - hw && ux <= cx + hw && uy >= cy - hh && uy <= cy + hh) {
                        float d = (ux - cx) * (ux - cx) + (uy - cy) * (uy - cy);
                        if (*out_idx < 0 || d < *out_dist) {
                            *out_idx = idx;
                            *out_dist = d;
                        }
                    }
                }
            }
        }
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        eui_find_cat_pane_hit_walk(link - 0x08, root, depth + 1, visited, ux, uy, out_idx, out_dist);
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
}

static bool eui_try_native_cat_tap(uint64_t scr, uint32_t sid, float ux, float uy, uint64_t pf) {
    if (uy < 135.0f || scr < GUEST_LO || scr + 0x40 >= GUEST_HI) return false;

    if (sid == 46 && scr + 0x3a60 < GUEST_HI) {
        int32_t eng = *(const int32_t *)(uintptr_t)(scr + 0x3a48);
        if (eng == 0) {
            int hit = dt_native_hit_inv_cat(ux, uy);
            if (hit < 0) {
                uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
                if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
                    uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
                    int visited = 0, hi = -1; float bd = 1e9f;
                    eui_find_cat_pane_hit_walk(root, root, 0, &visited, ux, uy, &hi, &bd);
                    if (hi >= 0 && hi <= 6) {
                        int32_t spg = *(const int32_t *)(uintptr_t)(scr + 0x3690ull + (uint64_t)hi * 0x80ull + 0x78ull);
                        if (spg >= 0) hit = hi;
                    }
                }
            }
            if (hit >= 0 && hit <= 6) {
                dt_native_set_inv_cat_target(hit);
                LOG("[catgrid-tap] sid=46 INV ux=%.0f uy=%.0f -> cat=%d\n", ux, uy, hit);
                return true;
            }
            return false;
        }
        if (eng == 2) {
            uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
            if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
                uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
                int visited = 0, hi = -1; float bd = 1e9f;
                eui_find_cat_pane_hit_walk(root, root, 0, &visited, ux, uy, &hi, &bd);
                if (hi >= 0 && hi <= 3) {
                    dt_native_set_log_target(hi);
                    LOG("[catgrid-tap] sid=46 LOG ux=%.0f uy=%.0f -> tab=%d\n", ux, uy, hi);
                    return true;
                }
            }
            return false;
        }
        return false;
    }

    uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
    if (lyt < GUEST_LO || lyt + 0x20 >= GUEST_HI) return false;
    uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
    int visited = 0, hit_idx = -1;
    float best_d = 1e9f;
    eui_find_cat_pane_hit_walk(root, root, 0, &visited, ux, uy, &hit_idx, &best_d);
    if (hit_idx >= 0) {
        if (sid == 33 && hit_idx <= 4) {
            dt_native_set_comp_target(hit_idx);
            LOG("[catgrid-tap] sid=33 COMP ux=%.0f uy=%.0f -> cat=%d\n", ux, uy, hit_idx);
            return true;
        }
        g_catgrid_pending_cat = hit_idx;
        g_catgrid_pending_ux = ux;
        g_catgrid_pending_uy = uy;
        g_catgrid_pending_xy = true;
        g_catgrid_pending_frame = pf;
        LOG("[catgrid-tap] sid=%u SHOP ux=%.0f uy=%.0f -> cat=%d\n", sid, ux, uy, hit_idx);
        return true;
    }
    return false;
}

// ---- Individual 1.9.0 Fix Handlers ----

int dt190_fix_slate_tab(Cpu *c) {
    int tgt = dt_native_take_slate_target();
    if (tgt >= 0 && tgt <= 3 && c->x[0] >= GUEST_LO && c->x[0] + 0x40 < GUEST_HI) {
        uint32_t cur = *(const uint32_t *)(uintptr_t)(c->x[0] + 0x28);
        c->x[1] = (uint64_t)tgt;
        if (c->x[2] != 0) c->x[2] = (tgt > (int)cur) ? 1ull : 2ull;
        LOG("[slate-native] direct tab jump %u -> %d (dir=%llu)\n",
            cur, tgt, (unsigned long long)c->x[2]);
    }
    return 0;
}

int dt190_fix_pause_open_tab(Cpu *c) {
    uint64_t pscr = c->x[19];
    if (pscr >= GUEST_LO && pscr + 0x3c00 < GUEST_HI) {
        g_pause_scr_190 = pscr;
        dt_native_reset_link_rot();
        int tgt = dt_native_take_pause_target();
        if (tgt >= 0 && tgt <= 2) sid30_latch_pause_eng_190(tgt);
        if (tgt >= 0 && tgt <= 2) {
            *(uint32_t *)(uintptr_t)(pscr + 0x3a48) = (uint32_t)tgt;
            *(uint32_t *)(uintptr_t)(pscr + 0x3a4c) = (uint32_t)tgt;
            int vis = (tgt == 2) ? 0 : (tgt == 0) ? 1 : 2;
            dt_native_set_pause_live(vis, -1, -1);
            LOG("[pause-native] pre-layout open tab -> %d (0=Inv,1=Sys,2=Log)\n", tgt);
        } else {
            uint32_t cur_open = *(const uint32_t *)(uintptr_t)(pscr + 0x3a48);
            if (cur_open <= 2) *(uint32_t *)(uintptr_t)(pscr + 0x3a4c) = cur_open;
        }
        __atomic_store_n(&g_native_pause_settled, 1, __ATOMIC_RELEASE);
    }
    return 0;
}

int dt190_fix_pause_tab_switch(Cpu *c) {
    uint64_t pscr = c->x[19];
    if (pscr >= GUEST_LO && pscr + 0x3c00 < GUEST_HI) {
        g_pause_scr_190 = pscr;
        uint32_t cur = *(const uint32_t *)(uintptr_t)(pscr + 0x3a48);
        int tgt = dt_native_take_pause_target();
        if (tgt >= 0 && tgt <= 2) sid30_latch_pause_eng_190(tgt);
        if (tgt >= 0 && tgt <= 2) {
            *(uint32_t *)(uintptr_t)(pscr + 0x3a4c) = (uint32_t)tgt;
            int snap = ((cur == 1 && tgt == 2) || (cur == 2 && tgt == 1)) ? 1 : 0;
            if (snap) __atomic_store_n(&g_pause_snap_once, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&g_native_pause_settled, 0, __ATOMIC_RELEASE);
            int vis = (tgt == 2) ? 0 : (tgt == 0) ? 1 : 2;
            dt_native_set_pause_live(vis, -1, -1);
            LOG("[pause-native] direct in-menu tab switch %u -> %d (snap=%d)\n", cur, tgt, snap);
        } else {
            __atomic_store_n(&g_native_pause_settled, 0, __ATOMIC_RELEASE);
        }
    }
    return 0;
}

int dt190_fix_pause_tab_snap(Cpu *c) {
    if (__atomic_exchange_n(&g_pause_snap_once, 0, __ATOMIC_ACQ_REL) != 0) {
        c->x[1] = 1;
    }
    return 0;
}

int dt190_fix_eui_force_slate_hit(Cpu *c) {
    uint64_t scr = c->x[19];
    if (scr >= GUEST_LO && scr + 0x100 < GUEST_HI && *(const uint8_t *)(uintptr_t)(scr + 0xfe) == 2) {
        uint32_t sid = *(const uint32_t *)(uintptr_t)(scr + 0xc0);
        if (sid == 42) return (framepace_paused() && framepace_slate_tab_190() == 1) ? 1 : 0;
        if (sid == 17 || sid == 74 || sid == 76) return framepace_screen_active_190(68) ? 1 : 0;
        if (sid == 4 || sid == 19 || sid == 20 || sid == 21 || sid == 23 ||
            sid == 31 || sid == 32 || sid == 33 || sid == 34 ||
            sid == 46 || sid == 48 || sid == 49 || sid == 50 || sid == 52 || sid == 53 ||
            sid == 55 || sid == 56 || sid == 57 || sid == 59 || sid == 60 || sid == 61 ||
            sid == 62 || sid == 63 || sid == 97 || sid == 98) return 1;
    }
    return 0;
}

int dt190_fix_eui_bypass_hid(Cpu *c) {
    (void)c;
    return 1;
}

int dt190_fix_opt_decide(Cpu *c) {
    uint64_t scr = c->x[0];
    if (scr && scr == g_opt_pending_scr && g_opt_pending_op <= 2 && scr + 0x36d0 < GUEST_HI) {
        uint64_t pf = renderer_present_count() + 1;
        if (pf >= g_opt_pending_frame && pf - g_opt_pending_frame <= 8) {
            *(uint32_t *)(uintptr_t)(scr + 0x36c0) = g_opt_pending_op;
            LOG("[opt-decide] applied op=%u at 0xe30668 (dt=%llu frames)\n",
                g_opt_pending_op, (unsigned long long)(pf - g_opt_pending_frame));
        }
        g_opt_pending_op = 3;
    }
    return 0;
}

int dt190_fix_catgrid_update(Cpu *c) {
    uint64_t pf = renderer_present_count() + 1;
    uint64_t grid = c->x[0];
    if (grid < GUEST_LO || grid + 0x2f8 >= GUEST_HI) return 0;

    int32_t tab_cap = *(const int32_t *)(uintptr_t)(grid + 0x288);
    int32_t tab_cnt = *(const int32_t *)(uintptr_t)(grid + 0x2a8);
    uint64_t arr    = *(const uint64_t *)(uintptr_t)(grid + 0x290);
    if (tab_cnt < 2 || tab_cnt > 12 || tab_cnt > tab_cap || arr < GUEST_LO || arr + (uint64_t)tab_cnt * 8ull >= GUEST_HI)
        return 0;

    if (g_msg74_choices_frame != 0 && pf >= g_msg74_choices_frame && pf - g_msg74_choices_frame <= 2)
        return 0;

    int32_t tgt = -1;
    float ux = 0.0f, uy = 0.0f;
    int hold = 0, trig = 0, rel = 0;
    bool have_tap = false;
    if (pf != g_catgrid_last_trig_pf && dt_native_eui_poll(&ux, &uy, &hold, &trig, &rel) && trig) {
        have_tap = true;
    } else if (g_catgrid_pending_xy && pf >= g_catgrid_pending_frame && pf - g_catgrid_pending_frame <= 6) {
        ux = g_catgrid_pending_ux;
        uy = g_catgrid_pending_uy;
        have_tap = true;
    }
    if (have_tap && uy >= 135.0f) {
        int best_i = -1;
        float best_d = 1e9f;
        for (int i = 0; i < tab_cnt; i++) {
            uint64_t tab = *(const uint64_t *)(uintptr_t)(arr + (uint64_t)i * 8ull);
            if (tab < GUEST_LO || tab + 0x390 >= GUEST_HI) continue;
            uint8_t dis0 = *(const uint8_t *)(uintptr_t)(tab + 0x38c);
            uint8_t dis1 = *(const uint8_t *)(uintptr_t)(tab + 0x38d);
            if (dis0 | dis1) continue;
            uint64_t ticon = *(const uint64_t *)(uintptr_t)(tab + 0x2e0);
            if (ticon < GUEST_LO || ticon + 0x18 >= GUEST_HI)
                ticon = *(const uint64_t *)(uintptr_t)(tab + 0x2e8);
            if (ticon < GUEST_LO || ticon + 0x18 >= GUEST_HI) continue;
            uint64_t pane = *(const uint64_t *)(uintptr_t)(ticon + 0x08);
            if (pane < GUEST_LO || pane + 0x98 >= GUEST_HI) continue;
            uint8_t pfl = *(const uint8_t *)(uintptr_t)(pane + 0x58);
            uint8_t pga = *(const uint8_t *)(uintptr_t)(pane + 0x5a);
            if ((pfl & 1u) == 0 || pga == 0) continue;
            float x0, y0, x1, y1, cx, cy;
            if (eui_pane_rect(pane, &x0, &y0, &x1, &y1, &cx, &cy)) {
                float hw = 34.0f, hh = 38.0f;
                if (ux >= cx - hw && ux <= cx + hw && uy >= cy - hh && uy <= cy + hh) {
                    float d = (ux - cx) * (ux - cx) + (uy - cy) * (uy - cy);
                    if (best_i < 0 || d < best_d) { best_i = i; best_d = d; }
                }
            }
        }
        if (best_i >= 0) {
            g_catgrid_last_trig_pf = pf;
            g_catgrid_pending_cat = -1;
            g_catgrid_pending_xy = false;
            dt_native_note_eui_hit(pf);
            dt_native_set_down_hit(true);
            tgt = best_i;
        }
    }

    if (tgt < 0 && g_catgrid_pending_cat >= 0) {
        if (pf >= g_catgrid_pending_frame && pf - g_catgrid_pending_frame <= 6) {
            int want = g_catgrid_pending_cat;
            if (want < tab_cnt) tgt = want;
        }
        g_catgrid_pending_cat = -1;
        g_catgrid_pending_xy = false;
    }

    if (tgt >= 0 && tgt < tab_cnt) {
        uint64_t tab = *(const uint64_t *)(uintptr_t)(arr + (uint64_t)tgt * 8ull);
        if (tab >= GUEST_LO && tab + 0x390 < GUEST_HI) {
            uint8_t dis0 = *(const uint8_t *)(uintptr_t)(tab + 0x38c);
            uint8_t dis1 = *(const uint8_t *)(uintptr_t)(tab + 0x38d);
            int32_t cur_cat = *(const int32_t *)(uintptr_t)(grid + 0x2e8);
            if (!(dis0 | dis1) && tgt != cur_cat) {
                c->x[1] = 0;
                c->x[2] = (uint64_t)tgt;
                LOG("[catgrid-native] 1-frame jump cur=%d -> cat=%d (n_tabs=%d)\n", cur_cat, tgt, tab_cnt);
                return 1;
            }
        }
    }
    return 0;
}

int dt190_fix_eui_hit(Cpu *c) {
    uint64_t scr = c->x[19], hitmgr = c->x[0], vt = c->x[8];
    if (!scr || !hitmgr || !vt) return 0;
    if (scr < GUEST_LO || scr + 0x1cf0 >= GUEST_HI) return 0;
    if (hitmgr < GUEST_LO || hitmgr + 0x40 >= GUEST_HI) return 0;
    if (vt < GUEST_LO || vt + 0x18 >= GUEST_HI) return 0;

    uint64_t pf = renderer_present_count() + 1;
    if (pf != g_last_sync_frame) {
        g_last_sync_frame = pf;
        eui_sync_pause_and_link_yaw();
        eui_check_capture_dump(pf);
    }

    if (*(const uint8_t *)(uintptr_t)(scr + 0xfe) != 2) return 0;
    uint32_t sid = *(const uint32_t *)(uintptr_t)(scr + 0xc0);
    if (eui_is_world_hud_sid(sid)) return 0;
    if (sid == 42 && (!framepace_paused() || framepace_slate_tab_190() != 1)) return 0;

    uint64_t head = hitmgr + 0x8;
    uint64_t prev_end = *(const uint64_t *)(uintptr_t)(hitmgr + 0x10);
    bool hm_empty = (prev_end == head || prev_end < GUEST_LO || prev_end >= GUEST_HI);

    bool is_modal_cand = (sid == 4 || sid == 17 || sid == 19 || sid == 20 || sid == 21 || sid == 23 ||
                          sid == 48 || sid == 49 || sid == 50 || sid == 52 || sid == 53 || sid == 55 ||
                          sid == 56 || sid == 57 || sid == 59 || sid == 60 || sid == 61 ||
                          sid == 62 || sid == 63 || sid == 74 || sid == 76 || sid == 97 || sid == 98);
    bool is_msg_dlg = (sid == 17 || sid == 74 || sid == 76);
    bool scr_hit_on = is_msg_dlg || (*(const uint8_t *)(uintptr_t)(scr + 0x1ce0) != 0);
    bool is_world_hud_sid = (sid == 0 || sid == 2 || sid == 3 || sid == 12 || sid == 13 || sid == 34 || sid == 37 || sid == 40 || sid == 41 || sid == 42 || sid == 45);
    if (!framepace_paused() && !is_world_hud_sid && is_modal_cand && !hm_empty && scr_hit_on) {
        uint64_t c0 = head;
        for (int g = 0; g < 48; g++) {
            uint64_t nx = *(const uint64_t *)(uintptr_t)c0;
            if (!nx || nx == head || nx < GUEST_LO || nx + 0x60 >= GUEST_HI) break;
            uint64_t hb0 = nx - 0x8;
            uint16_t fl0 = *(const uint16_t *)(uintptr_t)(hb0 + 0x3a);
            float tx0, ty0, tx1, ty1, sx0, sy0;
            bool ok = ((fl0 & 0x10u) != 0) || sid == 17 || sid == 19 || sid == 20 || sid == 21 || sid == 23 || sid == 74 || sid == 76;
            if (ok && eui_button_rect_ex(sid, hb0, &tx0, &ty0, &tx1, &ty1, &sx0, &sy0) > 0) {
                dt_native_mark_modal_eui(pf, sid);
                break;
            }
            if (nx == prev_end) break;
            c0 = nx;
        }
    }

    if (!framepace_paused() && !is_world_hud_sid && !eui_is_non_closable_sid(sid) && !hm_empty && scr_hit_on) {
        if (!framepace_screen_active_190(69) && !framepace_screen_active_190(75) &&
            !framepace_screen_active_190(86) && !framepace_screen_active_190(89)) {
            uint64_t c1 = head;
            for (int g = 0; g < 48; g++) {
                uint64_t nx = *(const uint64_t *)(uintptr_t)c1;
                if (!nx || nx == head || nx < GUEST_LO || nx + 0x60 >= GUEST_HI) break;
                uint64_t hb1 = nx - 0x8;
                float tx0, ty0, tx1, ty1, sx0, sy0;
                if (eui_button_rect_ex(sid, hb1, &tx0, &ty0, &tx1, &ty1, &sx0, &sy0) > 0 &&
                    (tx1 - tx0) >= 24.0f && (ty1 - ty0) >= 18.0f) {
                    dt_native_mark_closable_menu(pf, sid);
                    static uint32_t s_last_logged_closable = 0xFFFFFFFFu;
                    if (s_last_logged_closable != sid) {
                        s_last_logged_closable = sid;
                        LOG("[closable-menu] auto-X active on sid=%u\n", sid);
                    }
                    break;
                }
                if (nx == prev_end) break;
                c1 = nx;
            }
        }
    }

    if (!scr_hit_on &&
        !is_modal_cand && sid != 31 && sid != 32 && sid != 33 && sid != 34 && sid != 42 && sid != 46)
        return 0;

    bool map_free_now = false;
    if (sid == 42 && g_game_version == 190 && MAIN_BASE && !framepace_screen_active_190(34)) {
        uint64_t mm_ptr = MAIN_BASE + 0x1e17ef8ull;
        uint64_t mm = (mm_ptr >= GUEST_LO && mm_ptr + 8 < GUEST_HI) ? *(const uint64_t *)(uintptr_t)mm_ptr : 0;
        if (mm >= GUEST_LO && mm + 0x3900 < GUEST_HI) {
            bool cur_enabled = (*(const uint8_t *)(uintptr_t)(mm + 0x3885) != 0) &&
                               (*(const uint8_t *)(uintptr_t)(mm + 0x38c8) != 0);
            map_free_now = cur_enabled && !framepace_screen_active_190(68) && !framepace_screen_active_190(62);
            atomic_store_explicit(&g_map_cursor_free_flag, map_free_now ? 1 : 0, memory_order_release);
            float zoom = *(const float *)(uintptr_t)(mm + 0x888);
            if (map_free_now && isfinite(zoom) && zoom >= 0.01f && zoom <= 20.0f) {
                float cur_mx = *(const float *)(uintptr_t)(mm + 0x3868);
                float cur_my = *(const float *)(uintptr_t)(mm + 0x386c);
                float cur_cx = *(const float *)(uintptr_t)(mm + 0x3878);
                float cur_cy = *(const float *)(uintptr_t)(mm + 0x387c);
                if (atomic_exchange_explicit(&g_map_tap_pending, 0, memory_order_acq_rel) != 0) {
                    float tux = atomic_load_explicit(&g_map_tap_ux, memory_order_relaxed);
                    float tuy = atomic_load_explicit(&g_map_tap_uy, memory_order_relaxed);
                    float ix = tux, iy = tuy, id = 9999.0f;
                    bool hit_icon = map_scan_nearest_icon_190(c, mm, tux, tuy, 48.0f, &ix, &iy, &id);
                    float tx = hit_icon ? ix : tux;
                    float ty = hit_icon ? iy : tuy;
                    float dx = tx - cur_cx, dy = ty - cur_cy;
                    float dist = hypotf(dx, dy);
                    if (dist > 8.0f) {
                        map_jump_to_190(c, mm, cur_mx + dx / zoom, cur_my + dy / zoom);
                        float nm_x = *(const float *)(uintptr_t)(mm + 0x3868);
                        float nm_y = *(const float *)(uintptr_t)(mm + 0x386c);
                        float sc_x = *(const float *)(uintptr_t)(mm + 0x880);
                        float sc_y = *(const float *)(uintptr_t)(mm + 0x884);
                        if (isfinite(nm_x) && isfinite(nm_y) && isfinite(sc_x) && isfinite(sc_y)) {
                            *(float *)(uintptr_t)(mm + 0x3878) = (nm_x + sc_x) * zoom;
                            *(float *)(uintptr_t)(mm + 0x387c) = (nm_y + sc_y) * zoom;
                        }
                        uint64_t mim_ptr = MAIN_BASE + 0x1e18eb8ull;
                        if (mim_ptr >= GUEST_LO && mim_ptr + 8 < GUEST_HI) {
                            uint64_t mim = *(const uint64_t *)(uintptr_t)mim_ptr;
                            if (mim >= GUEST_LO && mim + 0x420 < GUEST_HI) {
                                *(uint64_t *)(uintptr_t)(mim + 0x410) = 0;
                                *(uint64_t *)(uintptr_t)(mim + 0x408) = 0;
                            }
                        }
                        if (scr >= GUEST_LO && scr + 0x3630 < GUEST_HI) {
                            uint64_t mctrl = *(const uint64_t *)(uintptr_t)(scr + 0x3628);
                            if (mctrl >= GUEST_LO && mctrl + 0xb358 < GUEST_HI) {
                                *(uint8_t *)(uintptr_t)(mctrl + 0xb33a) = 0;
                                *(uint32_t *)(uintptr_t)(mctrl + 0xb350) = 0;
                            }
                        }
                        g_map_tap_a_due_pf = pf + 3;
                    } else {
                        g_map_tap_a_due_pf = pf;
                    }
                    atomic_store_explicit(&g_map_magnet_active, 0, memory_order_release);
                }
                if (g_map_tap_a_due_pf != 0 && pf >= g_map_tap_a_due_pf) {
                    g_map_tap_a_due_pf = 0;
                    atomic_store_explicit(&g_map_tap_a_ready, 1, memory_order_release);
                }
                float nix = 0.0f, niy = 0.0f, ndist = 9999.0f;
                if (map_scan_nearest_icon_190(c, mm, cur_cx, cur_cy, 96.0f, &nix, &niy, &ndist)) {
                    float dx = nix - cur_cx, dy = niy - cur_cy;
                    atomic_store_explicit(&g_map_near_x, dx, memory_order_relaxed);
                    atomic_store_explicit(&g_map_near_y, dy, memory_order_relaxed);
                    atomic_store_explicit(&g_map_near_dist, ndist, memory_order_relaxed);
                    atomic_store_explicit(&g_map_near_pf, pf, memory_order_release);
                    if (atomic_load_explicit(&g_map_magnet_active, memory_order_acquire) != 0 && g_map_tap_a_due_pf == 0) {
                        if (ndist <= 1.2f || ndist >= 86.0f) {
                            atomic_store_explicit(&g_map_magnet_active, 0, memory_order_release);
                        } else {
                            float frac = (ndist < 5.0f) ? 1.0f : 0.38f;
                            map_jump_to_190(c, mm, cur_mx + (dx * frac) / zoom, cur_my + (dy * frac) / zoom);
                        }
                    }
                } else {
                    atomic_store_explicit(&g_map_near_dist, 9999.0f, memory_order_relaxed);
                    atomic_store_explicit(&g_map_near_pf, pf, memory_order_release);
                    atomic_store_explicit(&g_map_magnet_active, 0, memory_order_release);
                }
            } else {
                g_map_tap_a_due_pf = 0;
                atomic_store_explicit(&g_map_tap_pending, 0, memory_order_release);
                atomic_store_explicit(&g_map_magnet_active, 0, memory_order_release);
                atomic_store_explicit(&g_map_near_dist, 9999.0f, memory_order_relaxed);
            }
        }
    }
    if (sid == 42 && map_free_now) return 0;
    if (sid == 33) grid_apply_page_step_190(c, scr, &g_comp_page_step_req, dt_native_comp_detail_open(), 0x3670);
    if (sid == 32) grid_apply_page_step_190(c, scr, &g_album_page_step_req, dt_native_album_detail_open(), 0x3650);

    float ux = 0.0f, uy = 0.0f;
    int hold = 0, trig = 0, rel = 0;
    if (!dt_native_eui_poll(&ux, &uy, &hold, &trig, &rel)) {
        g_eui_down_hm = 0;
        g_eui_down_hb = 0;
        return 0;
    }

    if (sid == 1 && framepace_title_has_subscreen()) return 0;
    if ((sid == 19 || sid == 20 || sid == 21 || sid == 23) &&
        g_msg74_choices_frame != 0 && pf >= g_msg74_choices_frame && pf - g_msg74_choices_frame <= 2)
        return 0;
    if (rel && g_eui_rel_done_frame == pf) return 0;
    if (g_eui_down_hm != 0 && g_eui_down_hm != hitmgr) return 0;
    if (hm_empty) return 0;

    bool do_log = true;
    for (int i = 0; i < g_eui_logged_n; i++) if (g_eui_logged_scrs[i] == scr) { do_log = false; break; }
    if (do_log && g_eui_logged_n < 48) g_eui_logged_scrs[g_eui_logged_n++] = scr;

    *(uint32_t *)(uintptr_t)(hitmgr + 0x38) |= 0x6u;

    bool relax_bit4 = (sid == 17 || sid == 19 || sid == 20 || sid == 21 || sid == 23 ||
                       sid == 32 || sid == 33 || sid == 42 ||
                       sid == 74 || sid == 76);
    uint64_t matched_hb = 0;
    float matched_sx = ux, matched_sy = uy;
    float matched_x0 = 0.0f, matched_x1 = 0.0f;
    bool matched_bit4 = false;
    float best_d2 = 1e30f;
    int total_hm = 0, usable = 0;

    uint64_t cur = head;
    for (int guard = 0; guard < 128; guard++) {
        uint64_t nxt = *(const uint64_t *)(uintptr_t)cur;
        if (!nxt || nxt == head || nxt < GUEST_LO || nxt + 0x60 >= GUEST_HI) break;
        total_hm++;
        uint64_t hb = nxt - 0x8;
        uint16_t fl0 = *(const uint16_t *)(uintptr_t)(hb + 0x3a);
        bool is_b4 = (fl0 & 0x10u) != 0;
        bool vis_ok = true;
        if (relax_bit4) {
            uint64_t hp = *(const uint64_t *)(uintptr_t)(hb + 0x58);
            vis_ok = eui_pane_tree_visible(hp);
        }
        if (vis_ok && (relax_bit4 || is_b4)) {
            float bx0, by0, bx1, by1, sx, sy;
            int mode = eui_button_rect_ex(sid, hb, &bx0, &by0, &bx1, &by1, &sx, &sy);
            if (mode > 0) {
                float cx = 0.5f * (bx0 + bx1), cy = 0.5f * (by0 + by1);
                if (relax_bit4 && (cx < -645.0f || cx > 645.0f || cy < -365.0f || cy > 365.0f))
                    mode = 0;
                if (sid == 46 && !is_b4 && cy >= 165.0f && cy <= 220.0f && (bx1 - bx0) <= 44.0f && (by1 - by0) <= 44.0f)
                    mode = 0;
                if (sid == 33 && !is_b4 && cy >= 225.0f && cy <= 275.0f && (bx1 - bx0) <= 44.0f && (by1 - by0) <= 44.0f)
                    mode = 0;
                bool slate_grid_open = (sid == 33) || (sid == 32 && !dt_native_album_detail_open());
                if (slate_grid_open && fabsf(cx) > 535.0f && cy >= -255.0f && cy <= 255.0f)
                    mode = 0;
                if (slate_grid_open && fabsf(ux) >= 540.0f && uy >= -190.0f && uy <= 155.0f)
                    mode = 0;
                if (sid == 20 && !is_b4 && cy >= 265.0f && cy <= 320.0f && (bx1 - bx0) <= 44.0f && (by1 - by0) <= 44.0f)
                    mode = 0;
                if (sid == 52 && (cy < -270.0f || cy > 220.0f))
                    mode = 0;
            }
            if (mode > 0) {
                if (do_log && usable < 16) {
                    LOG("[eui-rect] sid=%u [%d] hb=%llx fl=0x%04x m=%d rect=(%.0f..%.0f,%.0f..%.0f)\n",
                        sid, usable, (unsigned long long)hb, fl0, mode, bx0, bx1, by0, by1);
                }
                usable++;
                if (ux >= bx0 - 6.0f && ux <= bx1 + 6.0f &&
                    uy >= by0 - 4.0f && uy <= by1 + 4.0f) {
                    float cx = 0.5f * (bx0 + bx1), cy = 0.5f * (by0 + by1);
                    float dx = ux - cx, dy = uy - cy;
                    float d2 = dx * dx + dy * dy;
                    if (!matched_hb || (is_b4 && !matched_bit4) || (is_b4 == matched_bit4 && d2 < best_d2)) {
                        matched_bit4 = is_b4;
                        best_d2 = d2;
                        matched_hb = hb;
                        matched_sx = sx;
                        matched_sy = sy;
                        matched_x0 = bx0;
                        matched_x1 = bx1;
                    }
                }
            }
        }
        if (nxt == prev_end) break;
        cur = nxt;
    }
    if (do_log) LOG("[eui-diag] sid=%u total=%d usable=%d\n", sid, total_hm, usable);

    uint64_t fn = *(const uint64_t *)(uintptr_t)(vt + 0x10);
    if (!fn || fn < GUEST_LO || fn >= GUEST_HI) return 0;

    if ((sid == 17 || sid == 74 || sid == 76) && usable > 0)
        g_msg74_choices_frame = pf;
    if (trig && uy >= 135.0f && (sid == 19 || sid == 20 || sid == 21 || sid == 23 || sid == 33 || sid == 46)) {
        if (eui_try_native_cat_tap(scr, sid, ux, uy, pf)) {
            dt_native_set_down_hit(true);
            dt_native_note_eui_hit(pf);
            return 0;
        }
    }
    if (trig) {
        if (matched_hb != 0) {
            g_eui_down_hm = hitmgr;
            g_eui_down_hb = matched_hb;
            g_eui_down_bx0 = matched_x0;
            g_eui_down_bx1 = matched_x1;
            dt_native_set_down_hit(true);
            dt_native_note_eui_hit(pf);
        } else {
            return 0;
        }
    }

    uint64_t prev_hit = *(const uint64_t *)(uintptr_t)(hitmgr + 0x28);
    uint64_t target_hb = matched_hb;
    bool suppress_decide = false;
    if (rel) {
        if (g_eui_down_hm == hitmgr && g_eui_down_hb != 0) {
            target_hb = (matched_hb != 0) ? matched_hb : g_eui_down_hb;
            if (prev_hit != target_hb) *(uint64_t *)(uintptr_t)(hitmgr + 0x28) = target_hb;
            if (sid == 52 && target_hb >= GUEST_LO && target_hb + 0x60 < GUEST_HI && scr + 0x36d0 < GUEST_HI) {
                int32_t nopt = *(const int32_t *)(uintptr_t)(scr + 0x36b0);
                uint64_t arr = *(const uint64_t *)(uintptr_t)(scr + 0x36b8);
                uint32_t tbl_n = *(const uint32_t *)(uintptr_t)(MAIN_BASE + 0x1e2e610ull);
                uint64_t tbl_p = *(const uint64_t *)(uintptr_t)(MAIN_BASE + 0x1e2e618ull);
                int opt_type = -1;
                if (nopt > 0 && nopt <= 32 && arr >= GUEST_LO && arr + (uint64_t)nopt * 8 < GUEST_HI &&
                    tbl_p >= GUEST_LO && tbl_n > 0 && tbl_n < 64) {
                    for (int oi = 0; oi < nopt; oi++) {
                        uint64_t ent = *(const uint64_t *)(uintptr_t)(arr + (uint64_t)oi * 8);
                        if (ent < GUEST_LO || ent + 0x58 >= GUEST_HI) continue;
                        uint32_t oid = *(const uint32_t *)(uintptr_t)(ent + 0x50);
                        uint32_t idx = (tbl_n > oid) ? oid : 0;
                        uint32_t tp  = *(const uint32_t *)(uintptr_t)(tbl_p + (uint64_t)idx * 0x30 + 0x10);
                        uint64_t hb_off = (tp == 0) ? 0x18 : (tp == 1) ? 0x20 : (tp == 2) ? 0x28 : 0;
                        if (hb_off && *(const uint64_t *)(uintptr_t)(ent + hb_off) == target_hb) {
                            opt_type = (int)tp;
                            break;
                        }
                    }
                }
                uint32_t op = 3;
                if (opt_type == 0) {
                    op = 0;
                } else if (opt_type == 1) {
                    float mid = 0.5f * (g_eui_down_bx0 + g_eui_down_bx1);
                    op = (ux < mid) ? 1u : 2u;
                }
                if (op <= 2) {
                    *(uint32_t *)(uintptr_t)(scr + 0x36c0) = op;
                    g_opt_pending_scr = scr;
                    g_opt_pending_op = op;
                    g_opt_pending_frame = pf;
                }
                LOG("[opt-tap] type=%d op=%u ux=%.0f bx=(%.0f..%.0f)\n",
                    opt_type, op, ux, g_eui_down_bx0, g_eui_down_bx1);
            } else if (sid == 17 || sid == 74 || sid == 76) {
                int32_t maxq = (scr + 0x758 < GUEST_HI) ? *(const int32_t *)(uintptr_t)(scr + 0x750) : 0;
                int32_t curq = (scr + 0x758 < GUEST_HI) ? *(const int32_t *)(uintptr_t)(scr + 0x754) : 0;
                LOG("[msg-tap] sid=%u ux=%.0f uy=%.0f bx=(%.0f..%.0f) qty=%d/%d\n",
                    sid, ux, uy, g_eui_down_bx0, g_eui_down_bx1, curq, maxq);
                if (maxq > 1 && maxq <= 999 && uy >= -190.0f && uy <= -135.0f && (g_eui_down_bx1 - g_eui_down_bx0) >= 160.0f) {
                    if (ux < g_eui_down_bx0 + 82.0f) {
                        dt_native_queue_opt_step(-1);
                        suppress_decide = true;
                    } else if (ux >= g_eui_down_bx0 + 112.0f && ux <= g_eui_down_bx0 + 195.0f) {
                        dt_native_queue_opt_step(1);
                        suppress_decide = true;
                    }
                }
            }
            dt_native_note_eui_hit(pf);
            g_eui_rel_done_frame = pf;
        }
        g_eui_down_hm = 0;
        g_eui_down_hb = 0;
    }

    if (!suppress_decide && target_hb >= GUEST_LO && target_hb + 0x40 < GUEST_HI) {
        uint16_t *thfl = (uint16_t *)(uintptr_t)(target_hb + 0x3a);
        *thfl = (uint16_t)((*thfl | 0x5fu) & ~0x200u);
    }
    if (suppress_decide) *(uint64_t *)(uintptr_t)(hitmgr + 0x28) = 0;

    g_eui_hit_pos[0] = matched_hb ? matched_sx : ux;
    g_eui_hit_pos[1] = matched_hb ? matched_sy : uy;
    c->x[1] = (trig || hold) ? (uint64_t)(uintptr_t)g_eui_hit_pos : 0ull;
    c->x[2] = (uint64_t)(trig ? 1 : 0);
    c->x[3] = (uint64_t)((rel && !suppress_decide) ? 1 : 0);
    c->x[4] = (uint64_t)(hold ? 1 : 0);
    c->x[8] = fn;
    return 1;
}

int dt190_fix_pause_null_item(Cpu *c) {
    uint64_t scr = c->x[19];
    if (scr >= GUEST_LO && scr + 0x3650 < GUEST_HI) {
        uint64_t item = *(const uint64_t *)(uintptr_t)(scr + 0x3648);
        if (item >= GUEST_LO && item + 0x38 < GUEST_HI) return 0;
    }
    LOG("[pause-guard] blocked NULL PouchItem* at 0xe3f4e0 (scr=%llx)\n", (unsigned long long)scr);
    return 1;
}

int dt190_fix_base_eui_bypass_hid(Cpu *c) {
    uint64_t scr = c->x[19];
    if (scr >= GUEST_LO && scr + 0x108 < GUEST_HI) {
        uint32_t sid = *(const uint32_t *)(uintptr_t)(scr + 0xc0);
        if (sid == 17 || sid == 74 || sid == 76) {
            if (framepace_screen_active_190(68)) return 1;
        }
    }
    return 0;
}

int dt190_fix_base_eui_hit(Cpu *c) {
    uint64_t scr = c->x[19];
    if (scr >= GUEST_LO && scr + 0x108 < GUEST_HI) {
        uint32_t sid = *(const uint32_t *)(uintptr_t)(scr + 0xc0);
        if (sid == 17 || sid == 74 || sid == 76) {
            if (framepace_screen_active_190(68)) return dt190_fix_eui_hit(c);
            uint64_t hitmgr = c->x[0];
            if (g_eui_down_hm == hitmgr) { g_eui_down_hm = 0; g_eui_down_hb = 0; }
            if (hitmgr >= GUEST_LO && hitmgr + 0x38 < GUEST_HI) {
                uint64_t stuck = *(const uint64_t *)(uintptr_t)(hitmgr + 0x28);
                if (stuck) {
                    *(uint64_t *)(uintptr_t)(hitmgr + 0x28) = 0;
                    LOG("[elixir-fix] cleared stale sid=%u HitMgr+0x28=%llx\n", sid, (unsigned long long)stuck);
                }
            }
        }
    }
    return 0;
}

static pthread_mutex_t g_stamina_flyt_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t lyt; bool has_energy; bool used; } g_stamina_flyt_cache[16];
static int g_stamina_flyt_next = 0;

static pthread_mutex_t g_stamina_done_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t pf, scr, root; float sh_cx, sh_cy; bool used; } g_stamina_done[8];
static int g_stamina_done_next = 0;

static bool eui_ascii_icontains(const char *hay, size_t hay_len, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    if (hay_len < nlen) return false;
    for (size_t i = 0; i + nlen <= hay_len; i++) {
        size_t j = 0;
        for (; j < nlen; j++) {
            char a = hay[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
            if (b >= 'A' && b <= 'Z') b = (char)(b + ('a' - 'A'));
            if (a != b) break;
        }
        if (j == nlen) return true;
    }
    return false;
}

static bool eui_is_energy_name(const char *nm) {
    if (!nm || !nm[0]) return false;
    size_t len = 0;
    while (len < 32 && nm[len]) len++;
    return eui_ascii_icontains(nm, len, "energy") ||
           eui_ascii_icontains(nm, len, "ganbari") ||
           eui_ascii_icontains(nm, len, "stamina");
}

static bool eui_lyt_has_flyt_energy_190(uint64_t lyt) {
    if (lyt < GUEST_LO || (lyt & 7ull) || lyt + 0x50ull > GUEST_HI) return false;
    pthread_mutex_lock(&g_stamina_flyt_mu);
    for (int i = 0; i < 16; i++) {
        if (g_stamina_flyt_cache[i].used && g_stamina_flyt_cache[i].lyt == lyt) {
            bool res = g_stamina_flyt_cache[i].has_energy;
            pthread_mutex_unlock(&g_stamina_flyt_mu);
            return res;
        }
    }
    pthread_mutex_unlock(&g_stamina_flyt_mu);

    bool found = false;
    for (uint64_t off = 0x10; off <= 0x48 && !found; off += 8) {
        uint64_t p = *(const uint64_t *)(uintptr_t)(lyt + off);
        if (p < GUEST_LO || (p & 3ull) || p + 0x20ull > GUEST_HI) continue;
        if (*(const uint32_t *)(uintptr_t)p != 0x54594c46u) continue;
        uint32_t bsz = *(const uint32_t *)(uintptr_t)(p + 0x0cull);
        if (bsz < 0x20u) continue;
        if (bsz > 6144u) bsz = 6144u;
        if (p + (uint64_t)bsz > GUEST_HI) bsz = (uint32_t)(GUEST_HI - p);
        const char *buf = (const char *)(uintptr_t)p;
        if (eui_ascii_icontains(buf, bsz, "EnergyGauge") ||
            eui_ascii_icontains(buf, bsz, "Ganbari") ||
            eui_ascii_icontains(buf, bsz, "Stamina")) {
            found = true;
        }
    }

    pthread_mutex_lock(&g_stamina_flyt_mu);
    g_stamina_flyt_cache[g_stamina_flyt_next].lyt = lyt;
    g_stamina_flyt_cache[g_stamina_flyt_next].has_energy = found;
    g_stamina_flyt_cache[g_stamina_flyt_next].used = true;
    g_stamina_flyt_next = (g_stamina_flyt_next + 1) & 15;
    pthread_mutex_unlock(&g_stamina_flyt_mu);
    return found;
}

static uint64_t eui_parts_subroot_190(uint64_t pane) {
    if (pane < GUEST_LO || (pane & 7ull) || pane + 0x130ull > GUEST_HI) return 0;
    for (uint64_t off = 0xd0; off <= 0x120; off += 8) {
        uint64_t sub_lyt = *(const uint64_t *)(uintptr_t)(pane + off);
        if (sub_lyt < GUEST_LO || (sub_lyt & 7ull) || sub_lyt + 0x50ull > GUEST_HI) continue;
        bool has_flyt = false;
        for (uint64_t lo = 0x10; lo <= 0x48; lo += 8) {
            uint64_t f = *(const uint64_t *)(uintptr_t)(sub_lyt + lo);
            if (f >= GUEST_LO && !(f & 3ull) && f + 0x20ull <= GUEST_HI &&
                *(const uint32_t *)(uintptr_t)f == 0x54594c46u) {
                has_flyt = true;
                break;
            }
        }
        if (!has_flyt) continue;
        uint64_t sub_root = *(const uint64_t *)(uintptr_t)(sub_lyt + 0x18ull);
        if (sub_root >= GUEST_LO && !(sub_root & 7ull) && sub_root + 0xb0ull <= GUEST_HI) {
            return sub_root;
        }
    }
    return 0;
}

static int eui_collect_subtree_190(uint64_t start_pane, bool allow_parts_subroot,
                                   uint64_t *out_panes, int max_panes,
                                   float *cx_out, float *cy_out, float *bw_out, float *bh_out) {
    int count = 0, head = 0;
    out_panes[count++] = start_pane;
    float min_x = 1e9f, min_y = 1e9f, max_x = -1e9f, max_y = -1e9f;
    int vis_count = 0;
    while (head < count) {
        uint64_t p = out_panes[head++];
        if (p < GUEST_LO || (p & 7ull) || p + 0xb0ull > GUEST_HI) continue;
        uint8_t flag = *(const uint8_t *)(uintptr_t)(p + 0x58ull);
        uint8_t ga = *(const uint8_t *)(uintptr_t)(p + 0x5aull);
        float pw = *(const float *)(uintptr_t)(p + 0x50ull);
        float ph = *(const float *)(uintptr_t)(p + 0x54ull);
        float ptx = *(const float *)(uintptr_t)(p + 0x7cull);
        float pty = *(const float *)(uintptr_t)(p + 0x8cull);
        if ((flag & 1u) && ga > 0u && isfinite(pw) && isfinite(ph) &&
            isfinite(ptx) && isfinite(pty) && pw > 1.0f && ph > 1.0f && pw < 1000.0f && ph < 700.0f) {
            float sx = fabsf(*(const float *)(uintptr_t)(p + 0x70ull)) + fabsf(*(const float *)(uintptr_t)(p + 0x74ull));
            float sy = fabsf(*(const float *)(uintptr_t)(p + 0x80ull)) + fabsf(*(const float *)(uintptr_t)(p + 0x84ull));
            if (isfinite(sx) && isfinite(sy) && sx > 0.05f && sy > 0.05f) {
                float hw = pw * sx * 0.5f, hh = ph * sy * 0.5f;
                if (ptx - hw < min_x) min_x = ptx - hw;
                if (ptx + hw > max_x) max_x = ptx + hw;
                if (pty - hh < min_y) min_y = pty - hh;
                if (pty + hh > max_y) max_y = pty + hh;
                vis_count++;
            }
        }
        uint64_t sent = p + 0x20ull;
        uint64_t lk = *(const uint64_t *)(uintptr_t)(sent + 0x08ull);
        for (int n = 0; n < 48 && lk && lk != sent && count < max_panes; n++) {
            if (lk < GUEST_LO + 0x10ull || (lk & 7ull) || lk + 0x10ull > GUEST_HI) break;
            uint64_t ch = lk - 0x08ull;
            uint64_t nx = *(const uint64_t *)(uintptr_t)(lk + 0x08ull);
            bool dup = false;
            for (int k = 0; k < count; k++) {
                if (out_panes[k] == ch) { dup = true; break; }
            }
            if (!dup && ch >= GUEST_LO && !(ch & 7ull) && ch + 0xb0ull <= GUEST_HI) {
                out_panes[count++] = ch;
            }
            lk = nx;
        }
        if (allow_parts_subroot && count < max_panes) {
            uint64_t sub_root = eui_parts_subroot_190(p);
            if (sub_root) {
                bool dup = false;
                for (int k = 0; k < count; k++) {
                    if (out_panes[k] == sub_root) { dup = true; break; }
                }
                if (!dup) out_panes[count++] = sub_root;
            }
        }
    }
    if (vis_count == 0 || max_x <= min_x || max_y <= min_y) return 0;
    *cx_out = 0.5f * (min_x + max_x);
    *cy_out = 0.5f * (min_y + max_y);
    *bw_out = max_x - min_x;
    *bh_out = max_y - min_y;
    return count;
}

static void eui_apply_stamina_clearance_190(uint64_t scr, uint32_t sid) {
    extern bool widescreen_stamina_clearance_wanted(void);
    extern bool widescreen_stamina_clearance(float gauge_lx, float gauge_ly, float *out_dx, float *out_dy);
    if (framepace_paused() || sid == 4 || sid == 34 || sid == 44) return;
    if (!widescreen_stamina_clearance_wanted()) return;
    if (*(const uint8_t *)(uintptr_t)(scr + 0xfeull) != 2u) return;

    uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30ull);
    if (lyt < GUEST_LO || (lyt & 7ull) || lyt + 0x50ull > GUEST_HI) return;
    uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18ull);
    if (root < GUEST_LO || (root & 7ull) || root + 0xb0ull > GUEST_HI) return;

    uint64_t bfs[96];
    int n_bfs = 0, qh = 0;
    bfs[n_bfs++] = root;
    uint64_t target_roots[4];
    int n_targets = 0;
    while (qh < n_bfs && n_targets < 4) {
        uint64_t p = bfs[qh++];
        if (p < GUEST_LO || (p & 7ull) || p + 0xb0ull > GUEST_HI) continue;
        char pnm[32];
        eui_find_pane_name(p, pnm);
        if (eui_is_energy_name(pnm)) {
            target_roots[n_targets++] = p;
            continue;
        }
        uint64_t sent = p + 0x20ull;
        uint64_t lk = *(const uint64_t *)(uintptr_t)(sent + 0x08ull);
        for (int n = 0; n < 48 && lk && lk != sent && n_bfs < 96; n++) {
            if (lk < GUEST_LO + 0x10ull || (lk & 7ull) || lk + 0x10ull > GUEST_HI) break;
            uint64_t ch = lk - 0x08ull;
            uint64_t nx = *(const uint64_t *)(uintptr_t)(lk + 0x08ull);
            bool dup = false;
            for (int k = 0; k < n_bfs; k++) {
                if (bfs[k] == ch) { dup = true; break; }
            }
            if (!dup) bfs[n_bfs++] = ch;
            lk = nx;
        }
    }

    bool standalone_fallback = false;
    if (n_targets == 0 && sid != 37 && eui_lyt_has_flyt_energy_190(lyt)) {
        target_roots[n_targets++] = root;
        standalone_fallback = true;
    }

    uint64_t pf = renderer_present_count();
    for (int ti = 0; ti < n_targets; ti++) {
        uint64_t panes[96];
        float cx = 0.0f, cy = 0.0f, bw = 0.0f, bh = 0.0f;
        int np = eui_collect_subtree_190(target_roots[ti], !standalone_fallback, panes, 96, &cx, &cy, &bw, &bh);
        if (np <= 0) continue;
        if (standalone_fallback && (bw > 360.0f || bh > 360.0f)) continue;

        bool already_shifted = false;
        pthread_mutex_lock(&g_stamina_done_mu);
        for (int i = 0; i < 8; i++) {
            if (g_stamina_done[i].used && g_stamina_done[i].pf == pf && g_stamina_done[i].scr == scr &&
                g_stamina_done[i].root == target_roots[ti] &&
                fabsf(cx - g_stamina_done[i].sh_cx) < 0.1f && fabsf(cy - g_stamina_done[i].sh_cy) < 0.1f) {
                already_shifted = true;
                break;
            }
        }
        pthread_mutex_unlock(&g_stamina_done_mu);
        if (already_shifted) continue;

        float dx = 0.0f, dy = 0.0f;
        if (!widescreen_stamina_clearance(cx, cy, &dx, &dy)) continue;
        for (int pi = 0; pi < np; pi++) {
            uint64_t qp = panes[pi];
            float *mtx = (float *)(uintptr_t)(qp + 0x70ull);
            if (isfinite(mtx[3]) && isfinite(mtx[7])) {
                mtx[3] += dx;
                mtx[7] += dy;
            }
        }

        pthread_mutex_lock(&g_stamina_done_mu);
        g_stamina_done[g_stamina_done_next].pf = pf;
        g_stamina_done[g_stamina_done_next].scr = scr;
        g_stamina_done[g_stamina_done_next].root = target_roots[ti];
        g_stamina_done[g_stamina_done_next].sh_cx = cx + dx;
        g_stamina_done[g_stamina_done_next].sh_cy = cy + dy;
        g_stamina_done[g_stamina_done_next].used = true;
        g_stamina_done_next = (g_stamina_done_next + 1) & 7;
        pthread_mutex_unlock(&g_stamina_done_mu);
    }
}

int dt190_fix_sc_draw(Cpu *c) {
    if (g_game_version != 190 || !MAIN_BASE) return 0;
    uint64_t scr = c->x[0];
    if (scr < GUEST_LO || scr + 0x100 >= GUEST_HI) return 0;
    uint32_t sid = *(const uint32_t *)(uintptr_t)(scr + 0xc0);
    eui_apply_stamina_clearance_190(scr, sid);
    bool want_s30 = native_want_sid30_sheikah_bg_190();
    if (sid == 29) {
        eui_strip_pause_white_bg_scr(sid, scr);
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
            uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
            if (root >= GUEST_LO && root + 0x60 < GUEST_HI) {
                uint8_t *rfl = (uint8_t *)(uintptr_t)(root + 0x58);
                uint8_t *ral = (uint8_t *)(uintptr_t)(root + 0x59);
                uint8_t *rga = (uint8_t *)(uintptr_t)(root + 0x5a);
                if (want_s30) {
                    *rfl &= (uint8_t)~1u;
                    *ral = 0;
                    *rga = 0;
                } else {
                    *rfl |= 1u;
                    if (*ral == 0) *ral = 255;
                    if (*rga == 0) *rga = 255;
                }
            }
        }
    }
    if (sid == 30) {
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
            uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
            if (root >= GUEST_LO && root + 0x98 < GUEST_HI) {
                g_sid30_root_cache = root;
                if (want_s30) sid30_apply_sheikah_bg_walk(root, root, 0, false);
                else sid30_force_hide_walk(root, root, 0);
            }
        }
    } else if (!want_s30) {
        sid30_force_hide_cached();
    }
    if (sid == 46) {
        eui_strip_pause_white_bg_scr(sid, scr);
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
            uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
            uint64_t stk[64];
            int sp = 0, vis = 0;
            if (root >= GUEST_LO && root + 0x98 < GUEST_HI) stk[sp++] = root;
            while (sp > 0 && vis < 96) {
                uint64_t p = stk[--sp];
                vis++;
                char pnm[32];
                eui_find_pane_name(p, pnm);
                if (!strcmp(pnm, "N_CaptureSlideR_00") || !strcmp(pnm, "N_CaptureSlideR_01") ||
                    !strcmp(pnm, "P_CaptureSlideR_00") || !strcmp(pnm, "P_CaptureSlideR_01")) {
                    *(uint8_t *)(uintptr_t)(p + 0x58) &= (uint8_t)~1u;
                    *(uint8_t *)(uintptr_t)(p + 0x59) = 0;
                    *(uint8_t *)(uintptr_t)(p + 0x5a) = 0;
                    continue;
                }
                if (p == root || !strcmp(pnm, "N_InOut_00") || !strcmp(pnm, "N_Cut_01")) {
                    uint64_t sent = p + 0x20;
                    uint64_t lnk = *(const uint64_t *)(uintptr_t)(p + 0x28);
                    for (int k = 0; k < 32 && lnk && lnk != sent && sp < 64; k++) {
                        if (lnk < GUEST_LO + 8 || lnk + 0x10 >= GUEST_HI) break;
                        stk[sp++] = lnk - 0x08;
                        lnk = *(const uint64_t *)(uintptr_t)(lnk + 0x08);
                    }
                }
            }
        }
    }
    if (sid == 47) {
        eui_strip_pause_white_bg_scr(sid, scr);
        int ptgt47 = dt_native_peek_pause_target();
        int stgt47 = dt_native_peek_slate_target();
        int live47 = native_live_pause_eng_190();
        bool is_inv47 = (ptgt47 == 0) || (ptgt47 < 0 && (live47 == 0 || (live47 < 0 && g_sid30_latch_pause_eng == 0)));
        bool show47 = (stgt47 < 0 && !framepace_screen_active_190(44)) && is_inv47;
        if (!show47) g_sc_skip_children_scr = scr;
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
            uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
            uint64_t stk[96];
            int sp = 0, vis = 0;
            if (root >= GUEST_LO && root + 0x98 < GUEST_HI) stk[sp++] = root;
            while (sp > 0 && vis < 200) {
                uint64_t p = stk[--sp];
                vis++;
                char pnm[32];
                eui_find_pane_name(p, pnm);
                uint8_t *fl = (uint8_t *)(uintptr_t)(p + 0x58);
                uint8_t *al = (uint8_t *)(uintptr_t)(p + 0x59);
                uint8_t *ga = (uint8_t *)(uintptr_t)(p + 0x5a);
                if (!show47) {
                    if (p == root || !strcmp(pnm, "N_InOut_00") || !strcmp(pnm, "N_InOut_01") ||
                        !strcmp(pnm, "N_TitleBar_00") || !strcmp(pnm, "N_TitleBarUp_00") ||
                        !strcmp(pnm, "N_TitleBarDown_00") || !strcmp(pnm, "N_Align_01") ||
                        !strcmp(pnm, "P_Icon_00") || !strcmp(pnm, "T_Rupee_00") ||
                        !strcmp(pnm, "T_Title_00") || !strcmp(pnm, "T_Title_01") ||
                        !strncmp(pnm, "Pa_Heart", 8)) {
                        *fl &= (uint8_t)~1u;
                        *al = 0;
                        *ga = 0;
                    }
                } else {
                    if (!strcmp(pnm, "T_Title_01") ||
                        !strcmp(pnm, "N_CaptureSlideInfoR_00") || !strcmp(pnm, "N_CaptureSlideInfoR_01") ||
                        !strcmp(pnm, "P_CaptureSlideR_00") || !strcmp(pnm, "P_CaptureSlideR_01") ||
                        ((!strcmp(pnm, "W_Base_01") || !strcmp(pnm, "W_Base_02")) && *(const float *)(uintptr_t)(p + 0x50) >= 650.0f)) {
                        *fl &= (uint8_t)~1u;
                        *al = 0;
                        *ga = 0;
                        continue;
                    }
                    if (p == root || !strcmp(pnm, "N_InOut_00") || !strcmp(pnm, "N_InOut_01") ||
                        !strcmp(pnm, "N_TitleBar_00") || !strcmp(pnm, "N_TitleBarUp_00") ||
                        !strcmp(pnm, "N_Align_01") || !strcmp(pnm, "P_Icon_00") ||
                        !strcmp(pnm, "T_Rupee_00") || !strcmp(pnm, "Pa_HeartGauge_00") ||
                        !strcmp(pnm, "T_Title_00")) {
                        *fl |= 1u;
                        uint8_t want_a = !strcmp(pnm, "T_Title_00") ? 200u : 255u;
                        if (*al == 0) *al = want_a;
                        if (*ga == 0) *ga = want_a;
                    }
                }
                uint64_t sent = p + 0x20;
                uint64_t lnk = *(const uint64_t *)(uintptr_t)(p + 0x28);
                for (int k = 0; k < 48 && lnk && lnk != sent && sp < 96; k++) {
                    if (lnk < GUEST_LO + 8 || lnk + 0x10 >= GUEST_HI) break;
                    stk[sp++] = lnk - 0x08;
                    lnk = *(const uint64_t *)(uintptr_t)(lnk + 0x08);
                }
            }
        }
    }
    if (sid == 1) {
        float wg = widescreen_factor();
        if (isfinite(wg) && fabsf(wg - 1.0f) > 0.005f) {
            uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
            if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
                uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
                uint64_t stk[128];
                int sp = 0;
                if (root >= GUEST_LO && root + 0x98 < GUEST_HI) stk[sp++] = root;
                int vis = 0;
                while (sp > 0 && vis < 300) {
                    uint64_t p = stk[--sp];
                    vis++;
                    char pnm[32];
                    eui_find_pane_name(p, pnm);
                    if (!strncmp(pnm, "P_Light_", 8) || (!strncmp(pnm, "P_Blur_", 7) && strcmp(pnm, "P_Blur_08"))) {
                        *(uint8_t *)(uintptr_t)(p + 0x58) &= (uint8_t)~1u;
                        *(uint8_t *)(uintptr_t)(p + 0x59) = 0;
                        *(uint8_t *)(uintptr_t)(p + 0x5a) = 0;
                        continue;
                    }
                    uint64_t sent = p + 0x20;
                    uint64_t lnk = *(const uint64_t *)(uintptr_t)(p + 0x28);
                    for (int k = 0; k < 64 && lnk && lnk != sent && sp < 128; k++) {
                        if (lnk < GUEST_LO + 8 || lnk + 0x10 >= GUEST_HI) break;
                        stk[sp++] = lnk - 0x08;
                        lnk = *(const uint64_t *)(uintptr_t)(lnk + 0x08);
                    }
                }
            }
        }
    }
    if (scr + 0x3740 >= GUEST_HI) return 0;
    if (*(const uint64_t *)(uintptr_t)scr != MAIN_BASE + 0x1cf51d8ull) return 0;

    int32_t mode = *(const int32_t *)(uintptr_t)(scr + 0x3738);
    bool non_rune_picker = (mode >= 0 && mode <= 3);
    pthread_mutex_lock(&g_sc_mtx);
    if (!non_rune_picker && (custom_hud_rune_fan_open() || g_sc_latch_hide)) {
        g_sc_latch_hide = true;
        g_sc_unhide_delay = 18;
        g_sc_skip_children_scr = scr;
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
            uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
            if (root >= GUEST_LO && root + 0x60 < GUEST_HI) {
                int vis = 0;
                sc_hide_non_capture_walk(root, root, 0, &vis, false);
            }
        }
    } else if (non_rune_picker) {
        g_sc_skip_children_scr = 0;
        if (g_sc_bak_n > 0) sc_restore_all();
        g_sc_latch_hide = false;
        g_sc_unhide_delay = 0;
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
            uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
            if (root >= GUEST_LO && root + 0x60 < GUEST_HI) {
                uint64_t sent = root + 0x20;
                uint64_t lnk = *(const uint64_t *)(uintptr_t)(root + 0x28);
                for (int i = 0; i < 32 && lnk && lnk != sent; i++) {
                    if (lnk < GUEST_LO + 8 || lnk + 0x10 >= GUEST_HI) break;
                    uint64_t ch = lnk - 0x08;
                    char cnm[32];
                    eui_find_pane_name(ch, cnm);
                    if (!strcmp(cnm, "P_Grad_00") || !strcmp(cnm, "N_All_00") ||
                        !strcmp(cnm, "N_CaptureText_00") || !strcmp(cnm, "N_CaptureTextBlur_00")) {
                        *(uint8_t *)(uintptr_t)(ch + 0x58) |= 1u;
                        if (!strcmp(cnm, "P_Grad_00")) {
                            float g = widescreen_factor();
                            if (!isfinite(g) || g < 0.55f) g = 1.0f;
                            if (g > 2.2f) g = 2.2f;
                            float span = fmaxf(1500.0f, fmaxf(1280.0f * fmaxf(1.0f, g), 720.0f / fminf(1.0f, g)) + 320.0f);
                            *(float *)(uintptr_t)(ch + 0x50) = span;
                            *(float *)(uintptr_t)(ch + 0x54) = span;
                        } else if (!strcmp(cnm, "N_All_00")) {
                            float g = widescreen_factor();
                            bool non_16_9 = isfinite(g) && fabsf(g - 1.0f) > 0.005f;
                            uint64_t s1 = ch + 0x20, l1 = *(const uint64_t *)(uintptr_t)(ch + 0x28);
                            for (int a = 0; a < 16 && l1 && l1 != s1; a++) {
                                if (l1 < GUEST_LO + 8 || l1 + 0x10 >= GUEST_HI) break;
                                uint64_t p1 = l1 - 0x08;
                                char n1[32];
                                eui_find_pane_name(p1, n1);
                                if (!strcmp(n1, "N_ShortCutPos_00")) {
                                    uint64_t s2 = p1 + 0x20, l2 = *(const uint64_t *)(uintptr_t)(p1 + 0x28);
                                    for (int b = 0; b < 16 && l2 && l2 != s2; b++) {
                                        if (l2 < GUEST_LO + 8 || l2 + 0x10 >= GUEST_HI) break;
                                        uint64_t p2 = l2 - 0x08;
                                        char n2[32];
                                        eui_find_pane_name(p2, n2);
                                        if (!strcmp(n2, "N_Capture_00") || !strcmp(n2, "N_Capture_01") || !strcmp(n2, "N_Cut_01")) {
                                            *(uint8_t *)(uintptr_t)(p2 + 0x58) |= 1u;
                                            if (!strcmp(n2, "N_Cut_01")) {
                                                uint64_t s3 = p2 + 0x20, l3 = *(const uint64_t *)(uintptr_t)(p2 + 0x28);
                                                for (int d = 0; d < 8 && l3 && l3 != s3; d++) {
                                                    if (l3 < GUEST_LO + 8 || l3 + 0x10 >= GUEST_HI) break;
                                                    uint64_t p3 = l3 - 0x08;
                                                    if (non_16_9) {
                                                        *(uint8_t *)(uintptr_t)(p3 + 0x58) &= (uint8_t)~1u;
                                                        *(uint8_t *)(uintptr_t)(p3 + 0x59) = 0;
                                                        *(uint8_t *)(uintptr_t)(p3 + 0x5a) = 0;
                                                    } else {
                                                        *(uint8_t *)(uintptr_t)(p3 + 0x58) |= 1u;
                                                    }
                                                    l3 = *(const uint64_t *)(uintptr_t)(l3 + 0x08);
                                                }
                                            }
                                        }
                                        l2 = *(const uint64_t *)(uintptr_t)(l2 + 0x08);
                                    }
                                    break;
                                }
                                l1 = *(const uint64_t *)(uintptr_t)(l1 + 0x08);
                            }
                        }
                    }
                    lnk = *(const uint64_t *)(uintptr_t)(lnk + 0x08);
                }
            }
        }
    }
    pthread_mutex_unlock(&g_sc_mtx);
    return 0;
}

int dt190_fix_sc_draw_skip_children(Cpu *c) {
    if (g_sc_skip_children_scr && c->x[20] == g_sc_skip_children_scr) {
        g_sc_skip_children_scr = 0;
        c->x[8] = 0;
        return 3;
    }
    return 0;
}

void dt190_vfr_tick(Cpu *c) {
    if (g_game_version != 190 || !MAIN_BASE || !c) return;
    eui_sync_rune_shortcut_hide();
    native_hud_truth_tick(c);
    native_rune_shortcut_sync_tick(c);
    eui_sync_rune_shortcut_hide();
    native_bow_equip_tick(c);
}

void dt190_reset(void) {
    g_sid30_root_cache = 0;
    g_sid30_latch_pause_eng = -1;
    g_pause_scr_190 = 0;
    g_last_sync_frame = 0;
    g_eui_down_hm = 0;
    g_eui_down_hb = 0;
    g_eui_down_bx0 = 0.0f;
    g_eui_down_bx1 = 0.0f;
    g_eui_rel_done_frame = 0;
    g_eui_logged_n = 0;
    g_bg_logged_n = 0;
    s_bg_hide_log_n = 0;
    s_pause_pane_diag_n = 0;
    g_rguide_logged_n = 0;
    g_link_yaw_saved = false;
    g_link_yaw_orig0 = 0.0f;
    g_link_yaw_orig1 = 0.0f;
    __atomic_store_n(&g_pause_snap_once, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_native_pause_settled, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_native_riding_bike, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_native_minimap_vis, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_native_scope_on, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_native_flurry_on, 0, __ATOMIC_RELEASE);

    pthread_mutex_lock(&g_sc_mtx);
    g_sc_bak_n = 0;
    g_sc_logged = false;
    g_sc_skip_children_scr = 0;
    g_sc_latch_hide = false;
    g_sc_unhide_delay = 0;
    pthread_mutex_unlock(&g_sc_mtx);

    pthread_mutex_lock(&g_stamina_flyt_mu);
    memset(g_stamina_flyt_cache, 0, sizeof g_stamina_flyt_cache);
    g_stamina_flyt_next = 0;
    pthread_mutex_unlock(&g_stamina_flyt_mu);

    pthread_mutex_lock(&g_stamina_done_mu);
    memset(g_stamina_done, 0, sizeof g_stamina_done);
    g_stamina_done_next = 0;
    pthread_mutex_unlock(&g_stamina_done_mu);

    g_opt_pending_scr = 0;
    g_opt_pending_op = 3;
    g_opt_pending_frame = 0;
    g_catgrid_pending_cat = -1;
    g_catgrid_pending_frame = 0;
    g_catgrid_last_trig_pf = 0;
    g_catgrid_pending_xy = false;
    g_msg74_choices_frame = 0;

    g_map_tap_a_due_pf = 0;
    atomic_store_explicit(&g_map_tap_pending, 0, memory_order_release);
    atomic_store_explicit(&g_map_tap_a_ready, 0, memory_order_release);
    atomic_store_explicit(&g_map_magnet_active, 0, memory_order_release);
    atomic_store_explicit(&g_map_cursor_free_flag, 0, memory_order_release);
    atomic_store_explicit(&g_map_near_dist, 9999.0f, memory_order_relaxed);
    atomic_store_explicit(&g_map_near_pf, 0, memory_order_release);

    atomic_store_explicit(&g_comp_sensor_mode_flag, 0, memory_order_release);
    atomic_store_explicit(&g_comp_detail_open_flag, 0, memory_order_release);
    atomic_store_explicit(&g_album_detail_open_flag, 0, memory_order_release);
    atomic_store_explicit(&g_slate_tabs_locked_flag, 0, memory_order_release);
    atomic_store_explicit(&g_has_sensor_plus_flag, 0, memory_order_release);
    atomic_store_explicit(&g_comp_can_target_flag, 0, memory_order_release);
    atomic_store_explicit(&g_comp_page_step_req, 0, memory_order_release);
    atomic_store_explicit(&g_album_page_step_req, 0, memory_order_release);

    g_dt_cnt[0] = g_dt_cnt[1] = 0;
    g_dt_write_frame = 0;
    atomic_store_explicit(&g_dt_read_idx, 0, memory_order_release);
    atomic_store_explicit(&g_dt_menu_group, 0, memory_order_release);
    atomic_store_explicit(&g_dt_pause_tab, -1, memory_order_release);
    atomic_store_explicit(&g_dt_slate_tab, -1, memory_order_release);
    atomic_store_explicit(&g_nat_slate_target, -1, memory_order_release);
    atomic_store_explicit(&g_nat_pause_target, -1, memory_order_release);
    atomic_store_explicit(&g_nat_pause_vis_tab, -1, memory_order_release);
    atomic_store_explicit(&g_nat_inv_cat, -1, memory_order_release);
    atomic_store_explicit(&g_nat_inv_page, -1, memory_order_release);
    atomic_store_explicit(&g_nat_log_tab, -1, memory_order_release);
    atomic_store_explicit(&g_nat_comp_cat, -1, memory_order_release);
    atomic_store_explicit(&g_nat_comp_tgt, -1, memory_order_release);
    atomic_store_explicit(&g_nat_log_tgt, -1, memory_order_release);
    atomic_store_explicit(&g_nat_inv_cat_tgt, -1, memory_order_release);
    atomic_store_explicit(&g_nat_opt_step, 0, memory_order_release);
    atomic_store_explicit(&g_nat_modal_frame, 0, memory_order_release);
    atomic_store_explicit(&g_nat_closable_frame, 0, memory_order_release);

    dt_native_eui_cancel();
    dt_native_reset_link_rot();
    bps_patcher_reset();
#ifdef __ANDROID__
    custom_hud_reset();
#endif
}

RT_ON_RESET(dt190_on_reset) {
    dt190_reset();
}

// ---- Exported symbols for Recompiled Mode (tools/patches.py) ----
__attribute__((visibility("default"))) void rt_vfr_frame_tick_190(Cpu *c) {
    dt190_vfr_tick(c);
}

__attribute__((visibility("default"))) int rt_hook_eui_hit(Cpu *c) {
    uint64_t saved_fn = c->x[8];
    uint64_t hitmgr = c->x[0];
    uint64_t real_vt = 0;
    if (hitmgr >= GUEST_LO && hitmgr + 8 < GUEST_HI) {
        uint64_t vt = *(const uint64_t *)(uintptr_t)hitmgr;
        if (vt >= GUEST_LO && vt + 0x18 < GUEST_HI) {
            real_vt = vt;
            c->x[8] = vt;
        }
    }
    int r = dt190_fix_eui_hit(c);
    if (!r || (real_vt && c->x[8] == real_vt)) c->x[8] = saved_fn;
    return r;
}

#define RT_HOOK_EXP(name, fn_call) \
    __attribute__((visibility("default"))) int name(Cpu *c) { return fn_call(c); }
RT_HOOK_EXP(rt_hook_slate_tab, dt190_fix_slate_tab)
RT_HOOK_EXP(rt_hook_pause_open_tab, dt190_fix_pause_open_tab)
RT_HOOK_EXP(rt_hook_pause_tab_switch, dt190_fix_pause_tab_switch)
RT_HOOK_EXP(rt_hook_pause_tab_snap, dt190_fix_pause_tab_snap)
RT_HOOK_EXP(rt_hook_eui_force_slate_hit, dt190_fix_eui_force_slate_hit)
RT_HOOK_EXP(rt_hook_eui_bypass_hid, dt190_fix_eui_bypass_hid)
RT_HOOK_EXP(rt_hook_opt_decide, dt190_fix_opt_decide)
RT_HOOK_EXP(rt_hook_catgrid_update, dt190_fix_catgrid_update)
RT_HOOK_EXP(rt_hook_base_eui_bypass_hid, dt190_fix_base_eui_bypass_hid)
RT_HOOK_EXP(rt_hook_base_eui_hit, dt190_fix_base_eui_hit)
RT_HOOK_EXP(rt_hook_pause_null_item, dt190_fix_pause_null_item)
RT_HOOK_EXP(rt_hook_sc_draw, dt190_fix_sc_draw)
RT_HOOK_EXP(rt_hook_sc_draw_skip_children, dt190_fix_sc_draw_skip_children)
#undef RT_HOOK_EXP
