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

#ifdef __cplusplus
}
#endif
