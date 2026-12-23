// Pure C11 draw-path optimization helpers (Pass 2: targeting measured #1 dyn & #2 sets/cbuf).
// Zero Vulkan/Android header dependency so host unit tests compile with clang -std=c11 -Werror.
// Default ON; opt-out via LARECOMP_VK_DRAW_OPT=0.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    DYN_DS   = 1u << 0,
    DYN_STEN = 1u << 1,
    DYN_BC   = 1u << 2,
    DYN_POLY = 1u << 3,
    DYN_POFF = 1u << 4,
    DYN_PRE  = 1u << 5,
    DYN_VP   = 1u << 6,
    DYN_SC   = 1u << 7,
    DYN_PART_A = DYN_DS | DYN_STEN | DYN_BC | DYN_POLY | DYN_POFF | DYN_PRE,
    DYN_ALL    = 0xFFu
};

static inline bool draw_opt_env_enabled(const char *env_val) {
    if (env_val && *env_val) return atoi(env_val) != 0;
    return true;
}

// --- O(1) scissor_rect() memo cache for non-RS_OUT or full-screen scissor draws ---
typedef struct {
    bool valid;
    int32_t raw_x, raw_y, raw_w, raw_h;
    int32_t pass_w, pass_h;
    float vp_sx, vp_sy, vp_ox, vp_oy;
    uint8_t t0_grp;
    int32_t out_x, out_y;
    uint32_t out_w, out_h;
} DrawScissorCache;

static inline void draw_scissor_cache_invalidate(DrawScissorCache *c) {
    c->valid = false;
}

static inline bool draw_scissor_cache_lookup(const DrawScissorCache *c,
                                             int32_t raw_x, int32_t raw_y, int32_t raw_w, int32_t raw_h,
                                             int32_t pass_w, int32_t pass_h,
                                             float vp_sx, float vp_sy, float vp_ox, float vp_oy,
                                             uint8_t t0_grp,
                                             int32_t *ox, int32_t *oy, uint32_t *ow, uint32_t *oh) {
    if (!c->valid) return false;
    if (c->raw_x != raw_x || c->raw_y != raw_y || c->raw_w != raw_w || c->raw_h != raw_h) return false;
    if (c->pass_w != pass_w || c->pass_h != pass_h) return false;
    if (c->vp_sx != vp_sx || c->vp_sy != vp_sy || c->vp_ox != vp_ox || c->vp_oy != vp_oy) return false;
    if (c->t0_grp != t0_grp) return false;
    *ox = c->out_x;
    *oy = c->out_y;
    *ow = c->out_w;
    *oh = c->out_h;
    return true;
}

static inline void draw_scissor_cache_store(DrawScissorCache *c,
                                            int32_t raw_x, int32_t raw_y, int32_t raw_w, int32_t raw_h,
                                            int32_t pass_w, int32_t pass_h,
                                            float vp_sx, float vp_sy, float vp_ox, float vp_oy,
                                            uint8_t t0_grp,
                                            int32_t ox, int32_t oy, uint32_t ow, uint32_t oh) {
    c->valid = true;
    c->raw_x = raw_x;
    c->raw_y = raw_y;
    c->raw_w = raw_w;
    c->raw_h = raw_h;
    c->pass_w = pass_w;
    c->pass_h = pass_h;
    c->vp_sx = vp_sx;
    c->vp_sy = vp_sy;
    c->vp_ox = vp_ox;
    c->vp_oy = vp_oy;
    c->t0_grp = t0_grp;
    c->out_x = ox;
    c->out_y = oy;
    c->out_w = ow;
    c->out_h = oh;
}

// --- O(1) k == 0 driver constant buffer memo keyed by (frame, sbuf_gen, size) ---
#define CBUF_DRV_HOT_STAGES 3u

typedef struct {
    bool valid;
    uint64_t frame;
    uint64_t sbuf_gen;
    uint64_t size;
    uint64_t seq;
    uint64_t buf;
    uint64_t off;
} CbufDrvHotSlot;

typedef struct {
    CbufDrvHotSlot slots[CBUF_DRV_HOT_STAGES];
} CbufDrvHotMemo;

static inline void cbuf_drv_hot_reset(CbufDrvHotMemo *m) {
    memset(m, 0, sizeof *m);
}

static inline bool cbuf_drv_hot_lookup(const CbufDrvHotMemo *m, int stage_slot,
                                       uint64_t frame, uint64_t sbuf_gen, uint64_t size,
                                       uint64_t *out_seq, uint64_t *out_buf, uint64_t *out_off) {
    if (stage_slot < 0 || stage_slot >= (int)CBUF_DRV_HOT_STAGES) return false;
    const CbufDrvHotSlot *s = &m->slots[stage_slot];
    if (!s->valid || s->frame != frame || s->sbuf_gen != sbuf_gen || s->size != size) return false;
    *out_seq = s->seq;
    *out_buf = s->buf;
    *out_off = s->off;
    return true;
}

static inline void cbuf_drv_hot_store(CbufDrvHotMemo *m, int stage_slot,
                                      uint64_t frame, uint64_t sbuf_gen, uint64_t size,
                                      uint64_t seq, uint64_t buf, uint64_t off) {
    if (stage_slot < 0 || stage_slot >= (int)CBUF_DRV_HOT_STAGES) return;
    CbufDrvHotSlot *s = &m->slots[stage_slot];
    s->valid = true;
    s->frame = frame;
    s->sbuf_gen = sbuf_gen;
    s->size = size;
    s->seq = seq;
    s->buf = buf;
    s->off = off;
}
