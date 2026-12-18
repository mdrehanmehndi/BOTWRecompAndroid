#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    DT_KIND_NONE      = 0,
    DT_KIND_INV_SLOT  = 1,
    DT_KIND_INV_CUR   = 2,
    DT_KIND_CAT_ICON  = 3,
    DT_KIND_QUEST_ROW = 4,
    DT_KIND_POPUP_BTN = 5,
    DT_KIND_POPUP_CUR = 6,
    DT_KIND_LIST_ROW  = 7,
    DT_KIND_LIST_CUR  = 8,
    DT_KIND_TALK_OPT  = 9,
};

typedef struct {
    float x0, y0, x1, y1;  // BOTW layout UI coords (1280-wide centered, +y up)
    float w, h;            // raw pane f[132], f[133]
    uint64_t fs_hash;
    uint8_t kind;
} DirectUiBox;

#define DIRECT_UI_MAX_BOXES 96

void direct_touch_record_pane(float x0, float y0, float x1, float y1,
                              float w, float h, uint64_t fs_hash, uint8_t kind);
int  direct_touch_snapshot(DirectUiBox *out, int max_n);
void direct_touch_set_menu_group(int grp);  // 0=none, 1=Plus(+), 2=Minus(-)
int  direct_touch_get_menu_group(void);
void direct_touch_set_pause_tab(int tab);   // 0=Log, 1=Inv, 2=Sys
int  direct_touch_get_pause_tab(void);
void direct_touch_set_slate_tab(int tab);   // 0=Runes, 1=Map, 2=Album, 3=Comp
int  direct_touch_get_slate_tab(void);

// ---- 1-Tap Frame + Live UI_SCREENS RAM Capture API
void dt_cap_request(void);
bool dt_cap_active(void);
void dt_cap_record_draw(const char *tag, int pass_w, int pass_h, uint64_t fs_hash,
                        int flags, float g_val, const float *f, const float *m, const float *fc);
void dt_cap_poll(void);
bool dt_cap_toast(char *buf, int buflen);

// ---- Direct-Touch 1.9.0 Native / Recompiled Engine Hooks
typedef struct Cpu Cpu;
void dt190_vfr_tick(Cpu *c);
void dt190_reset(void);

int dt190_fix_eui_hit(Cpu *c);
int dt190_fix_slate_tab(Cpu *c);
int dt190_fix_pause_open_tab(Cpu *c);
int dt190_fix_pause_tab_switch(Cpu *c);
int dt190_fix_pause_tab_snap(Cpu *c);
int dt190_fix_eui_force_slate_hit(Cpu *c);
int dt190_fix_eui_bypass_hid(Cpu *c);
int dt190_fix_opt_decide(Cpu *c);
int dt190_fix_catgrid_update(Cpu *c);
int dt190_fix_base_eui_bypass_hid(Cpu *c);
int dt190_fix_base_eui_hit(Cpu *c);
int dt190_fix_pause_null_item(Cpu *c);
int dt190_fix_sc_draw(Cpu *c);
int dt190_fix_sc_draw_skip_children(Cpu *c);

// ---- Direct-Touch Bridge API (shared between touch_controls.mm, widescreen.c, exec.c, custom_hud.cpp)
void dt_native_eui_input(float ux, float uy, bool down, bool move, bool up);
void dt_native_eui_cancel(void);
bool dt_native_eui_poll(float *ux, float *uy, int *hold, int *trig, int *rel);
void dt_native_set_slate_target(int tab);
int  dt_native_peek_slate_target(void);
int  dt_native_take_slate_target(void);
void dt_native_queue_opt_step(int dir);
int  dt_native_take_opt_step(void);
void dt_native_note_eui_hit(uint64_t ms);
uint64_t dt_native_last_eui_hit_ms(void);
void dt_native_set_pause_target(int eng_tab);
int  dt_native_peek_pause_target(void);
int  dt_native_take_pause_target(void);
void dt_native_set_pause_live(int vis_tab, int inv_cat, int inv_page);
int  dt_native_get_pause_tab(void);
int  dt_native_get_inv_cat(void);
int  dt_native_get_inv_page(void);
void dt_native_set_log_tab(int tab);
int  dt_native_get_log_tab(void);
void dt_native_set_comp_cat(int cat);
int  dt_native_get_comp_cat(void);
void dt_native_set_comp_target(int cat);
int  dt_native_take_comp_target(void);
void dt_native_set_log_target(int tab);
int  dt_native_take_log_target(void);
void dt_native_set_inv_cat_target(int cat);
int  dt_native_take_inv_cat_target(void);
void dt_native_set_down_hit(bool hit);
bool dt_native_had_down_hit(void);
void dt_native_mark_modal_eui(uint64_t frame, uint32_t sid);
bool widescreen_is_modal_eui_active(void);
uint32_t widescreen_modal_eui_sid(void);
void dt_native_mark_closable_menu(uint64_t frame, uint32_t sid);
bool widescreen_is_closable_menu_active(void);
void dt_native_add_link_rot(float ddeg);
bool dt_native_get_link_rot(float *out_deg);
void dt_native_reset_link_rot(void);
void dt_screen_cap_request(void);
bool dt_screen_cap_take(void);
void dt_screen_cap_set_toast(const char *msg);
bool dt_screen_cap_toast(char *out, size_t n);

bool native_pause_tab_settled(void);
bool native_is_riding_motorcycle(void);
bool native_minimap_visible(void);
bool native_is_scope_active(void);
bool native_flurry_rush_prompt(float *out_lx, float *out_ly, float *out_lsz);
int  dt_native_hit_inv_cat(float ux, float uy);
bool dt_native_msg74_has_choices(void);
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
bool dt_native_get_map_nearest_icon(float *out_x, float *out_y, float *out_dist);

#ifdef __cplusplus
}
#endif
