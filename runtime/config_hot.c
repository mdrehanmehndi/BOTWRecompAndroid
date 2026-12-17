#include "config_hot.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "rt.h"
#include "settings.h"

static UiHudConfig g_ui_cfg;
static WidescreenConfig g_ws_cfg;
static bool g_cfg_inited;

static void set_ui_defaults(UiHudConfig *c) {
    c->ghost_alpha = 1.0f;
    c->idle_fade_alpha = 0.45f;
    c->idle_fade_ms = 2500;
    c->fade_in_ms = 350;
    c->stroke_width = 1.5f;
    c->right_fill_alpha = 14;
    c->cyan_fill_alpha = 95;
    c->ivory_r = 239;
    c->ivory_g = 233;
    c->ivory_b = 213;
    c->cyan_r = 66;
    c->cyan_g = 215;
    c->cyan_b = 245;
    c->map_pan_gain = 3.5f;
    c->map_pan_deadzone_bypass = 0.45f;
    c->map_inertia_ms = 200;
    c->header_bar_frac = 0.15f;
    c->show_map_pills = true;
    c->show_pause_pills = true;
    c->show_title_back_pill = true;
    c->show_crouch_whistle_icons = true;
    c->pill_bottom_offset_u = 19.5f;
    c->close_btn_radius_u = 2.6f;
    c->crouch_whistle_radius_u = 3.2f;
    for (int i = 0; i < 25; i++) {
        c->btn_pos[i][0] = -1.0f;
        c->btn_pos[i][1] = -1.0f;
        c->btn_radius[i] = 0.0f;
        c->btn_visible[i] = true;
    }
}

static const char *k_btn_names[25] = {
    "move", "crouch", "weapon", "shield", "whistle", "slate", "scope", "inventory",
    "attack", "power", "block", "bow", "jump", "sprint", "a", "r",
    "menu", "push", "pull", "mleft", "mright", "cancel", "arrows", "album", "map"
};

static void set_ws_defaults(WidescreenConfig *c) {
    c->map_bottom_bar_y_offset = 0.0f;
    c->map_top_bar_y_offset = 0.0f;
    c->map_backdrop_min_w = 9999.0f;
    c->map_backdrop_min_h = 600.0f;
    c->dimmer_min_w = 1200.0f;
    c->dimmer_min_h = 700.0f;
    c->dimmer_max_center_x = 40.0f;
    c->title_cover_min_w = 600.0f;
    c->title_cover_min_h = 480.0f;
    c->loading_band_y_thresh = 350.0f;
    c->hud_suppressed_fade_alpha = 0.85f;
    c->movie_ambient_fill = true;
    c->movie_ambient_intensity = 0.38f;
    c->n_extra_backdrop_hashes = 0;
}

static char *read_all_text(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 262144) {
        fclose(f);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

static const char *find_json_val(const char *json, const char *key) {
    char pat[96];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    if (*p != ':') return NULL;
    p++;
    while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

static void json_float(const char *json, const char *key, float *dst, float lo, float hi) {
    const char *v = find_json_val(json, key);
    if (!v) return;
    char *end = NULL;
    float f = strtof(v, &end);
    if (end != v) {
        if (f < lo) f = lo;
        if (f > hi) f = hi;
        *dst = f;
    }
}

static void json_int(const char *json, const char *key, int *dst, int lo, int hi) {
    const char *v = find_json_val(json, key);
    if (!v) return;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (end != v) {
        if (n < lo) n = lo;
        if (n > hi) n = hi;
        *dst = (int)n;
    }
}

static void json_bool(const char *json, const char *key, bool *dst) {
    const char *v = find_json_val(json, key);
    if (!v) return;
    if (!strncmp(v, "true", 4)) *dst = true;
    else if (!strncmp(v, "false", 5)) *dst = false;
}

static void write_ui_json(const char *path, const UiHudConfig *c) {
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f,
            "{\n"
            "  \"ghost_alpha\": %.2f,\n"
            "  \"idle_fade_alpha\": %.2f,\n"
            "  \"idle_fade_ms\": %d,\n"
            "  \"fade_in_ms\": %d,\n"
            "  \"stroke_width\": %.2f,\n"
            "  \"right_fill_alpha\": %d,\n"
            "  \"cyan_fill_alpha\": %d,\n"
            "  \"ivory_r\": %d,\n"
            "  \"ivory_g\": %d,\n"
            "  \"ivory_b\": %d,\n"
            "  \"cyan_r\": %d,\n"
            "  \"cyan_g\": %d,\n"
            "  \"cyan_b\": %d,\n"
            "  \"map_pan_gain\": %.2f,\n"
            "  \"map_pan_deadzone_bypass\": %.2f,\n"
            "  \"map_inertia_ms\": %d,\n"
            "  \"header_bar_frac\": %.2f,\n"
            "  \"show_map_pills\": %s,\n"
            "  \"show_pause_pills\": %s,\n"
            "  \"show_title_back_pill\": %s,\n"
            "  \"show_crouch_whistle_icons\": %s,\n"
            "  \"pill_bottom_offset_u\": %.2f,\n"
            "  \"close_btn_radius_u\": %.2f,\n"
            "  \"crouch_whistle_radius_u\": %.2f,\n"
            "  \"buttons\": {\n",
            c->ghost_alpha, c->idle_fade_alpha, c->idle_fade_ms, c->fade_in_ms,
            c->stroke_width, c->right_fill_alpha, c->cyan_fill_alpha,
            c->ivory_r, c->ivory_g, c->ivory_b, c->cyan_r, c->cyan_g, c->cyan_b,
            c->map_pan_gain, c->map_pan_deadzone_bypass, c->map_inertia_ms,
            c->header_bar_frac,
            c->show_map_pills ? "true" : "false",
            c->show_pause_pills ? "true" : "false",
            c->show_title_back_pill ? "true" : "false",
            c->show_crouch_whistle_icons ? "true" : "false",
            c->pill_bottom_offset_u, c->close_btn_radius_u, c->crouch_whistle_radius_u);
    for (int i = 0; i < 25; i++) {
        fprintf(f, "    \"%s\": {\"x\": %.4f, \"y\": %.4f, \"r\": %.3f, \"visible\": %s}%s\n",
                k_btn_names[i], c->btn_pos[i][0], c->btn_pos[i][1], c->btn_radius[i],
                c->btn_visible[i] ? "true" : "false", i < 24 ? "," : "");
    }
    fprintf(f, "  }\n}\n");
    fclose(f);
}

static void write_ui_defaults_if_missing(const char *path, const UiHudConfig *c) {
    FILE *chk = fopen(path, "rb");
    if (chk) { fclose(chk); return; }
    write_ui_json(path, c);
}

static void write_ws_defaults_if_missing(const char *path, const WidescreenConfig *c) {
    FILE *chk = fopen(path, "rb");
    if (chk) { fclose(chk); return; }
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f,
            "{\n"
            "  \"map_bottom_bar_y_offset\": %.1f,\n"
            "  \"map_top_bar_y_offset\": %.1f,\n"
            "  \"map_backdrop_min_w\": %.1f,\n"
            "  \"map_backdrop_min_h\": %.1f,\n"
            "  \"dimmer_min_w\": %.1f,\n"
            "  \"dimmer_min_h\": %.1f,\n"
            "  \"dimmer_max_center_x\": %.1f,\n"
            "  \"title_cover_min_w\": %.1f,\n"
            "  \"title_cover_min_h\": %.1f,\n"
            "  \"loading_band_y_thresh\": %.1f,\n"
            "  \"hud_suppressed_fade_alpha\": %.2f,\n"
            "  \"movie_ambient_fill\": %s,\n"
            "  \"movie_ambient_intensity\": %.2f,\n"
            "  \"extra_backdrop_hashes\": []\n"
            "}\n",
            c->map_bottom_bar_y_offset, c->map_top_bar_y_offset,
            c->map_backdrop_min_w, c->map_backdrop_min_h,
            c->dimmer_min_w, c->dimmer_min_h, c->dimmer_max_center_x,
            c->title_cover_min_w, c->title_cover_min_h,
            c->loading_band_y_thresh, c->hud_suppressed_fade_alpha,
            c->movie_ambient_fill ? "true" : "false", c->movie_ambient_intensity);
    fclose(f);
}

static void parse_extra_hashes(const char *json, WidescreenConfig *c) {
    const char *v = find_json_val(json, "extra_backdrop_hashes");
    if (!v || *v != '[') return;
    const char *end = strchr(v, ']');
    if (!end) return;
    c->n_extra_backdrop_hashes = 0;
    const char *p = v + 1;
    while (p < end && c->n_extra_backdrop_hashes < 16) {
        const char *q1 = strchr(p, '"');
        if (!q1 || q1 >= end) break;
        const char *q2 = strchr(q1 + 1, '"');
        if (!q2 || q2 >= end) break;
        uint64_t h = strtoull(q1 + 1, NULL, 16);
        if (h) c->extra_backdrop_hashes[c->n_extra_backdrop_hashes++] = h;
        p = q2 + 1;
    }
}

static void parse_buttons_json(const char *json, UiHudConfig *ui) {
    const char *b = find_json_val(json, "buttons");
    if (!b || *b != '{') return;
    for (int i = 0; i < 25; i++) {
        char pat[48];
        snprintf(pat, sizeof pat, "\"%s\"", k_btn_names[i]);
        const char *p = strstr(b, pat);
        if (!p) continue;
        const char *obj = strchr(p, '{');
        const char *end = obj ? strchr(obj, '}') : NULL;
        if (!obj || !end) continue;
        size_t len = (size_t)(end - obj) + 1;
        if (len >= 512) continue;
        char sub[512];
        memcpy(sub, obj, len);
        sub[len] = '\0';
        json_float(sub, "x", &ui->btn_pos[i][0], -1.0f, 1.0f);
        json_float(sub, "y", &ui->btn_pos[i][1], -1.0f, 1.0f);
        json_float(sub, "r", &ui->btn_radius[i], 0.0f, 3.0f);
        json_bool(sub, "visible", &ui->btn_visible[i]);
    }
}

const char *config_hotfix_dir(void) {
    const char *d = getenv("LARECOMP_HOTFIX_DIR");
    return (d && *d) ? d : "/storage/emulated/0/Download/BOTWRecompHotfix";
}

static void rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                char child[1100];
                snprintf(child, sizeof child, "%s/%s", path, e->d_name);
                rm_rf(child);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static bool copy_file_if_diff(const char *src, const char *dst) {
    struct stat ss, ds;
    if (stat(src, &ss) != 0 || !S_ISREG(ss.st_mode)) return false;
    if (stat(dst, &ds) == 0 && ds.st_size == ss.st_size && ds.st_mtime >= ss.st_mtime) return false;
    FILE *in = fopen(src, "rb");
    if (!in) return false;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return false; }
    char buf[32768];
    for (size_t n; (n = fread(buf, 1, sizeof buf, in)) > 0;) fwrite(buf, 1, n, out);
    fclose(in);
    fclose(out);
    chmod(dst, 0664);
    return true;
}

static bool is_backup_filename(const char *name) {
    if (!name || !*name) return false;
    size_t len = strlen(name);
    if (len >= 4 && !strcmp(name + len - 4, ".bak")) return true;
    if (len >= 7 && !strcmp(name + len - 7, ".broken")) return true;
    return strstr(name, ".pre_") != NULL && len >= 4 && !strcmp(name + len - 4, "_bak");
}

static void sync_dir_override(const char *src_dir, const char *dst_dir, int depth) {
    if (depth > 8) return;
    DIR *d = opendir(src_dir);
    if (!d) return;
    mkdir(dst_dir, 0775);
    chmod(dst_dir, 0775);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (!strcmp(e->d_name, "libmain.so")) continue;
        if (is_backup_filename(e->d_name)) continue;
        char sp[1100], dp[1100];
        snprintf(sp, sizeof sp, "%s/%s", src_dir, e->d_name);
        snprintf(dp, sizeof dp, "%s/%s", dst_dir, e->d_name);
        struct stat st;
        if (stat(sp, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) sync_dir_override(sp, dp, depth + 1);
        else if (S_ISREG(st.st_mode)) copy_file_if_diff(sp, dp);
    }
    closedir(d);
}

static void prune_stale_dir(const char *src_dir, const char *dst_dir, int depth) {
    if (depth > 8) return;
    DIR *d = opendir(dst_dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char sp[1100], dp[1100];
        snprintf(sp, sizeof sp, "%s/%s", src_dir, e->d_name);
        snprintf(dp, sizeof dp, "%s/%s", dst_dir, e->d_name);
        struct stat ss, ds;
        if (lstat(dp, &ds) != 0) continue;
        if (is_backup_filename(e->d_name) || stat(sp, &ss) != 0) {
            rm_rf(dp);
        } else if (S_ISDIR(ds.st_mode) && S_ISDIR(ss.st_mode)) {
            prune_stale_dir(sp, dp, depth + 1);
        } else if (S_ISDIR(ds.st_mode) != S_ISDIR(ss.st_mode)) {
            rm_rf(dp);
        }
    }
    closedir(d);
}

static bool is_valid_mod_entry(const char *mods_root, const char *name) {
    if (!strcmp(name, "romfs") || !strcmp(name, ".bnp-game") || !strcmp(name, ".bnp-dlc")) return true;
    size_t l = strlen(name);
    if (l > 5 && !strcmp(name + l - 5, ".link")) return true;
    char sub[1200];
    struct stat st;
    const char *kinds[] = {"romfs", "exefs", "bnp"};
    for (int i = 0; i < 3; i++) {
        snprintf(sub, sizeof sub, "%s/%s/%s", mods_root, name, kinds[i]);
        if (stat(sub, &st) == 0 && S_ISDIR(st.st_mode)) return true;
    }
    return false;
}

static void clean_stale_mods_root(const char *mods_root) {
    DIR *d = opendir(mods_root);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || is_valid_mod_entry(mods_root, e->d_name)) continue;
        if (strncmp(e->d_name, "romfs", 5) != 0) continue;
        char p[1100];
        snprintf(p, sizeof p, "%s/%s", mods_root, e->d_name);
        rm_rf(p);
    }
    closedir(d);
}

void mods_clear_synced(void) {
    rm_rf("mods/romfs");
    clean_stale_mods_root("mods");
    rm_rf("../mods/romfs");
    clean_stale_mods_root("../mods");
}

static void write_cloud_defaults_if_missing(const char *path) {
    FILE *chk = fopen(path, "rb");
    if (chk) { fclose(chk); return; }
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f,
            "{\n"
            "  \"github_client_id\": \"Ov23li0J5hKHEVWbt9CR\",\n"
            "  \"repo_name\": \"botw-recomp-saves\",\n"
            "  \"sync_album_photos\": true,\n"
            "  \"auto_sync_enabled\": true,\n"
            "  \"debounce_ms\": 1200\n"
            "}\n");
    fclose(f);
}

void config_hot_sync_hub(void) {
    const char *hub = config_hotfix_dir();
    if (access(hub, R_OK | W_OK) != 0) {
        if (mkdir(hub, 0755) != 0) return;
    }
    char sub[1100];
    const char *dirs[] = {"config", "reshade", "reshade/Shaders", "reshade/Presets", "reshade/Textures", "mods", "mods/romfs", "skins", "logs"};
    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        snprintf(sub, sizeof sub, "%s/%s", hub, dirs[i]);
        mkdir(sub, 0755);
    }

    UiHudConfig udef;
    WidescreenConfig wdef;
    set_ui_defaults(&udef);
    set_ws_defaults(&wdef);

    char h_ui[1100], h_ws[1100], h_ini[1100], h_cloud[1100];
    snprintf(h_ui, sizeof h_ui, "%s/config/ui_hud.json", hub);
    snprintf(h_ws, sizeof h_ws, "%s/config/widescreen.json", hub);
    snprintf(h_ini, sizeof h_ini, "%s/config/botwrecompandroid.ini", hub);
    snprintf(h_cloud, sizeof h_cloud, "%s/config/cloud_sync.json", hub);

    const char *res_dir = getenv("LARECOMP_RES_DIR");
    if (res_dir && *res_dir) {
        char bsrc[1100];
        if (access(h_ui, F_OK) != 0) {
            snprintf(bsrc, sizeof bsrc, "%s/config/ui_hud.json", res_dir);
            copy_file_if_diff(bsrc, h_ui);
        }
        if (access(h_ws, F_OK) != 0) {
            snprintf(bsrc, sizeof bsrc, "%s/config/widescreen.json", res_dir);
            copy_file_if_diff(bsrc, h_ws);
        }
        if (access(h_cloud, F_OK) != 0) {
            snprintf(bsrc, sizeof bsrc, "%s/config/cloud_sync.json", res_dir);
            copy_file_if_diff(bsrc, h_cloud);
        }
    }
    write_ui_defaults_if_missing(h_ui, &udef);
    write_ws_defaults_if_missing(h_ws, &wdef);
    write_cloud_defaults_if_missing(h_cloud);
    copy_file_if_diff(h_ui, "config/ui_hud.json");
    copy_file_if_diff(h_ws, "config/widescreen.json");
    copy_file_if_diff(h_cloud, "config/cloud_sync.json");
    // App-storage botwrecompandroid.ini is authoritative so setup/mode flags are never clobbered by stale hub copies
    if (access("botwrecompandroid.ini", F_OK) != 0) {
        if (access(h_ini, R_OK) == 0) copy_file_if_diff(h_ini, "botwrecompandroid.ini");
    } else if (access("botwrecompandroid.ini", R_OK) == 0) {
        copy_file_if_diff("botwrecompandroid.ini", h_ini);
    }

    snprintf(sub, sizeof sub, "%s/reshade", hub);
    sync_dir_override(sub, "reshade", 0);
    // Clean any stale/renamed mod folders (like romfso) and sync ONLY exact mods/romfs
    clean_stale_mods_root("mods");
    clean_stale_mods_root("../mods");
    if (g_settings.mods_romfs_enabled) {
        snprintf(sub, sizeof sub, "%s/mods/romfs", hub);
        struct stat hs;
        if (stat(sub, &hs) == 0 && S_ISDIR(hs.st_mode)) {
            sync_dir_override(sub, "mods/romfs", 0);
            prune_stale_dir(sub, "mods/romfs", 0);
        }
    }
    snprintf(sub, sizeof sub, "%s/skins", hub);
    sync_dir_override(sub, "skins", 0);
}

void config_hot_save_ui_hud_buttons(const float pos[25][2], const float rad[25]) {
    if (!g_cfg_inited) config_hot_reload();
    for (int i = 0; i < 25; i++) {
        g_ui_cfg.btn_pos[i][0] = pos[i][0];
        g_ui_cfg.btn_pos[i][1] = pos[i][1];
        g_ui_cfg.btn_radius[i] = rad[i];
    }
    mkdir("config", 0755);
    write_ui_json("config/ui_hud.json", &g_ui_cfg);
    const char *hub = config_hotfix_dir();
    if (access(hub, W_OK) == 0) {
        char h_ui[1100];
        snprintf(h_ui, sizeof h_ui, "%s/config/ui_hud.json", hub);
        write_ui_json(h_ui, &g_ui_cfg);
    }
}

void config_hot_reload(void) {
    mkdir("config", 0755);
    config_hot_sync_hub();
    UiHudConfig ui;
    WidescreenConfig ws;
    set_ui_defaults(&ui);
    set_ws_defaults(&ws);

    const char *res_dir = getenv("LARECOMP_RES_DIR");
    if (res_dir && *res_dir) {
        char bsrc[1100];
        if (access("config/ui_hud.json", R_OK) != 0) {
            snprintf(bsrc, sizeof bsrc, "%s/config/ui_hud.json", res_dir);
            copy_file_if_diff(bsrc, "config/ui_hud.json");
        }
        if (access("config/widescreen.json", R_OK) != 0) {
            snprintf(bsrc, sizeof bsrc, "%s/config/widescreen.json", res_dir);
            copy_file_if_diff(bsrc, "config/widescreen.json");
        }
        if (access("config/cloud_sync.json", R_OK) != 0) {
            snprintf(bsrc, sizeof bsrc, "%s/config/cloud_sync.json", res_dir);
            copy_file_if_diff(bsrc, "config/cloud_sync.json");
        }
    }
    write_ui_defaults_if_missing("config/ui_hud.json", &ui);
    write_ws_defaults_if_missing("config/widescreen.json", &ws);
    write_cloud_defaults_if_missing("config/cloud_sync.json");

    char *ujson = read_all_text("config/ui_hud.json");
    if (ujson) {
        json_float(ujson, "ghost_alpha", &ui.ghost_alpha, 0.05f, 1.0f);
        json_float(ujson, "idle_fade_alpha", &ui.idle_fade_alpha, 0.05f, 1.0f);
        json_int(ujson, "idle_fade_ms", &ui.idle_fade_ms, 200, 30000);
        json_int(ujson, "fade_in_ms", &ui.fade_in_ms, 0, 2000);
        json_float(ujson, "stroke_width", &ui.stroke_width, 0.5f, 4.0f);
        json_int(ujson, "right_fill_alpha", &ui.right_fill_alpha, 0, 120);
        json_int(ujson, "cyan_fill_alpha", &ui.cyan_fill_alpha, 10, 255);
        json_int(ujson, "ivory_r", &ui.ivory_r, 0, 255);
        json_int(ujson, "ivory_g", &ui.ivory_g, 0, 255);
        json_int(ujson, "ivory_b", &ui.ivory_b, 0, 255);
        json_int(ujson, "cyan_r", &ui.cyan_r, 0, 255);
        json_int(ujson, "cyan_g", &ui.cyan_g, 0, 255);
        json_int(ujson, "cyan_b", &ui.cyan_b, 0, 255);
        json_float(ujson, "map_pan_gain", &ui.map_pan_gain, 0.5f, 10.0f);
        json_float(ujson, "map_pan_deadzone_bypass", &ui.map_pan_deadzone_bypass, 0.0f, 0.8f);
        json_int(ujson, "map_inertia_ms", &ui.map_inertia_ms, 0, 1000);
        json_float(ujson, "header_bar_frac", &ui.header_bar_frac, 0.05f, 0.35f);
        json_bool(ujson, "show_map_pills", &ui.show_map_pills);
        json_bool(ujson, "show_pause_pills", &ui.show_pause_pills);
        json_bool(ujson, "show_title_back_pill", &ui.show_title_back_pill);
        json_bool(ujson, "show_crouch_whistle_icons", &ui.show_crouch_whistle_icons);
        json_float(ujson, "pill_bottom_offset_u", &ui.pill_bottom_offset_u, 4.0f, 35.0f);
        json_float(ujson, "close_btn_radius_u", &ui.close_btn_radius_u, 1.5f, 6.0f);
        json_float(ujson, "crouch_whistle_radius_u", &ui.crouch_whistle_radius_u, 1.8f, 6.0f);
        parse_buttons_json(ujson, &ui);
        free(ujson);
    }

    char *wjson = read_all_text("config/widescreen.json");
    if (wjson) {
        json_float(wjson, "map_bottom_bar_y_offset", &ws.map_bottom_bar_y_offset, -120.0f, 120.0f);
        json_float(wjson, "map_top_bar_y_offset", &ws.map_top_bar_y_offset, -100.0f, 100.0f);
        json_float(wjson, "map_backdrop_min_w", &ws.map_backdrop_min_w, 600.0f, 20000.0f);
        json_float(wjson, "map_backdrop_min_h", &ws.map_backdrop_min_h, 300.0f, 2000.0f);
        json_float(wjson, "dimmer_min_w", &ws.dimmer_min_w, 600.0f, 3000.0f);
        json_float(wjson, "dimmer_min_h", &ws.dimmer_min_h, 300.0f, 2000.0f);
        json_float(wjson, "dimmer_max_center_x", &ws.dimmer_max_center_x, 1.0f, 300.0f);
        json_float(wjson, "title_cover_min_w", &ws.title_cover_min_w, 300.0f, 2000.0f);
        json_float(wjson, "title_cover_min_h", &ws.title_cover_min_h, 300.0f, 2000.0f);
        json_float(wjson, "loading_band_y_thresh", &ws.loading_band_y_thresh, 200.0f, 360.0f);
        json_float(wjson, "hud_suppressed_fade_alpha", &ws.hud_suppressed_fade_alpha, 0.1f, 1.0f);
        json_bool(wjson, "movie_ambient_fill", &ws.movie_ambient_fill);
        json_float(wjson, "movie_ambient_intensity", &ws.movie_ambient_intensity, 0.0f, 1.5f);
        parse_extra_hashes(wjson, &ws);
        free(wjson);
    }

    g_ui_cfg = ui;
    g_ws_cfg = ws;
    g_cfg_inited = true;
    for (int i = 0; i < 25; i++) {
        if (ui.btn_pos[i][0] >= 0.0f && ui.btn_pos[i][1] >= 0.0f) {
            g_settings.touch_pos2[i][0] = ui.btn_pos[i][0];
            g_settings.touch_pos2[i][1] = ui.btn_pos[i][1];
        }
        if (ui.btn_radius[i] > 0.0f) g_settings.touch_size2[i] = ui.btn_radius[i];
    }
    LOG("[config_hot] loaded config/ui_hud.json & config/widescreen.json (bot_off=%.1f, pan_gain=%.2f)\n",
        ws.map_bottom_bar_y_offset, ui.map_pan_gain);
}

void config_hot_init(void) {
    if (!g_cfg_inited) config_hot_reload();
}

const UiHudConfig *config_ui_hud(void) {
    if (!g_cfg_inited) config_hot_reload();
    return &g_ui_cfg;
}

const WidescreenConfig *config_widescreen(void) {
    if (!g_cfg_inited) config_hot_reload();
    return &g_ws_cfg;
}
