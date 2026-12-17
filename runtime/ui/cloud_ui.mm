#include "cloud_ui.h"

#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <vector>

#include "imgui_internal.h"
#include "ui_theme.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_NO_STDIO
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#include "stb_image.h"

extern "C" {
#include "../config_hot.h"
#include "../cloud/cloud_auth.h"
#include "../cloud/cloud_sync.h"
#include "../cloud/cloud_util.h"
#include "../platform.h"
uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);
}

// Decoded background pixel cache (kept across reboots; Vulkan textures re-uploaded per ImGui context)
static std::vector<uint8_t> g_bg_rgba;
static std::vector<uint8_t> g_bg_blur_rgba;
static int g_bg_w = 0, g_bg_h = 0;
static int g_blur_w = 0, g_blur_h = 0;
static bool g_bg_decoded = false;
static uint64_t g_bg_tex = 0;
static uint64_t g_bg_blur_tex = 0;

static bool g_account_popover_open = false;
static uint64_t g_copy_flash_ns = 0;
static bool g_skip_sync_requested = false;

enum CloudHitId {
    CLOUD_HIT_NONE = 0,
    CLOUD_HIT_PILL,
    CLOUD_HIT_POP_PANEL,
    CLOUD_HIT_POP_SIGNIN,
    CLOUD_HIT_POP_SYNC,
    CLOUD_HIT_POP_LOGOUT,
    CLOUD_HIT_LOGIN_SIGNIN,
    CLOUD_HIT_LOGIN_OFFLINE,
    CLOUD_HIT_LOGIN_OPEN,
    CLOUD_HIT_LOGIN_CANCEL,
    CLOUD_HIT_MODAL_USE_CLOUD,
    CLOUD_HIT_MODAL_KEEP_LOCAL,
    CLOUD_HIT_MODAL_SKIP_SYNC,
    CLOUD_HIT_COUNT
};

struct CloudHitRect {
    float x0, y0, x1, y1;
    bool active;
};

static CloudHitRect g_hit_rects[CLOUD_HIT_COUNT];
static int g_touch_hit = CLOUD_HIT_NONE;
static SDL_FingerID g_touch_fid = 0;
static bool g_touch_down = false;
static int g_mouse_hit = CLOUD_HIT_NONE;
static bool g_mouse_down = false;
static uint64_t g_touch_swallow_until_ms = 0;

static void cloud_set_rect(CloudHitId id, ImVec2 p0, ImVec2 p1) {
    g_hit_rects[id] = {p0.x, p0.y, p1.x, p1.y, true};
}
static void cloud_clear_login_rects(void) {
    for (int i = CLOUD_HIT_LOGIN_SIGNIN; i <= CLOUD_HIT_LOGIN_CANCEL; ++i) g_hit_rects[i].active = false;
}
static void cloud_clear_pill_rects(void) {
    for (int i = CLOUD_HIT_PILL; i <= CLOUD_HIT_POP_LOGOUT; ++i) g_hit_rects[i].active = false;
}
static void cloud_clear_modal_rects(void) {
    for (int i = CLOUD_HIT_MODAL_USE_CLOUD; i <= CLOUD_HIT_MODAL_SKIP_SYNC; ++i) g_hit_rects[i].active = false;
}
static bool cloud_rect_contains(const CloudHitRect &r, float x, float y, float pad) {
    return r.active && x >= r.x0 - pad && x <= r.x1 + pad && y >= r.y0 - pad && y <= r.y1 + pad;
}
static int cloud_pick_hit(float sx, float sy, bool pill_visible, bool login_active, bool conflict_active, bool wait_active) {
    if (conflict_active) {
        if (cloud_rect_contains(g_hit_rects[CLOUD_HIT_MODAL_USE_CLOUD], sx, sy, 6.0f)) return CLOUD_HIT_MODAL_USE_CLOUD;
        if (cloud_rect_contains(g_hit_rects[CLOUD_HIT_MODAL_KEEP_LOCAL], sx, sy, 6.0f)) return CLOUD_HIT_MODAL_KEEP_LOCAL;
        return CLOUD_HIT_NONE;
    }
    if (wait_active) {
        if (cloud_rect_contains(g_hit_rects[CLOUD_HIT_MODAL_SKIP_SYNC], sx, sy, 6.0f)) return CLOUD_HIT_MODAL_SKIP_SYNC;
        return CLOUD_HIT_NONE;
    }
    if (login_active) {
        if (cloud_rect_contains(g_hit_rects[CLOUD_HIT_LOGIN_OPEN], sx, sy, 6.0f)) return CLOUD_HIT_LOGIN_OPEN;
        if (cloud_rect_contains(g_hit_rects[CLOUD_HIT_LOGIN_CANCEL], sx, sy, 8.0f)) return CLOUD_HIT_LOGIN_CANCEL;
        if (cloud_rect_contains(g_hit_rects[CLOUD_HIT_LOGIN_SIGNIN], sx, sy, 6.0f)) return CLOUD_HIT_LOGIN_SIGNIN;
        if (cloud_rect_contains(g_hit_rects[CLOUD_HIT_LOGIN_OFFLINE], sx, sy, 10.0f)) return CLOUD_HIT_LOGIN_OFFLINE;
        return CLOUD_HIT_NONE;
    }
    if (pill_visible) {
        if (g_account_popover_open) {
            if (cloud_rect_contains(g_hit_rects[CLOUD_HIT_POP_SIGNIN], sx, sy, 6.0f)) return CLOUD_HIT_POP_SIGNIN;
            if (cloud_rect_contains(g_hit_rects[CLOUD_HIT_POP_SYNC], sx, sy, 6.0f)) return CLOUD_HIT_POP_SYNC;
            if (cloud_rect_contains(g_hit_rects[CLOUD_HIT_POP_LOGOUT], sx, sy, 6.0f)) return CLOUD_HIT_POP_LOGOUT;
            if (cloud_rect_contains(g_hit_rects[CLOUD_HIT_POP_PANEL], sx, sy, 2.0f)) return CLOUD_HIT_POP_PANEL;
        }
        if (cloud_rect_contains(g_hit_rects[CLOUD_HIT_PILL], sx, sy, 8.0f)) return CLOUD_HIT_PILL;
    }
    return CLOUD_HIT_NONE;
}
static void cloud_trigger_action(int hit, bool *out_open_login) {
    CloudAuthStatus ast;
    CloudSyncStatus sst;
    cloud_auth_get_status(&ast);
    cloud_sync_get_status(&sst);
    switch (hit) {
    case CLOUD_HIT_PILL:
        if (ast.state != CLOUD_AUTH_SIGNED_IN) {
            g_account_popover_open = false;
            cloud_auth_set_offline_mode(false);
            cloud_auth_start_device_flow();
            if (out_open_login) *out_open_login = true;
            fprintf(stderr, "[ratio-touch] cloud_ui pill -> cleared offline, started device flow\n");
        } else {
            g_account_popover_open = !g_account_popover_open;
        }
        break;
    case CLOUD_HIT_POP_SIGNIN:
        g_account_popover_open = false;
        cloud_auth_set_offline_mode(false);
        cloud_auth_start_device_flow();
        if (out_open_login) *out_open_login = true;
        fprintf(stderr, "[ratio-touch] cloud_ui pop_signin -> cleared offline, started device flow\n");
        break;
    case CLOUD_HIT_POP_SYNC:
        if (!sst.busy) cloud_sync_trigger_manual_sync();
        break;
    case CLOUD_HIT_POP_LOGOUT:
        g_account_popover_open = false;
        cloud_auth_sign_out();
        if (out_open_login) *out_open_login = true;
        break;
    case CLOUD_HIT_LOGIN_SIGNIN:
        cloud_auth_set_offline_mode(false);
        cloud_auth_start_device_flow();
        break;
    case CLOUD_HIT_LOGIN_OFFLINE:
        cloud_auth_set_offline_mode(true);
        break;
    case CLOUD_HIT_LOGIN_OPEN:
        SDL_SetClipboardText(ast.user_code);
        SDL_OpenURL(ast.verification_uri);
        g_copy_flash_ns = plat_now_ns();
        break;
    case CLOUD_HIT_LOGIN_CANCEL:
        cloud_auth_cancel_device_flow();
        break;
    case CLOUD_HIT_MODAL_USE_CLOUD:
        cloud_sync_resolve_conflict(true);
        break;
    case CLOUD_HIT_MODAL_KEEP_LOCAL:
        cloud_sync_resolve_conflict(false);
        break;
    case CLOUD_HIT_MODAL_SKIP_SYNC:
        g_skip_sync_requested = true;
        break;
    default:
        break;
    }
}

bool cloud_ui_handle_event(const SDL_Event *e, ImVec2 ds, bool pill_visible,
                           bool login_screen_active, bool *out_open_login) {
    if (out_open_login) *out_open_login = false;
    if (!e || ds.x <= 1.0f || ds.y <= 1.0f) return false;

    CloudSyncStatus sst;
    cloud_sync_get_status(&sst);
    bool conflict_active = (!login_screen_active && sst.state == CLOUD_SYNC_CONFLICT);
    bool wait_active = (!login_screen_active && !conflict_active && g_hit_rects[CLOUD_HIT_MODAL_SKIP_SYNC].active);

    if (e->type == SDL_EVENT_FINGER_DOWN || e->type == SDL_EVENT_FINGER_UP ||
        e->type == SDL_EVENT_FINGER_MOTION || e->type == SDL_EVENT_FINGER_CANCELED) {
        float sx = e->tfinger.x * ds.x;
        float sy = e->tfinger.y * ds.y;
        uint64_t now_ms = SDL_GetTicks();
        if (e->type == SDL_EVENT_FINGER_DOWN) {
            int hit = cloud_pick_hit(sx, sy, pill_visible, login_screen_active, conflict_active, wait_active);
            fprintf(stderr, "[ratio-touch] cloud_ui finger DOWN norm=(%.3f,%.3f) ds=(%.0f,%.0f) -> (%.1f,%.1f) hit=%d pill_vis=%d login=%d\n",
                    e->tfinger.x, e->tfinger.y, ds.x, ds.y, sx, sy, hit, (int)pill_visible, (int)login_screen_active);
            if (hit != CLOUD_HIT_NONE) {
                g_touch_down = true;
                g_touch_fid = e->tfinger.fingerID;
                g_touch_hit = hit;
                g_touch_swallow_until_ms = now_ms + 300;
                return true;
            }
            g_touch_swallow_until_ms = 0;
            if (pill_visible && g_account_popover_open) {
                g_account_popover_open = false;
            }
            return false;
        }
        if (g_touch_down && e->tfinger.fingerID == g_touch_fid) {
            g_touch_swallow_until_ms = now_ms + 250;
            if (e->type == SDL_EVENT_FINGER_MOTION) return true;
            int hit_down = g_touch_hit;
            g_touch_down = false;
            g_touch_hit = CLOUD_HIT_NONE;
            if (e->type == SDL_EVENT_FINGER_UP) {
                int hit_up = cloud_pick_hit(sx, sy, pill_visible, login_screen_active, conflict_active, wait_active);
                fprintf(stderr, "[ratio-touch] cloud_ui finger UP norm=(%.3f,%.3f) -> (%.1f,%.1f) hit_down=%d hit_up=%d\n",
                        e->tfinger.x, e->tfinger.y, sx, sy, hit_down, hit_up);
                if (hit_up == hit_down && hit_up != CLOUD_HIT_NONE && hit_up != CLOUD_HIT_POP_PANEL) {
                    cloud_trigger_action(hit_up, out_open_login);
                }
            }
            return true;
        }
        return false;
    }

    if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN || e->type == SDL_EVENT_MOUSE_BUTTON_UP ||
        e->type == SDL_EVENT_MOUSE_MOTION) {
        SDL_MouseID mid = (e->type == SDL_EVENT_MOUSE_MOTION) ? e->motion.which : e->button.which;
        if (mid == SDL_TOUCH_MOUSEID) {
            if (g_touch_down || SDL_GetTicks() < g_touch_swallow_until_ms) return true;
            return false;
        }
        if (e->type == SDL_EVENT_MOUSE_MOTION) return false;
        float sx = e->button.x, sy = e->button.y;
        if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN && e->button.button == SDL_BUTTON_LEFT) {
            int hit = cloud_pick_hit(sx, sy, pill_visible, login_screen_active, conflict_active, wait_active);
            fprintf(stderr, "[ratio-touch] cloud_ui mouse DOWN ds=(%.0f,%.0f) pos=(%.1f,%.1f) hit=%d\n",
                    ds.x, ds.y, sx, sy, hit);
            if (hit != CLOUD_HIT_NONE) {
                g_mouse_down = true;
                g_mouse_hit = hit;
                return true;
            }
            if (pill_visible && g_account_popover_open) {
                g_account_popover_open = false;
            }
            return false;
        }
        if (g_mouse_down && e->type == SDL_EVENT_MOUSE_BUTTON_UP && e->button.button == SDL_BUTTON_LEFT) {
            int hit_down = g_mouse_hit;
            g_mouse_down = false;
            g_mouse_hit = CLOUD_HIT_NONE;
            int hit_up = cloud_pick_hit(sx, sy, pill_visible, login_screen_active, conflict_active, wait_active);
            if (hit_up == hit_down && hit_up != CLOUD_HIT_NONE && hit_up != CLOUD_HIT_POP_PANEL) {
                cloud_trigger_action(hit_up, out_open_login);
            }
            return true;
        }
    }
    return false;
}

static void kawase_box_pass(const uint8_t *src, uint8_t *dst, int w, int h, int radius) {
    // Separable fast box blur approximation per Kawase step
    std::vector<uint8_t> tmp((size_t)w * h * 4);
    int div = radius * 2 + 1;
    for (int y = 0; y < h; ++y) {
        const uint8_t *row = src + (size_t)y * w * 4;
        uint8_t *trow = tmp.data() + (size_t)y * w * 4;
        int sr = 0, sg = 0, sb = 0, sa = 0;
        for (int k = -radius; k <= radius; ++k) {
            int cx = k < 0 ? 0 : (k >= w ? w - 1 : k);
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
        for (int k = -radius; k <= radius; ++k) {
            int cy = k < 0 ? 0 : (k >= h ? h - 1 : k);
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
    int dw = sw / 4; if (dw < 64) dw = 64;
    int dh = sh / 4; if (dh < 64) dh = 64;
    g_blur_w = dw;
    g_blur_h = dh;
    g_bg_blur_rgba.resize((size_t)dw * dh * 4);
    for (int y = 0; y < dh; ++y) {
        int sy = (y * sh) / dh;
        for (int x = 0; x < dw; ++x) {
            int sx = (x * sw) / dw;
            const uint8_t *p = src + ((size_t)sy * sw + sx) * 4;
            uint8_t *d = g_bg_blur_rgba.data() + ((size_t)y * dw + x) * 4;
            d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = 255;
        }
    }
    std::vector<uint8_t> scratch((size_t)dw * dh * 4);
    const int passes[] = {2, 4, 6, 9};
    for (int r : passes) {
        kawase_box_pass(g_bg_blur_rgba.data(), scratch.data(), dw, dh, r);
        g_bg_blur_rgba.swap(scratch);
    }
}

static void ensure_login_textures(void) {
    if (!g_bg_decoded) {
        g_bg_decoded = true;
        char hot_bg[1100], ui_dir[1100];
        const char *hub = config_hotfix_dir();
        snprintf(ui_dir, sizeof ui_dir, "%s/ui_assets", hub);
        snprintf(hot_bg, sizeof hot_bg, "%s/login_bg.jpg", ui_dir);

        const char *sd_candidates[] = {"/sdcard/Download/l1.jpg", "/storage/emulated/0/Download/l1.jpg"};
        const char *sd_src = NULL;
        struct stat st_sd = {};
        for (const char *c : sd_candidates) {
            if (stat(c, &st_sd) == 0 && S_ISREG(st_sd.st_mode) && st_sd.st_size > 0) {
                sd_src = c;
                break;
            }
        }
        // Keep hotfix ui_assets/login_bg.jpg synced with /sdcard/Download/l1.jpg if updated
        if (sd_src) {
            struct stat st_hot = {};
            bool need_copy = (stat(hot_bg, &st_hot) != 0 || st_hot.st_size != st_sd.st_size || st_sd.st_mtime > st_hot.st_mtime);
            if (need_copy) {
                cloud_mkdirs(ui_dir, 0775);
                size_t rlen = 0;
                uint8_t *raw = cloud_read_file(sd_src, 16u << 20, &rlen);
                if (raw) {
                    if (cloud_write_file_atomic(hot_bg, raw, rlen, 0664)) {
                        fprintf(stderr, "[cloud-ui] staged %s -> %s (%zu bytes)\n", sd_src, hot_bg, rlen);
                    }
                    free(raw);
                }
            }
        }

        char res_bg[1100] = "";
        if (const char *rdir = getenv("LARECOMP_RES_DIR")) snprintf(res_bg, sizeof res_bg, "%s/ui_assets/login_bg.jpg", rdir);
        const char *try_paths[] = {hot_bg, res_bg, "/sdcard/Download/l1.jpg", "/storage/emulated/0/Download/l1.jpg"};
        for (const char *p : try_paths) {
            size_t flen = 0;
            uint8_t *fbytes = cloud_read_file(p, 32u << 20, &flen);
            if (!fbytes) continue;
            int w = 0, h = 0, comp = 0;
            uint8_t *px = stbi_load_from_memory(fbytes, (int)flen, &w, &h, &comp, 4);
            free(fbytes);
            if (px && w > 0 && h > 0) {
                g_bg_w = w;
                g_bg_h = h;
                g_bg_rgba.assign(px, px + (size_t)w * h * 4);
                stbi_image_free(px);
                build_kawase_backdrop(g_bg_rgba.data(), w, h);
                fprintf(stderr, "[cloud-ui] loaded login background %dx%d from %s\n", w, h, p);
                break;
            }
            if (px) stbi_image_free(px);
        }
    }

    if (!g_bg_tex && !g_bg_rgba.empty() && g_bg_w > 0 && g_bg_h > 0) {
        g_bg_tex = vk_imgui_texture_rgba(g_bg_rgba.data(), g_bg_w, g_bg_h);
    }
    if (!g_bg_blur_tex && !g_bg_blur_rgba.empty() && g_blur_w > 0 && g_blur_h > 0) {
        g_bg_blur_tex = vk_imgui_texture_rgba(g_bg_blur_rgba.data(), g_blur_w, g_blur_h);
    }
}

void cloud_ui_shutdown(void) {
    g_bg_tex = 0;
    g_bg_blur_tex = 0;
}

static void compute_aspect_fill_uvs(ImVec2 ds, int iw, int ih, float scale, ImVec2 *uv0, ImVec2 *uv1) {
    if (iw <= 0 || ih <= 0 || ds.x <= 0 || ds.y <= 0) {
        *uv0 = ImVec2(0, 0);
        *uv1 = ImVec2(1, 1);
        return;
    }
    float ia = (float)iw / (float)ih;
    float wa = ds.x / ds.y;
    float u_span = 1.0f, v_span = 1.0f;
    if (wa > ia) v_span = ia / wa;
    else u_span = wa / ia;
    u_span /= scale;
    v_span /= scale;
    uv0->x = 0.5f - u_span * 0.5f;
    uv0->y = 0.5f - v_span * 0.5f;
    uv1->x = 0.5f + u_span * 0.5f;
    uv1->y = 0.5f + v_span * 0.5f;
}

static void draw_radial_emerald_bloom(ImDrawList *dl, ImVec2 c, float rx, float ry, float max_alpha) {
    const int rings = 7;
    for (int i = rings; i >= 1; --i) {
        float t = (float)i / (float)rings;
        float a = max_alpha * (1.0f - t) * (1.0f - t);
        if (a < 1.0f) continue;
        dl->AddEllipseFilled(c, ImVec2(rx * t, ry * t), IM_COL32(88, 255, 184, (int)a), 0.0f, 36);
    }
}

static void draw_frosted_obsidian_card(ImDrawList *dl, ImVec2 ds, ImVec2 uv0, ImVec2 uv1,
                                       ImVec2 a, ImVec2 b, float rounding) {
    // 1. Soft radial emerald ambient bloom behind the glass panel (#58FFB8)
    draw_radial_emerald_bloom(dl, ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f),
                              (b.x - a.x) * 0.72f, (b.y - a.y) * 0.72f, 24.0f);

    // 2. Soft drop shadow
    for (int i = 3; i >= 1; --i) {
        float d = (float)i * 6.0f;
        dl->AddRectFilled(ImVec2(a.x - d * 0.3f, a.y + d * 0.4f),
                          ImVec2(b.x + d * 0.3f, b.y + d),
                          IM_COL32(2, 6, 5, 42 / i), rounding + d * 0.5f);
    }

    // 3. Real downsampled Kawase blurred backdrop mapped 1:1 to screen UVs behind the card
    if (g_bg_blur_tex && ds.x > 0 && ds.y > 0) {
        ImVec2 cuv0(uv0.x + (uv1.x - uv0.x) * (a.x / ds.x),
                    uv0.y + (uv1.y - uv0.y) * (a.y / ds.y));
        ImVec2 cuv1(uv0.x + (uv1.x - uv0.x) * (b.x / ds.x),
                    uv0.y + (uv1.y - uv0.y) * (b.y / ds.y));
        dl->AddImageRounded((ImTextureID)g_bg_blur_tex, a, b, cuv0, cuv1, IM_COL32_WHITE, rounding);
    }

    // 4. Translucent dark obsidian glass fill: rgba(10, 18, 16, 0.62)
    dl->AddRectFilled(a, b, IM_COL32(10, 18, 16, 158), rounding);

    // 5. Subtle emerald corner sheen & top glass specular rim
    dl->AddRectFilledMultiColor(a, ImVec2(b.x, a.y + (b.y - a.y) * 0.25f),
                                IM_COL32(88, 255, 184, 14), IM_COL32(88, 255, 184, 6),
                                IM_COL32(10, 18, 16, 0), IM_COL32(10, 18, 16, 0));

    // 6. Crisp 1px frosted border: rgba(180, 240, 215, 0.28)
    dl->AddRect(a, b, IM_COL32(180, 240, 215, 72), rounding, 0, 1.0f);
}

static void draw_github_mark(ImDrawList *dl, ImVec2 c, float r, ImU32 col) {
    // Clean stylized vector cloud + emblem mark for GitHub Sign-In button
    dl->AddCircleFilled(c, r, col, 24);
    dl->AddCircleFilled(ImVec2(c.x - r * 0.34f, c.y - r * 0.72f), r * 0.22f, col, 10);
    dl->AddCircleFilled(ImVec2(c.x + r * 0.34f, c.y - r * 0.72f), r * 0.22f, col, 10);
    dl->AddCircleFilled(ImVec2(c.x, c.y + r * 0.14f), r * 0.54f, IM_COL32(10, 22, 18, 220), 18);
    dl->AddCircleFilled(ImVec2(c.x - r * 0.2f, c.y + r * 0.08f), r * 0.11f, col, 10);
    dl->AddCircleFilled(ImVec2(c.x + r * 0.2f, c.y + r * 0.08f), r * 0.11f, col, 10);
}

static void draw_emerald_spinner(ImDrawList *dl, ImVec2 c, float r, float t) {
    float a0 = t * 4.5f;
    float a1 = a0 + 3.6f;
    dl->AddCircle(c, r, IM_COL32(88, 255, 184, 45), 24, 2.2f);
    dl->PathArcTo(c, r, a0, a1, 20);
    dl->PathStroke(IM_COL32(88, 255, 184, 245), ImDrawFlags_None, 2.6f);
}

static bool glass_button(const char *id, const char *label, ImVec2 pos, ImVec2 sz, float rounding,
                         bool primary_emerald, bool disabled, bool github_icon, float k) {
    ImGui::SetCursorScreenPos(pos);
    ImGui::BeginDisabled(disabled);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, 0);
    bool clicked = ImGui::InvisibleButton(id, sz, ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    bool hovered = ImGui::IsItemHovered();
    bool held = ImGui::IsItemActive();
    bool focused = ui::nav_focused();
    ImGui::EndDisabled();

    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 b(pos.x + sz.x, pos.y + sz.y);
    float al = disabled ? 0.42f : 1.0f;

    if (primary_emerald) {
        if (hovered || focused) {
            draw_radial_emerald_bloom(dl, ImVec2((pos.x + b.x) * 0.5f, (pos.y + b.y) * 0.5f),
                                      sz.x * 0.58f, sz.y * 0.95f, 34.0f * al);
        }
        ImU32 fill_c = held ? IM_COL32(42, 166, 116, (int)(230 * al)) :
                       hovered ? IM_COL32(76, 232, 168, (int)(240 * al)) :
                                 IM_COL32(56, 206, 144, (int)(228 * al));
        dl->AddRectFilled(pos, b, fill_c, rounding);
        dl->AddRectFilled(ImVec2(pos.x + 1.5f, pos.y + 1.5f),
                          ImVec2(b.x - 1.5f, pos.y + (b.y - pos.y) * 0.45f),
                          IM_COL32(255, 255, 255, (int)((hovered ? 42 : 28) * al)), rounding * 0.8f);
        dl->AddRect(pos, b, IM_COL32(160, 255, 218, (int)(185 * al)), rounding, 0, 1.2f);
    } else {
        ImU32 fill = held ? IM_COL32(34, 54, 48, (int)(210 * al)) :
                     hovered ? IM_COL32(28, 46, 41, (int)(190 * al)) :
                               IM_COL32(18, 30, 27, (int)(175 * al));
        dl->AddRectFilled(pos, b, fill, rounding);
        dl->AddRect(pos, b, IM_COL32(180, 240, 215, (int)((hovered ? 110 : 64) * al)), rounding, 0, 1.0f);
    }

    ImU32 txt_col = primary_emerald ? IM_COL32(8, 22, 16, (int)(255 * al)) : IM_COL32(232, 244, 238, (int)(245 * al));
    ImVec2 tsz = ui::text_size(ui::F_BUTTON, label);
    float icon_w = github_icon ? 24.0f * k : 0.0f;
    float tx = pos.x + (sz.x - tsz.x - icon_w) * 0.5f;
    float cy = pos.y + sz.y * 0.5f;
    if (github_icon) {
        draw_github_mark(dl, ImVec2(tx + 9.0f * k, cy), 8.5f * k, txt_col);
        tx += icon_w;
    }
    ui::text(dl, ui::F_BUTTON, ImVec2(tx, cy - ui::size(ui::F_BUTTON) * 0.5f), txt_col, label);
    if (focused) ui::focus_ring(dl, pos, b, rounding);
    return clicked && !disabled;
}

static void draw_background_with_vignette(ImDrawList *dl, ImVec2 ds, ImVec2 *out_uv0, ImVec2 *out_uv1) {
    float t = (float)ImGui::GetTime();
    float breath = 1.0125f + 0.0125f * sinf(t * 0.35f);
    compute_aspect_fill_uvs(ds, g_bg_w, g_bg_h, breath, out_uv0, out_uv1);

    if (g_bg_tex) {
        dl->AddImage((ImTextureID)g_bg_tex, ImVec2(0, 0), ds, *out_uv0, *out_uv1);
    } else {
        dl->AddRectFilledMultiColor(ImVec2(0, 0), ds, IM_COL32(10, 24, 22, 255), IM_COL32(18, 38, 34, 255),
                                    IM_COL32(6, 14, 13, 255), IM_COL32(4, 10, 9, 255));
    }

    // Dark atmospheric vignette scrim: rgba(4, 10, 9, 0.35) center -> 0.72 edges
    dl->AddRectFilled(ImVec2(0, 0), ds, IM_COL32(4, 10, 9, 89));
    float ex = ds.x * 0.32f, ey = ds.y * 0.32f;
    ImU32 edge = IM_COL32(4, 10, 9, 95), clear = IM_COL32(4, 10, 9, 0);
    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(ds.x, ey), edge, edge, clear, clear);
    dl->AddRectFilledMultiColor(ImVec2(0, ds.y - ey), ds, clear, clear, edge, edge);
    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(ex, ds.y), edge, clear, clear, edge);
    dl->AddRectFilledMultiColor(ImVec2(ds.x - ex, 0), ds, clear, edge, edge, clear);
}

bool cloud_ui_draw_login_screen(ImVec2 ds, float s) {
    (void)s;
    ui::frame_begin(ds.y);
    float k = ui::k;

    cloud_clear_pill_rects();
    cloud_clear_modal_rects();
    cloud_clear_login_rects();

    ensure_login_textures();

    // Auto-copy device user_code and open verification_uri on UI thread when issued
    char pending_code[32] = {0}, pending_uri[256] = {0};
    if (cloud_auth_consume_open_browser_request(pending_code, sizeof pending_code, pending_uri, sizeof pending_uri)) {
        SDL_SetClipboardText(pending_code);
        SDL_OpenURL(pending_uri);
        g_copy_flash_ns = plat_now_ns();
    }

    CloudAuthStatus st;
    cloud_auth_get_status(&st);

    if (st.state == CLOUD_AUTH_SIGNED_IN || st.state == CLOUD_AUTH_OFFLINE) {
        return true;
    }

    ImDrawList *bg = ImGui::GetBackgroundDrawList();
    ImVec2 uv0(0, 0), uv1(1, 1);
    draw_background_with_vignette(bg, ds, &uv0, &uv1);

    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec4 in = ui::insets();
    float sx0 = in.x, sy0 = in.y;
    float sx1 = ds.x - in.z, sy1 = ds.y - in.w;
    float safe_w = fmaxf(200.0f, sx1 - sx0);
    float safe_h = fmaxf(180.0f, sy1 - sy0);

    // Responsive frosted obsidian card sizing across 7:5, 16:9, 21:9
    bool awaiting = (st.state == CLOUD_AUTH_AWAITING_USER || st.state == CLOUD_AUTH_REQUESTING_CODE || st.state == CLOUD_AUTH_VERIFYING);
    float card_h = awaiting ? 392.0f * k : 300.0f * k;
    if (st.error_msg[0]) card_h += 54.0f * k;
    float card_scale = fminf(1.0f, (safe_h - 24.0f * k) / fmaxf(1.0f, card_h));
    if (card_scale < 0.72f) card_scale = 0.72f;
    k *= card_scale;
    card_h *= card_scale;
    float card_w = fminf(440.0f * k, safe_w - 36.0f * k);
    card_w = fmaxf(card_w, fminf(300.0f * k, safe_w - 16.0f * k));

    // Balanced off-center on wide screens so the artwork subject on the left stays clearly visible
    float ar = ds.y > 0 ? ds.x / ds.y : 1.77f;
    float center_x = (ar >= 1.65f) ? (sx0 + safe_w * 0.64f) : (sx0 + safe_w * 0.5f);
    if (center_x + card_w * 0.5f > sx1 - 20.0f * k) center_x = sx1 - 20.0f * k - card_w * 0.5f;
    if (center_x - card_w * 0.5f < sx0 + 20.0f * k) center_x = sx0 + 20.0f * k + card_w * 0.5f;

    ImVec2 c0(floorf(center_x - card_w * 0.5f), floorf(sy0 + (safe_h - card_h) * 0.5f));
    ImVec2 c1(c0.x + card_w, c0.y + card_h);
    float rounding = 20.0f * k;

    draw_frosted_obsidian_card(dl, ds, uv0, uv1, c0, c1, rounding);

    float pad_x = 28.0f * k;
    float y = c0.y + 24.0f * k;
    float inner_w = card_w - pad_x * 2.0f;

    // Subtle "CLOUD SAVE SYNC" emerald badge
    {
        ui::SizeOverride so(10);
        const char *badge = "CLOUD SAVE SYNC";
        ImVec2 bts = ui::text_size(ui::F_BADGE, badge, 0, 0, 1.6f);
        float bw = bts.x + 24.0f * k, bh = bts.y + 10.0f * k;
        ImVec2 b0(c0.x + pad_x, y), b1(b0.x + bw, b0.y + bh);
        dl->AddRectFilled(b0, b1, IM_COL32(88, 255, 184, 24), 999.0f);
        dl->AddRect(b0, b1, IM_COL32(88, 255, 184, 92), 999.0f, 0, 1.0f);
        dl->AddCircleFilled(ImVec2(b0.x + 11.0f * k, (b0.y + b1.y) * 0.5f), 3.0f * k, IM_COL32(88, 255, 184, 255), 10);
        ui::text(dl, ui::F_BADGE, ImVec2(b0.x + 18.0f * k, b0.y + 5.0f * k), IM_COL32(150, 255, 212, 255), badge, 0, 0, 1.6f);
        y += bh + 12.0f * k;
    }

    // Header: BREATH OF THE WILD
    {
        ui::SizeOverride so(22);
        y += ui::text(dl, ui::F_HEADER, ImVec2(c0.x + pad_x, y), IM_COL32(242, 248, 245, 255), "BREATH OF THE WILD", inner_w, 1.15f);
        y += 6.0f * k;
    }

    if (st.state == CLOUD_AUTH_REQUESTING_CODE || st.state == CLOUD_AUTH_VERIFYING) {
        const char *msg = (st.state == CLOUD_AUTH_REQUESTING_CODE) ? "Connecting to GitHub..." : "Verifying GitHub account...";
        ui::SizeOverride so(14);
        ui::text(dl, ui::F_HELP, ImVec2(c0.x + pad_x, y), IM_COL32(180, 206, 196, 235), msg, inner_w);
        y += 42.0f * k;
        draw_emerald_spinner(dl, ImVec2(c0.x + card_w * 0.5f, y + 24.0f * k), 18.0f * k, (float)ImGui::GetTime());
        ImVec2 bp(c0.x + pad_x, c1.y - 68.0f * k), bs(inner_w, 44.0f * k);
        cloud_set_rect(CLOUD_HIT_LOGIN_CANCEL, bp, ImVec2(bp.x + bs.x, bp.y + bs.y));
        if (glass_button("##cancel_auth", "Cancel", bp, bs, 12.0f * k, false, false, false, k)) {
            cloud_auth_cancel_device_flow();
        }
        return false;
    }

    if (st.state == CLOUD_AUTH_AWAITING_USER) {
        {
            ui::SizeOverride so(13.5f);
            y += ui::text(dl, ui::F_HELP, ImVec2(c0.x + pad_x, y), IM_COL32(186, 214, 204, 235),
                          "Code copied! Paste it on the GitHub page and tap Authorize.", inner_w, 1.35f);
            y += 12.0f * k;
        }

        // Large crisp 8-character device code well
        ImVec2 w0(c0.x + pad_x, y), w1(c0.x + pad_x + inner_w, y + 64.0f * k);
        dl->AddRectFilled(w0, w1, IM_COL32(6, 14, 12, 215), 14.0f * k);
        dl->AddRect(w0, w1, IM_COL32(88, 255, 184, 135), 14.0f * k, 0, 1.4f);
        {
            ui::SizeOverride so(30);
            ImVec2 cts = ui::text_size(ui::F_HEADER, st.user_code, 0, 0, 3.0f);
            ui::text(dl, ui::F_HEADER,
                     ImVec2(w0.x + (inner_w - cts.x) * 0.5f, w0.y + (64.0f * k - cts.y) * 0.5f),
                     IM_COL32(115, 255, 198, 255), st.user_code, 0, 0, 3.0f);
        }
        y = w1.y + 12.0f * k;

        // Live emerald waiting spinner + countdown
        draw_emerald_spinner(dl, ImVec2(c0.x + pad_x + 10.0f * k, y + 10.0f * k), 8.0f * k, (float)ImGui::GetTime());
        char poll_line[96];
        snprintf(poll_line, sizeof poll_line, "Waiting for GitHub... (%d:%02d)",
                 st.seconds_left / 60, st.seconds_left % 60);
        {
            ui::SizeOverride so(13);
            ui::text(dl, ui::F_SESSION, ImVec2(c0.x + pad_x + 28.0f * k, y + 2.0f * k),
                     IM_COL32(170, 210, 194, 240), poll_line);
        }
        y += 32.0f * k;

        float cancel_y = c1.y - 60.0f * k;
        float open_y = fminf(y, cancel_y - 52.0f * k);
        ImVec2 ob_p(c0.x + pad_x, open_y), ob_s(inner_w, 44.0f * k);
        cloud_set_rect(CLOUD_HIT_LOGIN_OPEN, ob_p, ImVec2(ob_p.x + ob_s.x, ob_p.y + ob_s.y));
        if (glass_button("##open_browser", "Open GitHub Again",
                         ob_p, ob_s, 12.0f * k, true, false, false, k)) {
            SDL_SetClipboardText(st.user_code);
            SDL_OpenURL(st.verification_uri);
            g_copy_flash_ns = plat_now_ns();
        }

        ImVec2 cb_p(c0.x + pad_x, cancel_y), cb_s(inner_w, 40.0f * k);
        cloud_set_rect(CLOUD_HIT_LOGIN_CANCEL, cb_p, ImVec2(cb_p.x + cb_s.x, cb_p.y + cb_s.y));
        if (glass_button("##cancel_device", "Cancel", cb_p, cb_s, 12.0f * k, false, false, false, k)) {
            cloud_auth_cancel_device_flow();
        }
        return false;
    }

    // Default signed-out / error view
    {
        ui::SizeOverride so(13.5f);
        y += ui::text(dl, ui::F_HELP, ImVec2(c0.x + pad_x, y), IM_COL32(180, 206, 196, 228),
                      "Automatic cloud saves across devices", inner_w, 1.35f);
        y += 18.0f * k;
    }

    if (st.error_msg[0]) {
        ImVec2 e0(c0.x + pad_x, y), e1(c0.x + pad_x + inner_w, y + 42.0f * k);
        dl->AddRectFilled(e0, e1, IM_COL32(150, 44, 38, 65), 10.0f * k);
        dl->AddRect(e0, e1, IM_COL32(240, 110, 96, 130), 10.0f * k, 0, 1.0f);
        ui::SizeOverride so(12);
        ui::text(dl, ui::F_HELP, ImVec2(e0.x + 12.0f * k, e0.y + 8.0f * k), IM_COL32(255, 190, 180, 255),
                 st.error_msg, inner_w - 24.0f * k, 1.25f);
        y = e1.y + 12.0f * k;
    }

    {
        ImVec2 sb_p(c0.x + pad_x, y), sb_s(inner_w, 48.0f * k);
        cloud_set_rect(CLOUD_HIT_LOGIN_SIGNIN, sb_p, ImVec2(sb_p.x + sb_s.x, sb_p.y + sb_s.y));
        if (glass_button("##gh_signin", "Sign in with GitHub", sb_p, sb_s, 12.0f * k, true, false, true, k)) {
            cloud_auth_start_device_flow();
        }
    }

    // Footer: Play Offline
    {
        float fy = c1.y - 46.0f * k;
        ImVec2 op0(c0.x + pad_x, fy), op1(c0.x + pad_x + inner_w, fy + 32.0f * k);
        cloud_set_rect(CLOUD_HIT_LOGIN_OFFLINE, op0, op1);
        ImGui::SetCursorScreenPos(op0);
        ImGui::PushStyleColor(ImGuiCol_NavCursor, 0);
        if (ImGui::InvisibleButton("##play_offline", ImVec2(inner_w, 32.0f * k), ImGuiButtonFlags_EnableNav)) {
            cloud_auth_set_offline_mode(true);
        }
        ImGui::PopStyleColor();
        ui::SizeOverride so(13);
        const char *off = "Play Offline";
        ImVec2 ots = ui::text_size(ui::F_BUTTON, off);
        ui::text(dl, ui::F_BUTTON, ImVec2(c0.x + (card_w - ots.x) * 0.5f, fy + 5.0f * k),
                 ImGui::IsItemHovered() ? IM_COL32(220, 245, 235, 245) : IM_COL32(150, 178, 168, 210), off);
    }

    return false;
}

void cloud_ui_draw_account_pill(ImVec2 ds, float k, float top_y, float right_x, bool *out_open_login) {
    if (out_open_login) *out_open_login = false;
    cloud_clear_login_rects();
    cloud_clear_pill_rects();

    CloudAuthStatus ast;
    CloudSyncStatus sst;
    cloud_auth_get_status(&ast);
    cloud_sync_get_status(&sst);

    char pill_label[128];
    ImU32 dot_col = IM_COL32(160, 178, 170, 220);
    if (ast.state != CLOUD_AUTH_SIGNED_IN) {
        snprintf(pill_label, sizeof pill_label, "Cloud Saves Off");
        dot_col = IM_COL32(230, 180, 95, 235);
    } else if (sst.busy) {
        snprintf(pill_label, sizeof pill_label, "@%s · Syncing saves...", ast.username);
        float p = 0.45f + 0.55f * (0.5f + 0.5f * cosf((float)ImGui::GetTime() * 6.0f));
        dot_col = IM_COL32(88, 255, 184, (int)(255 * p));
    } else if (sst.state == CLOUD_SYNC_OFFLINE_QUEUED) {
        snprintf(pill_label, sizeof pill_label, "@%s · Offline", ast.username);
        dot_col = IM_COL32(245, 185, 78, 255);
    } else if (sst.state == CLOUD_SYNC_ERROR) {
        snprintf(pill_label, sizeof pill_label, "@%s · Sync paused", ast.username);
        dot_col = IM_COL32(245, 108, 96, 255);
    } else if (sst.state == CLOUD_SYNC_CONFLICT) {
        snprintf(pill_label, sizeof pill_label, "@%s · Choose save", ast.username);
        dot_col = IM_COL32(245, 185, 78, 255);
    } else {
        snprintf(pill_label, sizeof pill_label, "@%s · Cloud Saves On", ast.username);
        dot_col = IM_COL32(88, 255, 184, 255);
    }

    ImVec4 in = ui::insets();
    float clamped_right = fminf(right_x, ds.x - in.z - 8.0f * k);
    float clamped_top = fmaxf(top_y, in.y + 6.0f * k);

    ui::SizeOverride so(12);
    ImVec2 ts = ui::text_size(ui::F_BADGE, pill_label);
    float pw = fminf(ts.x + 34.0f * k, fmaxf(140.0f * k, clamped_right - in.x - 16.0f * k));
    float ph = ts.y + 14.0f * k;
    ImVec2 p0(clamped_right - pw, clamped_top);
    ImVec2 p1(clamped_right, clamped_top + ph);
    cloud_set_rect(CLOUD_HIT_PILL, p0, p1);

    float pop_w = fminf(308.0f * k, fmaxf(220.0f * k, ds.x - 32.0f * k));
    float pop_h = (ast.state == CLOUD_AUTH_SIGNED_IN) ? 188.0f * k : 136.0f * k;
    ImVec2 m0(clamped_right - pop_w, p1.y + 8.0f * k);
    ImVec2 m1(clamped_right, m0.y + pop_h);

    // Own top-level floating overlay window so ##home_body child NEVER intercepts taps!
    ImVec2 ov_p0 = g_account_popover_open ? ImVec2(fminf(p0.x, m0.x), p0.y) : p0;
    ImVec2 ov_p1 = g_account_popover_open ? ImVec2(fmaxf(p1.x, m1.x), m1.y) : p1;
    ImGui::SetNextWindowPos(ov_p0);
    ImGui::SetNextWindowSize(ImVec2(fmaxf(1.0f, ov_p1.x - ov_p0.x), fmaxf(1.0f, ov_p1.y - ov_p0.y)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##cloud_account_overlay", NULL,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground |
                 ImGuiWindowFlags_NoSavedSettings);
    ImDrawList *dl = ImGui::GetWindowDrawList();

    ImGui::SetCursorScreenPos(p0);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, 0);
    if (ImGui::InvisibleButton("##cloud_pill", ImVec2(pw, ph), ImGuiButtonFlags_EnableNav)) {
        if (ast.state != CLOUD_AUTH_SIGNED_IN) {
            g_account_popover_open = false;
            cloud_auth_set_offline_mode(false);
            cloud_auth_start_device_flow();
            if (out_open_login) *out_open_login = true;
        } else {
            g_account_popover_open = !g_account_popover_open;
        }
    }
    ImGui::PopStyleColor();
    bool hov = ImGui::IsItemHovered();

    dl->AddRectFilled(p0, p1, hov ? IM_COL32(18, 34, 30, 224) : IM_COL32(10, 18, 16, 188), 999.0f);
    dl->AddRect(p0, p1, IM_COL32(180, 240, 215, hov ? 125 : 74), 999.0f, 0, 1.0f);
    dl->AddCircleFilled(ImVec2(p0.x + 13.0f * k, (p0.y + p1.y) * 0.5f), 3.6f * k, dot_col, 12);
    ui::text(dl, ui::F_BADGE, ImVec2(p0.x + 22.0f * k, p0.y + 7.0f * k), IM_COL32(232, 244, 238, 255), pill_label);

    if (g_account_popover_open) {
        cloud_set_rect(CLOUD_HIT_POP_PANEL, m0, m1);
        dl->AddRectFilled(m0, m1, IM_COL32(10, 18, 16, 242), 14.0f * k);
        dl->AddRect(m0, m1, IM_COL32(180, 240, 215, 92), 14.0f * k, 0, 1.0f);

        float py = m0.y + 16.0f * k;
        float px = m0.x + 16.0f * k;
        float iw = pop_w - 32.0f * k;

        if (ast.state == CLOUD_AUTH_SIGNED_IN) {
            char acct_line[160];
            snprintf(acct_line, sizeof acct_line, "Cloud Saves On · @%s", ast.username);
            ui::text(dl, ui::F_SESSION, ImVec2(px, py), IM_COL32(150, 255, 212, 255), acct_line, iw);
            py += 22.0f * k;
            char friendly_st[160];
            if (sst.busy) {
                snprintf(friendly_st, sizeof friendly_st, "Syncing saves...");
            } else if (sst.state == CLOUD_SYNC_OFFLINE_QUEUED) {
                snprintf(friendly_st, sizeof friendly_st, "Offline — will sync automatically");
            } else if (sst.state == CLOUD_SYNC_ERROR) {
                snprintf(friendly_st, sizeof friendly_st, "Offline — will retry automatically");
            } else if (sst.last_sync_ok_ns > 0) {
                uint64_t age_s = (plat_now_ns() - sst.last_sync_ok_ns) / 1000000000ull;
                if (age_s < 90) snprintf(friendly_st, sizeof friendly_st, "Synced just now");
                else if (age_s < 3600) snprintf(friendly_st, sizeof friendly_st, "Synced %llum ago", (unsigned long long)(age_s / 60));
                else snprintf(friendly_st, sizeof friendly_st, "All saves backed up");
            } else {
                snprintf(friendly_st, sizeof friendly_st, "%s", sst.status_text[0] ? sst.status_text : "Cloud Saves On");
            }
            ui::text(dl, ui::F_HELP, ImVec2(px, py), IM_COL32(185, 206, 198, 235), friendly_st, iw);
            py += 38.0f * k;

            ImVec2 sy_p(px, py), sy_s(iw, 38.0f * k);
            cloud_set_rect(CLOUD_HIT_POP_SYNC, sy_p, ImVec2(sy_p.x + sy_s.x, sy_p.y + sy_s.y));
            if (glass_button("##pop_sync", sst.busy ? "Syncing saves..." : "Sync Now",
                             sy_p, sy_s, 10.0f * k, true, sst.busy, false, k)) {
                cloud_sync_trigger_manual_sync();
            }
            py += 46.0f * k;
            ImVec2 lo_p(px, py), lo_s(iw, 36.0f * k);
            cloud_set_rect(CLOUD_HIT_POP_LOGOUT, lo_p, ImVec2(lo_p.x + lo_s.x, lo_p.y + lo_s.y));
            if (glass_button("##pop_logout", "Log Out",
                             lo_p, lo_s, 10.0f * k, false, false, false, k)) {
                g_account_popover_open = false;
                cloud_auth_sign_out();
                if (out_open_login) *out_open_login = true;
            }
        } else {
            ui::text(dl, ui::F_HELP, ImVec2(px, py), IM_COL32(185, 206, 198, 235),
                     "Sign in to automatically back up and sync saves across devices.", iw, 1.3f);
            py += 50.0f * k;
            ImVec2 si_p(px, py), si_s(iw, 42.0f * k);
            cloud_set_rect(CLOUD_HIT_POP_SIGNIN, si_p, ImVec2(si_p.x + si_s.x, si_p.y + si_s.y));
            if (glass_button("##pop_signin", "Sign in with GitHub",
                             si_p, si_s, 10.0f * k, true, false, false, k)) {
                g_account_popover_open = false;
                cloud_auth_set_offline_mode(false);
                cloud_auth_start_device_flow();
                if (out_open_login) *out_open_login = true;
            }
        }
    }

    ImGui::End();
    ImGui::PopStyleVar();
}

bool cloud_ui_draw_modals(ImVec2 ds, float k, bool wants_play, bool *out_proceed_play, bool *out_cancel_play) {
    if (out_proceed_play) *out_proceed_play = false;
    if (out_cancel_play) *out_cancel_play = false;
    cloud_clear_modal_rects();

    CloudSyncStatus sst;
    cloud_sync_get_status(&sst);

    if (sst.state == CLOUD_SYNC_CONFLICT && cloud_auth_is_signed_in()) {
        g_skip_sync_requested = false;
        float mw = fminf(520.0f * k, ds.x - 40.0f * k);
        float mh = fminf(340.0f * k, ds.y - 32.0f * k);
        ImVec2 a(floorf((ds.x - mw) * 0.5f), floorf((ds.y - mh) * 0.5f));
        ImVec2 b(a.x + mw, a.y + mh);

        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ds);
        ImGui::Begin("##cloud_conflict_modal", NULL,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground |
                     ImGuiWindowFlags_NoSavedSettings);
        ImDrawList *dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(ImVec2(0, 0), ds, IM_COL32(2, 8, 7, 195));
        dl->AddRectFilled(a, b, IM_COL32(12, 22, 20, 245), 18.0f * k);
        dl->AddRect(a, b, IM_COL32(180, 240, 215, 92), 18.0f * k, 0, 1.2f);

        float px = a.x + 26.0f * k, y = a.y + 24.0f * k, iw = mw - 52.0f * k;
        ui::text(dl, ui::F_MODAL_TITLE, ImVec2(px, y), IM_COL32(240, 248, 244, 255), "Choose Your Save");
        y += 34.0f * k;
        {
            ui::SizeOverride so(13.5f);
            y += ui::text(dl, ui::F_HELP, ImVec2(px, y), IM_COL32(180, 206, 196, 235),
                          "Your save on this device is different from your Cloud Save. Pick which one to keep (a safety backup is saved first):",
                          iw, 1.35f);
            y += 16.0f * k;
        }

        float col_w = (iw - 14.0f * k) * 0.5f;
        ImVec2 la(px, y), lb(px + col_w, y + 106.0f * k);
        ImVec2 ra(lb.x + 14.0f * k, y), rb(ra.x + col_w, y + 106.0f * k);
        dl->AddRectFilled(la, lb, IM_COL32(16, 28, 25, 220), 12.0f * k);
        dl->AddRect(la, lb, IM_COL32(180, 240, 215, 58), 12.0f * k, 0, 1.0f);
        dl->AddRectFilled(ra, rb, IM_COL32(14, 34, 28, 220), 12.0f * k);
        dl->AddRect(ra, rb, IM_COL32(88, 255, 184, 96), 12.0f * k, 0, 1.0f);

        {
            ui::SizeOverride so(12);
            ui::text(dl, ui::F_SECTION, ImVec2(la.x + 14.0f * k, la.y + 12.0f * k), IM_COL32(210, 224, 216, 255), "THIS DEVICE");
            ui::text(dl, ui::F_HELP, ImVec2(la.x + 14.0f * k, la.y + 34.0f * k), IM_COL32(236, 244, 240, 255), sst.conflict.local_timestamp, col_w - 28.0f * k);
            ui::text(dl, ui::F_HELP, ImVec2(la.x + 14.0f * k, la.y + 56.0f * k), IM_COL32(165, 188, 178, 230), sst.conflict.local_device, col_w - 28.0f * k);
            char lmeta[64]; snprintf(lmeta, sizeof lmeta, "%d files · %.1f KB", sst.conflict.local_file_count, sst.conflict.local_bytes / 1024.0);
            ui::text(dl, ui::F_BADGE, ImVec2(la.x + 14.0f * k, la.y + 78.0f * k), IM_COL32(145, 175, 165, 215), lmeta);

            ui::text(dl, ui::F_SECTION, ImVec2(ra.x + 14.0f * k, ra.y + 12.0f * k), IM_COL32(115, 255, 198, 255), "CLOUD SAVE");
            ui::text(dl, ui::F_HELP, ImVec2(ra.x + 14.0f * k, ra.y + 34.0f * k), IM_COL32(236, 244, 240, 255), sst.conflict.cloud_timestamp, col_w - 28.0f * k);
            ui::text(dl, ui::F_HELP, ImVec2(ra.x + 14.0f * k, ra.y + 56.0f * k), IM_COL32(165, 200, 185, 230), sst.conflict.cloud_device, col_w - 28.0f * k);
            char cmeta[64]; snprintf(cmeta, sizeof cmeta, "%d files · %.1f KB", sst.conflict.cloud_file_count, sst.conflict.cloud_bytes / 1024.0);
            ui::text(dl, ui::F_BADGE, ImVec2(ra.x + 14.0f * k, ra.y + 78.0f * k), IM_COL32(145, 195, 175, 215), cmeta);
        }

        float by = b.y - 68.0f * k;
        cloud_set_rect(CLOUD_HIT_MODAL_USE_CLOUD, ImVec2(ra.x, by), ImVec2(ra.x + col_w, by + 46.0f * k));
        cloud_set_rect(CLOUD_HIT_MODAL_KEEP_LOCAL, ImVec2(la.x, by), ImVec2(la.x + col_w, by + 46.0f * k));
        if (glass_button("##use_cloud", "Use Cloud Save", ImVec2(ra.x, by), ImVec2(col_w, 46.0f * k), 12.0f * k, true, false, false, k)) {
            cloud_sync_resolve_conflict(true);
        }
        if (glass_button("##keep_local", "Keep This Device", ImVec2(la.x, by), ImVec2(col_w, 46.0f * k), 12.0f * k, false, false, false, k)) {
            cloud_sync_resolve_conflict(false);
        }
        ImGui::End();
        return true;
    }

    if (wants_play) {
        if (!cloud_auth_is_signed_in()) {
            g_skip_sync_requested = false;
            if (out_proceed_play) *out_proceed_play = true;
            return false;
        }
        if (g_skip_sync_requested || !cloud_sync_is_launch_blocking()) {
            g_skip_sync_requested = false;
            if (out_proceed_play) *out_proceed_play = true;
            return false;
        }
        float mw = fminf(360.0f * k, ds.x - 40.0f * k), mh = 180.0f * k;
        ImVec2 a(floorf((ds.x - mw) * 0.5f), floorf((ds.y - mh) * 0.5f)), b(a.x + mw, a.y + mh);
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ds);
        ImGui::Begin("##cloud_wait_modal", NULL,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground |
                     ImGuiWindowFlags_NoSavedSettings);
        ImDrawList *dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(ImVec2(0, 0), ds, IM_COL32(2, 8, 7, 180));
        dl->AddRectFilled(a, b, IM_COL32(12, 22, 20, 240), 16.0f * k);
        dl->AddRect(a, b, IM_COL32(180, 240, 215, 86), 16.0f * k, 0, 1.0f);
        draw_emerald_spinner(dl, ImVec2(a.x + 36.0f * k, a.y + 48.0f * k), 12.0f * k, (float)ImGui::GetTime());
        ui::text(dl, ui::F_MODAL_OPTION, ImVec2(a.x + 62.0f * k, a.y + 36.0f * k), IM_COL32(236, 246, 242, 255), sst.status_text);

        ImVec2 sk_p(a.x + 24.0f * k, b.y - 62.0f * k), sk_s(mw - 48.0f * k, 42.0f * k);
        cloud_set_rect(CLOUD_HIT_MODAL_SKIP_SYNC, sk_p, ImVec2(sk_p.x + sk_s.x, sk_p.y + sk_s.y));
        if (glass_button("##skip_sync_play", "Play Offline Now",
                         sk_p, sk_s, 11.0f * k, false, false, false, k)) {
            g_skip_sync_requested = false;
            if (out_proceed_play) *out_proceed_play = true;
        }
        ImGui::End();
        return true;
    }

    g_skip_sync_requested = false;
    return false;
}
