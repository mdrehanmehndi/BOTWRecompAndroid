#include "botw_font.h"

#include <dirent.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <unordered_map>
#include <vector>

extern "C" {
#include "../botw_formats.h"
#include "../nvn/tegra.h"
#include "../rt.h"

uint8_t *fs_romfs_read(const char *path, size_t *size);
uint8_t *fs_romfs_original(const char *path, size_t *size);
uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);
}

#define BCDEC_STATIC
#define BCDEC_BC4BC5_PRECISE
#define BCDEC_IMPLEMENTATION
#include "../nvn/bcdec.h"

namespace {

struct GlyphMetric {
    int8_t left;
    uint8_t glyph_w;
    uint8_t char_w;
};

struct BotwFontData {
    bool ready;
    bool loaded_via_romfs_mount;
    bool load_attempted;
    char source_desc[128];
    uint32_t bntx_fmt;

    uint8_t finf_height;
    uint8_t finf_width;
    uint8_t finf_ascent;
    uint16_t finf_line_feed;
    int8_t def_left;
    uint8_t def_glyph_w;
    uint8_t def_char_w;

    uint8_t cell_w;
    uint8_t cell_h;
    uint8_t nsheets;
    uint16_t baseline;
    uint16_t ncol;
    uint16_t nrow;
    uint16_t sheet_w;
    uint16_t sheet_h;
    uint16_t stride_x;
    uint16_t stride_y;

    std::vector<GlyphMetric> cwdh;
    std::unordered_map<uint32_t, uint16_t> cmap;
    std::vector<std::vector<uint8_t>> sheets_rgba;
};

static pthread_mutex_t g_font_lock = PTHREAD_MUTEX_INITIALIZER;
static BotwFontData g_font = {};

// GPU textures are tied to a specific ImGuiContext + Vulkan backend instance (launcher vs game).
static ImGuiContext *g_gpu_ctx = NULL;
static void *g_gpu_backend = NULL;
static uint32_t g_gpu_gen = 0;
static uint32_t g_cpu_gen = 0;
static std::vector<ImTextureID> g_gpu_tex;

static inline uint16_t rd16(const uint8_t *p) {
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}
static inline uint32_t rd32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static inline uint64_t rd64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static uint32_t utf8_next(const char *&p, const char *end) {
    if (p >= end) return 0;
    uint8_t c0 = (uint8_t)*p++;
    if (c0 < 0x80) return c0;
    if ((c0 & 0xE0) == 0xC0 && p < end) {
        uint8_t c1 = (uint8_t)*p;
        if ((c1 & 0xC0) == 0x80) { p++; return ((uint32_t)(c0 & 0x1F) << 6) | (c1 & 0x3F); }
    } else if ((c0 & 0xF0) == 0xE0 && p + 1 < end) {
        uint8_t c1 = (uint8_t)p[0], c2 = (uint8_t)p[1];
        if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80) {
            p += 2;
            return ((uint32_t)(c0 & 0x0F) << 12) | ((uint32_t)(c1 & 0x3F) << 6) | (c2 & 0x3F);
        }
    } else if ((c0 & 0xF8) == 0xF0 && p + 2 < end) {
        uint8_t c1 = (uint8_t)p[0], c2 = (uint8_t)p[1], c3 = (uint8_t)p[2];
        if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80 && (c3 & 0xC0) == 0x80) {
            p += 3;
            return ((uint32_t)(c0 & 0x07) << 18) | ((uint32_t)(c1 & 0x3F) << 12) |
                   ((uint32_t)(c2 & 0x3F) << 6) | (c3 & 0x3F);
        }
    }
    return '?';
}

static bool decode_bntx_sheets(const uint8_t *bntx, size_t bntx_sz, uint16_t expected_w, uint16_t expected_h,
                               uint8_t expected_sheets, BotwFontData &out) {
    if (bntx_sz < 0x48 || memcmp(bntx, "BNTX", 4) != 0 || memcmp(bntx + 0x20, "NX  ", 4) != 0) return false;
    uint32_t nx_cnt = rd32(bntx + 0x24);
    uint64_t info_arr_off = rd64(bntx + 0x28);
    if (nx_cnt < 1 || info_arr_off + 8 > bntx_sz) return false;
    uint64_t ti = rd64(bntx + info_arr_off);
    if (ti + 0x78 > bntx_sz || memcmp(bntx + ti, "BRTI", 4) != 0) return false;

    uint32_t fmt = rd32(bntx + ti + 0x1C);
    uint32_t bw = rd32(bntx + ti + 0x24);
    uint32_t bh = rd32(bntx + ti + 0x28);
    uint32_t arr_cnt = rd32(bntx + ti + 0x30);
    uint32_t blk_h_log2 = rd32(bntx + ti + 0x34);
    uint64_t ptrs_off = rd64(bntx + ti + 0x70);
    if (ptrs_off + 8 > bntx_sz) return false;
    uint64_t mip0_off = rd64(bntx + ptrs_off);
    if (mip0_off >= bntx_sz) return false;
    if (bw != expected_w || bh != expected_h || bw == 0 || bh == 0 || bw > 4096 || bh > 4096 || blk_h_log2 > 5) {
        return false;
    }

    uint32_t nsheets = expected_sheets > 0 ? expected_sheets : 1;
    if (arr_cnt < nsheets) nsheets = arr_cnt ? arr_cnt : 1;
    uint32_t fmt_type = fmt >> 8;
    uint32_t fmt_comp = fmt & 0xFF;

    uint32_t wb = bw, hb = bh, bpb = 0;
    if (fmt_type == 0x1D) {  // BC4
        wb = (bw + 3) / 4;
        hb = (bh + 3) / 4;
        bpb = 8;
    } else if (fmt_type == 0x02) {  // R8
        bpb = 1;
    } else if (fmt_type == 0x09) {  // RG8 / LA8
        bpb = 2;
    } else if (fmt_type == 0x0B) {  // RGBA8
        bpb = 4;
    } else {
        return false;
    }

    size_t layer_lin_bytes = (size_t)wb * hb * bpb;
    std::vector<uint8_t> lin(layer_lin_bytes * nsheets, 0);
    // Bounds check against Tegra GOB surface size for 1+ layers
    uint32_t row_bytes = wb * bpb;
    uint32_t width_gobs = (row_bytes + 63) / 64;
    uint32_t gob_rows = 8u << blk_h_log2;
    uint64_t block_rows = (hb + gob_rows - 1) / gob_rows;
    uint64_t need_bytes = (uint64_t)nsheets * block_rows * width_gobs * (512ull << blk_h_log2);
    if (mip0_off + need_bytes > bntx_sz) {
        // Clamp to remaining bytes if last block row isn't padded, as long as linear data fits
        if (mip0_off + layer_lin_bytes * nsheets > bntx_sz) return false;
    }

    tegra_deswizzle(bntx + mip0_off, lin.data(), wb, hb, nsheets, bpb, blk_h_log2, 0);

    out.bntx_fmt = fmt;
    out.sheets_rgba.clear();
    out.sheets_rgba.resize(nsheets);

    for (uint32_t s = 0; s < nsheets; s++) {
        const uint8_t *src = lin.data() + (size_t)s * layer_lin_bytes;
        std::vector<uint8_t> &rgba = out.sheets_rgba[s];
        rgba.resize((size_t)bw * bh * 4);

        if (fmt_type == 0x1D) {  // BC4 -> RGBA8 (255, 255, 255, alpha) with V-flip for Switch bottom-up FFNT
            int is_signed = (fmt_comp == 2) ? 1 : 0;
            uint8_t blk_out[16];
            for (uint32_t by = 0; by < hb; by++) {
                for (uint32_t bx = 0; bx < wb; bx++) {
                    const uint8_t *blk = src + ((size_t)by * wb + bx) * 8;
                    bcdec_bc4(blk, blk_out, 4, is_signed);
                    for (uint32_t py = 0; py < 4; py++) {
                        uint32_t sy = by * 4 + py;
                        if (sy >= bh) continue;
                        uint32_t dy = bh - 1 - sy;  // Switch BFFNT sheets are stored bottom-up
                        uint8_t *dst_row = rgba.data() + ((size_t)dy * bw + bx * 4) * 4;
                        for (uint32_t px = 0; px < 4; px++) {
                            if (bx * 4 + px >= bw) continue;
                            uint8_t a = blk_out[py * 4 + px];
                            dst_row[px * 4 + 0] = 255;
                            dst_row[px * 4 + 1] = 255;
                            dst_row[px * 4 + 2] = 255;
                            dst_row[px * 4 + 3] = a;
                        }
                    }
                }
            }
        } else {
            for (uint32_t sy = 0; sy < bh; sy++) {
                uint32_t dy = bh - 1 - sy;
                const uint8_t *srow = src + (size_t)sy * bw * bpb;
                uint8_t *drow = rgba.data() + (size_t)dy * bw * 4;
                for (uint32_t x = 0; x < bw; x++) {
                    if (fmt_type == 0x02) {
                        drow[x * 4 + 0] = 255;
                        drow[x * 4 + 1] = 255;
                        drow[x * 4 + 2] = 255;
                        drow[x * 4 + 3] = srow[x];
                    } else if (fmt_type == 0x09) {
                        drow[x * 4 + 0] = 255;
                        drow[x * 4 + 1] = 255;
                        drow[x * 4 + 2] = 255;
                        drow[x * 4 + 3] = srow[x * 2 + 1] ? srow[x * 2 + 1] : srow[x * 2];
                    } else {  // 0x0B RGBA8
                        drow[x * 4 + 0] = srow[x * 4 + 0];
                        drow[x * 4 + 1] = srow[x * 4 + 1];
                        drow[x * 4 + 2] = srow[x * 4 + 2];
                        drow[x * 4 + 3] = srow[x * 4 + 3];
                    }
                }
            }
        }
    }
    return true;
}

static bool parse_bffnt(const uint8_t *f, size_t n, BotwFontData &out) {
    if (!f || n < 0x34 || memcmp(f, "FFNT", 4) != 0) return false;
    uint16_t bom = rd16(f + 4);
    uint16_t hdr_sz = rd16(f + 6);
    uint16_t nblk = rd16(f + 16);
    if (bom != 0xFEFF || hdr_sz < 0x14 || hdr_sz > n || nblk < 3) return false;

    // FINF is first block at hdr_sz
    if (hdr_sz + 32 > n || memcmp(f + hdr_sz, "FINF", 4) != 0) return false;
    const uint8_t *finf = f + hdr_sz + 8;
    out.finf_height = finf[1];
    out.finf_width = finf[2];
    out.finf_ascent = finf[3];
    out.finf_line_feed = rd16(finf + 4);
    out.def_left = (int8_t)finf[8];
    out.def_glyph_w = finf[9];
    out.def_char_w = finf[10];
    uint32_t off_tglp = rd32(finf + 12);
    uint32_t off_cwdh = rd32(finf + 16);
    uint32_t off_cmap = rd32(finf + 20);
    if (out.finf_height == 0) out.finf_height = 39;
    if (out.finf_line_feed == 0) out.finf_line_feed = out.finf_height;

    if (off_tglp + 24 > n || off_tglp < 8 || memcmp(f + off_tglp - 8, "TGLP", 4) != 0) return false;
    const uint8_t *tglp = f + off_tglp;
    out.cell_w = tglp[0];
    out.cell_h = tglp[1];
    out.nsheets = tglp[2];
    out.baseline = rd16(tglp + 8);
    out.ncol = rd16(tglp + 12);
    out.nrow = rd16(tglp + 14);
    out.sheet_w = rd16(tglp + 16);
    out.sheet_h = rd16(tglp + 18);
    uint32_t sheet_off = rd32(tglp + 20);
    if (out.cell_w == 0 || out.cell_h == 0 || out.ncol == 0 || out.nrow == 0 || sheet_off >= n) return false;

    out.stride_x = ((uint32_t)out.ncol * (out.cell_w + 1) <= out.sheet_w) ? (out.cell_w + 1) : out.cell_w;
    out.stride_y = ((uint32_t)out.nrow * (out.cell_h + 1) <= out.sheet_h) ? (out.cell_h + 1) : out.cell_h;

    if (!decode_bntx_sheets(f + sheet_off, n - sheet_off, out.sheet_w, out.sheet_h, out.nsheets, out)) {
        return false;
    }

    // CWDH linked list
    out.cwdh.clear();
    uint32_t cwdh_off = off_cwdh;
    int guard = 0;
    while (cwdh_off != 0 && guard++ < 64) {
        if (cwdh_off < 8 || cwdh_off + 8 > n || memcmp(f + cwdh_off - 8, "CWDH", 4) != 0) break;
        uint16_t s_idx = rd16(f + cwdh_off);
        uint16_t e_idx = rd16(f + cwdh_off + 2);
        uint32_t nxt = rd32(f + cwdh_off + 4);
        if (e_idx < s_idx) break;
        size_t cnt = (size_t)e_idx - s_idx + 1;
        if (cwdh_off + 8 + cnt * 3 > n) break;
        if ((size_t)e_idx + 1 > out.cwdh.size()) {
            out.cwdh.resize((size_t)e_idx + 1, {out.def_left, out.def_glyph_w, out.def_char_w});
        }
        const uint8_t *ent = f + cwdh_off + 8;
        for (size_t i = 0; i < cnt; i++) {
            out.cwdh[s_idx + i] = {(int8_t)ent[i * 3 + 0], ent[i * 3 + 1], ent[i * 3 + 2]};
        }
        cwdh_off = nxt;
    }

    // CMAP linked list
    out.cmap.clear();
    uint32_t cmap_off = off_cmap;
    guard = 0;
    while (cmap_off != 0 && guard++ < 64) {
        if (cmap_off < 8 || cmap_off + 16 > n || memcmp(f + cmap_off - 8, "CMAP", 4) != 0) break;
        uint32_t c0 = rd32(f + cmap_off + 0);
        uint32_t c1 = rd32(f + cmap_off + 4);
        uint16_t method = rd16(f + cmap_off + 8);
        uint32_t nxt = rd32(f + cmap_off + 12);

        if (method == 0 && c1 >= c0 && cmap_off + 18 <= n) {
            uint16_t first_g = rd16(f + cmap_off + 16);
            uint32_t span = c1 - c0 + 1;
            if (span <= 65536) {
                for (uint32_t i = 0; i < span; i++) out.cmap[c0 + i] = (uint16_t)(first_g + i);
            }
        } else if (method == 1 && c1 >= c0 && cmap_off + 16 <= n) {
            uint32_t span = c1 - c0 + 1;
            if (span <= 65536 && cmap_off + 16 + (size_t)span * 2 <= n) {
                for (uint32_t i = 0; i < span; i++) {
                    uint16_t g = rd16(f + cmap_off + 16 + i * 2);
                    if (g != 0xFFFF) out.cmap[c0 + i] = g;
                }
            }
        } else if (method == 2 && cmap_off + 20 <= n) {
            uint16_t n_ent = rd16(f + cmap_off + 16);
            if (cmap_off + 20 + (size_t)n_ent * 8 <= n) {
                for (uint16_t i = 0; i < n_ent; i++) {
                    uint32_t cp = rd32(f + cmap_off + 20 + (size_t)i * 8);
                    uint16_t g = rd16(f + cmap_off + 20 + (size_t)i * 8 + 4);
                    if (g != 0xFFFF) out.cmap[cp] = g;
                }
            }
        }
        cmap_off = nxt;
    }

    out.ready = !out.cmap.empty() && !out.cwdh.empty() && !out.sheets_rgba.empty();
    return out.ready;
}

static uint8_t *read_font_sbfarc_sized(size_t *out_sz, std::string &out_path, bool &used_mount) {
    static const char *const kCandidates[] = {
        "Font/Font_US.sbfarc",
        "Font/Font_EU.sbfarc",
        "Font/Font_JP.sbfarc",
        "Font/Font_CN.sbfarc",
        "Font/Font_KR.sbfarc",
        "Font/Font_TH.sbfarc",
        "Font/Font_TW.sbfarc",
    };
    used_mount = false;
    *out_sz = 0;
    for (const char *rel : kCandidates) {
        size_t sz = 0;
        if (uint8_t *d = fs_romfs_read(rel, &sz)) {
            *out_sz = sz;
            out_path = rel;
            used_mount = true;
            return d;
        }
    }
    for (const char *rel : kCandidates) {
        size_t sz = 0;
        if (uint8_t *d = fs_romfs_original(rel, &sz)) {
            *out_sz = sz;
            out_path = rel;
            return d;
        }
    }
    const char *dirs[2] = {g_romfs_update_link, g_romfs_link ? g_romfs_link : g_romfs_dir};
    for (const char *dir_base : dirs) {
        if (!dir_base || !*dir_base) continue;
        std::string fdir = std::string(dir_base) + "/Font";
        if (DIR *dp = opendir(fdir.c_str())) {
            struct dirent *de;
            while ((de = readdir(dp)) != NULL) {
                if (strncmp(de->d_name, "Font_", 5) != 0) continue;
                size_t len = strlen(de->d_name);
                if (len < 12 || strcmp(de->d_name + len - 7, ".sbfarc") != 0) continue;
                std::string rel = std::string("Font/") + de->d_name;
                size_t sz = 0;
                if (uint8_t *d = fs_romfs_original(rel.c_str(), &sz)) {
                    closedir(dp);
                    *out_sz = sz;
                    out_path = rel;
                    return d;
                }
            }
            closedir(dp);
        }
    }
    return NULL;
}

static bool load_font_impl_locked(void) {
    g_font.load_attempted = true;
    size_t raw_sz = 0;
    std::string rel_path;
    bool via_mount = false;
    uint8_t *raw = read_font_sbfarc_sized(&raw_sz, rel_path, via_mount);
    if (!raw || raw_sz < 16) {
        free(raw);
        return false;
    }

    uint8_t *sarc_buf = raw;
    size_t sarc_sz = raw_sz;
    uint8_t *decompressed = NULL;
    if (memcmp(raw, "Yaz0", 4) == 0) {
        decompressed = yaz0_decompress(raw, raw_sz, &sarc_sz);
        free(raw);
        raw = NULL;
        if (!decompressed) return false;
        sarc_buf = decompressed;
    }

    SarcArchive arc;
    if (!sarc_read(sarc_buf, sarc_sz, false, &arc)) {
        free(sarc_buf);
        return false;
    }

    static const char *const kBffntNames[] = {"Normal_00.bffnt", "NormalS_00.bffnt"};
    SarcFile *picked = NULL;
    for (const char *bn : kBffntNames) {
        if ((picked = sarc_find(&arc, bn)) != NULL) break;
    }
    if (!picked) {
        for (int i = 0; i < arc.count; i++) {
            const char *nm = arc.files[i].name;
            size_t nl = nm ? strlen(nm) : 0;
            if (nl >= 6 && strcmp(nm + nl - 6, ".bffnt") == 0) {
                picked = &arc.files[i];
                break;
            }
        }
    }

    BotwFontData next = {};
    next.load_attempted = true;
    next.loaded_via_romfs_mount = via_mount;
    bool ok = picked && parse_bffnt(picked->data, picked->size, next);
    if (ok) {
        snprintf(next.source_desc, sizeof next.source_desc, "%s:%s", rel_path.c_str(), picked->name);
        g_font = std::move(next);
        g_cpu_gen++;
        fprintf(stderr, "[botw_font] loaded %s (fmt=0x%04x, %zu glyphs, %zu sheets %ux%u)\n",
                g_font.source_desc, g_font.bntx_fmt, g_font.cmap.size(),
                g_font.sheets_rgba.size(), g_font.sheet_w, g_font.sheet_h);
    }

    sarc_free(&arc);
    free(sarc_buf);
    return ok;
}

static void ensure_loaded_locked(void) {
    // Load once initially; if loaded only before romfs mount (or failed before import), retry once mount becomes live.
    if (!g_font.load_attempted) {
        load_font_impl_locked();
        return;
    }
    if (g_font.ready && !g_font.loaded_via_romfs_mount) {
        // Check cheaply if mounted romfs became ready (allows mod overrides in-game)
        size_t probe_sz = 0;
        if (uint8_t *probe = fs_romfs_read("Font/Font_US.sbfarc", &probe_sz)) {
            free(probe);
            load_font_impl_locked();
        }
    }
}

static bool ensure_gpu_textures_locked(void) {
    if (!g_font.ready) return false;
    ImGuiContext *ctx = ImGui::GetCurrentContext();
    void *backend = ctx ? ImGui::GetIO().BackendRendererUserData : NULL;
    if (!ctx || !backend) return false;

    if (g_gpu_ctx == ctx && g_gpu_backend == backend && g_gpu_gen == g_cpu_gen &&
        g_gpu_tex.size() == g_font.sheets_rgba.size()) {
        return true;
    }

    g_gpu_tex.clear();
    g_gpu_tex.resize(g_font.sheets_rgba.size(), (ImTextureID)0);
    for (size_t i = 0; i < g_font.sheets_rgba.size(); i++) {
        uint64_t tid = vk_imgui_texture_rgba(g_font.sheets_rgba[i].data(), g_font.sheet_w, g_font.sheet_h);
        if (!tid) return false;
        g_gpu_tex[i] = (ImTextureID)tid;
    }
    g_gpu_ctx = ctx;
    g_gpu_backend = backend;
    g_gpu_gen = g_cpu_gen;
    return true;
}

static bool lookup_glyph_locked(uint32_t cp, uint16_t &glyph_idx, GlyphMetric &met) {
    auto it = g_font.cmap.find(cp);
    if (it == g_font.cmap.end()) return false;
    glyph_idx = it->second;
    if (glyph_idx < g_font.cwdh.size()) met = g_font.cwdh[glyph_idx];
    else met = {g_font.def_left, g_font.def_glyph_w, g_font.def_char_w};
    return true;
}

static inline float glyph_advance_px(uint32_t cp, float scale, float fallback_h) {
    uint16_t gi = 0;
    GlyphMetric met = {};
    if (lookup_glyph_locked(cp, gi, met)) return (float)met.char_w * scale;
    ImFont *fb = ImGui::GetFont();
    if (!fb) return fallback_h * 0.5f;
    char buf[8];
    int n = 0;
    if (cp < 0x80) buf[n++] = (char)cp;
    else if (cp < 0x800) { buf[n++] = (char)(0xC0 | (cp >> 6)); buf[n++] = (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) {
        buf[n++] = (char)(0xE0 | (cp >> 12)); buf[n++] = (char)(0x80 | ((cp >> 6) & 0x3F)); buf[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        buf[n++] = (char)(0xF0 | (cp >> 18)); buf[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[n++] = (char)(0x80 | ((cp >> 6) & 0x3F)); buf[n++] = (char)(0x80 | (cp & 0x3F));
    }
    return fb->CalcTextSizeA(fallback_h, FLT_MAX, 0.0f, buf, buf + n).x;
}

}  // namespace

bool botw_font_ready(void) {
    pthread_mutex_lock(&g_font_lock);
    ensure_loaded_locked();
    bool ok = g_font.ready;
    pthread_mutex_unlock(&g_font_lock);
    return ok;
}

void botw_font_reload(void) {
    pthread_mutex_lock(&g_font_lock);
    load_font_impl_locked();
    pthread_mutex_unlock(&g_font_lock);
}

bool botw_font_has_glyphs(const char *text, const char *end) {
    if (!text) return false;
    if (!end) end = text + strlen(text);
    pthread_mutex_lock(&g_font_lock);
    ensure_loaded_locked();
    bool ok = g_font.ready;
    if (ok) {
        const char *p = text;
        while (p < end) {
            uint32_t cp = utf8_next(p, end);
            if (cp == '\n' || cp == '\r' || cp == '\t') continue;
            if (g_font.cmap.find(cp) == g_font.cmap.end()) {
                ok = false;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_font_lock);
    return ok;
}

ImVec2 botw_font_calc_size(float height_px, const char *text, const char *end, float tracking_px) {
    if (!text) return ImVec2(0.0f, 0.0f);
    if (!end) end = text + strlen(text);
    if (text >= end) return ImVec2(0.0f, height_px);

    pthread_mutex_lock(&g_font_lock);
    ensure_loaded_locked();
    if (!g_font.ready) {
        pthread_mutex_unlock(&g_font_lock);
        ImFont *fb = ImGui::GetFont();
        return fb ? fb->CalcTextSizeA(height_px, FLT_MAX, 0.0f, text, end) : ImVec2(0.0f, height_px);
    }

    float sc = height_px / (float)g_font.finf_height;
    float max_w = 0.0f, cur_w = 0.0f;
    int lines = 1, line_chars = 0;
    const char *p = text;
    while (p < end) {
        uint32_t cp = utf8_next(p, end);
        if (cp == '\r') continue;
        if (cp == '\n') {
            if (line_chars > 0 && tracking_px != 0.0f) cur_w -= tracking_px;
            if (cur_w > max_w) max_w = cur_w;
            cur_w = 0.0f;
            line_chars = 0;
            lines++;
            continue;
        }
        cur_w += glyph_advance_px(cp, sc, height_px) + tracking_px;
        line_chars++;
    }
    if (line_chars > 0 && tracking_px != 0.0f) cur_w -= tracking_px;
    if (cur_w > max_w) max_w = cur_w;
    float total_h = (lines > 1) ? ((float)(lines - 1) * (float)g_font.finf_line_feed * sc + height_px) : height_px;
    pthread_mutex_unlock(&g_font_lock);
    return ImVec2(max_w > 0.0f ? max_w : 0.0f, total_h);
}

const char *botw_font_word_wrap(float height_px, const char *text, const char *end, float max_width_px) {
    if (!text) return NULL;
    if (!end) end = text + strlen(text);
    if (text >= end || max_width_px <= 0.0f) return end;

    pthread_mutex_lock(&g_font_lock);
    ensure_loaded_locked();
    if (!g_font.ready) {
        pthread_mutex_unlock(&g_font_lock);
        ImFont *fb = ImGui::GetFont();
        if (!fb) return end;
        return fb->CalcWordWrapPositionA(height_px / fb->FontSize, text, end, max_width_px);
    }

    float sc = height_px / (float)g_font.finf_height;
    float line_w = 0.0f;
    const char *word_start = text;
    const char *last_break = NULL;
    const char *p = text;
    while (p < end) {
        const char *prev = p;
        uint32_t cp = utf8_next(p, end);
        if (cp == '\n') {
            pthread_mutex_unlock(&g_font_lock);
            return prev;
        }
        float adv = glyph_advance_px(cp, sc, height_px);
        if (cp == ' ' || cp == '\t') {
            last_break = prev;
            word_start = p;
        }
        if (line_w + adv > max_width_px && prev > text) {
            const char *ret = last_break ? last_break : prev;
            pthread_mutex_unlock(&g_font_lock);
            return ret;
        }
        line_w += adv;
        (void)word_start;
    }
    pthread_mutex_unlock(&g_font_lock);
    return end;
}

void botw_font_draw_text(ImDrawList *dl, ImVec2 pos, float height_px, ImU32 col, const char *text,
                         bool drop_shadow, const char *end, float tracking_px, float italic_shear, bool bold) {
    if (!dl || !text) return;
    if (!end) end = text + strlen(text);
    if (text >= end) return;

    pthread_mutex_lock(&g_font_lock);
    ensure_loaded_locked();
    if (!g_font.ready || !ensure_gpu_textures_locked()) {
        pthread_mutex_unlock(&g_font_lock);
        ImFont *fb = ImGui::GetFont();
        if (!fb) return;
        if (drop_shadow) {
            float off = fmaxf(1.5f, height_px * 0.065f);
            ImU32 sa = (ImU32)(((col >> IM_COL32_A_SHIFT) & 0xFF) * 0.85f);
            dl->AddText(fb, height_px, ImVec2(pos.x + off, pos.y + off), IM_COL32(0, 0, 0, sa), text, end);
        }
        dl->AddText(fb, height_px, pos, col, text, end);
        return;
    }

    float sc = height_px / (float)g_font.finf_height;
    float line_adv = (float)g_font.finf_line_feed * sc;
    uint32_t per_sheet = (uint32_t)g_font.ncol * (uint32_t)g_font.nrow;
    ImFont *fb = ImGui::GetFont();

    auto emit_pass = [&](ImVec2 origin, ImU32 pass_col) {
        float pen_x = origin.x;
        float pen_y = origin.y;
        const char *p = text;
        while (p < end) {
            const char *ch_start = p;
            uint32_t cp = utf8_next(p, end);
            if (cp == '\r') continue;
            if (cp == '\n') {
                pen_x = origin.x;
                pen_y += line_adv;
                continue;
            }
            uint16_t gi = 0;
            GlyphMetric met = {};
            if (lookup_glyph_locked(cp, gi, met)) {
                uint32_t sheet = per_sheet ? (gi / per_sheet) : 0;
                uint32_t local = per_sheet ? (gi % per_sheet) : gi;
                if (met.glyph_w > 0 && sheet < g_gpu_tex.size() && g_gpu_tex[sheet]) {
                    uint32_t col_i = local % g_font.ncol;
                    uint32_t row_i = local / g_font.ncol;
                    uint32_t px0 = col_i * g_font.stride_x + 1;
                    uint32_t py0 = row_i * g_font.stride_y + 1;
                    uint32_t px1 = px0 + met.glyph_w;
                    uint32_t py1 = py0 + g_font.cell_h;
                    float u0 = (float)px0 / (float)g_font.sheet_w;
                    float v0 = (float)py0 / (float)g_font.sheet_h;
                    float u1 = (float)px1 / (float)g_font.sheet_w;
                    float v1 = (float)py1 / (float)g_font.sheet_h;

                    float gx0 = pen_x + (float)met.left * sc;
                    float gy0 = pen_y;
                    float gx1 = gx0 + (float)met.glyph_w * sc;
                    float gy1 = gy0 + (float)g_font.cell_h * sc;
                    if (italic_shear != 0.0f) {
                        float sh = (gy1 - gy0) * italic_shear;
                        dl->AddImageQuad(g_gpu_tex[sheet],
                                         ImVec2(gx0 + sh, gy0), ImVec2(gx1 + sh, gy0),
                                         ImVec2(gx1, gy1), ImVec2(gx0, gy1),
                                         ImVec2(u0, v0), ImVec2(u1, v0),
                                         ImVec2(u1, v1), ImVec2(u0, v1), pass_col);
                    } else {
                        dl->AddImage(g_gpu_tex[sheet], ImVec2(gx0, gy0), ImVec2(gx1, gy1),
                                     ImVec2(u0, v0), ImVec2(u1, v1), pass_col);
                    }
                }
                pen_x += (float)met.char_w * sc + tracking_px;
            } else if (fb) {
                dl->AddText(fb, height_px, ImVec2(pen_x, pen_y), pass_col, ch_start, p);
                pen_x += fb->CalcTextSizeA(height_px, FLT_MAX, 0.0f, ch_start, p).x + tracking_px;
            }
        }
    };

    if (drop_shadow) {
        float off = fmaxf(1.5f, height_px * 0.065f);
        ImU32 sa = (ImU32)(((col >> IM_COL32_A_SHIFT) & 0xFF) * 0.85f);
        emit_pass(ImVec2(pos.x + off, pos.y + off), IM_COL32(0, 0, 0, sa));
    }
    if (bold) {
        float bdx = fmaxf(0.95f, height_px * 0.042f);
        float bdy = fmaxf(0.35f, height_px * 0.015f);
        ImU32 ba = (ImU32)(((col >> IM_COL32_A_SHIFT) & 0xFF) * 0.82f);
        ImU32 bcol = (col & 0x00FFFFFFu) | (ba << IM_COL32_A_SHIFT);
        emit_pass(ImVec2(pos.x + bdx, pos.y), bcol);
        emit_pass(ImVec2(pos.x + bdx * 0.5f, pos.y + bdy), bcol);
    }
    emit_pass(pos, col);
    pthread_mutex_unlock(&g_font_lock);
}

void botw_font_get_info(char *name_out, size_t name_cap, uint32_t *bntx_fmt_out,
                        int *glyph_count_out, int *sheet_count_out) {
    pthread_mutex_lock(&g_font_lock);
    ensure_loaded_locked();
    if (name_out && name_cap) snprintf(name_out, name_cap, "%s", g_font.ready ? g_font.source_desc : "");
    if (bntx_fmt_out) *bntx_fmt_out = g_font.ready ? g_font.bntx_fmt : 0;
    if (glyph_count_out) *glyph_count_out = g_font.ready ? (int)g_font.cmap.size() : 0;
    if (sheet_count_out) *sheet_count_out = g_font.ready ? (int)g_font.sheets_rgba.size() : 0;
    pthread_mutex_unlock(&g_font_lock);
}
