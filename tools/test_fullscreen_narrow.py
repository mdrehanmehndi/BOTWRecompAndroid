#!/usr/bin/env python3
"""Host unit tests for narrow-landscape Unlocked aspect ratio (output_scale.c, device.c, widescreen.c, exec.c)."""
import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]

PRELUDE = r'''
#include <assert.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define ENV(s) getenv(s)  // (as runtime/hle.h: the value, or NULL)
#define LOG(...) ((void)(0 && printf(__VA_ARGS__)))
#define RT_ON_RESET(name) static void name(void)
static uint64_t g_guest_lo = 0ull, g_guest_hi = 0ull;
#define GUEST_LO g_guest_lo
#define GUEST_HI g_guest_hi

enum { ASPECT_UNLOCKED = 0, ASPECT_ORIGINAL = 1 };
enum { RES_MATCH = 0, RES_1X = 1, RES_Q75 = 9, RES_Q50 = 10, RES_Q25 = 11, RES_DYNAMIC = 12 };
enum { OUT_AUTO = 0 };

static struct { int aspect, res_mode, out_lines; bool center_world_map; int dyn_min; } g_settings = {ASPECT_UNLOCKED, RES_MATCH, OUT_AUTO, false, 50};
static int g_game_version = 190;
static bool title, menu, touch, low_ram_flag;
static bool mock_hud_on = true, mock_talk = false;
static uint64_t frame = 100, scene = 100;

bool framepace_on_title(void) { return title; }
bool framepace_in_menu(void) { return menu; }
bool framepace_paused(void) { return menu; }
uint32_t framepace_pause_mask(void) { return menu ? 1u : 0u; }
bool framepace_is_movie_state(void) { return false; }
bool framepace_fade_active_190(void) { return false; }
bool framepace_hud_active_190(void) { return mock_hud_on && !menu && !title; }
bool framepace_screen_active_190(int sid) { return (sid == 44 && menu) || (sid == 17 && mock_talk); }
bool framepace_screen_visible_190(int sid) { (void)sid; return false; }
bool framepace_map_screen_active_190(void) { return false; }
int framepace_slate_tab_190(void) { return -1; }
bool framepace_title_has_subscreen(void) { return false; }
bool framepace_in_event(void) { return false; }
bool framepace_menu_screens_only(void) { return false; }  // (an item popup: not tested here)
bool framepace_on(void) { return true; }
int framepace_target(void) { return 30; }
int fps_mode_now(void) { return 1; }
uint64_t vk_scene_frame(void) { return scene; }
uint64_t renderer_present_count(void) { return frame; }
bool touch_hud_top(void) { return touch; }
bool vk_low_ram(void) { return low_ram_flag; }
int dt_native_get_pause_tab(void) { return 1; }
bool dt_native_album_detail_open(void) { return false; }
bool native_pause_tab_settled(void) { return true; }
bool widescreen_is_modal_eui_active(void) { return false; }
bool widescreen_is_closable_menu_active(void) { return false; }
int rt_coop_lookat(uint64_t cam, uint64_t dst) { (void)cam; (void)dst; return 0; }
bool rt_in_beast(void) { return false; }  // (runtime/coop.c)
void rt_coop_persp(uint64_t proj) { (void)proj; }  // (runtime/coop_looks.inc: names over heads)

static float from_bits(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static void eqf_at(int line, float a, float b) {
    if (!(fabsf(a - b) < 0.0005f)) { fprintf(stderr, "eqf fail at line %d: %.6f != %.6f\n", line, a, b); assert(0); }
}
#define eqf(a, b) eqf_at(__LINE__, (a), (b))
static void eqd_at(int line, double a, double b) {
    if (!(fabs(a - b) < 0.0005)) { fprintf(stderr, "eqd fail at line %d: %.6f != %.6f\n", line, a, b); assert(0); }
}
#define eqd(a, b) eqd_at(__LINE__, (a), (b))
'''

UI_STUBS = r'''
typedef struct { uint32_t width, height; int target; } NvnTexture;
typedef struct { uint64_t addr, size; } MockRange;
typedef struct { int ntex; int tex[4]; } MockFi;
typedef struct { int32_t x, y; } VkOffset2D;
typedef struct { uint32_t width, height; } VkExtent2D;
typedef struct { VkOffset2D offset; VkExtent2D extent; } VkRect2D;
enum { RS_OUT = 1 };
static NvnTexture target = {1920, 1080, 1};
static NvnTexture bg_tex = {1920, 1080, 1};
static MockFi mock_fi = {1, {0}};
static struct { struct { int ncolor; NvnTexture *color[1]; } rt; int scissor[1][4]; MockRange ubuf[2][1]; } st = {
    .rt = {1, {&target}},
    .scissor = {{0, 0, 1920, 1080}},
};
static struct { MockFi *fi; } mock_pr = {&mock_fi}, *pr = &mock_pr;
static NvnTexture *shader_texture_object(int s, int *t) { (void)s; (void)t; return &bg_tex; }
static float mock_tex_sx = 1.0f, mock_tex_sy = 0.9f;
static void renderer_texture_scale(NvnTexture *t, float *sx, float *sy) { (void)t; *sx = mock_tex_sx; *sy = mock_tex_sy; }
static int vk_texture_scale_group(NvnTexture *t) { (void)t; return RS_OUT; }
static uint32_t pass_w = 1728, pass_h = 1080;
static float vp_sx = 0.9f, vp_sy = 1.0f, vp_ox = 0.0f, vp_oy = 0.0f;
static float mock_pass_sx = 1.0f, mock_pass_sy = 0.9f;
static void pass_size(int *pw, int *ph) { *pw = (int)pass_w; *ph = (int)pass_h; }
static uint64_t g_cur_fs_hash;
static uint64_t last_hash;
static bool g_wide_backdrop;
static bool g_off_layout;
static bool g_debug_frame;
static float copied[140];
typedef struct { void *ptr; } VkSpan;
typedef VkSpan VkDescriptorBufferInfo;
static VkSpan vk_transient_copy(const void *f, uint64_t size, int align) {
    assert(size <= sizeof copied && align == 256);
    memset(copied, 0, sizeof copied);
    memcpy(copied, f, size);
    return (VkSpan){copied};
}
static VkSpan ubo_span(VkSpan c, uint64_t size) {
    assert(c.ptr == copied && size <= sizeof copied);
    return c;
}
static void panefix_log(const char *why, const float *f) { (void)why; (void)f; }
'''

EXEC_WRAPPERS = r'''
static bool run_cbuf(const float *f, uint64_t size, NvnTexture *t0) {
    assert(size >= 64);
    copied[0] = NAN;
    (void)ubo_span;
'''

EXEC_WRAPPER_MID = r'''
    return false;
}
'''

BACKDROP_HEAD = r'''
static void eval_wide_backdrop(void) {
    last_hash = g_cur_fs_hash;
'''

VIEWPORT_HEAD = r'''
static void eval_tall_ui_viewport(bool composite, const float *f, uint64_t size) {
    st.ubuf[0][0] = (MockRange){(uint64_t)(uintptr_t)f, size};
    float pass_sx = mock_pass_sx, pass_sy = mock_pass_sy;
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0.0f; vp_oy = 0.0f;
'''

SCISSOR_HEAD = r'''
static VkRect2D run_scissor_blocks(void) {
    int w = (int)pass_w, h = (int)pass_h;
    int x = st.scissor[0][0], y = st.scissor[0][1], sw = st.scissor[0][2], sh = st.scissor[0][3];
    float sx = vp_sx, sy = vp_sy, ox = vp_ox, oy = vp_oy;
    bool has_orig_l = false;
    float orig_lx = 0.0f, orig_ly = 0.0f;
'''

MAIN = r'''
static void boot(float shape, int aspect) {
    widescreen_reset();
    g_settings.aspect = aspect;
    widescreen_set_shape(shape);
    widescreen_set_factor(shape);
}

static void init_f_defaults(float *f, float px_aspect) {
    memset(f, 0, sizeof(float) * 140);
    f[0] = 1.0f;
    f[5] = px_aspect;
    f[14] = -1.0f;
    f[16] = 1.0f;
    f[21] = 1.0f;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--wide-test")) {
        setenv("LARECOMP_WIDE_TEST", argv[2], 1);
        OutScale os = {0};
        output_scale(2560, 1600, true, 1.0, 10.0, &os);
        double wt = atof(argv[2]);
        double want = (!isfinite(wt) || wt <= 0.0 || wt > 16.0) ? 0.9
                    : (wt > 1.005 || (wt < 0.995 && wt >= 9.0 / 16.0)) ? wt : 1.0;
        eqd(os.shape, want);
        eval_device_shape(2560, 1600);
        eqf(atomic_load_explicit(&g_shape, memory_order_relaxed), (float)want);
        return 0;
    }

    /* 1. output_scale.c & device.c shape guard tests */
    OutScale os = {0};
    /* 16:9 baseline */
    output_scale(1920, 1080, true, 1.0, 10.0, &os);
    eqd(os.shape, 1.0); eqd(os.vw, 1920.0); eqd(os.vh, 1080.0); eqd(os.vx, 0.0); eqd(os.vy, 0.0);
    /* 16:10 Auto (1080 lines) */
    output_scale(2560, 1600, true, 1.0, 10.0, &os);
    eqd(os.shape, 0.9);
    eqd(os.vw, 2560.0); eqd(os.vh, 1600.0); eqd(os.vx, 0.0); eqd(os.vy, 0.0);
    eqd(os.sx / os.sy, 0.9);
    eqd(os.scene_sx / os.scene_sy, 0.9);
    /* 16:10 Match display (out_lines = 1600 -> sy * 1080 = 1600) */
    g_settings.out_lines = 1600;
    output_scale(2560, 1600, true, 1.0, 10.0, &os);
    eqd(os.shape, 0.9); eqd(os.sy * 1080.0, 1600.0); eqd(os.sx * 1920.0, 2560.0);
    g_settings.out_lines = OUT_AUTO;
    /* 4:3 & exact 1:1 (9/16 = 0.5625) landscape */
    output_scale(2048, 1536, true, 1.0, 10.0, &os);
    eqd(os.shape, 0.75); eqd(os.vw, 2048.0); eqd(os.vh, 1536.0);
    output_scale(1440, 1440, true, 1.0, 10.0, &os);
    eqd(os.shape, 0.5625); eqd(os.vw, 1440.0); eqd(os.vh, 1440.0);
    /* Portrait rejected (letterboxed 16:9) */
    output_scale(1080, 2400, true, 1.0, 10.0, &os);
    eqd(os.shape, 1.0); eqd(os.vw, 1080.0); eqd(os.vh, 607.5);
    output_scale(1812, 2176, true, 1.0, 10.0, &os);
    eqd(os.shape, 1.0);
    output_scale(900, 1000, true, 1.0, 10.0, &os);
    eqd(os.shape, 1.0);
    /* Invalid extents (dh == 0, negative dw/dh, NaN) never produce NaN/Inf */
    output_scale(1920, 0, true, 1.0, 10.0, &os);
    assert(isfinite(os.sx) && isfinite(os.sy) && isfinite(os.scene_sx));
    eqd(os.shape, 1.0);
    output_scale(-1440, -1440, true, 1.0, 10.0, &os);
    eqd(os.shape, 1.0);
    output_scale(2560, 1600, true, NAN, NAN, &os);
    assert(isfinite(os.sx) && isfinite(os.sy) && isfinite(os.shape));
    /* 20:9 Ultrawide unchanged */
    output_scale(3200, 1440, true, 1.0, 10.0, &os);
    eqd(os.shape, 1.25); eqd(os.vw, 3200.0); eqd(os.vh, 1440.0);
    /* Original rejected */
    output_scale(2560, 1600, false, 1.0, 10.0, &os);
    eqd(os.shape, 1.0); eqd(os.vw, 2560.0); eqd(os.vh, 1440.0); eqd(os.vx, 0.0); eqd(os.vy, 80.0);
    /* device.c deadband [0.995, 1.005] and portrait guard */
    unsetenv("LARECOMP_WIDE_TEST");
    eval_device_shape(1916, 1080); eqf(atomic_load_explicit(&g_shape, memory_order_relaxed), 1.0f);  /* 0.9979 -> 1.0 */
    eval_device_shape(1928, 1080); eqf(atomic_load_explicit(&g_shape, memory_order_relaxed), 1.0f);  /* 1.0042 -> 1.0 */
    eval_device_shape(1080, 1920); eqf(atomic_load_explicit(&g_shape, memory_order_relaxed), 1.0f);  /* portrait -> 1.0 */
    eval_device_shape(1440, 1440); eqf(atomic_load_explicit(&g_shape, memory_order_relaxed), 0.5625f);
    eval_device_shape(2560, 1600); eqf(atomic_load_explicit(&g_shape, memory_order_relaxed), 0.9f);

    /* 2. widescreen.c camera Vert+, Hor-, LRU, resize restoration, rt_persp_aspect, reset */
    float proj[64] = {0};
    const int ni = 0x98 / 4, fi = 0x9C / 4, fvi = 0xA0 / 4, si = 0xA4 / 4, ci = 0xA8 / 4, ti = 0xAC / 4, ai = 0xB0 / 4;
    const float base = 16.0f / 9.0f;
    float orig_fovy = 50.0f * 0.0174532925f;

    /* 16:9 Original rejects widening/narrowing */
    boot(0.9f, ASPECT_ORIGINAL);
    proj[ni] = 1.0f; proj[fi] = 25000.0f; proj[fvi] = orig_fovy; proj[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    eqf(proj[ai], base); eqf(proj[fvi], orig_fovy);
    assert(!widescreen_ui_centred()); assert(!widescreen_narrow_vert_plus());

    /* 20:9 Ultrawide widens aspect without altering fovy */
    boot(1.25f, ASPECT_UNLOCKED);
    proj[ni] = 1.0f; proj[fi] = 25000.0f; proj[fvi] = orig_fovy; proj[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    eqf(proj[ai], base * 1.25f); eqf(proj[fvi], orig_fovy);
    assert(widescreen_ui_centred()); assert(!widescreen_narrow_vert_plus());
    assert(!atomic_load_explicit(&vert_used, memory_order_acquire));  /* zero mutex overhead in 20:9 */
    proj[ai] = base;
    eqf(from_bits(rt_persp_aspect((uint64_t)(uintptr_t)proj)), base * 1.25f);

    /* 16:10 Vert+ (mAngle / proj[fvi] preserved so fovy-derived blends cannot creep) */
    boot(0.9f, ASPECT_UNLOCKED);
    proj[ni] = 1.0f; proj[fi] = 25000.0f; proj[fvi] = orig_fovy; proj[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    float want_tan_09 = tanf(orig_fovy * 0.5f) / 0.9f;
    float want_half_09 = atanf(want_tan_09);
    eqf(proj[ai], base * 0.9f);
    eqf(proj[ti], want_tan_09);
    eqf(proj[si], sinf(want_half_09));
    eqf(proj[ci], cosf(want_half_09));
    eqf(proj[fvi], orig_fovy);
    assert(widescreen_narrow_vert_plus());
    assert(atomic_load_explicit(&vert_used, memory_order_acquire));

    /* Idempotency + dynamic near/far update without double-scaling */
    proj[ai] = base; proj[ni] = 0.25f; proj[fi] = 5000.0f;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    eqf(proj[ai], base * 0.9f);
    eqf(proj[ti], want_tan_09);
    eqf(proj[fvi], orig_fovy);

    /* LRU eviction (> 64 transient cameras) must NOT evict actively rebuilt main camera */
    float temps[300][64];
    for (int t = 0; t < 300; t++) {
        memset(temps[t], 0, sizeof temps[t]);
        temps[t][ni] = 1.0f; temps[t][fi] = 1000.0f; temps[t][fvi] = orig_fovy; temps[t][ai] = base;
        rt_persp_update((uint64_t)(uintptr_t)temps[t]);
        if (t % 50 == 0) {
            proj[ai] = base;
            rt_persp_update((uint64_t)(uintptr_t)proj);
            eqf(proj[ti], want_tan_09);
            eqf(proj[fvi], orig_fovy);
        }
    }
    proj[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    eqf(proj[ti], want_tan_09);
    eqf(proj[fvi], orig_fovy);

    /* Stack address reuse by native 1:1 (90 deg, near 0.1, far 300) camera after 16:9 (near 1.0, far 25000)
       on 1:1 display (want_aspect == 1.0f), AND unrelated aspect 0.8f reuse: neither mis-scales! */
    boot(0.5625f, ASPECT_UNLOCKED);
    float reused[64] = {0};
    reused[ni] = 1.0f; reused[fi] = 25000.0f; reused[fvi] = orig_fovy; reused[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)reused);
    reused[ni] = 0.1f; reused[fi] = 300.0f; reused[fvi] = 90.0f * 0.0174532925f;
    reused[si] = sinf(reused[fvi] * 0.5f); reused[ci] = cosf(reused[fvi] * 0.5f); reused[ti] = tanf(reused[fvi] * 0.5f);
    reused[ai] = 1.0f;  /* same numeric want_aspect=1.0 on 1:1 display, different near/far & trig */
    rt_persp_update((uint64_t)(uintptr_t)reused);
    eqf(reused[fvi], 90.0f * 0.0174532925f); eqf(reused[ti], 1.0f); eqf(reused[ai], 1.0f);
    reused[ni] = 0.1f; reused[fi] = 300.0f; reused[fvi] = orig_fovy; reused[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)reused);
    reused[fvi] = 90.0f * 0.0174532925f;
    reused[ai] = 0.8f;  /* unrelated aspect invalidates entry */
    rt_persp_update((uint64_t)(uintptr_t)reused);
    eqf(reused[fvi], 90.0f * 0.0174532925f); eqf(reused[ai], 0.8f);

    /* Dynamic FOV update while aspect stayed want_aspect -> scales cleanly */
    boot(0.9f, ASPECT_UNLOCKED);
    proj[ni] = 1.0f; proj[fi] = 25000.0f; proj[fvi] = orig_fovy; proj[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    float zoom_fovy = 20.0f * 0.0174532925f;
    proj[fvi] = zoom_fovy;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    float want_zoom_tan = tanf(zoom_fovy * 0.5f) / 0.9f;
    eqf(proj[ti], want_zoom_tan);
    eqf(proj[fvi], zoom_fovy);
    proj[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    eqf(proj[ti], want_zoom_tan);
    eqf(proj[fvi], zoom_fovy);

    /* 60-frame zoom/paraglider/cutscene lerp reading current proj[fvi]: 0.0000 creep with & without aspect reset */
    for (int reset_asp = 0; reset_asp < 2; reset_asp++) {
        float lerp_p[64] = {0};
        lerp_p[ni] = 1.0f; lerp_p[fi] = 25000.0f; lerp_p[fvi] = orig_fovy; lerp_p[ai] = base;
        float expected = orig_fovy;
        for (int fr = 0; fr < 60; fr++) {
            float target = fr < 30 ? zoom_fovy : orig_fovy;
            float cur = lerp_p[fvi];
            expected = expected + (target - expected) * 0.12f;
            float next = cur + (target - cur) * 0.12f;
            lerp_p[fvi] = next;
            lerp_p[si] = sinf(next * 0.5f); lerp_p[ci] = cosf(next * 0.5f); lerp_p[ti] = tanf(next * 0.5f);
            if (reset_asp || fr == 0) lerp_p[ai] = base;
            rt_persp_update((uint64_t)(uintptr_t)lerp_p);
            eqf(lerp_p[fvi], expected);
            eqf(lerp_p[ti], tanf(expected * 0.5f) / 0.9f);
        }
    }
    /* Copy projection into a fresh stack/object address -> zero double-scaling */
    float copy_p[64];
    memcpy(copy_p, proj, sizeof copy_p);
    copy_p[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)copy_p);
    eqf(copy_p[fvi], zoom_fovy);
    eqf(copy_p[ti], want_zoom_tan);

    /* Portrait shapes (< 9/16 = 0.5625) never reshape cameras; exact 0.5625 accepted */
    for (int pi = 0; pi < 3; pi++) {
        float ps = pi == 0 ? 0.561f : pi == 1 ? 0.54f : 0.506f;
        boot(ps, ASPECT_UNLOCKED);
        proj[fvi] = orig_fovy; proj[ai] = base;
        rt_persp_update((uint64_t)(uintptr_t)proj);
        eqf(proj[ai], base); eqf(proj[fvi], orig_fovy);
        eqf(from_bits(rt_persp_aspect((uint64_t)(uintptr_t)proj)), base);
    }
    boot(0.5625f, ASPECT_UNLOCKED);
    proj[fvi] = orig_fovy; proj[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    eqf(proj[ai], 1.0f);
    eqf(proj[ti], tanf(orig_fovy * 0.5f) / 0.5625f);
    eqf(proj[fvi], orig_fovy);

    /* Extreme fovy near 2.95 rad clamped safely <= 2.98 rad with consistent sin/cos/tan while preserving mAngle */
    float ext_proj[64] = {0};
    ext_proj[ni] = 1.0f; ext_proj[fi] = 1000.0f; ext_proj[fvi] = 2.95f; ext_proj[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)ext_proj);
    eqf(ext_proj[fvi], 2.95f);
    eqf(ext_proj[ti], tanf(1.49f));
    eqf(ext_proj[si], sinf(1.49f));
    eqf(ext_proj[ci], cosf(1.49f));

    /* Dynamic resize 0.90 -> 0.75 -> 1.00 restores trig/tan AND mAspect AND clears vert_used */
    boot(0.9f, ASPECT_UNLOCKED);
    proj[ni] = 1.0f; proj[fi] = 25000.0f; proj[fvi] = orig_fovy; proj[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    widescreen_set_shape(0.75f);
    eqf(from_bits(rt_persp_aspect((uint64_t)(uintptr_t)proj)), base * 0.75f);
    rt_persp_update((uint64_t)(uintptr_t)proj);
    eqf(proj[ai], base * 0.75f);
    eqf(proj[fvi], orig_fovy);
    eqf(proj[ti], tanf(orig_fovy * 0.5f) / 0.75f);
    widescreen_set_shape(1.0f);
    eqf(from_bits(rt_persp_aspect((uint64_t)(uintptr_t)proj)), base);
    rt_persp_update((uint64_t)(uintptr_t)proj);
    eqf(proj[ai], base);
    eqf(proj[fvi], orig_fovy);
    eqf(proj[ti], tanf(orig_fovy * 0.5f));
    eqf(proj[si], sinf(orig_fovy * 0.5f));
    eqf(proj[ci], cosf(orig_fovy * 0.5f));
    assert(!atomic_load_explicit(&vert_used, memory_order_acquire));

    /* Dynamic resize 0.75 -> 1.25 (ultrawide) restores trig/tan and widens mAspect to 2.2222 without guest 16:9 reset */
    boot(0.75f, ASPECT_UNLOCKED);
    proj[ni] = 1.0f; proj[fi] = 25000.0f; proj[fvi] = orig_fovy; proj[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    widescreen_set_shape(1.25f);
    rt_persp_update((uint64_t)(uintptr_t)proj);
    eqf(proj[ai], base * 1.25f);
    eqf(proj[fvi], orig_fovy);
    eqf(proj[ti], tanf(orig_fovy * 0.5f));
    assert(!atomic_load_explicit(&vert_used, memory_order_acquire));

    /* widescreen_reset() clears g_wide, menu_last, vert_used, and seen timestamps */
    frame = 500; scene = 400; menu = true;
    assert(widescreen_in_menu());
    widescreen_set_factor(0.9f);
    menu = false;
    widescreen_reset();
    eqf(widescreen_factor(), 1.0f);
    assert(!widescreen_in_menu());
    assert(!atomic_load_explicit(&vert_used, memory_order_acquire));

    /* LARECOMP_NARROW_HOR_MINUS=1 disables Vert+ fovy change */
    setenv("LARECOMP_NARROW_HOR_MINUS", "1", 1);
    boot(0.9f, ASPECT_UNLOCKED);
    proj[fvi] = orig_fovy; proj[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    assert(!widescreen_narrow_vert_plus());
    eqf(proj[ai], base * 0.9f);
    eqf(proj[fvi], orig_fovy);
    unsetenv("LARECOMP_NARROW_HOR_MINUS");

    /* 3. widescreen_hud_anchor, minimap_at, present_crop, ultrawide hud_shift */
    boot(0.9f, ASPECT_UNLOCKED);
    proj[fvi] = orig_fovy; proj[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    frame = 600; scene = 600; title = false; menu = false; touch = false;
    widescreen_minimap_seen();
    eqf(widescreen_hud_anchor(-574, 320), 40.0f);
    eqf(widescreen_hud_anchor(-180, 320), 40.0f);  /* 15-heart / yellow heart row stays intact */
    eqf(widescreen_hud_anchor(-554, 200), 40.0f);  /* far-left Champion/Rune icon moves up */
    eqf(widescreen_hud_anchor(-350, 200), 0.0f);   /* 3D enemy HP bar stays locked to world */
    eqf(widescreen_hud_anchor(500, 320), 40.0f);
    eqf(widescreen_hud_anchor(0, 320), 0.0f);
    eqf(widescreen_hud_anchor(0, -235), 0.0f);
    eqf(widescreen_hud_anchor(515, -245), -40.0f);
    eqf(widescreen_hud_anchor(-300, -330), -40.0f);
    eqf(widescreen_hud_anchor(-300, -300), 0.0f);
    eqf(widescreen_hud_anchor_text(-300, -300), -40.0f);
    touch = true;
    eqf(widescreen_hud_anchor(515, -245), 40.0f);
    float mx = 0, my = 0, mr = 0;
    assert(widescreen_minimap_at(2560, 1600, &mx, &my, &mr));
    eqf(mx, 2310.0f); eqf(my, 230.0f); eqf(mr, 210.0f);
    touch = false;

    /* v1.9.0 fullscreen scope anchors perimeter top edge; band, talk (SID 17), and menu suppress anchors */
    widescreen_scope_seen(); eqf(widescreen_hud_anchor(-574, 320), 40.0f); eqf(widescreen_hud_anchor(-574, 100), 0.0f); frame += 4;
    mock_hud_on = false; widescreen_band_seen(); eqf(widescreen_hud_anchor(-574, 320), 0.0f); mock_hud_on = true; frame += 4;
    mock_talk = true; widescreen_talk_seen(); eqf(widescreen_hud_anchor(-574, 320), 0.0f); mock_talk = false; frame += 4;
    menu = true; eqf(widescreen_hud_anchor(-574, 320), 0.0f); menu = false; frame += 31; scene = frame;

    /* LARECOMP_NO_SCOPE_BARS=1 keeps widescreen_cropped() false during scope */
    setenv("LARECOMP_NO_SCOPE_BARS", "1", 1);
    widescreen_scope_seen();
    assert(!widescreen_cropped());
    unsetenv("LARECOMP_NO_SCOPE_BARS");

    /* present_crop: Title & Scope stay fullscreen by default; LARECOMP_FORCE_SCOPE_BARS=1 letterboxes 4:3/16:10 Scope */
    float crop[4]; double vx, vy, vw, vh;
    vx = 0; vy = 0; vw = 2560; vh = 1600;
    assert(!widescreen_cropped());
    widescreen_present_crop(frame, 0.9, crop, &vx, &vy, &vw, &vh);
    eqd(vx, 0); eqd(vy, 0); eqd(vw, 2560); eqd(vh, 1600); eqf(crop[3], 1.0f);
    title = true;
    assert(!widescreen_cropped());
    widescreen_present_crop(frame, 0.9, crop, &vx, &vy, &vw, &vh);
    eqf(crop[0], 0.0f); eqf(crop[1], 0.0f); eqf(crop[2], 1.0f); eqf(crop[3], 1.0f);
    eqd(vy, 0.0); eqd(vh, 1600.0);
    title = false;
    menu = true; assert(!widescreen_cropped()); menu = false; frame += 31; scene = frame;
    widescreen_scope_seen();
    assert(!widescreen_cropped());
    setenv("LARECOMP_FORCE_SCOPE_BARS", "1", 1);
    assert(widescreen_cropped());
    vx = 0; vy = 0; vw = 2048; vh = 1536;
    widescreen_present_crop(frame, 0.75, crop, &vx, &vy, &vw, &vh);
    eqf(crop[1], 0.125f); eqf(crop[3], 0.75f); eqd(vy, 192.0); eqd(vh, 1152.0);
    vx = 0; vy = 0; vw = 3200; vh = 1440;
    widescreen_present_crop(frame, 1.25, crop, &vx, &vy, &vw, &vh);
    eqf(crop[0], 0.1f); eqf(crop[2], 0.8f); eqf(crop[3], 1.0f); eqd(vx, 320.0); eqd(vw, 2560.0);
    unsetenv("LARECOMP_FORCE_SCOPE_BARS");
    frame += 4; scene = frame;

    /* 4. exec.c extracted narrow / guard-page / map / backdrop / scissor / ultrawide logic */
    float f[140];
    /* 4a. Guard-page OOB test: 64-byte text UBO at page boundary before PROT_NONE page must NEVER fault */
    long pg = sysconf(_SC_PAGESIZE);
    assert(pg >= 4096);
    uint8_t *mem = mmap(NULL, (size_t)pg * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(mem != MAP_FAILED);
    assert(mprotect(mem + pg, (size_t)pg, PROT_NONE) == 0);
    float *short_text = (float *)(mem + pg - 64);
    short_text[0] = 1.0f; short_text[5] = -1.6f; short_text[14] = -1.0f; short_text[15] = 4.0f;
    short_text[3] = 0.0f; short_text[7] = -300.0f * 4.0f * 0.9f / 360.0f;
    g_cur_fs_hash = 0x28d0b545bd03bd61ull;
    assert(run_cbuf(short_text, 64, &target));  /* would SIGSEGV if tall_full_cover reads past 64 bytes */
    eqf(copied[7], -340.0f * 4.0f * 0.9f / 360.0f);
    /* Non-uniformly scaled text (sx != sy => !adapted && !fixed) still anchors under Vert+ and fits under Hor- */
    short_text[5] = -1.6f * 1.15f;
    short_text[7] = -300.0f * 4.0f * (1.6f * 1.15f / base) / 360.0f;
    assert(run_cbuf(short_text, 64, &target));
    eqf(copied[7], short_text[7] - 40.0f * 0.9f / 360.0f * 4.0f);
    munmap(mem, (size_t)pg * 2);
    g_cur_fs_hash = 0;

    /* Normal fitted Vert+ adapted pane with dy=0 -> no UBO rewrite */
    init_f_defaults(f, 1.6f); f[19] = 0; f[23] = 0;
    assert(!run_cbuf(f, sizeof f, &target));

    /* 4b. Vert+ adapted HUD pane (hearts) -> dy = +40 pushed into m[23] */
    init_f_defaults(f, 1.6f); f[19] = -574.0f; f[23] = 320.0f;
    assert(run_cbuf(f, sizeof f, &target)); eqf(copied[23], 360.0f); eqf(copied[5], 1.6f);

    /* 4d. Vert+ fixed (16:9 cam) UI pane -> m[4..7] *= 0.9 */
    init_f_defaults(f, base); f[19] = -574.0f; f[23] = 320.0f;
    assert(run_cbuf(f, sizeof f, &target)); eqf(copied[5], 1.6f); eqf(copied[23], 360.0f);

    /* 4e. Interior thin full-width bar (height 80, y=240..320), off-screen bars (+400..+480 / -480..-400),
       and negative-scale band rejected -> stay fitted! */
    menu = true; g_cur_fs_hash = 0x1111;
    init_f_defaults(f, 1.6f); f[19] = 0; f[23] = 280; f[132] = 1280; f[133] = 80; f[134] = -640; f[135] = 40;
    assert(!run_cbuf(f, sizeof f, &target));
    /* Completely off-screen top bar (y_lo=400 >= 359.5) stays untouched and does NOT set band_frame */
    menu = false; frame += 31; scene = frame;
    init_f_defaults(f, 1.6f); f[19] = 0; f[23] = 440; f[132] = 1280; f[133] = 80; f[134] = -640; f[135] = 40;
    assert(!run_cbuf(f, sizeof f, &target));
    init_f_defaults(f, 1.6f); f[19] = 0; f[23] = -440; f[132] = 1280; f[133] = 80; f[134] = -640; f[135] = 40;
    assert(!run_cbuf(f, sizeof f, &target));
    /* Negative f[21] in band_cand stays untouched */
    init_f_defaults(f, 1.6f); f[21] = -1.0f; f[19] = 0; f[23] = 360; f[132] = 1280; f[133] = 275; f[134] = -640; f[135] = 275;
    assert(!run_cbuf(f, sizeof f, &target));
    assert(fabsf(widescreen_hud_anchor(-574, 320) - 40.0f) < 1e-4f);  /* off-screen band did NOT poison band_frame */

    /* 4f. Covers (1280x720, sliding 4542x758, negative-scale flipped cover, pause_layer) stretch AND must NOT poison band_frame when in menu */
    menu = true;
    init_f_defaults(f, 1.6f); f[132] = 1280; f[133] = 720; f[134] = -640; f[135] = 360;
    assert(run_cbuf(f, sizeof f, &target)); eqf(copied[5], base);
    init_f_defaults(f, 1.6f); f[19] = -1700.0f; f[23] = -19.0f; f[132] = 4542; f[133] = 758; f[134] = -2295; f[135] = 379;
    assert(run_cbuf(f, sizeof f, &target)); eqf(copied[5], base);
    init_f_defaults(f, 1.6f); f[21] = -1.0f; f[132] = 1280; f[133] = 720; f[134] = -640; f[135] = 360;
    assert(run_cbuf(f, sizeof f, &target)); eqf(copied[5], base);
    /* Close menu on the very next frame: world HUD anchor activates immediately without 3-frame lag */
    menu = false; frame += 1; scene = frame;
    eqf(widescreen_hud_anchor(-574, 320), 40.0f);

    /* Scaled-down 1280x720 card (f[16]=0.5, f[21]=0.5) & inner 545-tall frame at y=-19 must NOT stretch */
    menu = true;
    init_f_defaults(f, 1.6f); f[16] = 0.5f; f[21] = 0.5f; f[132] = 1280; f[133] = 720; f[134] = -640; f[135] = 360;
    assert(!run_cbuf(f, sizeof f, &target));
    init_f_defaults(f, 1.6f); f[19] = 0; f[23] = -19.0f; f[132] = 1280; f[133] = 545; f[134] = -640; f[135] = 272.5f;
    assert(!run_cbuf(f, sizeof f, &target));
    /* Off-center / too-small backdrop must NOT match is_backdrop; centered backdrop matches */
    g_wide_backdrop = true; g_cur_fs_hash = 0xc94630386244616eull;
    init_f_defaults(f, 1.6f); f[19] = 0.0f; f[132] = 1280; f[133] = 400; f[134] = -640; f[135] = 200;
    assert(!run_cbuf(f, sizeof f, &target));
    init_f_defaults(f, 1.6f); f[19] = 200.0f; f[132] = 1200; f[133] = 630; f[134] = -600; f[135] = 315;
    assert(!run_cbuf(f, sizeof f, &target));
    init_f_defaults(f, 1.6f); f[19] = 0.0f; f[132] = 1200; f[133] = 630; f[134] = -600; f[135] = 315;
    assert(run_cbuf(f, sizeof f, &target)); eqf(copied[5], base);
    g_wide_backdrop = false; g_cur_fs_hash = 0;

    /* 4f2. Title & Scope crop protection + Scope menu==false/cropped==false check + Loading bands */
    menu = false; title = true; frame += 31; scene = frame;
    init_f_defaults(f, 1.6f); f[16] = 0.75f; f[21] = 0.75f;
    f[132] = 1920; f[133] = 1080; f[134] = -960; f[135] = 540; g_cur_fs_hash = 0xd4fa32dabc35066cull;
    assert(!run_cbuf(f, sizeof f, &target));
    title = false;

    /* Even with LARECOMP_NO_SCOPE_BARS (cropped==false), menu==false keeps 1280x608 0xe91b1fb6 out of map_open */
    map_frame = 0;
    init_f_defaults(f, 1.6f); f[132] = 1280; f[133] = 608; f[134] = -640; f[135] = 304; g_cur_fs_hash = 0xe91b1fb6e1eb920bull;
    assert(!run_cbuf(f, sizeof f, &target));
    assert(map_frame == 0);
    g_cur_fs_hash = 0;

    /* Loading screen cream top band (1280x275 at y=360, f[135]=0.0, fixed) at g=0.9 and g=0.75 */
    for (int ti_idx = 0; ti_idx < 2; ti_idx++) {
        float tg = ti_idx == 0 ? 0.9f : 0.75f;
        widescreen_set_shape(tg);
        widescreen_set_factor(tg);
        init_f_defaults(f, base); f[19] = 0; f[23] = 360.0f; f[132] = 1280; f[133] = 275; f[134] = -640; f[135] = 0.0f;
        g_cur_fs_hash = 0xc94630386244616eull;
        assert(run_cbuf(f, sizeof f, &target));
        float top_y = copied[23] + copied[21] * 0.0f;
        float seam_y = copied[23] + copied[21] * (-275.0f);
        eqf(top_y * (copied[5] / base) / 360.0f, 1.0f);
        eqf(seam_y * (copied[5] / base) / 360.0f, 85.0f * tg / 360.0f);
    }
    /* Bottom-edge full-width band (1280x100 at y=-360, f[135]=100, adapted) at g=0.9 */
    widescreen_set_shape(0.9f); widescreen_set_factor(0.9f);
    init_f_defaults(f, 1.6f); f[19] = 0; f[23] = -360.0f; f[132] = 1280; f[133] = 100; f[134] = -640; f[135] = 100.0f;
    g_cur_fs_hash = 0xd4fa32dabc35066cull;
    assert(run_cbuf(f, sizeof f, &target));
    eqf((copied[23] + copied[21] * 0.0f) * (copied[5] / base) / 360.0f, -1.0f);
    eqf((copied[23] + copied[21] * 100.0f) * (copied[5] / base) / 360.0f, -260.0f * 0.9f / 360.0f);
    menu = true; g_cur_fs_hash = 0; frame += 4; scene = frame;

    /* 4g. Map terrain + marker + text + scissor under Vert+ */
    init_f_defaults(f, 1.6f); f[132] = 1280; f[133] = 608; f[134] = -640; f[135] = 304;
    g_cur_fs_hash = 0xe91b1fb6e1eb920bull;
    assert(run_cbuf(f, sizeof f, &target)); eqf(copied[5], base);
    g_cur_fs_hash = 0x2222;
    init_f_defaults(f, 1.6f); f[19] = 100; f[23] = 180;
    assert(run_cbuf(f, sizeof f, &target)); eqf(copied[0], 1.0f / 0.9f); eqf(copied[5], base); eqf(copied[23], 180.0f); eqf(copied[21], 1.0f);
    init_f_defaults(f, base); f[19] = 100; f[23] = 180;
    assert(run_cbuf(f, sizeof f, &target)); eqf(copied[0], 1.0f / 0.9f); eqf(copied[5], base); eqf(copied[23], 180.0f);
    memset(f, 0, sizeof f); f[0] = 1.0f; f[5] = 1.6f; f[14] = -1.0f; f[15] = 2.0f; f[7] = 0.9f;
    assert(run_cbuf(f, 64, &target)); eqf(copied[7], 1.0f); eqf(copied[5], base); eqf(copied[0], 1.0f / 0.9f);
    memset(f, 0, sizeof f); f[0] = 1.0f; f[5] = base; f[14] = -1.0f; f[15] = 2.0f; f[7] = 1.0f;
    assert(run_cbuf(f, 64, &target)); eqf(copied[0], 1.0f / 0.9f); eqf(copied[5], base); eqf(copied[7], 1.0f);
    st.scissor[0][0] = 100; st.scissor[0][1] = 90; st.scissor[0][2] = 1720; st.scissor[0][3] = 900;
    VkRect2D sr = run_scissor_blocks();
    assert(sr.offset.y == 89 && sr.extent.height == 901);
    /* Centered map is opt-in. Check the fitted terrain, marker, scissor and final viewport
       at both the HONOR Magic V5 inner-screen size and 4:3. */
    const int displays[][2] = {{2352, 2172}, {2048, 1536}};
    for (int i = 0; i < 2; ++i) {
        double w = displays[i][0], h = displays[i][1], shape = w / h / base;
        widescreen_set_shape(shape); widescreen_set_factor(shape);
        g_cur_fs_hash = 0xe91b1fb6e1eb920bull;
        init_f_defaults(f, base * shape);
        f[132] = 1280; f[133] = 608; f[134] = -640; f[135] = 304;
        g_settings.center_world_map = false;
        assert(run_cbuf(f, sizeof f, &target)); eqf(copied[5], base);
        assert(!widescreen_cropped());
        g_settings.center_world_map = true;
        assert(!run_cbuf(f, sizeof f, &target));  /* terrain already fits */
        assert(widescreen_cropped());
        vx = vy = 0; vw = w; vh = h;
        widescreen_present_crop(frame, shape, crop, &vx, &vy, &vw, &vh);
        eqf(vw, w); eqf(vx, 0); eqf(vw / vh, base); eqf(2 * vy + vh, h);
        g_cur_fs_hash = 0x2222;
        init_f_defaults(f, base); f[19] = 100; f[23] = 180;
        assert(run_cbuf(f, sizeof f, &target));
        eqf(copied[23], 180); eqf(copied[5], base * shape);
        pass_w = (uint32_t)w; pass_h = (uint32_t)h;
        vp_sx = (float)w / target.width; vp_sy = (float)h / target.height;
        sr = run_scissor_blocks();
        double scale = w / target.width;
        assert(fabs(sr.offset.y - ((h - target.height * scale) / 2 + 90 * scale)) <= 1);
        assert(fabs(sr.extent.height - 900 * scale) < 2);
        frame += 11; scene = frame;
        assert(!widescreen_cropped());
    }
    pass_w = 1728; pass_h = 1080; vp_sx = 0.9f; vp_sy = 1.0f;
    g_settings.center_world_map = false;
    widescreen_set_shape(0.9f); widescreen_set_factor(0.9f);
    menu = false; map_frame = 0; frame += 31; scene = frame;
    touch = true; widescreen_minimap_seen();
    st.scissor[0][0] = 1625; st.scissor[0][1] = 800; st.scissor[0][2] = 200; st.scissor[0][3] = 200;
    sr = run_scissor_blocks();
    assert(sr.offset.y == 58 && sr.extent.height == 181);
    /* Clamping y < 0 works cleanly */
    st.scissor[0][1] = -20; st.scissor[0][3] = 100;
    sr = run_scissor_blocks();
    assert(sr.offset.y == 0);

    /* 4h. Hor- (LARECOMP_NARROW_HOR_MINUS=1) layout fit: adapted, fixed, condensed text, map, cover, band */
    setenv("LARECOMP_NARROW_HOR_MINUS", "1", 1);
    touch = false; widescreen_minimap_seen();
    init_f_defaults(f, 1.6f); f[19] = -574.0f; f[23] = 320.0f;
    assert(run_cbuf(f, sizeof f, &target));
    eqf(copied[0], 0.9f); eqf(copied[5], 1.44f); eqf(copied[23], 360.0f);
    init_f_defaults(f, base); f[19] = -574.0f; f[23] = 320.0f;
    assert(run_cbuf(f, sizeof f, &target));
    eqf(copied[0], 1.0f); eqf(copied[5], 1.6f); eqf(copied[23], 360.0f);
    memset(f, 0, sizeof f); f[0] = 1.0f; f[5] = -1.6f * 1.15f; f[14] = -1.0f; f[15] = 2.0f;
    f[7] = -300.0f * 2.0f / 360.0f;
    assert(run_cbuf(f, 64, &target));
    eqf(copied[0], 0.9f); eqf(copied[5], -1.6f * 1.15f * 0.9f);
    menu = true;
    init_f_defaults(f, 1.6f); f[132] = 1280; f[133] = 720; f[134] = -640; f[135] = 360;
    assert(run_cbuf(f, sizeof f, &target)); eqf(copied[0], 0.9f); eqf(copied[5], 1.6f);
    unsetenv("LARECOMP_NARROW_HOR_MINUS");

    /* 4i. 20:9 Ultrawide regression checks (cbuf_info + scissor_rect horizontal map expansion) */
    boot(1.25f, ASPECT_UNLOCKED);
    proj[fvi] = orig_fovy; proj[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    frame += 31; scene = frame; menu = false; touch = false;
    eqf(widescreen_hud_anchor(-574, 320), 0.0f);
    assert(widescreen_hud_shift(-574, 320) < -150.0f);
    init_f_defaults(f, base * 1.25f); f[19] = -574.0f; f[23] = 320.0f;
    assert(run_cbuf(f, sizeof f, &target));
    eqf(copied[19], -574.0f - 160.0f);
    /* Y-flipped loading-screen text (f[5] < 0, 16:9 layout camera): x row must narrow by g */
    init_f_defaults(f, -base); f[15] = 2.0f; f[3] = 0.5f;
    assert(run_cbuf(f, 64, &target));
    eqf(copied[0], 1.0f / 1.25f); eqf(copied[3], 0.5f / 1.25f);
    menu = true; widescreen_map_seen();
    assert(!widescreen_cropped());
    target.width = 1920; target.height = 1080; pass_w = 2400; pass_h = 1080; vp_sx = 1.25f; vp_sy = 1.0f; vp_ox = 0; vp_oy = 0;
    st.scissor[0][0] = 160; st.scissor[0][1] = 100; st.scissor[0][2] = 1600; st.scissor[0][3] = 880;
    sr = run_scissor_blocks();
    assert(sr.offset.x == 200 && sr.extent.width == 2000);
    /* Center world map at 16:9 on a wide screen (#620): the present crops to the middle 16:9 part, the clips not spread */
    g_settings.center_world_map = true; assert(widescreen_cropped());
    sr = run_scissor_blocks();
    assert(sr.offset.x == 400 && sr.extent.width == 1600);
    g_settings.center_world_map = false;

    /* 4j. draw_() narrow tall_ui viewport bypass & g_wide_backdrop scale-divergence check */
    boot(0.9f, ASPECT_UNLOCKED);
    proj[fvi] = orig_fovy; proj[ai] = base;
    rt_persp_update((uint64_t)(uintptr_t)proj);
    target.width = 1920; target.height = 1080; pass_w = 1920; pass_h = 1200;
    mock_pass_sx = 1.0f; mock_pass_sy = 1.0f / 0.9f;
    init_f_defaults(f, base * 0.9f);
    eval_tall_ui_viewport(false, f, sizeof f);
    eqf(vp_sx, 1.0f); eqf(vp_sy, 1.0f / 0.9f); eqf(vp_ox, 0.0f); eqf(vp_oy, 0.0f);
    f[14] = 0.0f;  /* non-layout draw still gets centered square-pixel viewport */
    eval_tall_ui_viewport(false, f, sizeof f);
    eqf(vp_sx, 1.0f); eqf(vp_sy, 1.0f); eqf(vp_ox, 0.0f); eqf(vp_oy, 60.0f);
    mock_tex_sx = 1.25f; mock_tex_sy = 1.0f;
    eval_wide_backdrop();
    assert(g_wide_backdrop);
    mock_tex_sx = 1.0f; mock_tex_sy = 1.0f / 0.9f;
    eval_wide_backdrop();
    assert(g_wide_backdrop);
    mock_tex_sx = 1.0f; mock_tex_sy = 1.0f;
    eval_wide_backdrop();
    assert(!g_wide_backdrop);
    g_wide_backdrop = false;

    /* 5. rt_persp_fovy: Vert+ frustum FOV matches mFovyTan without mutating mAngle */
    {
        uint32_t orig_bits = 0;
        memcpy(&orig_bits, &orig_fovy, 4);
        _Alignas(8) float fp[64] = {0};
        uintptr_t persp_vt = (uintptr_t)0x7001d05380ull;
        uintptr_t persp_vt2 = (uintptr_t)0x7001d053c0ull;
        uintptr_t ortho_vt = (uintptr_t)0x7001d05400ull;

        /* Null pointer, uninitialized g_persp_vtables (before first rt_persp_update), and invalid orig_s0 guard */
        eqf(from_bits(rt_persp_fovy(0, orig_bits)), orig_fovy);
        boot(0.9f, ASPECT_UNLOCKED);
        for (int vi = 0; vi < PERSP_VTABLES; vi++)
            assert(atomic_load_explicit(&g_persp_vtables[vi], memory_order_acquire) == 0);
        assert(!persp_vtable_match(persp_vt));
        memcpy(fp, &persp_vt, sizeof persp_vt);
        fp[ni] = 1.0f; fp[fi] = 25000.0f; fp[fvi] = orig_fovy; fp[ai] = base;
        eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, orig_bits)), orig_fovy);

        /* 16:10 (0.9) and 4:3 (0.75) Vert+ before and after rt_persp_update */
        for (int sh_i = 0; sh_i < 2; sh_i++) {
            float sh = sh_i == 0 ? 0.9f : 0.75f;
            float want_fovy = 2.0f * atanf(tanf(orig_fovy * 0.5f) / sh);
            boot(sh, ASPECT_UNLOCKED);
            memset(fp, 0, sizeof fp);
            memcpy(fp, &persp_vt, sizeof persp_vt);
            fp[ni] = 1.0f; fp[fi] = 25000.0f; fp[fvi] = orig_fovy;
            fp[si] = sinf(orig_fovy * 0.5f); fp[ci] = cosf(orig_fovy * 0.5f); fp[ti] = tanf(orig_fovy * 0.5f);
            fp[ai] = base;
            rt_persp_update((uint64_t)(uintptr_t)fp);
            assert(persp_vtable_match(persp_vt));
            eqf(fp[fvi], orig_fovy);
            eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, orig_bits)), want_fovy);
            /* Simulate next frame where game reset mAspect to 16:9 before rebuilding matrix */
            fp[ai] = base;
            eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, orig_bits)), want_fovy);
        }

        /* Multiple PerspectiveProjection subclasses recorded simultaneously without clobbering */
        {
            _Alignas(8) float fp2[64] = {0};
            float want_fovy = 2.0f * atanf(tanf(orig_fovy * 0.5f) / 0.9f);
            boot(0.9f, ASPECT_UNLOCKED);
            memset(fp, 0, sizeof fp);
            memcpy(fp, &persp_vt, sizeof persp_vt);
            fp[ni] = 1.0f; fp[fi] = 25000.0f; fp[fvi] = orig_fovy;
            fp[si] = sinf(orig_fovy * 0.5f); fp[ci] = cosf(orig_fovy * 0.5f); fp[ti] = tanf(orig_fovy * 0.5f);
            fp[ai] = base;
            rt_persp_update((uint64_t)(uintptr_t)fp);
            memcpy(fp2, &persp_vt2, sizeof persp_vt2);
            fp2[ni] = 1.0f; fp2[fi] = 25000.0f; fp2[fvi] = orig_fovy;
            fp2[si] = sinf(orig_fovy * 0.5f); fp2[ci] = cosf(orig_fovy * 0.5f); fp2[ti] = tanf(orig_fovy * 0.5f);
            fp2[ai] = base;
            rt_persp_update((uint64_t)(uintptr_t)fp2);
            assert(persp_vtable_match(persp_vt) && persp_vtable_match(persp_vt2));
            fp[ai] = base; fp2[ai] = base;
            eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, orig_bits)), want_fovy);
            eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp2, orig_bits)), want_fovy);
            memcpy(fp2, &ortho_vt, sizeof ortho_vt);
            eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp2, orig_bits)), orig_fovy);
        }

        /* Out-of-range and non-finite orig_s0 inputs pass through unmodified */
        boot(0.9f, ASPECT_UNLOCKED);
        rt_persp_update((uint64_t)(uintptr_t)fp);
        assert(persp_vtable_match(persp_vt));
        for (int bi = 0; bi < 4; bi++) {
            float bad = bi == 0 ? 0.005f : bi == 1 ? 3.05f : bi == 2 ? NAN : INFINITY;
            uint32_t bad_bits = 0, got_bits = 0;
            memcpy(&bad_bits, &bad, 4);
            got_bits = rt_persp_fovy((uint64_t)(uintptr_t)fp, bad_bits);
            assert(got_bits == bad_bits);
        }

        /* Native 4:3 PerspectiveProjection on 4:3 display (unscaled mFovyTan == tan(orig_fovy*0.5)) stays unscaled */
        boot(0.75f, ASPECT_UNLOCKED);
        memset(fp, 0, sizeof fp);
        memcpy(fp, &persp_vt, sizeof persp_vt);
        fp[ni] = 1.0f; fp[fi] = 25000.0f; fp[fvi] = orig_fovy;
        fp[si] = sinf(orig_fovy * 0.5f); fp[ci] = cosf(orig_fovy * 0.5f); fp[ti] = tanf(orig_fovy * 0.5f);
        fp[ai] = base * 0.75f;
        rt_persp_update((uint64_t)(uintptr_t)fp);
        assert(persp_vtable_match(persp_vt));
        eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, orig_bits)), orig_fovy);

        /* 1:1 shadow/reflection camera on 1:1 display (shape = 0.5625) with unscaled mFovyTan stays unscaled */
        boot(0.5625f, ASPECT_UNLOCKED);
        memcpy(fp, &persp_vt, sizeof persp_vt);
        fp[ai] = 1.0f;
        fp[ti] = tanf(orig_fovy * 0.5f);
        rt_persp_update((uint64_t)(uintptr_t)fp);
        assert(persp_vtable_match(persp_vt));
        eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, orig_bits)), orig_fovy);

        /* Wide-angle clamp near 1.49f matches mFovyTan in both is_16_9(p[6]) and scaled branches */
        boot(0.75f, ASPECT_UNLOCKED);
        float clamp_fovy = 2.95f;
        uint32_t clamp_bits = 0;
        memcpy(&clamp_bits, &clamp_fovy, 4);
        memset(fp, 0, sizeof fp);
        memcpy(fp, &persp_vt, sizeof persp_vt);
        fp[ni] = 1.0f; fp[fi] = 1000.0f; fp[fvi] = clamp_fovy; fp[ai] = base;
        rt_persp_update((uint64_t)(uintptr_t)fp);
        assert(persp_vtable_match(persp_vt));
        eqf(fp[fvi], clamp_fovy);
        eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, clamp_bits)), 2.98f);
        fp[ai] = base;
        eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, clamp_bits)), 2.98f);
        /* Non-finite p[5] in scaled slot safely falls back to orig_s0 */
        fp[ai] = base * 0.75f; fp[ti] = NAN;
        eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, orig_bits)), orig_fovy);

        /* Non-PerspectiveProjection subclass vtable guard returns orig_s0 unchanged */
        memcpy(fp, &ortho_vt, sizeof ortho_vt);
        fp[fvi] = orig_fovy; fp[ai] = base; fp[ti] = tanf(orig_fovy * 0.5f) / 0.75f;
        eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, orig_bits)), orig_fovy);

        /* Non-16:9 (1:1 shadow/reflection) on 16:10 returns orig_s0 unchanged */
        boot(0.9f, ASPECT_UNLOCKED);
        memcpy(fp, &persp_vt, sizeof persp_vt);
        fp[fvi] = orig_fovy; fp[ai] = 1.0f; fp[ti] = tanf(orig_fovy * 0.5f);
        rt_persp_update((uint64_t)(uintptr_t)fp);
        assert(persp_vtable_match(persp_vt));
        eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, orig_bits)), orig_fovy);

        /* Hor- opt-out returns orig_s0 unchanged even with live persp_vt and 16:9 aspect */
        setenv("LARECOMP_NARROW_HOR_MINUS", "1", 1);
        fp[ai] = base;
        assert(persp_vtable_match(persp_vt));
        eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, orig_bits)), orig_fovy);
        unsetenv("LARECOMP_NARROW_HOR_MINUS");

        /* aspect=original returns orig_s0 unchanged even with live persp_vt and 16:9 aspect */
        boot(0.75f, ASPECT_ORIGINAL);
        memcpy(fp, &persp_vt, sizeof persp_vt);
        fp[ai] = base;
        rt_persp_update((uint64_t)(uintptr_t)fp);
        assert(persp_vtable_match(persp_vt));
        eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, orig_bits)), orig_fovy);

        /* 16:9 native and 20:9 ultrawide return orig_s0 unchanged even with live persp_vt and 16:9 aspect */
        boot(1.0f, ASPECT_UNLOCKED);
        memcpy(fp, &persp_vt, sizeof persp_vt);
        fp[ai] = base;
        rt_persp_update((uint64_t)(uintptr_t)fp);
        assert(persp_vtable_match(persp_vt));
        eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, orig_bits)), orig_fovy);

        boot(1.25f, ASPECT_UNLOCKED);
        memcpy(fp, &persp_vt, sizeof persp_vt);
        fp[ai] = base;
        rt_persp_update((uint64_t)(uintptr_t)fp);
        assert(persp_vtable_match(persp_vt));
        eqf(from_bits(rt_persp_fovy((uint64_t)(uintptr_t)fp, orig_bits)), orig_fovy);

        /* widescreen_reset() clears all PERSP_VTABLES slots */
        widescreen_reset();
        for (int vi = 0; vi < PERSP_VTABLES; vi++)
            assert(atomic_load_explicit(&g_persp_vtables[vi], memory_order_acquire) == 0);
        boot(0.9f, ASPECT_UNLOCKED);
    }

    /* 6. Run 2: 7:5 / Multi-Aspect ratios, Pro Camera POV FOV, stationary Dyn FOV, and FOV sens scaling */
    {
        eqf(aspect_7_5_target_ratio(CUST_ASPECT_UNLOCKED), 0.0f);
        eqf(aspect_7_5_target_ratio(CUST_ASPECT_ORIGINAL), 16.0f / 9.0f);
        eqf(aspect_7_5_target_ratio(CUST_ASPECT_4_3), 4.0f / 3.0f);
        eqf(aspect_7_5_target_ratio(CUST_ASPECT_7_5), 7.0f / 5.0f);
        eqf(aspect_7_5_target_ratio(CUST_ASPECT_3_2), 3.0f / 2.0f);
        eqf(aspect_7_5_target_ratio(CUST_ASPECT_16_10), 1.6f);
        eqf(aspect_7_5_target_ratio(CUST_ASPECT_18_9), 2.0f);
        eqf(aspect_7_5_target_ratio(CUST_ASPECT_195_9), 19.5f / 9.0f);
        eqf(aspect_7_5_target_ratio(CUST_ASPECT_20_9), 20.0f / 9.0f);
        eqf(aspect_7_5_target_ratio(CUST_ASPECT_21_9), 21.0f / 9.0f);
        float fx = 0, fy = 0, fw = 0, fh = 0;
        aspect_7_5_fit_box(2400.0f, 1080.0f, 7.0f / 5.0f, &fx, &fy, &fw, &fh);
        eqf(fh, 1080.0f); eqf(fw, 1512.0f); eqf(fx, 444.0f); eqf(fy, 0.0f);

        menu = false; title = false;
        g_custom_test.camera_fov = 1.0f;
        g_custom_test.camera_dyn_fov = CAM_DYN_STRONG;
        eqf(cam_pov_190_effective_fov_mul(orig_fovy, true, 25000.0f, false, true), 1.0f);
        eqf(widescreen_fov_sens_scale(), 1.0f);

        g_custom_test.camera_fov = 0.75f;
        g_custom_test.camera_dyn_fov = CAM_DYN_OFF;
        eqf(cam_pov_190_effective_fov_mul(orig_fovy, true, 25000.0f, false, false), 0.75f);
        float narrow_scale = widescreen_fov_sens_scale();
        assert(narrow_scale < 0.85f && narrow_scale >= 0.60f);

        g_custom_test.camera_fov = 1.35f;
        float wide_scale = widescreen_fov_sens_scale();
        assert(wide_scale > 1.25f && wide_scale <= 1.40f);

        float dummy_eye[3], dummy_at[3];
        assert(!widescreen_camera_lookat(0, 0, dummy_eye, dummy_at));

        g_custom_test.camera_fov = 1.0f;
        g_custom_test.camera_dyn_fov = CAM_DYN_OFF;
        widescreen_reset();
    }

    puts("PASS: output_scale, device shape, widescreen Vert+/Hor-/20:9/16:9, PROT_NONE guard, map/band/cover/scissor/fovy + Run2 camera tests");
    return 0;
}
'''

def _strip_custom_src(src: str) -> str:
    src = re.sub(r'^#pragma once\s*$', '', src, flags=re.M)
    src = re.sub(r'^#include\s*[<"].*[>"]\s*$', '', src, flags=re.M)
    return src

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--wsl', action='store_true')
    parser.add_argument('--negative-control', choices=['camera', 'ui', 'anchor', 'map', 'center_map', 'crop', 'band', 'crop_title', 'oob_guard', 'tall_ui', 'backdrop', 'fovy', 'loading_yflip'])
    args = parser.parse_args()

    out_scale_src = (ROOT / 'runtime/nvn/output_scale.c').read_text(encoding='utf-8')
    out_scale_src = re.sub(r'^#include "[^"]+"\s*$', '', out_scale_src, flags=re.M)
    out_scale_src = 'typedef struct { double sx, sy, scene_sx, scene_sy, shape, vx, vy, vw, vh; } OutScale;\n' + out_scale_src

    dev_src = (ROOT / 'runtime/nvn/vulkan/device.c').read_text(encoding='utf-8')
    d_start = dev_src.index('        static bool wt_init;')
    d_end = dev_src.index('        {\n            static double last_dw, last_dh;', d_start)
    dev_guard = dev_src[d_start:d_end].replace('static bool wt_init;', 'bool wt_init = false;')
    dev_func = f'static void eval_device_shape(double dw, double dh) {{\n{dev_guard}\n}}\n'

    cs_hdr = _strip_custom_src((ROOT / 'custom/include/custom_settings.h').read_text(encoding='utf-8'))
    ch_hdr = _strip_custom_src((ROOT / 'custom/src/shell/config_hot.h').read_text(encoding='utf-8'))
    a75_hdr = _strip_custom_src((ROOT / 'custom/src/camera/aspect_7_5_eui.h').read_text(encoding='utf-8'))
    a75_src = _strip_custom_src((ROOT / 'custom/src/camera/aspect_7_5_eui.c').read_text(encoding='utf-8'))
    cam_hdr = _strip_custom_src((ROOT / 'custom/src/camera/camera_pov_190.h').read_text(encoding='utf-8'))
    cam_src = _strip_custom_src((ROOT / 'custom/src/camera/camera_pov_190.c').read_text(encoding='utf-8'))

    custom_stubs = r'''
static CustomSettings g_custom_test = {
    .aspect_preset = CUST_ASPECT_UNLOCKED,
    .camera_preset = CAM_PRESET_VANILLA,
    .camera_fov = 1.00f,
    .camera_dist = 1.00f,
    .camera_bow_fov = CAM_BOW_VANILLA,
    .camera_dyn_fov = CAM_DYN_OFF,
    .camera_cutscene_fov = CAM_CUTSCENE_VANILLA,
    .map_pan_sens = 1.00f,
    .mods_romfs_enabled = true,
};
const CustomSettings *custom_settings_get(void) { return &g_custom_test; }
CustomSettings *custom_settings_get_mut(void) { return &g_custom_test; }

static WidescreenConfig g_ws_cfg_test = {
    .map_bottom_bar_y_offset = 0.0f,
    .map_top_bar_y_offset = 0.0f,
    .map_backdrop_min_w = 1200.0f,
    .map_backdrop_min_h = 650.0f,
    .dimmer_min_w = 1150.0f,
    .dimmer_min_h = 620.0f,
    .dimmer_max_center_x = 128.0f,
    .title_cover_min_w = 1200.0f,
    .title_cover_min_h = 650.0f,
    .loading_band_y_thresh = 359.5f,
    .hud_suppressed_fade_alpha = 0.18f,
};
const WidescreenConfig *config_widescreen(void) { return &g_ws_cfg_test; }
bool fsr4_bridge_is_enabled(void) { return false; }
void fsr4_bridge_push_cpu_view(uint64_t scene_frame, const float view_3x4[12]) { (void)scene_frame; (void)view_3x4; }
void fsr4_bridge_push_cpu_proj(uint64_t scene_frame, float near_z, float far_z, float tan_half_y, float aspect) {
    (void)scene_frame; (void)near_z; (void)far_z; (void)tan_half_y; (void)aspect;
}
void fsr4_bridge_push_cpu_proj_ex(uint64_t scene_frame, uint64_t proj_ptr, float near_z, float far_z, float tan_half_y, float aspect) {
    (void)scene_frame; (void)proj_ptr; (void)near_z; (void)far_z; (void)tan_half_y; (void)aspect;
}
'''

    ws_src = (ROOT / 'runtime/hle/widescreen.c').read_text(encoding='utf-8')
    ws_src = re.sub(r'^#include\s+[<"].+[>"]\s*$', '', ws_src, flags=re.M)

    ex = (ROOT / 'runtime/nvn/vulkan/exec.c').read_text(encoding='utf-8')
    wh_start = ex.index('static float wide_half(void)')
    wh_end = ex.index('// LARECOMP_LOG_PANEFIX=1', wh_start)
    wide_helpers = ex[wh_start:wh_end]

    sc1_start = ex.index('    {   // The minimap group up top')
    sc1_end = ex.index('    if (sx != 1 || sy != 1 || ox != 0 || oy != 0) {', sc1_start)
    sc2_end = ex.index('    return (VkRect2D){{x, y}, {(uint32_t)sw, (uint32_t)sh}};', sc1_end)
    scissor_block = ex[sc1_start:sc2_end]

    bd_start = ex.index('            extern bool widescreen_ui_centred(void);\n            g_wide_backdrop = false;')
    bd_end = ex.index('            // A menu layout\'s pane or text', bd_start)
    backdrop_block = ex[bd_start:bd_end]

    vp_start = ex.index('        extern bool widescreen_ui_centred(void);\n        extern float widescreen_factor(void);')
    vp_end = ex.index('    }\n    {   // camera-attached effects sized for 16:9', vp_start)
    viewport_block = ex[vp_start:vp_end]

    cb_start = ex.index('        bool _ui_axis_ok = (f[1] == 0 && f[2] == 0) ||')
    cb_end = ex.index('\n    }\n#ifdef __ANDROID__', cb_start)
    cb_block = ex[cb_start:cb_end]
    cb_block = cb_block.replace('return ubo_span(c, size);', '{ ubo_span(c, size); return true; }')

    source = (
        PRELUDE
        + cs_hdr + '\n'
        + ch_hdr + '\n'
        + custom_stubs + '\n'
        + a75_hdr + '\n'
        + cam_hdr + '\n'
        + a75_src + '\n'
        + cam_src + '\n'
        + out_scale_src + '\n'
        + ws_src + '\n'
        + dev_func + '\n'
        + UI_STUBS
        + wide_helpers
        + BACKDROP_HEAD + backdrop_block + '}\n'
        + VIEWPORT_HEAD + viewport_block + '}\n'
        + EXEC_WRAPPERS + cb_block + EXEC_WRAPPER_MID
        + SCISSOR_HEAD + scissor_block + '    return (VkRect2D){{x, y}, {(uint32_t)sw, (uint32_t)sh}};\n}\n'
        + MAIN
    )

    if args.negative_control == 'camera':
        old = '((shape >= NARROW_MIN && shape < 0.999f) || shape > 1.001f)'
        assert old in source
        source = source.replace(old, '(shape > 1.001f)', 1)
    elif args.negative_control == 'ui':
        old = 'for (int i = 4; i < 8; i++) m[i] *= g;'
        assert old in source
        source = source.replace(old, '/* negative control */')
    elif args.negative_control == 'anchor':
        old = 'float e = 360.0f * (1.0f / wide - 1.0f);'
        assert old in source
        source = source.replace(old, 'float e = 0.0f;', 1)
    elif args.negative_control == 'map':
        old = 'for (int i = 4; i < 8; i++) m[i] /= g;'
        assert old in source
        source = source.replace(old, '/* negative control */')
    elif args.negative_control == 'center_map':
        old = '(widescreen_center_map() && widescreen_map_open(wide))'
        assert old in source
        source = source.replace(old, '(widescreen_center_map() && wide > 1.001f && widescreen_map_open(wide))', 1)
    elif args.negative_control == 'crop':
        old = 'crop[3] = (float)shape, crop[1] = (1.0f - crop[3]) * 0.5f;'
        assert old in source
        source = source.replace(old, '/* negative control */', 1)
    elif args.negative_control == 'band':
        old = 'bool top_band = band_cand && isfinite(y_lo) && isfinite(y_hi) && y_hi >= 359.5f &&'
        assert old in source
        source = source.replace(old, 'bool top_band = false &&', 1)
    elif args.negative_control == 'crop_title':
        old = 'scope && ENV("LARECOMP_FORCE_SCOPE_BARS")'
        assert old in source
        source = source.replace(old, 'false', 1)
    elif args.negative_control == 'oob_guard':
        old = 'bool is_cover = !title_art_t && !cropped && !widescreen_map_open(g) && pane && (tall_full_cover(f) || sc_vign_t);'
        assert old in source
        source = source.replace(old, 'bool is_cover = !title_art_t && !cropped && !widescreen_map_open(g) && (tall_full_cover(f) || sc_vign_t);', 1)
    elif args.negative_control == 'tall_ui':
        old = 'if (!composite && !tall_ui) {'
        assert old in source
        source = source.replace(old, 'if (!composite && ((void)tall_ui, true)) {', 1)
    elif args.negative_control == 'backdrop':
        old = 'g_wide_backdrop = sx > sy * 1.01f || sx < sy * 0.99f;'
        assert old in source
        source = source.replace(old, 'g_wide_backdrop = sx > sy * 1.01f;', 1)
    elif args.negative_control == 'fovy':
        old = 'if (!widescreen_allowed() || !shape_vert_plus(shape)) return orig_s0;'
        assert old in source
        source = source.replace(old, 'return orig_s0;', 1)
    elif args.negative_control == 'loading_yflip':
        old = 'for (int i = 0; i < 4; i++) m[i] /= g;'
        assert old in source
        source = source.replace(old, '/* negative control */')

    with tempfile.TemporaryDirectory(prefix='fullscreen-narrow-') as directory:
        binary = Path(directory) / 'test'
        if args.wsl:
            target = '/mnt/' + binary.drive[0].lower() + binary.as_posix()[2:]
            compiler, cmd = ['wsl', 'gcc'], ['wsl', target]
        else:
            target = str(binary)
            compiler, cmd = shlex.split(os.environ.get('CC', 'cc')), [target]
        subprocess.run(
            compiler + ['-std=c11', '-D_POSIX_C_SOURCE=200809L', '-D_DEFAULT_SOURCE', '-Wall', '-Wextra', '-Werror', '-x', 'c', '-', '-lm', '-lpthread', '-o', target],
            input=source.encode('utf-8'),
            check=True,
        )
        res = subprocess.run(cmd)
        if args.negative_control:
            assert res.returncode != 0, f'Negative control not detected: {args.negative_control}'
            print('PASS: detected negative control:', args.negative_control)
        else:
            res.check_returncode()
            for wt in ('-0.5', '0.5', '0.5625', '0.75', '0.996', '1.25', 'inf'):
                subprocess.run(cmd + ['--wide-test', wt], check=True)
            print('PASS: --wide-test -0.5, 0.5, 0.5625, 0.75, 0.996, 1.25, inf')
            run_fsr4_bridge_tests(compiler)
            run_winfg_tests(compiler)
            run_phase41_perf_vfx_tests(compiler)
        run_phase41b_tests(compiler)
        run_phase42_tests(compiler)

def run_fsr4_bridge_tests(compiler):
    br_hdr = (ROOT / 'custom/src/vulkan/fsr4_bridge.h').read_text(encoding='utf-8')
    br_hdr = re.sub(r'^#pragma once\s*$', '', br_hdr, flags=re.M)
    br_hdr = re.sub(r'^#include\s+[<"].+[>"]\s*$', '', br_hdr, flags=re.M)
    br_cpp = (ROOT / 'custom/src/vulkan/fsr4_bridge.cpp').read_text(encoding='utf-8')
    s0 = br_cpp.index('// Pure Math & Policy Helpers')
    s1 = br_cpp.index('// Runtime Settings Queries')
    br_math = br_cpp[s0:s1]
    test_src = r'''
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
''' + br_hdr + '\n' + br_math + r'''
static void make_yaw_view(double yaw_right_rad, double tx, double ty, double tz, double out[16]) {
    /* Right-handed (+X right, +Y up, -Z forward): rotating camera RIGHT by +yaw_right_rad
       moves world points LEFT in view space (vx = c*wx + s*wz), so V uses R_y(+yaw_right_rad)
       with row0 = (c, 0, s), row2 = (-s, 0, c). */
    double c = cos(yaw_right_rad), s = sin(yaw_right_rad);
    float v34[12] = {
        (float)c,   0.0f, (float)s, (float)tx,
        0.0f,       1.0f, 0.0f,     (float)ty,
        (float)-s,  0.0f, (float)c, (float)tz,
    };
    fsr4_bridge_view34_to_col44(v34, out);
}

static void make_pitch_view(double pitch_up_rad, double out[16]) {
    /* Rotating camera UP by +pitch_up_rad moves world points DOWN in view space (vy = c*wy - s*wz). */
    double c = cos(pitch_up_rad), s = sin(pitch_up_rad);
    float v34[12] = {
        1.0f, 0.0f,       0.0f,      0.0f,
        0.0f, (float)c,   (float)s,  0.0f,
        0.0f, (float)-s,  (float)c,  0.0f,
    };
    fsr4_bridge_view34_to_col44(v34, out);
}

static void mul_mat4_vec4_d(const double m[16], const double v[4], double out[4]) {
    for (int r = 0; r < 4; r++)
        out[r] = m[0*4+r]*v[0] + m[1*4+r]*v[1] + m[2*4+r]*v[2] + m[3*4+r]*v[3];
}

static void mul_mat4f_vec4_d(const float m[16], bool col_major, const double v[4], double out[4]) {
    for (int r = 0; r < 4; r++) {
        if (col_major) out[r] = m[0*4+r]*v[0] + m[1*4+r]*v[1] + m[2*4+r]*v[2] + m[3*4+r]*v[3];
        else           out[r] = m[r*4+0]*v[0] + m[r*4+1]*v[1] + m[r*4+2]*v[2] + m[r*4+3]*v[3];
    }
}

int main(void) {
    /* 1. Full-res depth priority: 637x450 D16_UNORM NEVER overwrites 1274x900 D32_SFLOAT / D24_S8 */
    assert(fsr4_depth_pass_better(0, 0, 0, 0, 0, 1274, 900, 1274, 900, 126, false));
    assert(!fsr4_depth_pass_better(1274, 900, 1274, 900, 126, 637, 450, 1274, 900, 124, true));
    assert(!fsr4_depth_pass_better(1274, 900, 1274, 900, 129, 637, 450, 1274, 900, 126, true));
    assert(fsr4_depth_pass_better(637, 450, 1274, 900, 124, 1274, 900, 1274, 900, 126, true));
    assert(fsr4_depth_pass_better(1274, 900, 1274, 900, 124, 1274, 900, 1274, 900, 126, true));
    assert(!fsr4_depth_pass_better(1274, 900, 1274, 900, 126, 1274, 900, 1274, 900, 124, true));

    /* 2. 32-phase Halton (2,3) jitter bounds, uniqueness & menu/title/map disable */
    float jx0, jy0, nx0, ny0;
    fsr4_bridge_compute_jitter(0, 1274, 900, false, &jx0, &jy0, &nx0, &ny0);
    assert(jx0 == 0.0f && jy0 == 0.0f && nx0 == 0.0f && ny0 == 0.0f);

    float seen_x[32], seen_y[32];
    for (uint32_t i = 0; i < 32; i++) {
        float jx, jy, nx, ny;
        fsr4_bridge_compute_jitter(i, 1274, 900, true, &jx, &jy, &nx, &ny);
        assert(jx >= -0.5f && jx <= 0.5f);
        assert(jy >= -0.5f && jy <= 0.5f);
        assert(fabsf(nx - (2.0f * jx / 1274.0f)) < 1e-7f);
        assert(fabsf(ny - (2.0f * jy / 900.0f)) < 1e-7f);
        seen_x[i] = jx;
        seen_y[i] = jy;
        for (uint32_t j = 0; j < i; j++) {
            assert(fabsf(seen_x[i] - seen_x[j]) > 1e-5f || fabsf(seen_y[i] - seen_y[j]) > 1e-5f);
        }
    }

    /* 3. Surgical Proj & J*VP jitter matching (proves exact [-0.5,+0.5] px shift, zero camera warp!) */
    double proj[16], v_prev[16], v_curr[16], vp_prev[16], vp_curr[16], inv_curr[16], c2p[16];
    fsr4_bridge_build_proj_revz(1.0f, 25000.0f, tanf(0.5f * 50.0f * 3.14159265f / 180.0f), 1274.0f / 900.0f, false, proj);
    assert(proj[8] == 0.0 && proj[9] == 0.0);
    make_yaw_view(0.15, 10.0, 2.0, -5.0, v_prev);
    fsr4_bridge_mat4_mul_d(proj, v_prev, vp_prev);

    const float jx_px = 0.375f, jy_px = -0.25f;
    const float jx_ndc = 2.0f * jx_px / 1274.0f, jy_ndc = 2.0f * jy_px / 900.0f;
    float proj_f[16], vp_f[16], patched[16];
    for (int i = 0; i < 16; i++) { proj_f[i] = (float)proj[i]; vp_f[i] = (float)vp_prev[i]; }
    int kind = 0; bool is_cm = false;
    double view_pt[4] = {2.0, 1.0, -15.0, 1.0};
    double wpt[4] = {12.0, 3.0, -20.0, 1.0};

    /* 3a. Standalone Proj (col-major) */
    assert(fsr4_bridge_match_and_jitter_mat4(proj_f, proj, vp_prev, jx_ndc, jy_ndc, true, patched, &kind, &is_cm));
    assert(kind == FSR4_JITTER_MATCH_PROJ && is_cm);
    double c0[4], c1[4];
    mul_mat4_vec4_d(proj, view_pt, c0);
    mul_mat4f_vec4_d(patched, true, view_pt, c1);
    assert(fabs((c1[0]/c1[3] - c0[0]/c0[3]) - jx_ndc) < 1e-5);
    assert(fabs((c1[1]/c1[3] - c0[1]/c0[3]) - (-jy_ndc)) < 1e-5);

    /* 3b. Pre-multiplied VP (col-major): J*VP yields exact (jx, -jy) NDC shift, zero camera warp */
    assert(fsr4_bridge_match_and_jitter_mat4(vp_f, proj, vp_prev, jx_ndc, jy_ndc, true, patched, &kind, &is_cm));
    assert(kind == FSR4_JITTER_MATCH_VP && is_cm);
    mul_mat4_vec4_d(vp_prev, wpt, c0);
    mul_mat4f_vec4_d(patched, true, wpt, c1);
    assert(fabs((c1[0]/c1[3] - c0[0]/c0[3]) - jx_ndc) < 1e-5);
    assert(fabs((c1[1]/c1[3] - c0[1]/c0[3]) - (-jy_ndc)) < 1e-5);

    /* 3c. Row-major VP must also match & yield identical shift */
    float vp_row[16];
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) vp_row[r*4+c] = (float)vp_prev[c*4+r];
    assert(fsr4_bridge_match_and_jitter_mat4(vp_row, proj, vp_prev, jx_ndc, jy_ndc, true, patched, &kind, &is_cm));
    assert(kind == FSR4_JITTER_MATCH_VP && !is_cm);
    mul_mat4f_vec4_d(patched, false, wpt, c1);
    assert(fabs((c1[0]/c1[3] - c0[0]/c0[3]) - jx_ndc) < 1e-5);
    assert(fabs((c1[1]/c1[3] - c0[1]/c0[3]) - (-jy_ndc)) < 1e-5);

    /* 3d. Random unrelated object matrix MUST be rejected (fail-safe: never warp camera!) */
    float bogus[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 12,34,56,1};
    assert(!fsr4_bridge_match_and_jitter_mat4(bogus, proj, vp_prev, jx_ndc, jy_ndc, true, patched, &kind, &is_cm));

    /* 4. Reprojection sanity (ndc_y_up = true matching negative-height viewport!) */
    make_yaw_view(0.0, 0.0, 0.0, 0.0, v_prev);
    make_yaw_view(0.0, 0.0, 0.0, 0.0, v_curr);
    fsr4_bridge_mat4_mul_d(proj, v_prev, vp_prev);
    fsr4_bridge_mat4_mul_d(proj, v_curr, vp_curr);
    assert(fsr4_bridge_mat4_inv_d(vp_curr, inv_curr));
    fsr4_bridge_mat4_mul_d(vp_prev, inv_curr, c2p);
    float mvx, mvy;
    fsr4_bridge_reproject_uv_y(c2p, 0.5f, 0.5f, 0.05f, 1274, 900, true, &mvx, &mvy);
    assert(fabsf(mvx) < 1e-4f && fabsf(mvy) < 1e-4f);

    /* Yaw RIGHT -> world moves LEFT -> prev_uv.x > curr_uv.x -> +X positive */
    make_yaw_view(0.02, 0.0, 0.0, 0.0, v_curr);
    fsr4_bridge_mat4_mul_d(proj, v_curr, vp_curr);
    assert(fsr4_bridge_mat4_inv_d(vp_curr, inv_curr));
    fsr4_bridge_mat4_mul_d(vp_prev, inv_curr, c2p);
    float mvx_r, mvy_r;
    fsr4_bridge_reproject_uv_y(c2p, 0.5f, 0.5f, 0.05f, 1274, 900, true, &mvx_r, &mvy_r);
    assert(mvx_r > 5.0f && fabsf(mvy_r) < 0.25f);

    /* Pitch UP -> world moves DOWN (larger uv.y in top-down) -> prev_uv.y < curr_uv.y -> -Y negative */
    make_pitch_view(0.02, v_curr);
    fsr4_bridge_mat4_mul_d(proj, v_curr, vp_curr);
    assert(fsr4_bridge_mat4_inv_d(vp_curr, inv_curr));
    fsr4_bridge_mat4_mul_d(vp_prev, inv_curr, c2p);
    float mvx_u, mvy_u;
    fsr4_bridge_reproject_uv_y(c2p, 0.5f, 0.5f, 0.05f, 1274, 900, true, &mvx_u, &mvy_u);
    assert(fabsf(mvx_u) < 0.25f && mvy_u < -5.0f);

    /* Pitch DOWN -> world moves UP (smaller uv.y) -> prev_uv.y > curr_uv.y -> +Y positive */
    make_pitch_view(-0.02, v_curr);
    fsr4_bridge_mat4_mul_d(proj, v_curr, vp_curr);
    assert(fsr4_bridge_mat4_inv_d(vp_curr, inv_curr));
    fsr4_bridge_mat4_mul_d(vp_prev, inv_curr, c2p);
    float mvx_d, mvy_d;
    fsr4_bridge_reproject_uv_y(c2p, 0.5f, 0.5f, 0.05f, 1274, 900, true, &mvx_d, &mvy_d);
    assert(fabsf(mvx_d) < 0.25f && mvy_d > 5.0f && fabsf(mvy_d + mvy_u) < 0.2f);

    /* 5. Camera-cut / reset thresholds (> 8m teleport, > 25 deg snap, menu resume, aspect jump) */
    make_yaw_view(0.0, 0.0, 0.0, 0.0, v_curr);
    assert(!fsr4_bridge_detect_cut(v_prev, v_curr, 1274, 900, 1274, 900, true, false));
    assert(fsr4_bridge_detect_cut(v_prev, v_curr, 1274, 900, 1274, 900, false, false));
    assert(fsr4_bridge_detect_cut(v_prev, v_curr, 1274, 900, 1274, 900, true, true));
    make_yaw_view(0.0, 10.0, 0.0, 0.0, v_curr);
    assert(strcmp(fsr4_bridge_detect_cut_reason(v_prev, v_curr, 1274, 900, 1274, 900, true, false), "teleport") == 0);
    make_yaw_view(0.6, 0.0, 0.0, 0.0, v_curr);
    assert(strcmp(fsr4_bridge_detect_cut_reason(v_prev, v_curr, 1274, 900, 1274, 900, true, false), "rot_snap") == 0);
    make_yaw_view(0.0, 0.0, 0.0, 0.0, v_curr);
    assert(strcmp(fsr4_bridge_detect_cut_reason(v_prev, v_curr, 1274, 900, 900, 900, true, false), "aspect") == 0);

    /* 6. Auto mipLodBias calculation for 0.75x, 1.0x, 1.5x, 2.0x */
    assert(fabsf(fsr4_bridge_mip_lod_bias_value(FSR4_MIP_BIAS_OFF, 0.75f) - 0.0f) < 1e-6f);
    assert(fabsf(fsr4_bridge_mip_lod_bias_value(FSR4_MIP_BIAS_AUTO, 0.75f) - log2f(0.75f / 2.0f)) < 1e-5f);
    assert(fabsf(fsr4_bridge_mip_lod_bias_value(FSR4_MIP_BIAS_AUTO, 1.00f) - (-1.0f)) < 1e-5f);
    assert(fabsf(fsr4_bridge_mip_lod_bias_value(FSR4_MIP_BIAS_AUTO, 1.50f) - log2f(1.50f / 2.0f)) < 1e-5f);
    assert(fabsf(fsr4_bridge_mip_lod_bias_value(FSR4_MIP_BIAS_AUTO, 2.00f) - 0.0f) < 1e-5f);
    assert(fabsf(fsr4_bridge_mip_lod_bias_value(FSR4_MIP_BIAS_AUTO, 0.25f) - (-1.5f)) < 1e-5f);

    /* 7. revZ=0 standard-Z [0..1] projection, unprojection, and yaw/pitch MV polarity */
    double proj_std[16], vp_sp[16], vp_sc[16], inv_sc[16], c2p_s[16];
    fsr4_bridge_build_proj(0.10f, 25000.0f, 0.5204f, 1.4151f, false, false, proj_std);
    double near_pt[4] = {0.0, 0.0, -(double)0.10f, 1.0}, far_pt[4] = {0.0, 0.0, -(double)25000.0f, 1.0}, pclip[4];
    mul_mat4_vec4_d(proj_std, near_pt, pclip);
    assert(fabs(pclip[2] / pclip[3] - 0.0) < 1e-9);   /* near -> 0.0 */
    mul_mat4_vec4_d(proj_std, far_pt, pclip);
    assert(fabs(pclip[2] / pclip[3] - 1.0) < 1e-9);   /* far -> 1.0 */
    make_yaw_view(0.0, 0.0, 0.0, 0.0, v_prev);
    make_yaw_view(0.0, 0.0, 0.0, 0.0, v_curr);
    fsr4_bridge_mat4_mul_d(proj_std, v_prev, vp_sp);
    fsr4_bridge_mat4_mul_d(proj_std, v_curr, vp_sc);
    assert(fsr4_bridge_mat4_inv_d(vp_sc, inv_sc));
    fsr4_bridge_mat4_mul_d(vp_sp, inv_sc, c2p_s);
    fsr4_bridge_reproject_uv_y(c2p_s, 0.5f, 0.5f, 0.99f, 1274, 900, true, &mvx, &mvy);
    assert(fabsf(mvx) < 1e-4f && fabsf(mvy) < 1e-4f);
    make_yaw_view(0.02, 0.0, 0.0, 0.0, v_curr);
    fsr4_bridge_mat4_mul_d(proj_std, v_curr, vp_sc);
    assert(fsr4_bridge_mat4_inv_d(vp_sc, inv_sc));
    fsr4_bridge_mat4_mul_d(vp_sp, inv_sc, c2p_s);
    fsr4_bridge_reproject_uv_y(c2p_s, 0.5f, 0.5f, 0.99f, 1274, 900, true, &mvx_r, &mvy_r);
    assert(mvx_r > 5.0f && fabsf(mvy_r) < 0.25f);
    make_pitch_view(0.02, v_curr);
    fsr4_bridge_mat4_mul_d(proj_std, v_curr, vp_sc);
    assert(fsr4_bridge_mat4_inv_d(vp_sc, inv_sc));
    fsr4_bridge_mat4_mul_d(vp_sp, inv_sc, c2p_s);
    fsr4_bridge_reproject_uv_y(c2p_s, 0.5f, 0.5f, 0.99f, 1274, 900, true, &mvx_u, &mvy_u);
    assert(fabsf(mvx_u) < 0.25f && mvy_u < -5.0f);

    /* 8. Dynamic open-field near-plane policy (allows 0.10 <-> 0.85/0.98; rejects secondary/extreme) */
    assert(fsr4_bridge_accept_proj(false, 0, 0, 0, 0, false, 0, 0, 0, 0, 0.10f, 25000.0f, 0.5204f, 1.4151f));
    assert(fsr4_bridge_accept_proj(true, 0.10f, 25000.0f, 0.5204f, 1.4151f, true, 0.10f, 25000.0f, 0.5204f, 1.4151f, 0.85f, 25000.0f, 0.5204f, 1.4151f));
    assert(fsr4_bridge_accept_proj(true, 0.10f, 25000.0f, 0.5204f, 1.4151f, true, 0.10f, 25000.0f, 0.5204f, 1.4151f, 0.98f, 25000.0f, 0.5204f, 1.4151f));
    assert(fsr4_bridge_accept_proj(true, 0.98f, 25000.0f, 0.5204f, 1.4151f, false, 0, 0, 0, 0, 0.10f, 25000.0f, 0.5204f, 1.4151f));
    /* Reject extreme secondary near planes (> 4.0m intra-frame, or > 1.5m && > 3x locked) and small-far passes */
    assert(!fsr4_bridge_accept_proj(true, 0.85f, 25000.0f, 0.5204f, 1.4151f, true, 0.85f, 25000.0f, 0.5204f, 1.4151f, 6.0f, 25000.0f, 0.5204f, 1.4151f));
    assert(!fsr4_bridge_accept_proj(true, 0.85f, 25000.0f, 0.5204f, 1.4151f, false, 0, 0, 0, 0, 0.85f, 2000.0f, 0.5204f, 1.4151f));

    /* 9. Exact 1.00x UV override scale across SGSR 2 (1.5x/2.0x/Match Window) & FSR 4 (1920x1080) */
    float os_x, os_y;
    fsr4_bridge_compute_override_scale(1912, 1350, 1274, 900, &os_x, &os_y);
    assert(fabsf(os_x * 1274.0f - 1912.0f) < 1e-3f && fabsf(os_y * 900.0f - 1350.0f) < 1e-3f);
    fsr4_bridge_compute_override_scale(2548, 1800, 1274, 900, &os_x, &os_y);
    assert(fabsf(os_x * 1274.0f - 2548.0f) < 1e-3f && fabsf(os_y * 900.0f - 1800.0f) < 1e-3f);
    fsr4_bridge_compute_override_scale(3000, 2120, 1274, 900, &os_x, &os_y);
    assert(fabsf(os_x * 1274.0f - 3000.0f) < 1e-3f && fabsf(os_y * 900.0f - 2120.0f) < 1e-3f);
    fsr4_bridge_compute_override_scale(1920, 1080, 1274, 900, &os_x, &os_y);
    assert(fabsf(os_x * 1274.0f - 1920.0f) < 1e-3f && fabsf(os_y * 900.0f - 1080.0f) < 1e-3f);

    /* 10. GPU Z-row extraction (GL [-1,1] & VK [0,1] & revZ=1) + Sky vs Near/Mid/Far MV sign consistency */
    {
        /* 10a. Extract exact (near, far) from GL [-1,1] VP at Hyrule Field coords (2000, 200, 2000) */
        const float gn = 0.85f, gf = 25000.0f, ty = 0.5858f, asp = 1274.0f / 900.0f;
        double p_gl[16] = {0};
        p_gl[0] = (1.0 / ty) / asp;
        p_gl[5] = 1.0 / ty;
        p_gl[10] = -(double)(gf + gn) / (double)(gf - gn);
        p_gl[11] = -1.0;
        p_gl[14] = -(2.0 * (double)gf * (double)gn) / (double)(gf - gn);
        double v_hy[16], vp_gl[16];
        make_yaw_view(0.25, -2000.0, -200.0, -2000.0, v_hy);
        fsr4_bridge_mat4_mul_d(p_gl, v_hy, vp_gl);
        float vp_gl_f[16], vp_gl_row[16], en = 0, ef = 0;
        for (int i = 0; i < 16; i++) vp_gl_f[i] = (float)vp_gl[i];
        for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) vp_gl_row[r*4+c] = (float)vp_gl[c*4+r];
        assert(fsr4_bridge_extract_gpu_proj_zf(vp_gl_f, FSR4_JITTER_MATCH_VP, true, v_hy, true, false, &en, &ef));
        assert(fabsf(en - gn) < 0.01f && fabsf(ef - gf) < 250.0f);
        assert(fsr4_bridge_extract_gpu_proj_zf(vp_gl_row, FSR4_JITTER_MATCH_VP, false, v_hy, true, false, &en, &ef));
        assert(fabsf(en - gn) < 0.01f && fabsf(ef - gf) < 250.0f);

        /* 10b. Extract exact (near, far) from VK [0,1] stdZ and revZ=1 standalone Proj */
        double p_vk[16], p_rv[16];
        fsr4_bridge_build_proj(gn, gf, ty, asp, false, false, p_vk);
        fsr4_bridge_build_proj(gn, gf, ty, asp, false, true, p_rv);
        float p_vk_f[16], p_rv_f[16];
        for (int i = 0; i < 16; i++) { p_vk_f[i] = (float)p_vk[i]; p_rv_f[i] = (float)p_rv[i]; }
        assert(fsr4_bridge_extract_gpu_proj_zf(p_vk_f, FSR4_JITTER_MATCH_PROJ, true, NULL, false, false, &en, &ef));
        assert(fabsf(en - gn) < 0.005f && fabsf(ef - gf) < 100.0f);
        assert(fsr4_bridge_extract_gpu_proj_zf(p_rv_f, FSR4_JITTER_MATCH_PROJ, true, NULL, false, true, &en, &ef));
        assert(fabsf(en - gn) < 0.005f && fabsf(ef - gf) < 100.0f);

        /* 10c. Pure yaw-right and pitch-up at (2000,200,2000): 5m, 50m, 5000m, AND sky MUST ALL share exact same MV sign! */
        const double dists[3] = {5.0, 50.0, 5000.0};
        const double wpos[3] = {2000.0, 200.0, 2000.0};
        for (int rev = 0; rev <= 1; rev++) {
            double p_cur[16], vp_p[16], vp_c[16], c2p_rel[16];
            fsr4_bridge_build_proj(gn, gf, ty, asp, false, rev != 0, p_cur);
            float sky_z = rev ? 1e-5f : (1.0f - 1e-5f);

            /* Helper: compute rigid view translation t = -R * wpos so the camera rotates in place at (2000,200,2000) */
            double tp[3], tc[3];
            /* Yaw RIGHT (+0.02 rad): all depths + sky must be +X (positive) */
            make_yaw_view(0.0, 0.0, 0.0, 0.0, vp_p);
            for (int r = 0; r < 3; r++) tp[r] = -(vp_p[r]*wpos[0] + vp_p[4+r]*wpos[1] + vp_p[8+r]*wpos[2]);
            vp_p[12] = tp[0]; vp_p[13] = tp[1]; vp_p[14] = tp[2];
            make_yaw_view(0.02, 0.0, 0.0, 0.0, vp_c);
            for (int r = 0; r < 3; r++) tc[r] = -(vp_c[r]*wpos[0] + vp_c[4+r]*wpos[1] + vp_c[8+r]*wpos[2]);
            vp_c[12] = tc[0]; vp_c[13] = tc[1]; vp_c[14] = tc[2];
            assert(fsr4_bridge_compose_curr_to_prev(vp_p, p_cur, vp_c, p_cur, c2p_rel));
            float sx_sky, sy_sky;
            fsr4_bridge_reproject_uv_y(c2p_rel, 0.5f, 0.5f, sky_z, 1274, 900, true, &sx_sky, &sy_sky);
            assert(sx_sky > 5.0f && fabsf(sy_sky) < 0.25f);
            for (int di = 0; di < 3; di++) {
                double pt[4] = {0.0, 0.0, -dists[di], 1.0}, cl[4];
                mul_mat4_vec4_d(p_cur, pt, cl);
                float dz = (float)(cl[2] / cl[3]);
                float mx, my;
                fsr4_bridge_reproject_uv_y(c2p_rel, 0.5f, 0.5f, dz, 1274, 900, true, &mx, &my);
                assert(mx > 5.0f && mx * sx_sky > 0.0f && fabsf(mx - sx_sky) < 0.1f && fabsf(my) < 0.25f);
            }

            /* Pitch UP (+0.02 rad): all depths + sky must be -Y (negative) */
            make_pitch_view(0.02, vp_c);
            for (int r = 0; r < 3; r++) tc[r] = -(vp_c[r]*wpos[0] + vp_c[4+r]*wpos[1] + vp_c[8+r]*wpos[2]);
            vp_c[12] = tc[0]; vp_c[13] = tc[1]; vp_c[14] = tc[2];
            assert(fsr4_bridge_compose_curr_to_prev(vp_p, p_cur, vp_c, p_cur, c2p_rel));
            fsr4_bridge_reproject_uv_y(c2p_rel, 0.5f, 0.5f, sky_z, 1274, 900, true, &sx_sky, &sy_sky);
            assert(sy_sky < -5.0f && fabsf(sx_sky) < 0.25f);
            for (int di = 0; di < 3; di++) {
                double pt[4] = {0.0, 0.0, -dists[di], 1.0}, cl[4];
                mul_mat4_vec4_d(p_cur, pt, cl);
                float dz = (float)(cl[2] / cl[3]);
                float mx, my;
                fsr4_bridge_reproject_uv_y(c2p_rel, 0.5f, 0.5f, dz, 1274, 900, true, &mx, &my);
                assert(my < -5.0f && my * sy_sky > 0.0f && fabsf(my - sy_sky) < 0.1f && fabsf(mx) < 0.25f);
            }
        }

        /* 10d. Orbit camera (Link at 6m): matching n_cpu==n_gpu==0.85 keeps field(15m)/hill(50m)/sky ALL same sign! */
        {
            double p_bad[16], p_good[16], vp_o0[16], vp_o1[16], c2p_bad[16], c2p_good[16];
            fsr4_bridge_build_proj(0.10f, gf, ty, asp, false, false, p_bad);
            fsr4_bridge_build_proj(0.85f, gf, ty, asp, false, false, p_good);
            /* Camera orbits +0.035 rad around origin at distance 6.0m (right-handed) */
            double a = 0.035, d = 6.0;
            make_yaw_view(0.0, 0.0, 0.0, -d, vp_o0);
            make_yaw_view(a,   0.0, 0.0, -d, vp_o1);
            assert(fsr4_bridge_compose_curr_to_prev(vp_o0, p_bad,  vp_o1, p_bad,  c2p_bad));
            assert(fsr4_bridge_compose_curr_to_prev(vp_o0, p_good, vp_o1, p_good, c2p_good));
            double field_pt[4] = {0.0, 0.0, -15.0, 1.0}, cl[4];
            mul_mat4_vec4_d(p_good, field_pt, cl);
            float z_field = (float)(cl[2] / cl[3]);
            float mx_sky, my_sky, mx_bad, my_bad, mx_good, my_good;
            fsr4_bridge_reproject_uv_y(c2p_good, 0.5f, 0.5f, 1.0f - 1e-5f, 1274, 900, true, &mx_sky, &my_sky);
            fsr4_bridge_reproject_uv_y(c2p_bad,  0.5f, 0.5f, z_field, 1274, 900, true, &mx_bad, &my_bad);
            fsr4_bridge_reproject_uv_y(c2p_good, 0.5f, 0.5f, z_field, 1274, 900, true, &mx_good, &my_good);
            assert(mx_bad * mx_sky < 0.0f);   /* confirms old n=0.10 vs 0.85 bug flipped field opposite to sky! */
            assert(mx_good * mx_sky > 0.0f);  /* confirms matched GPU Z-row aligns field and sky! */
        }
    }

    /* 11. 3x3 color-box disocclusion reactive mask (dynamic Link eyes/face vs static jittered edge) */
    {
        /* 11a. Static jittered edge (colors blend between dark hair and bright skin inside 3x3 box): reactive == 0 */
        const float edge_3x3[9][3] = {
            {0.20f, 0.15f, 0.10f}, {0.20f, 0.15f, 0.10f}, {0.85f, 0.70f, 0.55f},
            {0.20f, 0.15f, 0.10f}, {0.50f, 0.40f, 0.30f}, {0.85f, 0.70f, 0.55f},
            {0.20f, 0.15f, 0.10f}, {0.50f, 0.40f, 0.30f}, {0.85f, 0.70f, 0.55f},
        };
        const float prev_jittered[3] = {0.52f, 0.42f, 0.32f};
        assert(fsr4_bridge_color_box_reactive(edge_3x3, prev_jittered) < 1e-4f);

        /* 11b. Moving Link dark eye onto bright cheek (curr = dark eye, prev = bright skin): reactive >= 0.85 */
        const float eye_3x3[9][3] = {
            {0.08f, 0.06f, 0.05f}, {0.09f, 0.07f, 0.06f}, {0.08f, 0.06f, 0.05f},
            {0.07f, 0.05f, 0.04f}, {0.06f, 0.05f, 0.04f}, {0.08f, 0.06f, 0.05f},
            {0.10f, 0.08f, 0.07f}, {0.09f, 0.07f, 0.06f}, {0.10f, 0.08f, 0.07f},
        };
        const float prev_cheek[3] = {0.88f, 0.70f, 0.54f};
        assert(fsr4_bridge_color_box_reactive(eye_3x3, prev_cheek) >= 0.85f);

        /* 11c. Vacated pixel where dark eye used to be (curr = bright cheek, prev = dark eye): reactive >= 0.85 */
        const float cheek_3x3[9][3] = {
            {0.86f, 0.68f, 0.52f}, {0.88f, 0.70f, 0.54f}, {0.87f, 0.69f, 0.53f},
            {0.88f, 0.70f, 0.54f}, {0.89f, 0.71f, 0.55f}, {0.87f, 0.69f, 0.53f},
            {0.86f, 0.68f, 0.52f}, {0.88f, 0.70f, 0.54f}, {0.87f, 0.69f, 0.53f},
        };
        const float prev_eye[3] = {0.06f, 0.05f, 0.04f};
        assert(fsr4_bridge_color_box_reactive(cheek_3x3, prev_eye) >= 0.85f);
    }

    /* 12. Smooth FOV shift (tanY 0.52 -> 0.59 with small pos delta) MUST NOT trigger cut or suppress jitter */
    {
        double vp0[16], vp1[16];
        make_yaw_view(0.0, 0.0, 0.0, -5.0, vp0);
        make_yaw_view(0.02, 0.05, 0.0, -5.05, vp1);
        /* Not a cut even when FOV shifts smoothly; jitter stays ON */
        assert(strcmp(fsr4_bridge_detect_cut_reason(vp0, vp1, 1274, 900, 1274, 900, true, false), "none") == 0);
        assert(fsr4_bridge_should_jitter(true, true, false, 1) == true);
        assert(fsr4_bridge_should_jitter(true, true, false, 10) == true);
        /* True hard cut resets for 1 single frame, then jitter resumes on frame +1 */
        assert(fsr4_bridge_should_jitter(true, true, true, 0) == false);
        assert(fsr4_bridge_should_jitter(true, true, false, 0) == false);
        assert(fsr4_bridge_should_jitter(true, true, false, 1) == true);
        /* Menus/title disable jitter */
        assert(fsr4_bridge_should_jitter(true, false, false, 10) == false);
        assert(fsr4_bridge_should_jitter(false, true, false, 10) == false);
    }

    /* 13. FSR 4 CAS 5-tap sharpening math (flat region unchanged, edge sharpens strictly within [min5, max5]) */
    {
        assert(fabsf(fsr4_bridge_sharpness_value(FSR4_SHARP_OFF) - 0.00f) < 1e-6f);
        assert(fabsf(fsr4_bridge_sharpness_value(FSR4_SHARP_LOW) - 0.35f) < 1e-6f);
        assert(fabsf(fsr4_bridge_sharpness_value(FSR4_SHARP_MEDIUM) - 0.65f) < 1e-6f);
        assert(fabsf(fsr4_bridge_sharpness_value(FSR4_SHARP_HIGH) - 0.90f) < 1e-6f);

        /* 13a. Flat region stays strictly identical at all sharpness levels */
        const float flat[3] = {0.42f, 0.58f, 0.31f};
        float out[3];
        for (int m = 0; m < FSR4_SHARP_COUNT; m++) {
            float sh = fsr4_bridge_sharpness_value(m);
            fsr4_cas_sharpen_5tap(flat, flat, flat, flat, flat, sh, out);
            for (int ch = 0; ch < 3; ch++) {
                assert(fabsf(out[ch] - flat[ch]) < 1e-5f);
            }
        }

        /* 13b. High-contrast edge sharpens strictly without exceeding [min5, max5] (zero halo ringing) */
        const float c_edge[3] = {0.55f, 0.55f, 0.55f};
        const float n_edge[3] = {0.30f, 0.30f, 0.30f};
        const float s_edge[3] = {0.70f, 0.70f, 0.70f};
        const float e_edge[3] = {0.55f, 0.55f, 0.55f};
        const float w_edge[3] = {0.30f, 0.30f, 0.30f};
        /* Off leaves center unchanged */
        fsr4_cas_sharpen_5tap(c_edge, n_edge, s_edge, e_edge, w_edge, 0.0f, out);
        assert(fabsf(out[0] - 0.55f) < 1e-6f);
        /* Low < Medium < High sharpening magnitude, all clamped inside [0.30, 0.70] */
        float o_lo[3], o_md[3], o_hi[3];
        fsr4_cas_sharpen_5tap(c_edge, n_edge, s_edge, e_edge, w_edge, 0.35f, o_lo);
        fsr4_cas_sharpen_5tap(c_edge, n_edge, s_edge, e_edge, w_edge, 0.65f, o_md);
        fsr4_cas_sharpen_5tap(c_edge, n_edge, s_edge, e_edge, w_edge, 0.90f, o_hi);
        for (int ch = 0; ch < 3; ch++) {
            assert(o_lo[ch] > 0.55f && o_lo[ch] <= 0.70f);
            assert(o_md[ch] > o_lo[ch] && o_md[ch] <= 0.70f);
            assert(o_hi[ch] >= o_md[ch] && o_hi[ch] <= 0.70f);
        }

        /* 13c. Steep binary step (Link hood/eye silhouette) never rings past [0.10, 0.95] */
        const float c_hi[3] = {0.95f, 0.95f, 0.95f};
        const float dark[3] = {0.10f, 0.10f, 0.10f};
        fsr4_cas_sharpen_5tap(c_hi, dark, c_hi, c_hi, dark, 0.90f, out);
        assert(out[0] >= 0.10f && out[0] <= 0.95f);
        const float c_lo[3] = {0.10f, 0.10f, 0.10f};
        fsr4_cas_sharpen_5tap(c_lo, c_hi, dark, dark, c_hi, 0.90f, out);
        assert(out[0] >= 0.10f && out[0] <= 0.95f);
    }

    /* 14. NPU Thermal Governor hysteresis (84C step-down -> Eco/SVS, 80C hold, 78C recover -> Balanced) */
    {
        Fsr4ThermalGovState st;
        memset(&st, 0, sizeof st);
        assert(strcmp(fsr4_npu_thermal_step(&st, FSR4_NPU_PWR_AUTO, 75), "balanced") == 0);
        assert(!st.throttled);
        assert(strcmp(fsr4_npu_thermal_step(&st, FSR4_NPU_PWR_AUTO, 83), "balanced") == 0);
        assert(!st.throttled);
        /* >= 84C (85C) steps down to eco */
        assert(strcmp(fsr4_npu_thermal_step(&st, FSR4_NPU_PWR_AUTO, 85), "eco") == 0);
        assert(st.throttled);
        /* 80C holds throttled eco (hysteresis prevents oscillation) */
        assert(strcmp(fsr4_npu_thermal_step(&st, FSR4_NPU_PWR_AUTO, 80), "eco") == 0);
        assert(st.throttled);
        assert(strcmp(fsr4_npu_thermal_step(&st, FSR4_NPU_PWR_AUTO, 79), "eco") == 0);
        assert(st.throttled);
        /* <= 78C (77C) recovers to balanced */
        assert(strcmp(fsr4_npu_thermal_step(&st, FSR4_NPU_PWR_AUTO, 77), "balanced") == 0);
        assert(!st.throttled);
        /* 80C holds balanced */
        assert(strcmp(fsr4_npu_thermal_step(&st, FSR4_NPU_PWR_AUTO, 80), "balanced") == 0);
        assert(!st.throttled);
        /* Explicit manual modes override thermal state */
        assert(strcmp(fsr4_npu_thermal_step(&st, FSR4_NPU_PWR_ECO, 50), "eco") == 0);
        assert(strcmp(fsr4_npu_thermal_step(&st, FSR4_NPU_PWR_BAL, 90), "balanced") == 0);
        assert(strcmp(fsr4_npu_thermal_step(&st, FSR4_NPU_PWR_PERF, 90), "performance") == 0);
    }

    /* 15. 7:5 Output Grid sizing, alignment, AHB tensor buffer math & override scale */
    {
        uint32_t gw = 0, gh = 0;
        fsr4_npu_grid_dims(FSR4_GRID_75_FAST, &gw, &gh);
        assert(gw == 1600u && gh == 1120u);
        assert((gw % 64u) == 0u && (gh % 32u) == 0u);
        assert(fsr4_npu_grid_aligned(gw, gh));

        fsr4_npu_grid_dims(FSR4_GRID_75_SHARP, &gw, &gh);
        assert(gw == 1984u && gh == 1408u);
        assert((gw % 64u) == 0u && (gh % 64u) == 0u);
        assert(fsr4_npu_grid_aligned(gw, gh));

        fsr4_npu_grid_dims(FSR4_GRID_169_CLASSIC, &gw, &gh);
        assert(gw == 1920u && gh == 1080u);
        assert((gw % 64u) == 0u && (gh % 8u) == 0u);
        assert(fsr4_npu_grid_aligned(gw, gh));

        assert(!fsr4_npu_grid_aligned(1274u, 900u));
        assert(!fsr4_npu_grid_aligned(1602u, 1120u));

        uint32_t in_b = 0, out_off = 0, stride = 0, total = 0;
        fsr4_npu_ahb_layout(1920u, 1080u, &in_b, &out_off, &stride, &total);
        assert(in_b == 8342464u && out_off == 16687104u && stride == 25030656u && total == 50061312u);

        fsr4_npu_ahb_layout(1600u, 1120u, &in_b, &out_off, &stride, &total);
        assert(in_b == 802u * 562u * 16u);
        assert((out_off % 4096u) == 0u && out_off >= 2u * in_b);
        assert((stride % 4096u) == 0u && stride >= out_off + in_b);
        assert(total == 2u * stride);

        fsr4_npu_ahb_layout(1984u, 1408u, &in_b, &out_off, &stride, &total);
        assert(in_b == 994u * 706u * 16u);
        assert((out_off % 4096u) == 0u && out_off >= 2u * in_b);
        assert((stride % 4096u) == 0u && stride >= out_off + in_b);
        assert(total == 2u * stride);

        fsr4_bridge_compute_override_scale(1600u, 1120u, 1274u, 900u, &os_x, &os_y);
        assert(fabsf(os_x * 1274.0f - 1600.0f) < 1e-3f && fabsf(os_y * 900.0f - 1120.0f) < 1e-3f);
        fsr4_bridge_compute_override_scale(1984u, 1408u, 1274u, 900u, &os_x, &os_y);
        assert(fabsf(os_x * 1274.0f - 1984.0f) < 1e-3f && fabsf(os_y * 900.0f - 1408.0f) < 1e-3f);
    }

    printf("PASS: fsr4_bridge Phase 3.4 host unit tests (depth priority, Halton32, J*VP/Proj jitter, GPU Z-row, revZ=0/1 sky-vs-terrain MV sign, orbit fix, 3x3 color-box reactive, 1.00x scale, cuts, smooth FOV jitter keep-alive, mipLodBias, CAS 5-tap, NPU thermal guard, 7:5 grid sizing)\n");
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix='fsr4-bridge-test-') as directory:
        binary = Path(directory) / 'test'
        subprocess.run(
            compiler + ['-std=c11', '-D_POSIX_C_SOURCE=200809L', '-D_DEFAULT_SOURCE', '-Wall', '-Wextra', '-Werror', '-x', 'c', '-', '-lm', '-o', str(binary)],
            input=test_src.encode('utf-8'),
            check=True,
        )
        subprocess.run([str(binary)], check=True)

def run_winfg_tests(compiler):
    wfg_hdr = (ROOT / 'custom/src/vulkan/winfg/winfg.h').read_text(encoding='utf-8')
    wfg_hdr = re.sub(r'^#pragma once\s*$', '', wfg_hdr, flags=re.M)
    wfg_hdr = re.sub(r'^#include\s+[<"].+[>"]\s*$', '', wfg_hdr, flags=re.M)
    test_src = r'''
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
''' + wfg_hdr + r'''
int main(void) {
    /* 1. Depth linearization (both revZ=0 and revZ=1) */
    {
        float d_near_std = winfg_linearize_depth(0.0f, 0.1f, 1000.0f, false);
        float d_far_std  = winfg_linearize_depth(1.0f, 0.1f, 1000.0f, false);
        assert(fabsf(d_near_std - 0.1f) < 1e-3f);
        assert(fabsf(d_far_std - 1000.0f) < 1.0f);
        float d_near_rev = winfg_linearize_depth(1.0f, 0.1f, 1000.0f, true);
        float d_far_rev  = winfg_linearize_depth(0.0f, 0.1f, 1000.0f, true);
        assert(fabsf(d_near_rev - 0.1f) < 1e-3f);
        assert(fabsf(d_far_rev - 1000.0f) < 1.0f);
    }

    /* 2. Step A & B: Smooth-hill vs sharp Link cliff isolation & grass-leak-free foreground flow selection */
    {
        /* Smooth grassy hillside slope (3.0m .. 9.0m across 3x3, center 6.0m) -> MUST return fg_mask = 0! */
        assert(winfg_is_fg_cliff(6.0f, 5.2f, 6.8f) == false);
        assert(winfg_use_fg_flow(0.0f, winfg_is_fg_cliff(6.0f, 5.2f, 6.8f), 6.0f, 5.2f, 0.50f, 0.60f) == false);
        /* Gentle hill even with larger span: background side of cliff (center 8.5m > min 3.0m * 1.15) -> 0 */
        assert(winfg_is_fg_cliff(8.5f, 3.0f, 9.0f) == false);
        /* Sharp Link silhouette cliff (3.5m vs 40.0m grass behind him) -> MUST return fg_mask = 1! */
        assert(winfg_is_fg_cliff(3.5f, 3.5f, 40.0f) == true);
        assert(winfg_use_fg_flow(0.0f, true, 3.5f, 3.5f, 0.50f, 0.60f) == true);
        /* Distant cliff (> 6.5m mountain ridge vs sky) stays on exact analytical camera MV */
        assert(winfg_is_fg_cliff(7.5f, 7.5f, 120.0f) == false);
        assert(winfg_use_fg_flow(0.0f, false, 7.5f, 7.5f, 0.50f, 0.60f) == false);
        /* Grass pixel OUTSIDE Link's center capsule (even with reactive = 0.70!) -> MUST return fg_mask = 0! */
        assert(winfg_use_fg_flow(0.70f, false, 4.0f, 4.0f, 0.15f, 0.70f) == false);
        assert(winfg_use_fg_flow(0.70f, false, 4.0f, 4.0f, 0.85f, 0.70f) == false);
        /* Near reactive pixel INSIDE Link's center capsule (d < 6.5m, reactive >= 0.65) -> fg_mask = 1! */
        assert(winfg_use_fg_flow(0.70f, false, 4.0f, 4.0f, 0.50f, 0.60f) == true);
        /* Moderate grass/shadow reactive inside capsule (0.55 < 0.65) -> stays 0 */
        assert(winfg_use_fg_flow(0.55f, false, 4.0f, 4.0f, 0.50f, 0.60f) == false);
        /* Distant high-reactive (> 6.5m) inside capsule -> stays 0 */
        assert(winfg_use_fg_flow(0.90f, false, 15.0f, 15.0f, 0.50f, 0.60f) == false);
    }

    /* 3. Moving-dot warp interpolation algebra (both FAST_2X and HYBRID_LINK) */
    {
        /* Dot moves from prev_x = 100 (t=0) to curr_x = 120 (t=1); at alpha = 0.5, dot MUST be at x = 110! */
        float prev_x = 100.0f, curr_x = 120.0f, alpha = 0.5f;
        float f01 = curr_x - prev_x;  /* +20 (prev -> curr, of3_flow / FAST_2X / HYBRID_LINK uBwd) */
        float f10 = prev_x - curr_x;  /* -20 (curr -> prev, fsr4_mv_reconstruct / uFwd) */
        float p_mid = prev_x + alpha * (curr_x - prev_x); /* 110 */
        float sp_prev = 0.0f, sp_curr = 0.0f;
        winfg_warp_sample_positions(p_mid, f01, f10, alpha, &sp_prev, &sp_curr);
        assert(fabsf(p_mid - 110.0f) < 1e-4f);
        assert(fabsf(sp_prev - 100.0f) < 1e-4f);
        assert(fabsf(sp_curr - 120.0f) < 1e-4f);
    }

    /* 4. Step C: Two-layer anti-halo background rejection & tightened foreground snap gate */
    {
        /* Background grass (20m): clean bg at both endpoints -> 0 (normal blend) */
        assert(winfg_bg_anti_halo_select(20.0f, 19.5f, 20.2f) == 0);
        /* prev sample lands on Link (3m) -> 1 (reject prev, keep curr grass) */
        assert(winfg_bg_anti_halo_select(20.0f, 3.0f, 20.1f) == 1);
        /* curr sample lands on Link (3m) -> 2 (reject curr, keep prev grass) */
        assert(winfg_bg_anti_halo_select(20.0f, 19.8f, 3.0f) == 2);
        /* both endpoints occluded by foreground -> 3 (snap curr) */
        assert(winfg_bg_anti_halo_select(20.0f, 3.0f, 3.5f) == 3);
        /* Mild grass depth variation (18m vs 20m) is NOT rejected */
        assert(winfg_bg_anti_halo_select(20.0f, 18.0f, 19.0f) == 0);

        /* Balanced foreground Link snap gate: photoErr > 0.09 or contentDiff > 0.20 snaps to crisp curr_color */
        assert(winfg_fg_should_snap(0.11f, 0.05f) == true);
        assert(winfg_fg_should_snap(0.02f, 0.22f) == true);
        assert(winfg_fg_should_snap(0.07f, 0.16f) == false);
    }

    /* 5. Diff-mask HUD stamp (wfg_hud_stamp.frag) */
    {
        /* Unchanged background (diff = 0) keeps gen_col identically */
        float bg = winfg_hud_stamp_mix(0.75f, 0.40f, 0.40f, 0.0f);
        assert(fabsf(bg - 0.75f) < 1e-5f);
        /* Crisp HUD pixel (diff = 0.50 > 0.022) stamps final_col verbatim */
        float hud = winfg_hud_stamp_mix(0.10f, 0.40f, 0.90f, 0.0f);
        assert(fabsf(hud - 0.90f) < 1e-5f);
        /* Semi-transparent minimap border/pin (diff = 0.025 > 0.022) stamps final_col verbatim (m = 1.0)! */
        float pin = winfg_hud_stamp_mix(0.10f, 0.400f, 0.425f, 0.0f);
        assert(fabsf(pin - 0.425f) < 1e-5f);
        /* 2-texel dilated HUD edge (neighbor diff = 0.025) also stamps final_col verbatim */
        float edge = winfg_hud_stamp_mix(0.10f, 0.40f, 0.40f, 0.025f);
        assert(fabsf(edge - 0.40f) < 1e-5f);
    }

    /* 6. Non-drifting SurfaceFlinger FIFO 120 Hz midpoint pacing schedule */
    {
        const uint64_t vs120 = 8333333ull;
        uint64_t anchor = 1000000000ull;
        uint64_t last_real = 0;
        for (int i = 0; i < 60; i++) {
            uint64_t now = anchor + (uint64_t)i * 22222222ull + 1500000ull; /* steady 45 real FPS */
            uint64_t gen_ns = 0, real_ns = 0;
            winfg_compute_midpoint_schedule(now, last_real, 22222222ull, vs120, anchor, &gen_ns, &real_ns);
            /* Never back-to-back 0 */
            assert(gen_ns > 0 && real_ns > gen_ns);
            /* Strictly >= 4 ms and snapped to 120 Hz vblank (>= 8.333 ms) */
            assert((real_ns - gen_ns) >= 4000000ull);
            assert((real_ns - gen_ns) >= vs120);
            /* 45 real FPS (half_dt=11.1ms) rounds to nearest vsync (8.333ms), NEVER runaway 2*vs! */
            assert((real_ns - gen_ns) == vs120);
            /* NEVER drifts more than 3 vsyncs ahead of now even after 60 frames! */
            assert(real_ns <= now + 4ull * vs120);
            /* Aligned to anchor + k * vs120 */
            assert(((gen_ns - anchor) % vs120) == 0);
            assert(((real_ns - anchor) % vs120) == 0);
            last_real = real_ns;
        }
        /* Fast frame dt (e.g. 6 ms) still respects minimum 120 Hz vblank gap */
        uint64_t g2 = 0, r2 = 0;
        winfg_compute_midpoint_schedule(anchor + 500000000ull, 0, 6000000ull, vs120, anchor, &g2, &r2);
        assert(g2 > 0 && (r2 - g2) >= vs120);
    }

    /* 7. 1.5x (3:2) cadence, 60 Hz safety guard, dark-fade/warmup skip gate, sRGB format check & flow scale */
    {
        /* 2.0x generates on every real frame: 2 real -> 4 presented */
        int pres_2x = 0;
        for (uint64_t i = 0; i < 2; i++) pres_2x += 1 + (winfg_should_generate_cadence(WINFG_MULT_20X, i) ? 1 : 0);
        assert(pres_2x == 4);
        /* 1.5x generates on odd frames only: 2 real -> 3 presented */
        int pres_15x = 0;
        for (uint64_t i = 0; i < 2; i++) pres_15x += 1 + (winfg_should_generate_cadence(WINFG_MULT_15X, i) ? 1 : 0);
        assert(pres_15x == 3);
        assert(winfg_should_generate_cadence(WINFG_MULT_15X, 0) == false);
        assert(winfg_should_generate_cadence(WINFG_MULT_15X, 1) == true);
        assert(winfg_should_generate_cadence(WINFG_MULT_15X, 2) == false);
        assert(winfg_should_generate_cadence(WINFG_MULT_15X, 3) == true);

        /* 60 Hz guard: 2.0x on stuck 60 Hz (16.67 ms) at 25/40 FPS steps down to 1.5x; at 20 stays 2.0x; at 52 skips (-1) */
        assert(winfg_effective_mult(WINFG_MULT_20X, 16666667ull, 20.0) == WINFG_MULT_20X);
        assert(winfg_effective_mult(WINFG_MULT_20X, 16666667ull, 25.0) == WINFG_MULT_15X);
        assert(winfg_effective_mult(WINFG_MULT_20X, 16666667ull, 40.0) == WINFG_MULT_15X);
        assert(winfg_effective_mult(WINFG_MULT_20X, 16666667ull, 52.0) == -1);
        assert(winfg_effective_mult(WINFG_MULT_20X, 8333333ull, 45.0) == WINFG_MULT_20X);
        assert(winfg_effective_mult(WINFG_MULT_15X, 8333333ull, 45.0) == WINFG_MULT_15X);

        /* Dark fade (mean_luma < 0.04) resets & skips 3 warmup frames */
        uint32_t warm = 0, vhist = 10;
        assert(winfg_update_fade_cut_gate(0.02f, 0.35f, true, false, &warm, &vhist) == true);
        assert(warm == 3u && vhist == 0u);
        assert(winfg_update_fade_cut_gate(0.35f, 0.35f, true, false, &warm, &vhist) == true && warm == 2u);
        assert(winfg_update_fade_cut_gate(0.35f, 0.35f, true, false, &warm, &vhist) == true && warm == 1u);
        assert(winfg_update_fade_cut_gate(0.35f, 0.35f, true, false, &warm, &vhist) == true && warm == 0u);
        assert(winfg_update_fade_cut_gate(0.35f, 0.35f, true, false, &warm, &vhist) == false);

        /* Sudden luma cut (> 0.20 delta) resets & skips 3 warmup frames */
        assert(winfg_update_fade_cut_gate(0.75f, 0.40f, true, false, &warm, &vhist) == true);
        assert(warm == 3u && vhist == 0u);

        /* VkFormat 64 (A2B10G10R10_UNORM_PACK32) is NOT sRGB -> uses hardware vkCmdBlitImage conversion! */
        assert(winfg_is_srgb_vk_format(64u) == false);
        assert(winfg_is_srgb_vk_format(37u) == false);
        assert(winfg_is_srgb_vk_format(43u) == true);
        assert(winfg_is_srgb_vk_format(50u) == true);

        /* Flow scale dimensions on 3000x2120 (7:5) stay even & <= 1920x1080 */
        uint32_t fw = 0, fh = 0;
        winfg_compute_flow_dims(3000u, 2120u, WINFG_FLOW_100, &fw, &fh);
        assert(fw == 1528u && fh == 1080u);
        winfg_compute_flow_dims(3000u, 2120u, WINFG_FLOW_75, &fw, &fh);
        assert(fw == 1146u && fh == 810u);
        winfg_compute_flow_dims(3000u, 2120u, WINFG_FLOW_50, &fw, &fh);
        assert(fw == 764u && fh == 540u);

        /* Dual-FG mutual exclusion (Win-FG vs Upstream LSFG / S2NFG) + FSR 4 direct-present routing */
        assert(winfg_select_fg_backend(WINFG_MODE_OFF, false, 0) == FG_BACKEND_OFF);
        assert(winfg_select_fg_backend(WINFG_MODE_OFF, true, 0) == FG_BACKEND_LSFG);
        assert(winfg_select_fg_backend(WINFG_MODE_OFF, true, 1) == FG_BACKEND_S2NFG);
        assert(winfg_select_fg_backend(WINFG_MODE_FAST_2X, false, 0) == FG_BACKEND_WINFG);
        assert(winfg_select_fg_backend(WINFG_MODE_FAST_2X, true, 0) == FG_BACKEND_WINFG);
        assert(winfg_select_fg_backend(WINFG_MODE_HYBRID_LINK, true, 1) == FG_BACKEND_WINFG);
        assert(fsr4_routes_direct_present(true, FG_BACKEND_OFF, true) == true);
        assert(fsr4_routes_direct_present(true, FG_BACKEND_LSFG, true) == true);
        assert(fsr4_routes_direct_present(true, FG_BACKEND_S2NFG, true) == true);
        assert(fsr4_routes_direct_present(true, FG_BACKEND_WINFG, true) == false);
        assert(fsr4_routes_direct_present(false, FG_BACKEND_LSFG, true) == false);
        assert(fsr4_routes_direct_present(true, FG_BACKEND_LSFG, false) == false);

        /* NPU upscaler mutual exclusion (FSR 4.1.2 Lite NPU vs Upstream S2NSR on Hexagon HTP) */
        assert(winfg_select_npu_upscaler(false, 3 /* SGSR1 */) == NPU_UP_NONE);
        assert(winfg_select_npu_upscaler(false, 6 /* S2NSR */) == NPU_UP_S2NSR);
        assert(winfg_select_npu_upscaler(true, 3 /* SGSR1 */) == NPU_UP_FSR4);
        assert(winfg_select_npu_upscaler(true, 6 /* S2NSR */) == NPU_UP_FSR4);
    }

    printf("PASS: winfg Phase 3.3 + v0.9.0 dual-FG (LSFG/S2NFG/Win-FG) & NPU upscaler (FSR4/S2NSR) mutual exclusion tests\n");
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix='winfg-test-') as directory:
        binary = Path(directory) / 'test_winfg'
        subprocess.run(
            compiler + ['-std=c11', '-D_POSIX_C_SOURCE=200809L', '-D_DEFAULT_SOURCE', '-Wall', '-Wextra', '-Werror', '-x', 'c', '-', '-lm', '-o', str(binary)],
            input=test_src.encode('utf-8'),
            check=True,
        )
        subprocess.run([str(binary)], check=True)

def run_phase41_perf_vfx_tests(compiler):
    test_src = r'''
#include <assert.h>
#include <stdio.h>
#include "runtime/nvn/vulkan/vfx_snap_guard.h"
#include "runtime/nvn/vulkan/push_desc_cache.h"

int main(void) {
    /* 1. VFX compute snapshot policy & in-flight GPU-write coherency guard (Fix 1) */
    {
        assert(vfx_cs_snap_enabled(false, NULL) == false);
        assert(vfx_cs_snap_enabled(false, "1") == false);
        assert(vfx_cs_snap_enabled(true, NULL) == false);
        assert(vfx_cs_snap_enabled(true, "") == false);
        assert(vfx_cs_snap_enabled(true, "0") == false);
        assert(vfx_cs_snap_enabled(true, "1") == true);

        VfxGpuWriteGuard g;
        vfx_guard_reset(&g);
        assert(vfx_guard_can_snapshot(&g, 0x1000, 0x2000, 0) == true);

        /* Mark [0x1000, 0x2000) written by GPU submission seq 5 */
        vfx_guard_mark_write(&g, 0x1000, 0x2000, 5);
        assert(vfx_guard_can_snapshot(&g, 0x1000, 0x2000, 4) == false);
        assert(vfx_guard_can_snapshot(&g, 0x1800, 0x2800, 4) == false);
        assert(vfx_guard_can_snapshot(&g, 0x2000, 0x3000, 4) == true);
        assert(vfx_guard_can_snapshot(&g, 0x1000, 0x2000, 5) == true);

        /* Coalesce overlapping range with newer seq 8 */
        vfx_guard_mark_write(&g, 0x1800, 0x3000, 8);
        assert(vfx_guard_can_snapshot(&g, 0x1000, 0x1200, 7) == false);
        vfx_guard_retire(&g, 7);
        assert(vfx_guard_can_snapshot(&g, 0x1000, 0x1200, 7) == false);
        vfx_guard_retire(&g, 8);
        assert(vfx_guard_can_snapshot(&g, 0x1000, 0x3000, 8) == true);

        /* Ring wrap overflow_seq remains conservative until completed_seq catches up */
        vfx_guard_reset(&g);
        for (uint32_t i = 0; i < VFX_GUARD_SLOTS + 4u; i++) {
            uint64_t lo = (uint64_t)i * 0x2000ull;
            vfx_guard_mark_write(&g, lo, lo + 0x1000ull, (uint64_t)(i + 1u));
        }
        assert(vfx_guard_can_snapshot(&g, 0x900000ull, 0x901000ull, 0) == false);
        vfx_guard_retire(&g, 100);
        assert(vfx_guard_can_snapshot(&g, 0x900000ull, 0x901000ull, 100) == true);
    }

    /* 2. Push descriptor set selection & delta dirty-mask cache (Fix 3) */
    {
        assert(push_desc_select_set(4, 12, 32, true) == 1);
        assert(push_desc_select_set(4, 40, 32, true) == 0);
        assert(push_desc_select_set(40, 40, 32, true) == -1);
        assert(push_desc_select_set(4, 12, 32, false) == -1);
        assert(push_desc_select_set(4, 12, 0, true) == -1);

        PushDescCache c;
        push_desc_cache_invalidate(&c);
        PushDescSlot s[4] = {
            {0, 6, 0x100, 0x00, 256},
            {1, 6, 0x100, 0x100, 256},
            {32, 1, 0xaaa, 0xbbb, 1},
            {33, 1, 0xccc, 0xddd, 1},
        };
        uint32_t dirty[PUSH_DESC_MAX_SLOTS];
        uint32_t nd = 0;

        /* Cold cache pushes all 4 slots */
        uint32_t skip = push_desc_cache_diff_and_update(&c, 0x1111, 1, s, 4, dirty, &nd);
        assert(skip == 0 && nd == 4);

        /* Identical bindings skip all 4 slots */
        skip = push_desc_cache_diff_and_update(&c, 0x1111, 1, s, 4, dirty, &nd);
        assert(skip == 4 && nd == 0);

        /* Single-slot change marks ONLY that slot dirty */
        s[1].b = 0x200;
        skip = push_desc_cache_diff_and_update(&c, 0x1111, 1, s, 4, dirty, &nd);
        assert(skip == 3 && nd == 1 && dirty[0] == 1);

        /* Pipeline-layout switch invalidates cache and pushes all 4 */
        skip = push_desc_cache_diff_and_update(&c, 0x2222, 1, s, 4, dirty, &nd);
        assert(skip == 0 && nd == 4);

        /* Invalidate (command-buffer reset) pushes all 4 again */
        push_desc_cache_invalidate(&c);
        skip = push_desc_cache_diff_and_update(&c, 0x2222, 1, s, 4, dirty, &nd);
        assert(skip == 0 && nd == 4);
    }

    /* 3. Vertex-buffer bind-skip cache (Fix 3) */
    {
        VtxBindCache vc;
        vtx_bind_cache_reset(&vc);
        assert(vtx_bind_cache_need_bind(&vc, 0, 0x5000, 0, 32) == true);
        assert(vtx_bind_cache_need_bind(&vc, 0, 0x5000, 0, 32) == false);
        assert(vtx_bind_cache_need_bind(&vc, 0, 0x5000, 64, 32) == true);
        assert(vtx_bind_cache_need_bind(&vc, 0, 0x6000, 64, 32) == true);
        assert(vtx_bind_cache_need_bind(&vc, 0, 0x6000, 64, 48) == true);
        assert(vtx_bind_cache_need_bind(&vc, 0, 0x6000, 64, 48) == false);
        vtx_bind_cache_reset(&vc);
        assert(vtx_bind_cache_need_bind(&vc, 0, 0x6000, 64, 48) == true);
    }

    /* 4. ReShade depth snapshot skip guard (Fix 2) */
    {
        assert(reshade_depth_snap_needed(false, false, true) == false);
        assert(reshade_depth_snap_needed(true, true, true) == false);
        assert(reshade_depth_snap_needed(true, false, false) == false);
        assert(reshade_depth_snap_needed(true, false, true) == true);
    }

    printf("PASS: phase4.1 perf & VFX host unit tests (cs_snap guard, ring overflow, push desc delta, vtx bind skip, ReShade depth guard)\n");
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix='phase41-test-') as directory:
        binary = Path(directory) / 'test_phase41'
        subprocess.run(
            compiler + ['-std=c11', '-D_POSIX_C_SOURCE=200809L', '-D_DEFAULT_SOURCE',
                        '-Wall', '-Wextra', '-Werror', f'-I{ROOT}', '-x', 'c', '-', '-o', str(binary)],
            input=test_src.encode('utf-8'),
            check=True,
        )
        subprocess.run([str(binary)], check=True)

def run_phase41b_tests(compiler):
    test_src = r'''
#include <assert.h>
#include <stdio.h>
#include "runtime/nvn/vulkan/fb_policy.h"
#include "runtime/hle/framepace_policy.h"
#include "custom/src/shell/bench_runner.h"

int main(void) {
    /* 1. fbcopy coalescing / Adreno 750 #129 protection + kill-switch */
    {
        /* Kill-switch (0) never coalesces */
        assert(fb_snap_policy_should_coalesce(0, true, false, 1, false) == false);
        assert(fb_snap_policy_should_coalesce(0, false, false, 1, false) == false);
        /* Large snapshot never coalesces */
        assert(fb_snap_policy_should_coalesce(1, false, false, 1, true) == false);
        /* Read-only depth always coalesces (mathematically exact) */
        assert(fb_snap_policy_should_coalesce(1, true, false, 1, false) == true);
        assert(fb_snap_policy_should_coalesce(1, true, false, 6, false) == true);
        /* STRICT #129 guard: depth-writing color self-reads NEVER coalesce */
        assert(fb_snap_policy_should_coalesce(1, false, true, 1, false) == false);
        assert(fb_snap_policy_should_coalesce(2, false, true, 1, false) == false);
        assert(fb_snap_policy_should_coalesce(2, false, true, 6, false) == false);
        /* Single-RT non-depth-writing VFX color coalesces in default mode 1 */
        assert(fb_snap_policy_should_coalesce(1, false, false, 1, false) == true);
        /* MRT non-depth-writing decals stay uncoalesced in mode 1, opt-in in mode 2 */
        assert(fb_snap_policy_should_coalesce(1, false, false, 4, false) == false);
        assert(fb_snap_policy_should_coalesce(2, false, false, 4, false) == true);
    }

    /* 2. Set-0 descriptor bind caching alongside set-1 push descriptors */
    {
        /* Cold / disabled / layout changed -> must bind */
        assert(set0_bind_cache_need_bind(false, true, 1u, 0x10, 0x10, 2, 2, true) == true);
        assert(set0_bind_cache_need_bind(true, false, 1u, 0x10, 0x10, 2, 2, true) == true);
        assert(set0_bind_cache_need_bind(true, true, 0u, 0x10, 0x10, 2, 2, true) == true);
        /* Identical set-0 + dyn offsets -> skip vkCmdBindDescriptorSets */
        assert(set0_bind_cache_need_bind(true, true, 1u, 0x10, 0x10, 2, 2, true) == false);
        /* Changed set-0 handle / dyn count / dyn bytes -> rebind */
        assert(set0_bind_cache_need_bind(true, true, 1u, 0x10, 0x20, 2, 2, true) == true);
        assert(set0_bind_cache_need_bind(true, true, 1u, 0x10, 0x10, 2, 3, true) == true);
        assert(set0_bind_cache_need_bind(true, true, 1u, 0x10, 0x10, 2, 2, false) == true);
    }

    /* 3. framepace.c Rune-Wheel unpause snap & 101281018 vs 1011267c4 interval clamp */
    {
        /* Secondary caller requesting interval 3 while clock is at 2 gets clamped to 2 */
        assert(framepace_clamp_present_interval(3, 2, 2) == 2);
        assert(framepace_clamp_present_interval(3, 1, 5) == 2);
        assert(framepace_clamp_present_interval(2, 2, 2) == 2);
        /* Clock genuinely at 20 fps (vfr_iv=3) -> holds 3 */
        assert(framepace_clamp_present_interval(2, 3, 2) == 3);
        /* 40/45 fps mode (fps_mode=4) -> holds 1 */
        assert(framepace_clamp_present_interval(3, 1, 4) == 1);
        /* Unpause edge from Rune Wheel snaps and escapes transient interval=3 */
        uint32_t iv = 3;
        assert(framepace_should_snap_unpause(false, false, &iv, 2, 12.0) == false && iv == 3);
        assert(framepace_should_snap_unpause(true, true, &iv, 2, 12.0) == false && iv == 3);
        assert(framepace_should_snap_unpause(true, false, &iv, 2, 12.0) == true && iv == 1);
        iv = 3;
        assert(framepace_should_snap_unpause(true, false, &iv, 2, 22.0) == true && iv == 2);
        iv = 3;
        assert(framepace_should_snap_unpause(true, false, &iv, 3, 22.0) == true && iv == 3);
    }

    printf("PASS: phase4.1b host unit tests (fbcopy coalescing & #129 guard, set0 cache, Rune-Wheel unpause & interval clamp)\n");
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix='phase41b-test-') as directory:
        binary = Path(directory) / 'test_phase41b'
        subprocess.run(
            compiler + ['-std=c11', '-D_POSIX_C_SOURCE=200809L', '-D_DEFAULT_SOURCE',
                        '-Wall', '-Wextra', '-Werror', f'-I{ROOT}', '-x', 'c', '-', '-o', str(binary)],
            input=test_src.encode('utf-8'),
            check=True,
        )
        subprocess.run([str(binary)], check=True)


def run_phase42_tests(compiler):
    test_src = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "runtime/nvn/vulkan/fb_policy.h"
#include "runtime/nvn/vulkan/cbuf_dedup.h"
#include "runtime/hle/framepace_policy.h"
#include "custom/src/shell/bench_runner.h"

int main(void) {
    /* 1. fbcopy mode 2: c_mrt_nodw coalesced, c_dw strictly NEVER coalesced, mode 0 off */
    {
        assert(fb_snap_policy_should_coalesce(0, false, false, 4, false) == false);
        assert(fb_snap_policy_should_coalesce(2, false, false, 4, false) == true);
        assert(fb_snap_policy_should_coalesce(2, false, false, 1, false) == true);
        assert(fb_snap_policy_should_coalesce(2, true, false, 4, false) == true);
        assert(fb_snap_policy_should_coalesce(2, false, true, 1, false) == false);
        assert(fb_snap_policy_should_coalesce(2, false, true, 4, false) == false);
        assert(fb_snap_policy_should_coalesce(2, false, false, 4, true) == false);
    }

    /* 2. cbuf_drv_ring: 16-slot multi-shader alternation, content change miss, reset */
    {
        static CbufDrvRing ring;
        memset(&ring, 0, sizeof ring);
        uint8_t a[0x100], b[0x100], c[0x100];
        memset(a, 0x11, sizeof a);
        memset(b, 0x22, sizeof b);
        memset(c, 0x33, sizeof c);
        uint64_t h0, h1, oseq = 0, obuf = 0, ooff = 0;

        cbuf_hash128(a, sizeof a, &h0, &h1);
        assert(!cbuf_drv_lookup(&ring, 0, a, sizeof a, h0, h1, &oseq, &obuf, &ooff));
        cbuf_drv_store(&ring, 0, 5, a, sizeof a, h0, h1, 0xAAA, 0x100);

        cbuf_hash128(b, sizeof b, &h0, &h1);
        cbuf_drv_store(&ring, 0, 5, b, sizeof b, h0, h1, 0xBBB, 0x200);

        /* Alternation hits both a and b (single-slot dedupe would miss both) */
        cbuf_hash128(a, sizeof a, &h0, &h1);
        assert(cbuf_drv_lookup(&ring, 0, a, sizeof a, h0, h1, &oseq, &obuf, &ooff));
        assert(oseq == 5 && obuf == 0xAAA && ooff == 0x100);

        cbuf_hash128(b, sizeof b, &h0, &h1);
        assert(cbuf_drv_lookup(&ring, 0, b, sizeof b, h0, h1, &oseq, &obuf, &ooff));
        assert(oseq == 5 && obuf == 0xBBB && ooff == 0x200);

        /* Unseen content misses */
        cbuf_hash128(c, sizeof c, &h0, &h1);
        assert(!cbuf_drv_lookup(&ring, 0, c, sizeof c, h0, h1, &oseq, &obuf, &ooff));

        /* Reset invalidates */
        cbuf_drv_reset(&ring);
        cbuf_hash128(a, sizeof a, &h0, &h1);
        assert(!cbuf_drv_lookup(&ring, 0, a, sizeof a, h0, h1, &oseq, &obuf, &ooff));
    }

    /* 3. CbufDedupCache: 4-way addr hit, cross-addr content hash hit, invalidation */
    {
        static CbufDedupCache cc;
        memset(&cc, 0, sizeof cc);
        cbuf_dedup_begin_frame(&cc, 10);
        uint8_t buf1[256], buf2[256];
        memset(buf1, 0x5A, sizeof buf1);
        memset(buf2, 0x5A, sizeof buf2);
        uint64_t h0, h1, oseq = 0, obuf = 0, ooff = 0;

        cbuf_hash128(buf1, sizeof buf1, &h0, &h1);
        assert(!cbuf_addr_lookup(&cc, 0x10000, 256, &oseq, &obuf, &ooff));
        assert(!cbuf_hash_lookup(&cc, 256, h0, h1, &oseq, &obuf, &ooff));
        cbuf_addr_store(&cc, 7, 0x10000, 256, 0x1234, 0x400);
        cbuf_hash_store(&cc, 7, 256, h0, h1, 0x1234, 0x400);

        /* Same addr/size hits */
        assert(cbuf_addr_lookup(&cc, 0x10000, 256, &oseq, &obuf, &ooff));
        assert(oseq == 7 && obuf == 0x1234 && ooff == 0x400);

        /* Different addr with identical bytes hits hash cache */
        uint64_t g0, g1;
        cbuf_hash128(buf2, sizeof buf2, &g0, &g1);
        assert(g0 == h0 && g1 == h1);
        assert(cbuf_hash_lookup(&cc, 256, g0, g1, &oseq, &obuf, &ooff));
        assert(obuf == 0x1234 && ooff == 0x400);

        /* Changed content misses hash cache */
        buf2[128] ^= 0xFF;
        cbuf_hash128(buf2, sizeof buf2, &g0, &g1);
        assert(!cbuf_hash_lookup(&cc, 256, g0, g1, &oseq, &obuf, &ooff));

        /* Range invalidation drops overlapping addr */
        cbuf_dedup_invalidate_range(&cc, 0x10080, 0x100C0);
        assert(!cbuf_addr_lookup(&cc, 0x10000, 256, &oseq, &obuf, &ooff));

        /* Barrier/frame reset invalidates both */
        cbuf_addr_store(&cc, 8, 0x20000, 256, 0x5678, 0x800);
        cbuf_dedup_invalidate_all(&cc);
        assert(!cbuf_addr_lookup(&cc, 0x20000, 256, &oseq, &obuf, &ooff));
        assert(!cbuf_hash_lookup(&cc, 256, h0, h1, &oseq, &obuf, &ooff));

        /* Frame change resets */
        cbuf_addr_store(&cc, 9, 0x30000, 256, 0x9999, 0x0);
        cbuf_dedup_begin_frame(&cc, 11);
        assert(!cbuf_addr_lookup(&cc, 0x30000, 256, &oseq, &obuf, &ooff));
    }

    /* 4. bench_runner v1.9.0 Screen-ID state machine */
    {
        BenchSm sm;
        memset(&sm, 0, sizeof sm);
        sm.phase = BENCH_PHASE_BOOT_WAIT;
        BenchScreens s_boot = {0};
        BenchScreens s_title = {.sid1 = true};
        BenchScreens s_loadmenu = {.sid1 = true, .sid56 = true};
        BenchScreens s_loading = {.sid78 = true};
        BenchScreens s_world = {.sid29 = true, .sid30 = true, .sid37 = true};
        uint64_t b = 0; int32_t lx = 0, ly = 0, rx = 0, ry = 0;
        const uint64_t MS = 1000000ull;

        /* BOOT_WAIT ignores non-title boot frames */
        for (int i = 0; i < 40; i++) bench_sm_step(&sm, (uint64_t)(i * 16) * MS, &s_boot, &b, &lx, &ly, &rx, &ry);
        assert(sm.phase == BENCH_PHASE_BOOT_WAIT && b == 0);
        /* 29 title frames stay in BOOT_WAIT; 30th advances to TITLE_CONTINUE */
        for (int i = 0; i < 29; i++) bench_sm_step(&sm, (1000 + i * 16) * MS, &s_title, &b, &lx, &ly, &rx, &ry);
        assert(sm.phase == BENCH_PHASE_BOOT_WAIT);
        bench_sm_step(&sm, 1500 * MS, &s_title, &b, &lx, &ly, &rx, &ry);
        assert(sm.phase == BENCH_PHASE_TITLE_CONTINUE);

        /* TITLE_CONTINUE taps A (120ms hold, 900ms cooldown) */
        bench_sm_step(&sm, sm.phase_start_ns + 50 * MS, &s_title, &b, &lx, &ly, &rx, &ry);
        assert(b == BENCH_BTN_A);
        bench_sm_step(&sm, sm.phase_start_ns + 300 * MS, &s_title, &b, &lx, &ly, &rx, &ry);
        assert(b == 0);
        bench_sm_step(&sm, sm.phase_start_ns + 1050 * MS, &s_title, &b, &lx, &ly, &rx, &ry);
        assert(b == BENCH_BTN_A);

        /* sid=56 opens LOAD_MENU */
        bench_sm_step(&sm, sm.phase_start_ns + 1200 * MS, &s_loadmenu, &b, &lx, &ly, &rx, &ry);
        assert(sm.phase == BENCH_PHASE_LOAD_MENU);
        bench_sm_step(&sm, sm.phase_start_ns + 50 * MS, &s_loadmenu, &b, &lx, &ly, &rx, &ry);
        assert(b == BENCH_BTN_A);
        /* sid=56 closes -> LOADING_WAIT (no input) */
        bench_sm_step(&sm, sm.phase_start_ns + 400 * MS, &s_loading, &b, &lx, &ly, &rx, &ry);
        assert(sm.phase == BENCH_PHASE_LOADING_WAIT && b == 0);

        /* 29+30+37 active without 1/56/78 -> SETTLE_WORLD (45 frames) */
        bench_sm_step(&sm, sm.phase_start_ns + 5000 * MS, &s_world, &b, &lx, &ly, &rx, &ry);
        assert(sm.phase == BENCH_PHASE_SETTLE_WORLD && sm.entered_world);
        for (int i = 0; i < 44; i++) bench_sm_step(&sm, sm.phase_start_ns + (uint64_t)((i + 1) * 16) * MS, &s_world, &b, &lx, &ly, &rx, &ry);
        assert(sm.phase == BENCH_PHASE_RAIN_IDLE);

        /* rain_idle 4s -> bomb_1 */
        bench_sm_step(&sm, sm.phase_start_ns + 4000 * MS, &s_world, &b, &lx, &ly, &rx, &ry);
        assert(sm.phase == BENCH_PHASE_BOMB_1);
        uint64_t tb = sm.phase_start_ns;
        bench_sm_step(&sm, tb + 50 * MS, &s_world, &b, &lx, &ly, &rx, &ry);
        assert(b == BENCH_BTN_L);
        bench_sm_step(&sm, tb + 650 * MS, &s_world, &b, &lx, &ly, &rx, &ry);
        assert(b == BENCH_BTN_A);
        bench_sm_step(&sm, tb + 1050 * MS, &s_world, &b, &lx, &ly, &rx, &ry);
        assert(b == BENCH_BTN_L && !sm.want_shot);
        bench_sm_step(&sm, tb + 1250 * MS, &s_world, &b, &lx, &ly, &rx, &ry);
        assert(sm.want_shot && sm.shot_fired);
        sm.want_shot = false;
        bench_sm_step(&sm, tb + 3500 * MS, &s_world, &b, &lx, &ly, &rx, &ry);
        assert(sm.phase == BENCH_PHASE_BOMB_2);

        /* bomb_2 -> rune_wheel -> done */
        bench_sm_step(&sm, sm.phase_start_ns + 3500 * MS, &s_world, &b, &lx, &ly, &rx, &ry);
        assert(sm.phase == BENCH_PHASE_RUNE_WHEEL);
        uint64_t tw = sm.phase_start_ns;
        bench_sm_step(&sm, tw + 200 * MS, &s_world, &b, &lx, &ly, &rx, &ry);
        assert(ly == 32767 && b == BENCH_BTN_UP);
        bench_sm_step(&sm, tw + 1000 * MS, &s_world, &b, &lx, &ly, &rx, &ry);
        assert(ly == 32767 && b == 0);
        bench_sm_step(&sm, tw + 3150 * MS, &s_world, &b, &lx, &ly, &rx, &ry);
        assert(sm.phase == BENCH_PHASE_DONE && sm.finished);
        assert(bench_sm_step(&sm, tw + 4000 * MS, &s_world, &b, &lx, &ly, &rx, &ry) == false);
    }

    /* 5. Iteration 2 cbuf optimization policy (CMD_BARRIER wipe & placed-heap cbwin auto) */
    {
        assert(cbuf_should_wipe_on_barrier(0) == true);
        assert(cbuf_should_wipe_on_barrier(1) == false);
        assert(cbuf_cbwin_auto_on(1, true, false, false) == true);
        assert(cbuf_cbwin_auto_on(0, true, false, false) == false);
        assert(cbuf_cbwin_auto_on(0, false, true, true) == true);
        assert(cbuf_cbwin_auto_on(0, false, true, false) == false);
    }

    /* 6. Iteration 3: depth-func EQUAL/NEVER, barrier preserve (#129 safe), 120Hz catch-up g_step guard */
    {
        assert(fb_draw_modifies_depth(false, true, true, 2) == false);
        assert(fb_draw_modifies_depth(true, false, true, 2) == false);
        assert(fb_draw_modifies_depth(true, true, false, 2) == false);
        assert(fb_draw_modifies_depth(true, true, true, 1) == false); /* NEVER */
        assert(fb_draw_modifies_depth(true, true, true, 3) == false); /* EQUAL */
        assert(fb_draw_modifies_depth(true, true, true, 2) == true);  /* LESS */
        assert(fb_draw_modifies_depth(true, true, true, 4) == true);  /* LEQUAL */
        assert(fb_barrier_preserve_snap(0, true) == false);
        assert(fb_barrier_preserve_snap(1, false) == false);
        assert(fb_barrier_preserve_snap(1, true) == true);
        assert(fb_barrier_preserve_snap(2, false) == true);
        assert(framepace_effective_step(true, true, 0.25f, 0.86f) == 0.86f);
        assert(framepace_effective_step(true, true, 0.25f, 0.28f) == 0.25f);
        assert(framepace_effective_step(false, true, 0.25f, 0.86f) == 0.25f);
        assert(framepace_effective_step(true, false, 0.90f, 0.86f) == 0.90f);
    }

    printf("PASS: phase4.2 host unit tests (fb mode 2, cbuf_dedup, Screen-ID bench_runner SM, iter2 cbuf policy, iter3 fb+gstep)\n");
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix='phase42-test-') as directory:
        binary = Path(directory) / 'test_phase42'
        subprocess.run(
            compiler + ['-std=c11', '-D_POSIX_C_SOURCE=200809L', '-D_DEFAULT_SOURCE',
                        '-Wall', '-Wextra', '-Werror', f'-I{ROOT}', '-x', 'c', '-', '-o', str(binary)],
            input=test_src.encode('utf-8'),
            check=True,
        )
        subprocess.run([str(binary)], check=True)

if __name__ == '__main__':
    main()
