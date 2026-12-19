// BOTW Mobile UI v3 — Liquid Glass: tokens, fonts, icons, Kawase-blurred wallpaper backdrop,
// screen-space Liquid Glass surfaces, touch press-fade ripples, and shared controls (ui_theme.h).
#include "ui_theme.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

#ifdef __APPLE__
#import <Metal/Metal.h>
#endif
#include <SDL3/SDL.h>

#include "imgui_internal.h"

#include "i18n.h"
#include "botw_font.h"
#include "option_rows.h"
#include "../paths.h"

#ifdef __ANDROID__
#include <jni.h>
#endif

#ifndef __APPLE__
extern "C" uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);  // nvn/vulkan/imgui_glue.cpp
#endif
extern float g_screen_dp;   // ui/menu.mm: the screen's px a dp (0: not known yet)
extern int g_screen_h_px;   // and its height in pixels

namespace ui {

float k = 1;

// Karla's ascent + descent is 1.169 em: ImGui's font size is that height, CSS's is the em - so a CSS size s is an
// ImGui size s * EM, and the letters come out as large as the reference's
static const float EM = 1.169f;

// ------------------------------------------------------------------ fonts
// The roles' CSS size and the face they are baked in (one baked size per face and size band: drawn smaller from it)
enum Face { REG_S, REG_L, TEXT, SEMI_S, SEMI_L, BOLD_S, BOLD_L, HERO, NFACE };
static const struct { float css; Face face; } k_role[F_COUNT] = {
    {12, REG_S}, {28, SEMI_L}, {25, SEMI_L}, {17, SEMI_S}, {12, BOLD_S}, {19, TEXT},   {14, REG_S},
    {17, REG_L}, {16, SEMI_S}, {15, REG_L},  {11, SEMI_S}, {24, BOLD_L}, {19, REG_L}, {13, REG_S},
    {65, HERO},  {21, BOLD_L}, {22, BOLD_L}, {18, SEMI_S}, {23, SEMI_L},
};
// (the hero face: the game's name, in English everywhere - its few letters only, the atlas stays small at 65)
static const ImWchar k_hero_ranges[] = {' ', ' ', 'B', 'B', 'W', 'W', 'a', 'a', 'd', 'f', 'h', 'i', 'l', 'l', 'o', 'o',
                                        'r', 't', 0};
static const struct { const char *file; float css; const ImWchar *ranges; } k_face[NFACE] = {
    {"Karla-Regular.ttf", 14}, {"Karla-Regular.ttf", 19}, {"Karla-Text.ttf", 19}, {"Karla-SemiBold.ttf", 17},
    {"Karla-SemiBold.ttf", 28}, {"Karla-Bold.ttf", 12}, {"Karla-Bold.ttf", 24}, {"Karla-Medium.ttf", 65, k_hero_ranges},
};
static float g_size_ov;  // (SizeOverride: a CSS size for the role drawn now; 0 none)
SizeOverride::SizeOverride(float css) : prev(g_size_ov) { g_size_ov = css; }
SizeOverride::~SizeOverride() { g_size_ov = prev; }

struct Ctx {
    ImGuiContext *ctx;
    ImFont *face[NFACE];
    float baked_k;
    ImTextureID icons, bg, bg_blur, sicons;
    int bg_w, bg_h;
    int blur_w, blur_h;
    bool icons_tried, bg_tried, sicons_tried;
};
static Ctx g_ctxs[4];

// Shared CPU pixel caches for crisp + Kawase-blurred launcher wallpaper (decoded once per process)
static std::vector<uint8_t> g_bg_px;
static std::vector<uint8_t> g_blur_px;
static int g_bg_px_w, g_bg_px_h;
static int g_blur_px_w, g_blur_px_h;
static bool g_bg_decoded;

static Ctx *cur(bool add = false) {
    ImGuiContext *c = ImGui::GetCurrentContext();
    for (Ctx &x : g_ctxs) if (x.ctx == c) return &x;
    if (!add) return NULL;
    for (Ctx &x : g_ctxs) if (!x.ctx) { memset(&x, 0, sizeof x); x.ctx = c; return &x; }
    return NULL;
}

float font_scale(void) {
    static float fs = -1;
    if (fs > 0) return fs;
    fs = 1;
#ifdef __ANDROID__
    // Android's font size setting (Settings > Display > Font size): Configuration.fontScale
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = (jobject)SDL_GetAndroidActivity();
    if (env && act) {
        jclass ac = env->GetObjectClass(act);
        jmethodID gr = env->GetMethodID(ac, "getResources", "()Landroid/content/res/Resources;");
        jobject res = gr ? env->CallObjectMethod(act, gr) : NULL;
        jclass rc = res ? env->GetObjectClass(res) : NULL;
        jmethodID gc = rc ? env->GetMethodID(rc, "getConfiguration", "()Landroid/content/res/Configuration;") : NULL;
        jobject conf = gc ? env->CallObjectMethod(res, gc) : NULL;
        jclass cc = conf ? env->GetObjectClass(conf) : NULL;
        jfieldID f = cc ? env->GetFieldID(cc, "fontScale", "F") : NULL;
        if (f) fs = env->GetFloatField(conf, f);
        if (env->ExceptionCheck()) env->ExceptionClear(), fs = 1;
        for (jobject o : {(jobject)cc, conf, (jobject)rc, res, (jobject)ac, act})
            if (o) env->DeleteLocalRef(o);
    }
#endif
    // (bigger letters are wanted, but past 1.3 a landscape phone shows about one row: the rows scroll, the menu stays usable)
    fs = fs < 0.85f ? 0.85f : fs > 1.3f ? 1.3f : fs;
    if (getenv("LARECOMP_UI_FONT_SCALE")) fs = (float)atof(getenv("LARECOMP_UI_FONT_SCALE"));  // (test)
    return fs;
}

float px_per_dp(float target_h) {
    float density = g_screen_dp, screen_h = (float)g_screen_h_px;
    if (!(density > 0) || !(screen_h > 0)) {  // (the start screen may draw before the menu saw the window)
        SDL_DisplayID d = SDL_GetPrimaryDisplay();
        density = d ? SDL_GetDisplayContentScale(d) : 0;
        const SDL_DisplayMode *m = d ? SDL_GetCurrentDisplayMode(d) : NULL;
        if (m) screen_h = (float)(m->w < m->h ? m->w : m->h);  // (the menus are landscape)
    }
#ifndef __ANDROID__
    if (!(density > 0)) density = 1;
#endif
    if (!(density > 0)) density = 2.75f;
    if (!(screen_h > 0) || !(target_h > 0)) screen_h = target_h = 1;
    // (0.85: the user's call on the POCO, 2026-11-28 - the package's units at the phone's density came out 15% too big;
    // 0.78: "a bit smaller" again, 2026-12-01)
    float v = density * target_h / screen_h * font_scale() * 0.78f;
    if (getenv("LARECOMP_UI_DP")) v = (float)atof(getenv("LARECOMP_UI_DP"));  // (test)
    return v > 0.5f ? v : 0.5f;
}

bool add_fonts(ImFontAtlas *atlas, float pd) {
    Ctx *c = cur(true);
    if (!c) return false;
    // (a new context: the start screen makes one each time it shows, maybe where the last one was - nothing of the
    // old one's, its textures went with its backend)
    ImGuiContext *keep = c->ctx;
    memset(c, 0, sizeof *c);
    c->ctx = keep;
    c->baked_k = pd;
    // Latin with its accents, Latin Extended-A, dashes and quotes, the ellipsis, arrows, the check mark
    static const ImWchar ranges[] = {0x20, 0xFF, 0x100, 0x17F, 0x2010, 0x2027, 0x2030, 0x203A, 0x2190, 0x2193, 0x2713, 0x2713, 0};
    bool ok = true;
    for (int f = 0; f < NFACE; f++) {
        char path[1100], dev[160];
        snprintf(dev, sizeof dev, "third_party/fonts/Karla/%s", k_face[f].file);
        c->face[f] = NULL;
        if (!rt_resource(k_face[f].file, dev, path, sizeof path)) { ok = false; continue; }
        if (FILE *fp = fopen(path, "rb")) fclose(fp);  // (a missing file is an assertion in ImGui)
        else { ok = false; continue; }
        ImFontConfig cfg;
        cfg.OversampleH = 1, cfg.OversampleV = 1, cfg.PixelSnapH = true;
        float px = roundf(k_face[f].css * EM * pd);
        c->face[f] = atlas->AddFontFromFileTTF(path, px, &cfg, k_face[f].ranges ? k_face[f].ranges : ranges);
        if (c->face[f] && !k_face[f].ranges) i18n_merge_fonts(atlas, px);  // (the menu language's other letters: ui/i18n.mm)
        else ok = false;
    }
    return ok;
}

ImFont *font(Font f) {
    Ctx *c = cur();
    ImFont *ft = c ? c->face[k_role[f].face] : NULL;
    return ft ? ft : ImGui::GetFont();
}
float size(Font f) { return (g_size_ov > 0 ? g_size_ov : k_role[f].css) * EM * k; }

void frame_begin(float target_h) { k = px_per_dp(target_h); }

static volatile float g_insets[4];  // (fractions of the window; the main thread writes, render threads read)
void set_insets(float l, float t, float r, float b) { g_insets[0] = l, g_insets[1] = t, g_insets[2] = r, g_insets[3] = b; }
ImVec4 insets(void) {
    // (the sides only: the app is immersive full screen, landscape - no status or navigation bar over it - and the
    // top inset Android still reports, the status bar's, left a band empty over the menus: the user, 2026-11-28. The
    // camera cutout is on a side in landscape)
    ImVec2 d = ImGui::GetIO().DisplaySize;
    return ImVec4(g_insets[0] * d.x, 0, g_insets[2] * d.x, 0);
}

ImU32 alpha(ImU32 c, float a) {
    float na = (float)((c >> IM_COL32_A_SHIFT) & 0xFF) * (a < 0 ? 0 : a > 1 ? 1 : a);
    return (c & ~IM_COL32_A_MASK) | ((ImU32)(na + 0.5f) << IM_COL32_A_SHIFT);
}

// ------------------------------------------------------------------ text
static const char *next_utf8(const char *s, const char *end) {
    const char *n = s + 1;
    while (n < end && ((unsigned char)*n & 0xC0) == 0x80) n++;
    return n;
}

// One line with tracking (letter by letter) or without
static float line_width(ImFont *ft, float sz, const char *s, const char *e, float tr, bool use_botw) {
    if (use_botw) return botw_font_calc_size(sz * 0.92f, s, e, tr).x;
    if (tr == 0) return ft->CalcTextSizeA(sz, FLT_MAX, 0, s, e).x;
    float w = 0;
    int n = 0;
    for (const char *c = s; c < e; c = next_utf8(c, e), n++) w += ft->CalcTextSizeA(sz, FLT_MAX, 0, c, next_utf8(c, e)).x + tr;
    return n ? w - tr : 0;
}
static void line_draw(ImDrawList *dl, ImFont *ft, float sz, ImVec2 p, ImU32 c, const char *s, const char *e, float tr,
                      bool use_botw) {
    if (use_botw) {
        botw_font_draw_text(dl, p, sz * 0.92f, c, s, false, e, tr);
        return;
    }
    if (tr == 0) { dl->AddText(ft, sz, p, c, s, e); return; }
    for (const char *ch = s; ch < e; ch = next_utf8(ch, e)) {
        const char *n = next_utf8(ch, e);
        dl->AddText(ft, sz, p, c, ch, n);
        p.x += ft->CalcTextSizeA(sz, FLT_MAX, 0, ch, n).x + tr;
    }
}

// Lays the text out (paragraphs at '\n', words wrapped at `wrap`), calling fn(line start, end, x offset 0, y) per line
template <class F>
static ImVec2 layout(Font f, const char *s, const char *end, float wrap, float lh, float tracking, F fn,
                     bool *out_botw = NULL) {
    ImFont *ft = font(f);
    float sz = size(f), tr = tracking * k;
    float css = (g_size_ov > 0 ? g_size_ov : k_role[f].css) * k, adv = lh > 0 ? lh * css : sz;
    float lead = (adv - sz) * 0.5f;
    if (!end) end = s + strlen(s);
    bool use_botw = botw_font_ready() && botw_font_has_glyphs(s, end);
    if (out_botw) *out_botw = use_botw;
    float y = 0, w = 0;
    const char *p = s;
    while (true) {
        const char *pe = (const char *)memchr(p, '\n', (size_t)(end - p));
        if (!pe) pe = end;
        const char *l = p;
        do {
            const char *le = pe;
            if (wrap > 0 && tr == 0) {
                le = use_botw ? botw_font_word_wrap(sz * 0.92f, l, pe, wrap)
                              : ft->CalcWordWrapPositionA(sz / ft->FontSize, l, pe, wrap);
                if (le <= l) le = next_utf8(l, pe);
            }
            const char *te = le;
            while (te > l && (te[-1] == ' ' || te[-1] == '\t')) te--;
            float lw = line_width(ft, sz, l, te, tr, use_botw);
            w = fmaxf(w, lw);
            fn(l, te, y + lead);
            y += adv;
            l = le;
            while (l < pe && (*l == ' ' || *l == '\t')) l++;
        } while (l < pe);
        if (pe >= end) break;
        p = pe + 1;
    }
    return ImVec2(w, y);
}

ImVec2 text_size(Font f, const char *s, float wrap, float lh, float tracking, const char *end) {
    if (!s) return ImVec2(0, 0);
    return layout(f, s, end, wrap, lh, tracking, [](const char *, const char *, float) {});
}

float text(ImDrawList *dl, Font f, ImVec2 p, ImU32 c, const char *s, float wrap, float lh, float tracking, const char *end) {
    if (!s) return 0;
    ImFont *ft = font(f);
    float sz = size(f), tr = tracking * k;
    bool use_botw = false;
    return layout(f, s, end, wrap, lh, tracking, [&](const char *l, const char *e, float y) {
               line_draw(dl, ft, sz, ImVec2(roundf(p.x), roundf(p.y + y)), c, l, e, tr, use_botw);
           }, &use_botw).y;
}

// ------------------------------------------------------------------ textures & Kawase blur
static ImTextureID upload_rgba(const uint8_t *px, int w, int h) {
    if (!px || w <= 0 || h <= 0) return 0;
#ifdef __APPLE__
    extern void *ui_metal_device(void);
    id<MTLDevice> dev = (__bridge id<MTLDevice>)ui_metal_device();
    if (!dev) return 0;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:w height:h mipmapped:NO];
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    if (!tex) return 0;
    [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:px bytesPerRow:(NSUInteger)w * 4];
    return (ImTextureID)CFBridgingRetain(tex);
#else
    return (ImTextureID)vk_imgui_texture_rgba(px, w, h);
#endif
}

static ImTextureID load_png(const char *asset, const char *dev, int *w, int *h) {
    char path[1100];
    if (!rt_resource(asset, dev, path, sizeof path)) return 0;
    SDL_Surface *src = SDL_LoadPNG(path);
    SDL_Surface *rgba = src ? SDL_ConvertSurface(src, SDL_PIXELFORMAT_RGBA32) : NULL;
    if (src) SDL_DestroySurface(src);
    if (!rgba) return 0;
    std::vector<uint8_t> px((size_t)rgba->w * rgba->h * 4);
    for (int y = 0; y < rgba->h; y++)
        memcpy(px.data() + (size_t)y * rgba->w * 4, (const uint8_t *)rgba->pixels + (size_t)y * rgba->pitch, (size_t)rgba->w * 4);
    ImTextureID t = upload_rgba(px.data(), rgba->w, rgba->h);
    if (w) *w = rgba->w;
    if (h) *h = rgba->h;
    SDL_DestroySurface(rgba);
    return t;
}

static void kawase_box_pass(const uint8_t *src, uint8_t *dst, int w, int h, int radius) {
    std::vector<uint8_t> tmp((size_t)w * h * 4);
    int div = radius * 2 + 1;
    for (int y = 0; y < h; ++y) {
        const uint8_t *row = src + (size_t)y * w * 4;
        uint8_t *trow = tmp.data() + (size_t)y * w * 4;
        int sr = 0, sg = 0, sb = 0, sa = 0;
        for (int r = -radius; r <= radius; ++r) {
            int cx = r < 0 ? 0 : (r >= w ? w - 1 : r);
            sr += row[cx * 4 + 0];
            sg += row[cx * 4 + 1];
            sb += row[cx * 4 + 2];
            sa += row[cx * 4 + 3];
        }
        for (int x = 0; x < w; ++x) {
            trow[x * 4 + 0] = (uint8_t)(sr / div);
            trow[x * 4 + 1] = (uint8_t)(sg / div);
            trow[x * 4 + 2] = (uint8_t)(sb / div);
            trow[x * 4 + 3] = (uint8_t)(sa / div);
            int x_add = x + radius + 1; if (x_add >= w) x_add = w - 1;
            int x_sub = x - radius;     if (x_sub < 0)  x_sub = 0;
            sr += row[x_add * 4 + 0] - row[x_sub * 4 + 0];
            sg += row[x_add * 4 + 1] - row[x_sub * 4 + 1];
            sb += row[x_add * 4 + 2] - row[x_sub * 4 + 2];
            sa += row[x_add * 4 + 3] - row[x_sub * 4 + 3];
        }
    }
    for (int x = 0; x < w; ++x) {
        int sr = 0, sg = 0, sb = 0, sa = 0;
        for (int r = -radius; r <= radius; ++r) {
            int cy = r < 0 ? 0 : (r >= h ? h - 1 : r);
            const uint8_t *p = tmp.data() + ((size_t)cy * w + x) * 4;
            sr += p[0]; sg += p[1]; sb += p[2]; sa += p[3];
        }
        for (int y = 0; y < h; ++y) {
            uint8_t *d = dst + ((size_t)y * w + x) * 4;
            d[0] = (uint8_t)(sr / div);
            d[1] = (uint8_t)(sg / div);
            d[2] = (uint8_t)(sb / div);
            d[3] = (uint8_t)(sa / div);
            int y_add = y + radius + 1; if (y_add >= h) y_add = h - 1;
            int y_sub = y - radius;     if (y_sub < 0)  y_sub = 0;
            const uint8_t *pa = tmp.data() + ((size_t)y_add * w + x) * 4;
            const uint8_t *ps = tmp.data() + ((size_t)y_sub * w + x) * 4;
            sr += pa[0] - ps[0];
            sg += pa[1] - ps[1];
            sb += pa[2] - ps[2];
            sa += pa[3] - ps[3];
        }
    }
}

static void build_kawase_backdrop(const uint8_t *src, int sw, int sh) {
    // Downsample to ~768px wide for fast, silky smooth multi-pass Kawase blur (< 1.1 MB VRAM)
    int dw = sw > 1536 ? 768 : (sw / 2);
    if (dw < 128) dw = 128;
    int dh = (int)roundf((float)dw * (float)sh / (float)(sw > 0 ? sw : 1));
    if (dh < 64) dh = 64;
    g_blur_px_w = dw;
    g_blur_px_h = dh;
    g_blur_px.resize((size_t)dw * dh * 4);
    for (int y = 0; y < dh; ++y) {
        int sy = (y * sh) / dh;
        for (int x = 0; x < dw; ++x) {
            int sx = (x * sw) / dw;
            const uint8_t *p = src + ((size_t)sy * sw + sx) * 4;
            uint8_t *d = g_blur_px.data() + ((size_t)y * dw + x) * 4;
            d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = 255;
        }
    }
    std::vector<uint8_t> scratch((size_t)dw * dh * 4);
    const int passes[] = {2, 4, 6, 9};
    for (int r : passes) {
        kawase_box_pass(g_blur_px.data(), scratch.data(), dw, dh, r);
        g_blur_px.swap(scratch);
    }
}

static Ctx *ensure_bg(void) {
    Ctx *x = cur(true);
    if (!x) return NULL;
    if (!g_bg_decoded) {
        g_bg_decoded = true;
        char path[1100];
        if (rt_resource("launcher-background.png", "assets/artwork/great-plateau-background-v2.png", path, sizeof path)) {
            SDL_Surface *src = SDL_LoadPNG(path);
            SDL_Surface *rgba = src ? SDL_ConvertSurface(src, SDL_PIXELFORMAT_RGBA32) : NULL;
            if (src) SDL_DestroySurface(src);
            if (rgba && rgba->w > 0 && rgba->h > 0) {
                g_bg_px_w = rgba->w;
                g_bg_px_h = rgba->h;
                g_bg_px.resize((size_t)rgba->w * rgba->h * 4);
                for (int y = 0; y < rgba->h; y++)
                    memcpy(g_bg_px.data() + (size_t)y * rgba->w * 4,
                           (const uint8_t *)rgba->pixels + (size_t)y * rgba->pitch, (size_t)rgba->w * 4);
                build_kawase_backdrop(g_bg_px.data(), g_bg_px_w, g_bg_px_h);
                fprintf(stderr, "[ui] loaded launcher wallpaper %dx%d + Kawase blur %dx%d\n",
                        g_bg_px_w, g_bg_px_h, g_blur_px_w, g_blur_px_h);
            }
            if (rgba) SDL_DestroySurface(rgba);
        }
    }
    if (!x->bg && !x->bg_tried && !g_bg_px.empty()) {
        x->bg_tried = true;
        x->bg = upload_rgba(g_bg_px.data(), g_bg_px_w, g_bg_px_h);
        x->bg_w = g_bg_px_w;
        x->bg_h = g_bg_px_h;
    }
    if (!x->bg_blur && !g_blur_px.empty()) {
        x->bg_blur = upload_rgba(g_blur_px.data(), g_blur_px_w, g_blur_px_h);
        x->blur_w = g_blur_px_w;
        x->blur_h = g_blur_px_h;
    }
    return x;
}

// ------------------------------------------------------------------ icons: a 6 x 3 grid of 72 px cells (80 apart, 4 in)
// in a 512 x 256 atlas (assets/atlas/icons.json)
static const unsigned char k_icon_cell[I_NONE][2] = {
    {0, 0}, {1, 0}, {2, 0}, {3, 0}, {4, 0}, {5, 0},  // crest, chevron-down, arrow-left, arrow-right, arrow-out, copy
    {2, 1}, {3, 1}, {0, 1}, {1, 1},                  // check, close, home, lock
    {0, 2}, {5, 1}, {1, 2}, {4, 1},                  // network, player, plus, warning
};

void icon(ImDrawList *dl, Icon i, ImVec2 c, float sz, ImU32 tint) {
    if (i < 0 || i >= I_NONE) return;
    Ctx *x = cur(true);
    if (!x) return;
    if (!x->icons && !x->icons_tried) {
        x->icons_tried = true;
        x->icons = load_png("ui-icons@3x.png", "assets/artwork/ui-icons-v2@3x.png", NULL, NULL);
    }
    if (!x->icons) return;
    float u0 = (4 + 80 * k_icon_cell[i][0]) / 512.0f, v0 = (4 + 80 * k_icon_cell[i][1]) / 256.0f;
    float h = sz * k * 0.5f;
    dl->AddImage(x->icons, ImVec2(c.x - h, c.y - h), ImVec2(c.x + h, c.y + h), ImVec2(u0, v0),
                 ImVec2(u0 + 72 / 512.0f, v0 + 72 / 256.0f), tint);
}

// ------------------------------------------------------------------ the approved Sheikah icons: 4 x 3 cells of 120 px,
// 8 px gutters, 4 px around, in a 512 x 384 atlas (assets/icons-approved-v3/atlas.json)
void sicon(ImDrawList *dl, SheikahIcon i, ImVec2 c, float sz, float al) {
    if (i < 0 || i >= S_NONE) return;
    Ctx *x = cur(true);
    if (!x) return;
    if (!x->sicons && !x->sicons_tried) {
        x->sicons_tried = true;
        x->sicons = load_png("ui-icons-sheikah@3x.png", "assets/artwork/ui-icons-sheikah-v3@3x.png", NULL, NULL);
    }
    if (!x->sicons) return;
    int col = i % 4, row = i / 4;
    float u0 = (4 + 128 * col) / 512.0f, v0 = (4 + 128 * row) / 384.0f;
    float h = sz * k * 0.5f;
    dl->AddImage(x->sicons, ImVec2(c.x - h, c.y - h), ImVec2(c.x + h, c.y + h), ImVec2(u0, v0),
                 ImVec2(u0 + 120 / 512.0f, v0 + 120 / 384.0f), alpha(IM_COL32_WHITE, al));
}

// ------------------------------------------------------------------ background & Liquid Glass surfaces
void background_uvs(ImVec2 a, ImVec2 b, float focus_x, ImVec2 *uv0, ImVec2 *uv1) {
    Ctx *x = ensure_bg();
    float W = b.x - a.x, H = b.y - a.y;
    int iw = x && x->bg_w > 0 ? x->bg_w : g_bg_px_w;
    int ih = x && x->bg_h > 0 ? x->bg_h : g_bg_px_h;
    if (iw <= 0 || ih <= 0 || W <= 0 || H <= 0) {
        *uv0 = ImVec2(0, 0);
        *uv1 = ImVec2(1, 1);
        return;
    }
    float ia = (float)iw / (float)ih;
    float wa = W / H;
    if (wa <= ia) {
        float u_span = wa / ia;
        float u0 = (1.0f - u_span) * focus_x;
        if (u0 < 0.0f) u0 = 0.0f;
        if (u0 + u_span > 1.0f) u0 = 1.0f - u_span;
        *uv0 = ImVec2(u0, 0.0f);
        *uv1 = ImVec2(u0 + u_span, 1.0f);
    } else {
        float v_span = ia / wa;
        float v0 = (1.0f - v_span) * 0.52f;
        if (v0 < 0.0f) v0 = 0.0f;
        if (v0 + v_span > 1.0f) v0 = 1.0f - v_span;
        *uv0 = ImVec2(0.0f, v0);
        *uv1 = ImVec2(1.0f, v0 + v_span);
    }
}

void background_art(ImDrawList *dl, ImVec2 a, ImVec2 b, float focus_x) {
    Ctx *x = ensure_bg();
    dl->AddRectFilled(a, b, IM_COL32(10, 18, 20, 255));
    if (x && x->bg && x->bg_w > 0 && x->bg_h > 0) {
        ImVec2 uv0(0, 0), uv1(1, 1);
        background_uvs(a, b, focus_x, &uv0, &uv1);
        dl->AddImage(x->bg, a, b, uv0, uv1);
    } else {
        dl->AddRectFilledMultiColor(a, b, IM_COL32(16, 30, 34, 255), IM_COL32(28, 48, 46, 255),
                                    IM_COL32(10, 18, 20, 255), IM_COL32(8, 14, 16, 255));
    }
}

void background(ImDrawList *dl, ImVec2 a, ImVec2 b) {
    background_art(dl, a, b, kDefaultBgFocusX);
    float W = b.x - a.x, H = b.y - a.y;
    ImU32 left_dark = IM_COL32(8, 14, 16, 118), left_clear = IM_COL32(8, 14, 16, 0);
    dl->AddRectFilledMultiColor(a, ImVec2(a.x + W * 0.42f, b.y), left_dark, left_clear, left_clear, left_dark);
    ImU32 bot_clear = IM_COL32(6, 12, 14, 0), bot_dark = IM_COL32(6, 12, 14, 128);
    dl->AddRectFilledMultiColor(ImVec2(a.x, b.y - H * 0.24f), b, bot_clear, bot_clear, bot_dark, bot_dark);
}

void background_blurred(ImDrawList *dl, ImVec2 a, ImVec2 b, float focus_x, ImU32 scrim) {
    Ctx *x = ensure_bg();
    dl->AddRectFilled(a, b, IM_COL32(10, 18, 20, 255));
    if (x && (x->bg_blur || x->bg)) {
        ImVec2 uv0(0, 0), uv1(1, 1);
        background_uvs(a, b, focus_x, &uv0, &uv1);
        dl->AddImage(x->bg_blur ? x->bg_blur : x->bg, a, b, uv0, uv1);
    }
    if (scrim) dl->AddRectFilled(a, b, scrim);
}

void glass_backdrop(ImDrawList *dl, ImVec2 a, ImVec2 b, float rounding, ImVec2 screen_origin, ImVec2 screen_size,
                    float focus_x) {
    Ctx *x = ensure_bg();
    if (!x || (!x->bg_blur && !x->bg)) return;
    ImVec2 ds = screen_size.x > 0 && screen_size.y > 0 ? screen_size : ImGui::GetIO().DisplaySize;
    if (ds.x <= 0 || ds.y <= 0) return;
    ImVec2 uv0(0, 0), uv1(1, 1);
    background_uvs(screen_origin, ImVec2(screen_origin.x + ds.x, screen_origin.y + ds.y), focus_x, &uv0, &uv1);
    float fx0 = fminf(1.0f, fmaxf(0.0f, (a.x - screen_origin.x) / ds.x));
    float fy0 = fminf(1.0f, fmaxf(0.0f, (a.y - screen_origin.y) / ds.y));
    float fx1 = fminf(1.0f, fmaxf(0.0f, (b.x - screen_origin.x) / ds.x));
    float fy1 = fminf(1.0f, fmaxf(0.0f, (b.y - screen_origin.y) / ds.y));
    ImVec2 cuv0(uv0.x + (uv1.x - uv0.x) * fx0, uv0.y + (uv1.y - uv0.y) * fy0);
    ImVec2 cuv1(uv0.x + (uv1.x - uv0.x) * fx1, uv0.y + (uv1.y - uv0.y) * fy1);
    ImDrawFlags cf = (rounding > 0.0f) ? ImDrawFlags_RoundCornersAll : ImDrawFlags_RoundCornersNone;
    dl->AddImageRounded(x->bg_blur ? x->bg_blur : x->bg, a, b, cuv0, cuv1, IM_COL32_WHITE, rounding, cf);
}

static ImU32 lerp_col(ImU32 c0, ImU32 c1, float t) {
    int r0 = (c0 >> IM_COL32_R_SHIFT) & 0xFF, g0 = (c0 >> IM_COL32_G_SHIFT) & 0xFF;
    int b0 = (c0 >> IM_COL32_B_SHIFT) & 0xFF, a0 = (c0 >> IM_COL32_A_SHIFT) & 0xFF;
    int r1 = (c1 >> IM_COL32_R_SHIFT) & 0xFF, g1 = (c1 >> IM_COL32_G_SHIFT) & 0xFF;
    int b1 = (c1 >> IM_COL32_B_SHIFT) & 0xFF, a1 = (c1 >> IM_COL32_A_SHIFT) & 0xFF;
    return IM_COL32((int)(r0 + (r1 - r0) * t), (int)(g0 + (g1 - g0) * t),
                    (int)(b0 + (b1 - b0) * t), (int)(a0 + (a1 - a0) * t));
}

static void draw_top_specular_rim(ImDrawList *dl, ImVec2 a, ImVec2 b, float r, ImU32 col, float thickness) {
    float w = b.x - a.x, h = b.y - a.y;
    if (w <= 4.0f || h <= 4.0f) return;
    if (r >= 2.0f && w > 2.0f * r + 2.0f && h > 2.0f * r + 2.0f) {
        float ri = r - 1.0f;
        dl->PathClear();
        dl->PathArcTo(ImVec2(a.x + 1.0f + ri, a.y + 1.0f + ri), ri, IM_PI, IM_PI * 1.5f, 10);
        dl->PathArcTo(ImVec2(b.x - 1.0f - ri, a.y + 1.0f + ri), ri, IM_PI * 1.5f, IM_PI * 2.0f, 10);
        dl->PathStroke(col, ImDrawFlags_None, thickness);
    } else if (r <= 0.0f) {
        dl->AddLine(ImVec2(a.x, a.y + 0.5f), ImVec2(b.x, a.y + 0.5f), col, thickness);
    }
}

void glass_rect(ImDrawList *dl, ImVec2 a, ImVec2 b, float rounding, GlassKind kind, ImVec2 screen_origin,
                ImVec2 screen_size, float focus_x, bool drop_shadow) {
    float w = b.x - a.x, h = b.y - a.y;
    if (w <= 0.0f || h <= 0.0f) return;
    float r = (rounding > 0.0f) ? fminf(rounding, fminf(w, h) * 0.5f) : 0.0f;
    ImDrawFlags cf = (r > 0.0f) ? ImDrawFlags_RoundCornersAll : ImDrawFlags_RoundCornersNone;

    if (drop_shadow) {
        for (int i = 3; i >= 1; --i) {
            float d = (float)i * 4.5f * k;
            float sr = (r > 0.0f) ? (r + d * 0.35f) : 0.0f;
            ImDrawFlags scf = (sr > 0.0f) ? ImDrawFlags_RoundCornersAll : ImDrawFlags_RoundCornersNone;
            dl->AddRectFilled(ImVec2(a.x - d * 0.15f, a.y + d * 0.35f), ImVec2(b.x + d * 0.15f, b.y + d * 0.85f),
                              IM_COL32(4, 9, 11, 34 / i), sr, scf);
        }
    }
    glass_backdrop(dl, a, b, r, screen_origin, screen_size, focus_x);

    ImU32 fill = UI_RGBA(0x0E, 0x18, 0x1A, 0x70);
    ImU32 fill_bot = fill;
    ImU32 border = UI_RGBA(0xFF, 0xFF, 0xFF, 0x38);
    ImU32 spec_top = UI_RGBA(0xFF, 0xFF, 0xFF, 0x22);
    switch (kind) {
    case GLASS_HERO:
        fill = UI_RGBA(0x0E, 0x18, 0x1A, 0x70);
        fill_bot = UI_RGBA(0x0A, 0x12, 0x14, 0x82);
        border = UI_RGBA(0xFF, 0xFF, 0xFF, 0x3C);
        spec_top = UI_RGBA(0xFF, 0xFF, 0xFF, 0x28);
        break;
    case GLASS_PANEL:
        fill = UI_RGBA(0x0E, 0x18, 0x1A, 0x7E);
        fill_bot = UI_RGBA(0x0A, 0x12, 0x14, 0x8E);
        border = UI_RGBA(0xFF, 0xFF, 0xFF, 0x36);
        spec_top = UI_RGBA(0xFF, 0xFF, 0xFF, 0x1A);
        break;
    case GLASS_DOCK:
        fill = UI_RGBA(0x0A, 0x12, 0x14, 0x9E);
        fill_bot = UI_RGBA(0x08, 0x10, 0x12, 0xAE);
        border = UI_RGBA(0xFF, 0xFF, 0xFF, 0x29);
        spec_top = UI_RGBA(0xFF, 0xFF, 0xFF, 0x14);
        break;
    case GLASS_MODAL:
        fill = UI_RGBA(0x0A, 0x12, 0x14, 0xC4);
        fill_bot = UI_RGBA(0x08, 0x10, 0x12, 0xD0);
        border = UI_RGBA(0xFF, 0xFF, 0xFF, 0x42);
        spec_top = UI_RGBA(0xFF, 0xFF, 0xFF, 0x20);
        break;
    case GLASS_GOLD:
        fill = UI_RGBA(0xC9, 0xA4, 0x52, 0x8C);
        fill_bot = UI_RGBA(0x9C, 0x7B, 0x32, 0x9C);
        border = UI_RGBA(0xF2, 0xD8, 0x8E, 0xA8);
        spec_top = UI_RGBA(0xFF, 0xF5, 0xCC, 0x3A);
        break;
    case GLASS_MIST:
        fill = UI_RGBA(0xFF, 0xFF, 0xFF, 0x1E);
        fill_bot = UI_RGBA(0xDF, 0xEB, 0xE9, 0x14);
        border = UI_RGBA(0xFF, 0xFF, 0xFF, 0x42);
        spec_top = UI_RGBA(0xFF, 0xFF, 0xFF, 0x24);
        break;
    case GLASS_AMBER:
        fill = UI_RGBA(0xF2, 0xB8, 0x4B, 0x38);
        fill_bot = UI_RGBA(0xD4, 0x8C, 0x2A, 0x48);
        border = UI_RGBA(0xF2, 0xB8, 0x4B, 0x8A);
        spec_top = UI_RGBA(0xFF, 0xE8, 0xA8, 0x28);
        break;
    }

    ImU32 fill_mid = (fill == fill_bot) ? fill : lerp_col(fill, fill_bot, 0.45f);
    dl->AddRectFilled(a, b, fill_mid, r, cf);

    if (r > 0.0f && w > 4.0f && h >= 40.0f * k && h > 2.0f * r + 2.0f) {
        float r_in = fmaxf(0.0f, r - 1.0f);
        float top_end = fminf(b.y - 1.0f, a.y + 1.0f + fmaxf(fminf(h * 0.36f, 52.0f * k), 2.0f * r_in));
        dl->AddRectFilled(ImVec2(a.x + 1.0f, a.y + 1.0f), ImVec2(b.x - 1.0f, top_end), alpha(spec_top, 0.32f),
                          r_in, r_in > 0.0f ? ImDrawFlags_RoundCornersAll : ImDrawFlags_RoundCornersNone);
    }
    draw_top_specular_rim(dl, a, b, r, alpha(spec_top, 0.85f), fmaxf(1.0f, 1.05f * k));
    dl->AddRect(a, b, border, r, cf, fmaxf(1.0f, 1.0f * k * 0.55f));
}

// ------------------------------------------------------------------ Touch press & fade-out ripple
struct PressAnim {
    ImGuiID id;
    ImVec2 origin;
    float alpha;
    float hold_time;
    bool active;
    bool releasing;
};
static PressAnim g_press_anims[16];

void press_ripple_update(ImGuiID id, bool pressed_now, bool triggered, bool cancelled, ImVec2 touch_pos) {
    if (!id) return;
    float dt = ImGui::GetIO().DeltaTime;
    if (dt <= 0 || dt > 0.1f) dt = 1.0f / 60.0f;
    PressAnim *slot = NULL, *free_slot = NULL;
    for (int i = 0; i < 16; i++) {
        if (g_press_anims[i].id == id && g_press_anims[i].active) { slot = &g_press_anims[i]; break; }
        if (!g_press_anims[i].active && !free_slot) free_slot = &g_press_anims[i];
    }
    // Cancel immediately on scroll so scrolling never flashes a click highlight
    if (cancelled) {
        if (slot) {
            slot->alpha = 0.0f;
            slot->hold_time = 0.0f;
            slot->active = false;
            slot->releasing = false;
            slot->id = 0;
        }
        return;
    }
    if (pressed_now) {
        if (!slot) {
            slot = free_slot ? free_slot : &g_press_anims[0];
            slot->id = id;
            slot->origin = touch_pos;
            slot->alpha = 0.0f;
            slot->hold_time = 0.0f;
            slot->active = true;
        }
        slot->releasing = false;
        slot->hold_time += dt;
        // Defer pressed surface highlight ~75 ms on touch so quick scroll starts never flash
        bool defer = (ImGui::GetIO().MouseSource == ImGuiMouseSource_TouchScreen);
        if (!defer || slot->hold_time >= 0.075f || triggered) {
            slot->alpha = fminf(1.0f, slot->alpha + dt / 0.065f);
        }
        if (triggered) {
            if (slot->alpha < 0.65f) slot->alpha = 0.65f;
            slot->releasing = true;
        }
    } else if (slot) {
        if (triggered && slot->alpha < 0.65f) slot->alpha = 0.65f;
        slot->releasing = true;
        slot->alpha = fmaxf(0.0f, slot->alpha - dt / 0.13f);
        if (slot->alpha <= 0.001f) slot->active = false, slot->hold_time = 0.0f, slot->id = 0;
    } else if (triggered) {
        slot = free_slot ? free_slot : &g_press_anims[0];
        slot->id = id;
        slot->origin = touch_pos;
        slot->alpha = 0.70f;
        slot->hold_time = 0.08f;
        slot->active = true;
        slot->releasing = true;
    }
}

void press_ripple_draw(ImDrawList *dl, ImGuiID id, ImVec2 a, ImVec2 b, float rounding, bool warm_tint) {
    if (!id) return;
    float w = b.x - a.x, h = b.y - a.y;
    if (w <= 0.0f || h <= 0.0f) return;
    float r = (rounding > 0.0f) ? fminf(rounding, fminf(w, h) * 0.5f) : 0.0f;
    ImDrawFlags cf = (r > 0.0f) ? ImDrawFlags_RoundCornersAll : ImDrawFlags_RoundCornersNone;
    for (int i = 0; i < 16; i++) {
        const PressAnim &p = g_press_anims[i];
        if (!p.active || p.id != id || p.alpha <= 0.001f) continue;
        // Subtle, native-feeling pressed surface tint ease (no jarring expanding inner ripple ring)
        float e = p.alpha * p.alpha * (3.0f - 2.0f * p.alpha);
        ImU32 tint = warm_tint ? IM_COL32(246, 222, 148, (int)(38.0f * e))
                               : IM_COL32(255, 255, 255, (int)(26.0f * e));
        dl->AddRectFilled(a, b, tint, r, cf);
        break;
    }
}

// ------------------------------------------------------------------ focus
bool nav_focused(void) { return ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible; }

void focus_ring(ImDrawList *dl, ImVec2 a, ImVec2 b, float r) {
    float o = 3 * k + 1.5f * k;
    dl->AddRect(ImVec2(a.x - o, a.y - o), ImVec2(b.x + o, b.y + o), col::focus, r + o, 0, 2.5f * k);
}

// ------------------------------------------------------------------ the Discord pill
// The logo (Discord's mark, its 127 x 96 outline with the arcs as curves), w pixels wide, centred on c; eyes in `eyes`
static void discord_logo(ImDrawList *dl, ImVec2 c, float w, ImU32 body, ImU32 eyes) {
    float s = w / 127.14f;
    ImVec2 o(c.x - 63.57f * s, c.y - 48.18f * s);
    auto P = [&](float x, float y) { return ImVec2(o.x + x * s, o.y + y * s); };
    dl->PathLineTo(P(107.7f, 8.07f));
    dl->PathBezierQuadraticCurveTo(P(95, 3), P(81.47f, 0));
    dl->PathLineTo(P(78.11f, 6.83f));
    dl->PathBezierQuadraticCurveTo(P(63.57f, 4.65f), P(49, 6.83f));
    dl->PathLineTo(P(45.64f, 0));
    dl->PathBezierQuadraticCurveTo(P(32.2f, 3), P(19.39f, 8.09f));
    dl->PathBezierCubicCurveTo(P(2.79f, 32.65f), P(-1.71f, 56.6f), P(0.54f, 80.21f));
    dl->PathBezierQuadraticCurveTo(P(14.5f, 91), P(32.71f, 96.36f));
    dl->PathLineTo(P(39.6f, 85.25f));
    dl->PathLineTo(P(28.75f, 80.07f));
    dl->PathLineTo(P(31.41f, 78.07f));
    dl->PathBezierQuadraticCurveTo(P(63.57f, 92.4f), P(95.73f, 78.07f));
    dl->PathLineTo(P(98.39f, 80.07f));
    dl->PathLineTo(P(87.52f, 85.26f));
    dl->PathLineTo(P(94.41f, 96.36f));
    dl->PathBezierQuadraticCurveTo(P(112.6f, 91), P(126.6f, 80.22f));
    dl->PathBezierCubicCurveTo(P(129.24f, 52.84f), P(122.09f, 29.11f), P(107.7f, 8.07f));
    dl->_Path.pop_back();  // (back at the start: the outline closes itself)
    // (traced anticlockwise on screen; ImGui's anti-aliased fill wants clockwise, or the edge comes out hard)
    for (int i = 0, j = dl->_Path.Size - 1; i < j; i++, j--) ImSwap(dl->_Path[i], dl->_Path[j]);
    dl->PathFillConcave(body);
    dl->AddEllipseFilled(P(42.45f, 53), ImVec2(11.4f * s, 12.7f * s), eyes);
    dl->AddEllipseFilled(P(84.69f, 53), ImVec2(11.4f * s, 12.7f * s), eyes);
}

static const ImU32 k_blurple = UI_RGBA(0x58, 0x65, 0xF2, 0xFF), k_blurple_hover = UI_RGBA(0x6D, 0x78, 0xF5, 0xFF);

ImVec2 discord_size(float h) {
    SizeOverride so(15);
    return ImVec2(h * 0.4f + h * 0.62f + 8 * k + text_size(F_BUTTON, "Discord").x + h * 0.4f, h);
}

bool discord_button(ImVec2 p, float h) {
    ImVec2 sz = discord_size(h), b(p.x + sz.x, p.y + h);
    // (the touch area at least 48 tall, the pill centred in it)
    float th = fmaxf(h, 48 * k);
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y - (th - h) * 0.5f));
    ImGui::PushStyleColor(ImGuiCol_NavCursor, 0);
    bool hit = ImGui::InvisibleButton("##discord", ImVec2(sz.x, th), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    bool foc = nav_focused(), hov = ImGui::IsItemHovered() || ImGui::IsItemActive();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImU32 fill = hov ? k_blurple_hover : k_blurple;
    dl->AddRectFilled(p, b, fill, h * 0.5f);
    float lw = h * 0.62f, cy = p.y + h * 0.5f;
    discord_logo(dl, ImVec2(p.x + h * 0.4f + lw * 0.5f, cy), lw, IM_COL32_WHITE, fill);
    SizeOverride so(15);
    text(dl, F_BUTTON, ImVec2(p.x + h * 0.4f + lw + 8 * k, cy - size(F_BUTTON) * 0.5f), IM_COL32_WHITE, "Discord");
    if (foc) focus_ring(dl, p, b, h * 0.5f);
    return hit;
}

// ------------------------------------------------------------------ buttons
static const float k_btn_h = 50, k_footer_h = 46;

ImVec2 button_size(const char *label, ButtonKind kind, Icon ic) {
    const char *t = tr(label);
    bool foot = kind == B_BACK || kind == B_SUBTLE;
    float padx = foot ? 18 : 22, w = text_size(F_BUTTON, t).x + 2 * padx * k;
    if (ic != I_NONE) w += (20 + 9) * k;
    return ImVec2(ceilf(w), (foot ? k_footer_h : k_btn_h) * k);
}

bool button(const char *label, ButtonKind kind, Icon ic, bool icon_after, bool disabled, float min_w) {
    const char *t = tr(label);
    ImVec2 sz = button_size(label, kind, ic);
    if (min_w > sz.x) sz.x = min_w;
    ImGui::PushID(label);
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::BeginDisabled(disabled);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, 0);
    bool clicked = ImGui::InvisibleButton("##b", sz, ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    ImGuiID bid = ImGui::GetItemID();
    bool foc = nav_focused(), held = ImGui::IsItemActive() && !disabled;
    bool hov = ImGui::IsItemHovered() && ImGui::GetIO().MouseSource == ImGuiMouseSource_Mouse && !disabled;
    ImGui::EndDisabled();
    bool scroll_cancel = ::opt_touch_scroll_active();
    if (scroll_cancel) clicked = false;
    press_ripple_update(bid, held, clicked, scroll_cancel, ImGui::GetIO().MousePos);

    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 b(a.x + sz.x, a.y + sz.y);
    float r = 12 * k, al = disabled ? 0.42f : 1.0f;
    ImU32 fill = 0, border = 0, text_c = col::text_primary;
    switch (kind) {
    case B_PRIMARY:
        fill = UI_RGBA(0xC9, 0xA4, 0x52, 0xB8);
        border = UI_RGBA(0xF2, 0xD8, 0x8E, 0xB0);
        text_c = UI_RGBA(0xFF, 0xFC, 0xF0, 0xFF);
        break;
    case B_SECONDARY:
        fill = col::secondary_fill;
        border = col::secondary_border;
        text_c = col::secondary_text;
        break;
    case B_DANGER:
        fill = col::danger_fill;
        border = col::danger_border;
        text_c = col::danger_text;
        break;
    case B_BACK:
        fill = col::footer_back_fill;
        border = col::secondary_border;
        text_c = col::footer_back_text;
        break;
    case B_SUBTLE:
        fill = UI_RGBA(0xFF, 0xFF, 0xFF, 0x0C);
        border = UI_RGBA(0xE2, 0xC3, 0x75, 0x50);
        text_c = col::footer_subtle;
        break;
    }
    if (fill) dl->AddRectFilled(a, b, alpha(fill, al), r, ImDrawFlags_RoundCornersAll);
    if (fill && !disabled) {
        draw_top_specular_rim(dl, a, b, r, IM_COL32(255, 255, 255, kind == B_PRIMARY ? 64 : 36), fmaxf(1.0f, 1.05f * k));
    }
    if (hov) dl->AddRectFilled(a, b, IM_COL32(255, 255, 255, 16), r, ImDrawFlags_RoundCornersAll);
    press_ripple_draw(dl, bid, a, b, r, kind == B_PRIMARY);
    if (border) dl->AddRect(a, b, alpha(border, al), r, ImDrawFlags_RoundCornersAll, fmaxf(1, k * 0.6f));
    float tw = text_size(F_BUTTON, t).x, iw = ic != I_NONE ? (20 + 9) * k : 0;
    float x = a.x + (sz.x - tw - iw) * 0.5f, cy = a.y + sz.y * 0.5f;
    ImU32 itint = alpha(IM_COL32_WHITE, al);
    if (ic != I_NONE && !icon_after) icon(dl, ic, ImVec2(x + 10 * k, cy), 20, itint), x += iw;
    text(dl, F_BUTTON, ImVec2(x, cy - size(F_BUTTON) * 0.5f), alpha(text_c, al), t);
    if (ic != I_NONE && icon_after) icon(dl, ic, ImVec2(x + tw + 9 * k + 10 * k, cy), 20, itint);
    if (foc) focus_ring(dl, a, b, r);
    ImGui::PopID();
    return clicked && !disabled;
}

// (.actions: flex, gap 12, wrapping, margin-top 15)
static float g_ax0, g_ax, g_ay, g_aright, g_arow;
void actions_begin(void) {
    ImGui::Dummy(ImVec2(0, 15 * k));
    ImVec2 p = ImGui::GetCursorScreenPos();
    g_ax0 = g_ax = p.x, g_ay = p.y, g_aright = p.x + ImGui::GetContentRegionAvail().x, g_arow = 0;
}
void actions_next(const char *label, ButtonKind kind, Icon ic) {
    ImVec2 sz = button_size(label, kind, ic);
    if (g_ax > g_ax0 && g_ax + sz.x > g_aright) g_ax = g_ax0, g_ay += g_arow + 12 * k, g_arow = 0;
    ImGui::SetCursorScreenPos(ImVec2(g_ax, g_ay));
    g_ax += sz.x + 12 * k, g_arow = fmaxf(g_arow, sz.y);
}
void actions_end(void) {
    ImGui::SetCursorScreenPos(ImVec2(g_ax0, g_ay + g_arow));
    ImGui::Dummy(ImVec2(0, 0));
}

// ------------------------------------------------------------------ notices, badges
void notice(const char *t, bool error) {
    t = tr(t);
    float w = ImGui::GetContentRegionAvail().x, px = 18 * k, py = 16 * k;
    ImVec2 a = ImGui::GetCursorScreenPos();
    float th = text_size(F_NOTICE, t, w - 2 * px, 1.55f).y;
    ImVec2 b(a.x + w, a.y + th + 2 * py);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    glass_backdrop(dl, a, b, 14 * k);
    dl->AddRectFilled(a, b, error ? col::error_fill : col::notice_fill, 14 * k, ImDrawFlags_RoundCornersAll);
    dl->AddRect(a, b, error ? col::error_border : col::notice_border, 14 * k, ImDrawFlags_RoundCornersAll, fmaxf(1, k * 0.6f));
    text(dl, F_NOTICE, ImVec2(a.x + px, a.y + py), error ? col::error_text : col::notice_text, t, w - 2 * px, 1.55f);
    ImGui::Dummy(ImVec2(w, b.y - a.y));
    ImGui::Dummy(ImVec2(0, 18 * k - ImGui::GetStyle().ItemSpacing.y));
}

ImVec2 badge(ImDrawList *dl, ImVec2 p, const char *t, bool draw) {
    std::string up = ui_upper(tr(t));
    ImVec2 ts = text_size(F_BADGE, up.c_str(), 0, 0, 1);
    ImVec2 sz(ts.x + 20 * k, ts.y + 14 * k);
    if (draw) {
        dl->AddRectFilled(p, ImVec2(p.x + sz.x, p.y + sz.y), col::tag_fill, 999.0f, ImDrawFlags_RoundCornersAll);
        dl->AddRect(p, ImVec2(p.x + sz.x, p.y + sz.y), col::tag_border, 999.0f, ImDrawFlags_RoundCornersAll, fmaxf(1, k * 0.55f));
        text(dl, F_BADGE, ImVec2(p.x + 10 * k, p.y + 7 * k), col::tag_text, up.c_str(), 0, 0, 1);
    }
    return sz;
}

// ------------------------------------------------------------------ modals (Liquid Glass)
static int g_modal_depth;
bool modal_begin(const char *id, float max_w_dp) {
    ImGuiIO &io = ImGui::GetIO();
    ImVec4 in = insets();
    float avail_w = io.DisplaySize.x - in.x - in.z, avail_h = io.DisplaySize.y - in.y - in.w;
    float w = fminf(max_w_dp * k, avail_w - 28 * k);
    ImGui::SetNextWindowPos(ImVec2(in.x + avail_w * 0.5f, in.y + avail_h * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0), ImVec2(w, avail_h * 0.88f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, col::modal_backdrop);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 22 * k);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(26 * k, 24 * k));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12 * k, 0));
    bool open = ImGui::BeginPopupModal(id, NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                                                    ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(5);
    ImGui::PopStyleColor(4);
    if (open) {
        g_modal_depth++;
        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
        glass_rect(dl, wp, ImVec2(wp.x + ws.x, wp.y + ws.y), 22 * k, GLASS_MODAL, ImVec2(0, 0), io.DisplaySize,
                   kDefaultBgFocusX, false);
    }
    return open;
}
void modal_end(void) {
    g_modal_depth--;
    ImGui::EndPopup();
}
void modal_title(const char *t) {
    t = tr(t);
    float w = ImGui::GetContentRegionAvail().x;
    ImVec2 p = ImGui::GetCursorScreenPos();
    float h = text(ImGui::GetWindowDrawList(), F_MODAL_TITLE, p, col::modal_text, t, w);
    ImGui::Dummy(ImVec2(w, h + 12 * k));
}
void modal_body(const char *t) {
    t = tr(t);
    float w = ImGui::GetContentRegionAvail().x;
    ImVec2 p = ImGui::GetCursorScreenPos();
    // (dialog p: 16 px at line height 1.6, margin 1em above and below)
    float h = text(ImGui::GetWindowDrawList(), F_VALUE, p, col::modal_body, t, w, 1.6f * 16 / 17);
    ImGui::Dummy(ImVec2(w, h + 16 * k));
}

int confirm(const char *id, const char *title, const char *body, const char *yes, bool danger) {
    int r = 0;
    if (!modal_begin(id)) return 0;
    modal_title(title);
    modal_body(body);
    ImGui::Dummy(ImVec2(0, 4 * k));
    if (button("Cancel", B_SECONDARY)) r = -1;
    ImGui::SameLine(0, 12 * k);
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    if (button(yes, danger ? B_DANGER : B_PRIMARY)) r = 1;
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) r = -1;
    if (r) ImGui::CloseCurrentPopup();
    modal_end();
    return r;
}

// ------------------------------------------------------------------ toast
static std::string g_toast;
static double g_toast_at;
void toast(const char *t) { g_toast = tr(t), g_toast_at = ImGui::GetTime(); }
void toast_draw(void) {
    if (g_toast.empty()) return;
    double age = ImGui::GetTime() - g_toast_at;
    if (age > 3.2 + 0.2) { g_toast.clear(); return; }
    float a = age < 0.2 ? (float)(age / 0.2) : age > 3.2 ? (float)(1 - (age - 3.2) / 0.2) : 1;
    ImGuiIO &io = ImGui::GetIO();
    ImVec4 in = insets();
    ImVec2 ts = text_size(F_VALUE, g_toast.c_str(), fminf(600 * k, io.DisplaySize.x * 0.8f));
    ImVec2 sz(ts.x + 48 * k, ts.y + 30 * k);
    ImVec2 p((io.DisplaySize.x - sz.x) * 0.5f, io.DisplaySize.y - in.w - 32 * k - sz.y);
    ImVec2 b(p.x + sz.x, p.y + sz.y);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(p, b, alpha(col::toast_fill, a), 14 * k, ImDrawFlags_RoundCornersAll);
    dl->AddRect(p, b, alpha(col::modal_border, a), 14 * k, ImDrawFlags_RoundCornersAll, fmaxf(1, k * 0.6f));
    text(dl, F_VALUE, ImVec2(p.x + 24 * k, p.y + 15 * k), alpha(col::toast_text, a), g_toast.c_str(), ts.x + 1);
}

}  // namespace ui
