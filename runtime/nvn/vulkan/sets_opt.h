// Pure C11 Pass 3 optimization helpers:
// - PreFbMemo: O(1) memo for draw_writes() + resolve_feedback() + alias_draw_check() on zero-feedback draws.
// - StageFastMemo: O(1) per-stage descriptor-set / push-descriptor fast-skip cache keyed by
//   (prog, set, seq, tex_gen, ubuf_gen, sbuf_gen, pool_gen, snap_gen, view_gen, ubo_marks_gen, rscale, mirror_w).
// Zero Vulkan/Android header dependency so host unit tests compile with clang -std=c11 -Werror.
// Default ON; opt-out via LARECOMP_VK_SETS_OPT=0.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static inline bool sets_opt_env_enabled(const char *env_val) {
    if (env_val && *env_val) return atoi(env_val) != 0;
    return true;
}

// --- Target A: O(1) pre (draw_writes + resolve_feedback + alias_draw_check) memo ---
typedef struct {
    bool valid;
    bool has_bindless;
    bool in_pass;
    bool rt_dirty;
    bool cur_dwrite;
    uint32_t pass_written;
    uint32_t pass_dup_null;
    uint32_t draw_w;
    int32_t naliases;
    const void *prog;
    uint64_t rt_gen;
    uint64_t dsw_gen;
    uint64_t tex_gen0;
    uint64_t tex_gen1;
    uint64_t ubuf_gen0;
    uint64_t ubuf_gen1;
    uint64_t snap_gen;
    uint64_t view_gen;
} PreFbMemo;

static inline void pre_fb_memo_invalidate(PreFbMemo *m) {
    m->valid = false;
}

static inline bool pre_fb_memo_lookup(const PreFbMemo *m,
                                      const void *prog,
                                      uint64_t rt_gen, uint64_t dsw_gen,
                                      uint64_t tex_gen0, uint64_t tex_gen1,
                                      uint64_t ubuf_gen0, uint64_t ubuf_gen1,
                                      uint64_t snap_gen, uint64_t view_gen,
                                      uint32_t pass_written, uint32_t pass_dup_null,
                                      bool in_pass, bool rt_dirty, int32_t naliases,
                                      uint32_t *out_draw_w, bool *out_cur_dwrite) {
    if (!m->valid) return false;
    if (m->prog != prog || m->rt_gen != rt_gen || m->dsw_gen != dsw_gen) return false;
    if (m->tex_gen0 != tex_gen0 || m->tex_gen1 != tex_gen1) return false;
    if (m->has_bindless && (m->ubuf_gen0 != ubuf_gen0 || m->ubuf_gen1 != ubuf_gen1)) return false;
    if (m->snap_gen != snap_gen || m->view_gen != view_gen) return false;
    if (m->pass_written != pass_written || m->pass_dup_null != pass_dup_null) return false;
    if (m->in_pass != in_pass || m->rt_dirty != rt_dirty || m->naliases != naliases) return false;
    *out_draw_w = m->draw_w;
    *out_cur_dwrite = m->cur_dwrite;
    return true;
}

static inline void pre_fb_memo_store(PreFbMemo *m,
                                     const void *prog, bool has_bindless,
                                     uint64_t rt_gen, uint64_t dsw_gen,
                                     uint64_t tex_gen0, uint64_t tex_gen1,
                                     uint64_t ubuf_gen0, uint64_t ubuf_gen1,
                                     uint64_t snap_gen, uint64_t view_gen,
                                     uint32_t pass_written, uint32_t pass_dup_null,
                                     bool in_pass, bool rt_dirty, int32_t naliases,
                                     uint32_t draw_w, bool cur_dwrite) {
    m->valid = true;
    m->has_bindless = has_bindless;
    m->prog = prog;
    m->rt_gen = rt_gen;
    m->dsw_gen = dsw_gen;
    m->tex_gen0 = tex_gen0;
    m->tex_gen1 = tex_gen1;
    m->ubuf_gen0 = ubuf_gen0;
    m->ubuf_gen1 = ubuf_gen1;
    m->snap_gen = snap_gen;
    m->view_gen = view_gen;
    m->pass_written = pass_written;
    m->pass_dup_null = pass_dup_null;
    m->in_pass = in_pass;
    m->rt_dirty = rt_dirty;
    m->naliases = naliases;
    m->draw_w = draw_w;
    m->cur_dwrite = cur_dwrite;
}

// --- Target B: O(1) per-stage descriptor-set / push-descriptor fast-skip cache ---
#define STAGE_FAST_MAX_DYN 64u

typedef struct {
    bool valid;
    bool has_rscale;
    const void *prog;
    uint32_t set;
    uint64_t seq;
    uint64_t tex_gen;
    uint64_t ubuf_gen;
    uint64_t sbuf_gen;
    uint64_t pool_gen;
    uint64_t snap_gen;
    uint64_t view_gen;
    uint32_t ubo_marks_gen;
    float rscale_row0[4];
    float mirror_w;
    // Cached output (for stage_set_fast):
    uint64_t ds;
    uint32_t ndyn;
    uint32_t dyn[STAGE_FAST_MAX_DYN];
} StageFastEntry;

typedef struct {
    StageFastEntry set_slots[2];   // 0 = VS, 1 = FS (stage_set_fast)
    StageFastEntry push_slots[2];  // 0 = VS, 1 = FS (stage_push_descriptors_inner)
} StageFastMemo;

static inline void stage_fast_memo_invalidate_all(StageFastMemo *m) {
    m->set_slots[0].valid = false;
    m->set_slots[1].valid = false;
    m->push_slots[0].valid = false;
    m->push_slots[1].valid = false;
}

static inline bool stage_fast_key_match(const StageFastEntry *e,
                                        const void *prog, uint32_t set, uint64_t seq,
                                        uint64_t tex_gen, uint64_t ubuf_gen, uint64_t sbuf_gen,
                                        uint64_t pool_gen, uint64_t snap_gen, uint64_t view_gen,
                                        uint32_t ubo_marks_gen,
                                        const float *rscale_row0, float mirror_w) {
    if (!e->valid) return false;
    if (e->prog != prog || e->set != set || e->seq != seq) return false;
    if (e->tex_gen != tex_gen || e->ubuf_gen != ubuf_gen || e->sbuf_gen != sbuf_gen) return false;
    if (e->pool_gen != pool_gen || e->snap_gen != snap_gen || e->view_gen != view_gen) return false;
    if (e->ubo_marks_gen != ubo_marks_gen || e->mirror_w != mirror_w) return false;
    bool has_rs = (rscale_row0 != NULL);
    if (e->has_rscale != has_rs) return false;
    if (has_rs && memcmp(e->rscale_row0, rscale_row0, sizeof e->rscale_row0) != 0) return false;
    return true;
}

static inline void stage_fast_key_store(StageFastEntry *e,
                                        const void *prog, uint32_t set, uint64_t seq,
                                        uint64_t tex_gen, uint64_t ubuf_gen, uint64_t sbuf_gen,
                                        uint64_t pool_gen, uint64_t snap_gen, uint64_t view_gen,
                                        uint32_t ubo_marks_gen,
                                        const float *rscale_row0, float mirror_w) {
    e->valid = true;
    e->prog = prog;
    e->set = set;
    e->seq = seq;
    e->tex_gen = tex_gen;
    e->ubuf_gen = ubuf_gen;
    e->sbuf_gen = sbuf_gen;
    e->pool_gen = pool_gen;
    e->snap_gen = snap_gen;
    e->view_gen = view_gen;
    e->ubo_marks_gen = ubo_marks_gen;
    e->mirror_w = mirror_w;
    e->has_rscale = (rscale_row0 != NULL);
    if (rscale_row0) memcpy(e->rscale_row0, rscale_row0, sizeof e->rscale_row0);
    else memset(e->rscale_row0, 0, sizeof e->rscale_row0);
}

static inline bool stage_fast_set_lookup(const StageFastMemo *m, int sg,
                                         const void *prog, uint32_t set, uint64_t seq,
                                         uint64_t tex_gen, uint64_t ubuf_gen, uint64_t sbuf_gen,
                                         uint64_t pool_gen, uint64_t snap_gen, uint64_t view_gen,
                                         uint32_t ubo_marks_gen,
                                         const float *rscale_row0, float mirror_w,
                                         uint64_t *out_ds, uint32_t *out_dyn, uint32_t *out_ndyn) {
    if (sg < 0 || sg > 1) return false;
    const StageFastEntry *e = &m->set_slots[sg];
    if (!stage_fast_key_match(e, prog, set, seq, tex_gen, ubuf_gen, sbuf_gen,
                              pool_gen, snap_gen, view_gen, ubo_marks_gen,
                              rscale_row0, mirror_w))
        return false;
    *out_ds = e->ds;
    if (out_ndyn) *out_ndyn = e->ndyn;
    if (out_dyn && e->ndyn) memcpy(out_dyn, e->dyn, (size_t)e->ndyn * sizeof(uint32_t));
    return true;
}

static inline void stage_fast_set_store(StageFastMemo *m, int sg,
                                        const void *prog, uint32_t set, uint64_t seq,
                                        uint64_t tex_gen, uint64_t ubuf_gen, uint64_t sbuf_gen,
                                        uint64_t pool_gen, uint64_t snap_gen, uint64_t view_gen,
                                        uint32_t ubo_marks_gen,
                                        const float *rscale_row0, float mirror_w,
                                        uint64_t ds, const uint32_t *dyn, uint32_t ndyn) {
    if (sg < 0 || sg > 1 || ndyn > STAGE_FAST_MAX_DYN) return;
    StageFastEntry *e = &m->set_slots[sg];
    stage_fast_key_store(e, prog, set, seq, tex_gen, ubuf_gen, sbuf_gen,
                         pool_gen, snap_gen, view_gen, ubo_marks_gen,
                         rscale_row0, mirror_w);
    e->ds = ds;
    e->ndyn = ndyn;
    if (dyn && ndyn) memcpy(e->dyn, dyn, (size_t)ndyn * sizeof(uint32_t));
}

static inline bool stage_fast_push_lookup(const StageFastMemo *m, int sg,
                                          const void *prog, uint32_t set, uint64_t seq,
                                          uint64_t tex_gen, uint64_t ubuf_gen, uint64_t sbuf_gen,
                                          uint64_t pool_gen, uint64_t snap_gen, uint64_t view_gen,
                                          uint32_t ubo_marks_gen,
                                          const float *rscale_row0, float mirror_w) {
    if (sg < 0 || sg > 1) return false;
    return stage_fast_key_match(&m->push_slots[sg], prog, set, seq, tex_gen, ubuf_gen, sbuf_gen,
                                pool_gen, snap_gen, view_gen, ubo_marks_gen,
                                rscale_row0, mirror_w);
}

static inline void stage_fast_push_store(StageFastMemo *m, int sg,
                                         const void *prog, uint32_t set, uint64_t seq,
                                         uint64_t tex_gen, uint64_t ubuf_gen, uint64_t sbuf_gen,
                                         uint64_t pool_gen, uint64_t snap_gen, uint64_t view_gen,
                                         uint32_t ubo_marks_gen,
                                         const float *rscale_row0, float mirror_w) {
    if (sg < 0 || sg > 1) return;
    stage_fast_key_store(&m->push_slots[sg], prog, set, seq, tex_gen, ubuf_gen, sbuf_gen,
                         pool_gen, snap_gen, view_gen, ubo_marks_gen,
                         rscale_row0, mirror_w);
}
