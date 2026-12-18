#include "bps_patcher.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "paths.h"
#include "rt.h"

extern int g_game_version;
static bool g_bundled_bps_ok;

static uint64_t bps_dec_var(const uint8_t *p, size_t len, size_t *pos) {
    uint64_t v = 0, shift = 1;
    while (*pos < len) {
        uint8_t x = p[(*pos)++];
        v += (uint64_t)(x & 0x7Fu) * shift;
        if (x & 0x80u) return v;
        shift <<= 7;
        v += shift;
    }
    return 0;
}

uint8_t *bps_apply(const uint8_t *src, size_t src_len, const uint8_t *pat, size_t pat_len, size_t *out_len) {
    if (!src || !pat || pat_len < 16 || memcmp(pat, "BPS1", 4) != 0) return NULL;
    size_t pos = 4;
    uint64_t slen = bps_dec_var(pat, pat_len, &pos);
    uint64_t dlen = bps_dec_var(pat, pat_len, &pos);
    uint64_t mlen = bps_dec_var(pat, pat_len, &pos);
    if (slen != (uint64_t)src_len || pos + mlen + 12 > pat_len || dlen == 0 || dlen > 128u * 1024u * 1024u) return NULL;
    pos += (size_t)mlen;
    uint8_t *dst = (uint8_t *)malloc((size_t)dlen);
    if (!dst) return NULL;
    size_t end = pat_len - 12, out_p = 0;
    int64_t src_rel = 0, dst_rel = 0;
    while (pos < end) {
        uint64_t d = bps_dec_var(pat, end, &pos);
        uint64_t cmd = d & 3u, ln = (d >> 2) + 1u;
        if (out_p + ln > dlen) { free(dst); return NULL; }
        if (cmd == 0) {
            if (out_p + ln > src_len) { free(dst); return NULL; }
            memcpy(dst + out_p, src + out_p, (size_t)ln);
            out_p += (size_t)ln;
        } else if (cmd == 1) {
            if (pos + ln > end) { free(dst); return NULL; }
            memcpy(dst + out_p, pat + pos, (size_t)ln);
            pos += (size_t)ln;
            out_p += (size_t)ln;
        } else if (cmd == 2) {
            uint64_t o = bps_dec_var(pat, end, &pos);
            src_rel += (o & 1u) ? -(int64_t)(o >> 1) : (int64_t)(o >> 1);
            if (src_rel < 0 || (uint64_t)src_rel + ln > src_len) { free(dst); return NULL; }
            memcpy(dst + out_p, src + src_rel, (size_t)ln);
            src_rel += (int64_t)ln;
            out_p += (size_t)ln;
        } else {
            uint64_t o = bps_dec_var(pat, end, &pos);
            dst_rel += (o & 1u) ? -(int64_t)(o >> 1) : (int64_t)(o >> 1);
            if (dst_rel < 0 || (uint64_t)dst_rel >= dlen) { free(dst); return NULL; }
            for (uint64_t i = 0; i < ln; i++) {
                if ((uint64_t)dst_rel >= out_p) { free(dst); return NULL; }
                dst[out_p++] = dst[dst_rel++];
            }
        }
    }
    if (out_p != dlen) { free(dst); return NULL; }
    *out_len = (size_t)dlen;
    return dst;
}

static void bps_mkdirs(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *s = tmp + 1; *s; s++) {
        if (*s == '/') { *s = 0; mkdir(tmp, 0755); *s = '/'; }
    }
}

void bps_apply_bundled_ui_patches(BnpRead read, void *ud, bool enabled) {
    g_bundled_bps_ok = false;
    if (rt_game_version() != 190 || (g_game_version != 0 && g_game_version != 190)) {
        LOG("[bps] skipping bundled UI .bps patches (requires game_version == 190; rt=%d, loaded=%d)\n",
            rt_game_version(), g_game_version);
        return;
    }
    if (!read || !enabled) return;
    const char *res_dir = getenv("LARECOMP_RES_DIR");
    if (!res_dir || !*res_dir) return;

    // Order: apply RSTB.bps FIRST so no other patch activates if RSTB.bps fails.
    static const struct { const char *vrel; const char *mrel; const char *bps; } pairs[] = {
        {"System/Resource/ResourceSizeTable.product.srsizetable", "System/Resource/ResourceSizeTable.product.srsizetable", "RSTB.bps"},
        {"Font/Font_US.sbfarc", "Font/Font_US.sbfarc", "Font_US.sbfarc.bps"},
        {"Pack/Bootup.pack", "Pack/Bootup.pack", "Bootup.pack.bps"},
        {"Pack/Bootup_USen.pack", "Pack/Bootup_USen.pack", "Bootup_USen.pack.bps"},
        {"Pack/Title.pack", "Pack/Title_tall.pack", "Title_tall.pack.bps"},
        {"Pack/Title.pack", "Pack/Title_wide.pack", "Title_wide.pack.bps"},
    };
    enum { N_PAIRS = sizeof(pairs) / sizeof(pairs[0]) };

    uint64_t sig = 0;
    for (size_t i = 0; i < N_PAIRS; i++) {
        char pp[1024];
        struct stat sb;
        snprintf(pp, sizeof pp, "%s/patches/%s", res_dir, pairs[i].bps);
        if (stat(pp, &sb) != 0) return;  // patches not bundled
        sig = sig * 1315423911ull + (uint64_t)sb.st_size + 1u;
    }

    char want_stamp[64], cur_stamp[64] = "";
    snprintf(want_stamp, sizeof want_stamp, "bps1:%llx\n", (unsigned long long)sig);
    FILE *sf = fopen("mods/romfs/.bps_stamp", "rb");
    if (sf) {
        size_t n = fread(cur_stamp, 1, sizeof(cur_stamp) - 1, sf);
        fclose(sf);
        cur_stamp[n] = 0;
        struct stat rstb_sb;
        if (!strcmp(cur_stamp, want_stamp) &&
            stat("mods/romfs/System/Resource/ResourceSizeTable.product.srsizetable", &rstb_sb) == 0 &&
            rstb_sb.st_size > 0) {
            g_bundled_bps_ok = true;
            return;  // already patched
        }
    }

    uint8_t *outs[N_PAIRS] = {0};
    size_t out_lens[N_PAIRS] = {0};
    int ok_cnt = 0;
    for (size_t i = 0; i < N_PAIRS; i++) {
        char pp[1024];
        snprintf(pp, sizeof pp, "%s/patches/%s", res_dir, pairs[i].bps);
        FILE *pf = fopen(pp, "rb");
        if (!pf) break;
        fseek(pf, 0, SEEK_END);
        long plen = ftell(pf);
        fseek(pf, 0, SEEK_SET);
        if (plen <= 0) { fclose(pf); break; }
        uint8_t *pat = (uint8_t *)malloc((size_t)plen);
        if (!pat) { fclose(pf); break; }
        size_t pr = fread(pat, 1, (size_t)plen, pf);
        fclose(pf);
        size_t slen = 0, dlen = 0;
        uint8_t *src = read(ud, pairs[i].vrel, &slen);
        uint8_t *dst = (pr == (size_t)plen && src) ? bps_apply(src, slen, pat, (size_t)plen, &dlen) : NULL;
        free(pat);
        free(src);
        if (!dst) {
            LOG("[bps] bundled bps failed: %s (aborting bundled patch batch)\n", pairs[i].bps);
            break;
        }
        outs[i] = dst;
        out_lens[i] = dlen;
        ok_cnt++;
    }
    if (ok_cnt == N_PAIRS) {
        int written = 0;
        for (size_t i = 0; i < N_PAIRS; i++) {
            char outp[1024];
            snprintf(outp, sizeof outp, "mods/romfs/%s", pairs[i].mrel);
            bps_mkdirs(outp);
            FILE *of = fopen(outp, "wb");
            if (of) {
                if (fwrite(outs[i], 1, out_lens[i], of) == out_lens[i]) written++;
                fclose(of);
            }
        }
        if (written == N_PAIRS) {
            bps_mkdirs("mods/romfs/.bps_stamp");
            sf = fopen("mods/romfs/.bps_stamp", "wb");
            if (sf) { fputs(want_stamp, sf); fclose(sf); }
            g_bundled_bps_ok = true;
            LOG("[bps] bundled UI .bps patches applied (%d files -> mods/romfs/)\n", written);
        }
    }
    for (size_t i = 0; i < N_PAIRS; i++) free(outs[i]);
}

bool bps_bundled_ui_patches_ok(void) {
    return g_bundled_bps_ok;
}

int bps_title_pack_tier(void) {
    if (rt_game_version() != 190 || g_game_version != 190 || !g_bundled_bps_ok) return 0;
    extern float widescreen_target_aspect(void);
    extern float vk_swapchain_aspect(void);
    float ar = widescreen_target_aspect();
    if (ar <= 0.1f) ar = vk_swapchain_aspect();
    if (ar <= 0.1f) return 0;
    if (ar < 1.75f) return -1;
    if (ar > 1.80f) return 1;
    return 0;
}

void bps_patcher_reset(void) {
    g_bundled_bps_ok = false;
}
