// Clean-room constant-buffer deduplication & reuse caches (Phase 4.2).
// Zero Vulkan/Android dependencies so host unit tests compile with clang -std=c11 -Werror.
// Kill-switch in exec.c: LARECOMP_VK_CBUF_DEDUP=0.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define CBUF_DRV_MAX_SIZE   0x800u
#define CBUF_DRV_SLOTS      16u
#define CBUF_DRV_STAGES     3u   // 0=VS/other, 1=FS, 2=CS

#define CBUF_ADDR_SETS      256u
#define CBUF_ADDR_WAYS      4u   // 1024 entries

#define CBUF_HASH_SETS      256u
#define CBUF_HASH_WAYS      2u   // 512 entries
#define CBUF_HASH_MAX_SIZE  0x4000u

// Fast deterministic 128-bit content hash (splitmix/wy-style mixing, zero UB).
static inline uint64_t cbuf_mix64(uint64_t x) {
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

static inline void cbuf_hash128(const void *data, uint64_t size, uint64_t *out_h0, uint64_t *out_h1) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h0 = 0x9E3779B97F4A7C15ull ^ size;
    uint64_t h1 = 0xBF58476D1CE4E5B9ull ^ (size * 0x94D049BB133111EBull);
    uint64_t i = 0;
    while (i + 16u <= size) {
        uint64_t w0, w1;
        memcpy(&w0, p + i, 8);
        memcpy(&w1, p + i + 8, 8);
        h0 = (h0 ^ w0) * 0x9E3779B97F4A7C15ull;
        h0 = (h0 << 27) | (h0 >> 37);
        h1 = (h1 ^ w1) * 0xD6E8FEB86659FD93ull;
        h1 = (h1 << 31) | (h1 >> 33);
        h0 += h1;
        i += 16u;
    }
    if (i + 8u <= size) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h0 ^= w;
        h1 += w * 0xC2B2AE3D27D4EB4Full;
        i += 8u;
    }
    uint64_t tail = 0;
    uint64_t sh = 0;
    while (i < size) {
        tail |= ((uint64_t)p[i]) << sh;
        sh += 8u;
        i++;
    }
    if (sh) {
        h0 ^= tail;
        h1 ^= (tail << 1) ^ size;
    }
    *out_h0 = cbuf_mix64(h0 ^ (h1 >> 17));
    *out_h1 = cbuf_mix64(h1 ^ (h0 << 13) ^ size);
}

// --- k == 0 driver constant table (drv[0x800]) 16-slot per-stage ring ---
typedef struct {
    uint64_t gen;
    uint64_t seq;
    uint64_t size;
    uint64_t h0, h1;
    uint64_t buf;
    uint64_t off;
    uint8_t data[CBUF_DRV_MAX_SIZE];
} CbufDrvEntry;

typedef struct {
    CbufDrvEntry entries[CBUF_DRV_STAGES][CBUF_DRV_SLOTS];
    uint32_t next[CBUF_DRV_STAGES];
    uint64_t gen;
} CbufDrvRing;

static inline void cbuf_drv_reset(CbufDrvRing *r) {
    r->gen++;
    if (r->gen == 0) {
        memset(r->entries, 0, sizeof r->entries);
        r->gen = 1;
    }
}

static inline bool cbuf_drv_lookup(const CbufDrvRing *r, int stage_slot, const void *data,
                                   uint64_t size, uint64_t h0, uint64_t h1,
                                   uint64_t *out_seq, uint64_t *out_buf, uint64_t *out_off) {
    if (!r->gen || stage_slot < 0 || stage_slot >= (int)CBUF_DRV_STAGES || size > CBUF_DRV_MAX_SIZE)
        return false;
    const CbufDrvEntry *slots = r->entries[stage_slot];
    for (uint32_t i = 0; i < CBUF_DRV_SLOTS; i++) {
        const CbufDrvEntry *e = &slots[i];
        if (e->gen == r->gen && e->size == size && e->h0 == h0 && e->h1 == h1 &&
            memcmp(e->data, data, (size_t)size) == 0) {
            *out_seq = e->seq;
            *out_buf = e->buf;
            *out_off = e->off;
            return true;
        }
    }
    return false;
}

static inline void cbuf_drv_store(CbufDrvRing *r, int stage_slot, uint64_t seq,
                                  const void *data, uint64_t size, uint64_t h0, uint64_t h1,
                                  uint64_t buf, uint64_t off) {
    if (stage_slot < 0 || stage_slot >= (int)CBUF_DRV_STAGES || size > CBUF_DRV_MAX_SIZE)
        return;
    if (!r->gen) r->gen = 1;
    uint32_t idx = r->next[stage_slot] & (CBUF_DRV_SLOTS - 1u);
    r->next[stage_slot] = (idx + 1u) & (CBUF_DRV_SLOTS - 1u);
    CbufDrvEntry *e = &r->entries[stage_slot][idx];
    e->gen = r->gen;
    e->seq = seq;
    e->size = size;
    e->h0 = h0;
    e->h1 = h1;
    e->buf = buf;
    e->off = off;
    memcpy(e->data, data, (size_t)size);
}

// --- k >= 1 game UBO 4-way address cache + 2-way 128-bit content-hash cache ---
typedef struct {
    uint64_t gen;
    uint64_t seq;
    uint64_t addr;
    uint64_t size;
    uint64_t buf;
    uint64_t off;
} CbufAddrEntry;

typedef struct {
    uint64_t gen;
    uint64_t seq;
    uint64_t size;
    uint64_t h0, h1;
    uint64_t buf;
    uint64_t off;
} CbufHashEntry;

typedef struct {
    CbufAddrEntry addr_tab[CBUF_ADDR_SETS][CBUF_ADDR_WAYS];
    uint8_t addr_next[CBUF_ADDR_SETS];
    CbufHashEntry hash_tab[CBUF_HASH_SETS][CBUF_HASH_WAYS];
    uint8_t hash_next[CBUF_HASH_SETS];
    uint64_t gen;
    uint64_t frame;
} CbufDedupCache;

static inline uint32_t cbuf_addr_set(uint64_t addr, uint64_t size) {
    uint64_t h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    return (uint32_t)(h ^ (h >> 32)) & (CBUF_ADDR_SETS - 1u);
}

static inline uint32_t cbuf_hash_set(uint64_t h0, uint64_t size) {
    uint64_t h = h0 ^ (size * 0xD6E8FEB86659FD93ull);
    return (uint32_t)(h ^ (h >> 32)) & (CBUF_HASH_SETS - 1u);
}

static inline void cbuf_dedup_invalidate_all(CbufDedupCache *c) {
    c->gen++;
    if (c->gen == 0) {
        memset(c->addr_tab, 0, sizeof c->addr_tab);
        memset(c->hash_tab, 0, sizeof c->hash_tab);
        c->gen = 1;
    }
}

static inline void cbuf_dedup_begin_frame(CbufDedupCache *c, uint64_t frame) {
    if (c->frame != frame || !c->gen) {
        c->frame = frame;
        cbuf_dedup_invalidate_all(c);
    }
}

// Invalidate address entries overlapping [lo, hi) and bump content-hash safety cleanly.
static inline void cbuf_dedup_invalidate_range(CbufDedupCache *c, uint64_t lo, uint64_t hi) {
    if (!c->gen || hi <= lo) return;
    for (uint32_t s = 0; s < CBUF_ADDR_SETS; s++) {
        for (uint32_t w = 0; w < CBUF_ADDR_WAYS; w++) {
            CbufAddrEntry *e = &c->addr_tab[s][w];
            if (e->gen == c->gen && e->addr < hi && lo < e->addr + e->size) {
                e->gen = 0;
            }
        }
    }
}

static inline bool cbuf_addr_lookup(const CbufDedupCache *c, uint64_t addr, uint64_t size,
                                    uint64_t *out_seq, uint64_t *out_buf, uint64_t *out_off) {
    if (!c->gen) return false;
    uint32_t s = cbuf_addr_set(addr, size);
    const CbufAddrEntry *ways = c->addr_tab[s];
    for (uint32_t w = 0; w < CBUF_ADDR_WAYS; w++) {
        const CbufAddrEntry *e = &ways[w];
        if (e->gen == c->gen && e->addr == addr && e->size == size) {
            *out_seq = e->seq;
            *out_buf = e->buf;
            *out_off = e->off;
            return true;
        }
    }
    return false;
}

static inline void cbuf_addr_store(CbufDedupCache *c, uint64_t seq, uint64_t addr, uint64_t size,
                                   uint64_t buf, uint64_t off) {
    if (!c->gen) c->gen = 1;
    uint32_t s = cbuf_addr_set(addr, size);
    uint32_t w = c->addr_next[s] & (CBUF_ADDR_WAYS - 1u);
    for (uint32_t i = 0; i < CBUF_ADDR_WAYS; i++) {
        if (c->addr_tab[s][i].gen == c->gen && c->addr_tab[s][i].addr == addr && c->addr_tab[s][i].size == size) {
            w = i;
            break;
        }
        if (c->addr_tab[s][i].gen != c->gen) {
            w = i;
        }
    }
    if (w == (c->addr_next[s] & (CBUF_ADDR_WAYS - 1u))) {
        c->addr_next[s] = (uint8_t)((w + 1u) & (CBUF_ADDR_WAYS - 1u));
    }
    c->addr_tab[s][w] = (CbufAddrEntry){c->gen, seq, addr, size, buf, off};
}

static inline bool cbuf_hash_lookup(const CbufDedupCache *c, uint64_t size, uint64_t h0, uint64_t h1,
                                    uint64_t *out_seq, uint64_t *out_buf, uint64_t *out_off) {
    if (!c->gen || size > CBUF_HASH_MAX_SIZE) return false;
    uint32_t s = cbuf_hash_set(h0, size);
    const CbufHashEntry *ways = c->hash_tab[s];
    for (uint32_t w = 0; w < CBUF_HASH_WAYS; w++) {
        const CbufHashEntry *e = &ways[w];
        if (e->gen == c->gen && e->size == size && e->h0 == h0 && e->h1 == h1) {
            *out_seq = e->seq;
            *out_buf = e->buf;
            *out_off = e->off;
            return true;
        }
    }
    return false;
}

static inline void cbuf_hash_store(CbufDedupCache *c, uint64_t seq, uint64_t size,
                                   uint64_t h0, uint64_t h1, uint64_t buf, uint64_t off) {
    if (size > CBUF_HASH_MAX_SIZE) return;
    if (!c->gen) c->gen = 1;
    uint32_t s = cbuf_hash_set(h0, size);
    uint32_t w = c->hash_next[s] & (CBUF_HASH_WAYS - 1u);
    for (uint32_t i = 0; i < CBUF_HASH_WAYS; i++) {
        if (c->hash_tab[s][i].gen == c->gen && c->hash_tab[s][i].size == size &&
            c->hash_tab[s][i].h0 == h0 && c->hash_tab[s][i].h1 == h1) {
            w = i;
            break;
        }
        if (c->hash_tab[s][i].gen != c->gen) {
            w = i;
        }
    }
    if (w == (c->hash_next[s] & (CBUF_HASH_WAYS - 1u))) {
        c->hash_next[s] = (uint8_t)((w + 1u) & (CBUF_HASH_WAYS - 1u));
    }
    c->hash_tab[s][w] = (CbufHashEntry){c->gen, seq, size, h0, h1, buf, off};
}

// Iteration 2 policy helpers:
// 1. CPU-owned UBO caches do not need wiping on render-pass CMD_BARRIER when LARECOMP_VK_CBUF_OPT!=0.
// 2. Enable zero-duplicate cbwin base-snapshot + row-patch path on placed-heap GPUs (Adreno 750) too.
static inline bool cbuf_should_wipe_on_barrier(int cbuf_opt_on) {
    return cbuf_opt_on == 0;
}

static inline bool cbuf_cbwin_auto_on(int cbuf_opt_on, bool gmem_placed, bool gcopy_mode, bool is_mali) {
    if (cbuf_opt_on && gmem_placed) return true;
    return !gmem_placed && gcopy_mode && is_mali;
}

// --- Stage 1 clean-room: render-thread hot lookup micro-cache & placed-heap direct memo ---
#define CBUF_HOT_SLOTS 8u
typedef struct {
    uint64_t gen;
    uint64_t frame;
    uint64_t seq;
    uint64_t addr;
    uint64_t size;
    uint64_t buf;
    uint64_t off;
    uint32_t chunk_idx;
} CbufHotEntry;

typedef struct {
    CbufHotEntry slots[CBUF_HOT_SLOTS];
    uint64_t gen;
} CbufHotCache;

static inline uint32_t cbuf_hot_idx(uint64_t addr, uint64_t size) {
    uint64_t h = (addr >> 8) ^ (size >> 4) ^ (addr >> 15);
    return (uint32_t)(h & (CBUF_HOT_SLOTS - 1u));
}

static inline void cbuf_hot_invalidate_all(CbufHotCache *hc) {
    hc->gen++;
    if (hc->gen == 0) {
        memset(hc->slots, 0, sizeof hc->slots);
        hc->gen = 1;
    }
}

static inline void cbuf_hot_invalidate_range(CbufHotCache *hc, uint64_t lo, uint64_t hi) {
    if (!hc->gen || hi <= lo) return;
    for (uint32_t i = 0; i < CBUF_HOT_SLOTS; i++) {
        CbufHotEntry *e = &hc->slots[i];
        if (e->gen == hc->gen && e->addr < hi && lo < e->addr + e->size) e->gen = 0;
    }
}

static inline bool cbuf_hot_lookup(const CbufHotCache *hc, uint64_t frame, uint64_t addr, uint64_t size,
                                   uint64_t *out_seq, uint64_t *out_buf, uint64_t *out_off, uint32_t *out_chunk_idx) {
    if (!hc->gen) return false;
    const CbufHotEntry *e = &hc->slots[cbuf_hot_idx(addr, size)];
    if (e->gen == hc->gen && e->frame == frame && e->addr == addr && e->size == size) {
        *out_seq = e->seq;
        *out_buf = e->buf;
        *out_off = e->off;
        *out_chunk_idx = e->chunk_idx;
        return true;
    }
    return false;
}

static inline void cbuf_hot_store(CbufHotCache *hc, uint64_t frame, uint64_t seq, uint64_t addr, uint64_t size,
                                  uint64_t buf, uint64_t off, uint32_t chunk_idx) {
    if (!hc->gen) hc->gen = 1;
    hc->slots[cbuf_hot_idx(addr, size)] = (CbufHotEntry){hc->gen, frame, seq, addr, size, buf, off, chunk_idx};
}

// Micro-cache for ubo_direct() placed-heap checks (skips repeated 256-B ubo_inline_has scans).
#define UBO_DIRECT_HOT_SLOTS 8u
typedef struct {
    uint64_t heap_gen;
    uint32_t ubo_gen;
    uint64_t addr;
    uint64_t size;
    bool ok;
} UboDirectHotEntry;

typedef struct {
    UboDirectHotEntry slots[UBO_DIRECT_HOT_SLOTS];
    uint64_t heap_gen;
} UboDirectHotCache;

static inline void ubo_direct_hot_invalidate_all(UboDirectHotCache *dc) {
    dc->heap_gen++;
    if (dc->heap_gen == 0) {
        memset(dc->slots, 0, sizeof dc->slots);
        dc->heap_gen = 1;
    }
}

static inline bool ubo_direct_hot_lookup(const UboDirectHotCache *dc, uint32_t ubo_gen, uint64_t addr, uint64_t size,
                                         bool *out_ok) {
    if (!dc->heap_gen) return false;
    const UboDirectHotEntry *e = &dc->slots[cbuf_hot_idx(addr, size)];
    if (e->heap_gen == dc->heap_gen && e->ubo_gen == ubo_gen && e->addr == addr && e->size == size) {
        *out_ok = e->ok;
        return true;
    }
    return false;
}

static inline void ubo_direct_hot_store(UboDirectHotCache *dc, uint32_t ubo_gen, uint64_t addr, uint64_t size, bool ok) {
    if (!dc->heap_gen) dc->heap_gen = 1;
    dc->slots[cbuf_hot_idx(addr, size)] = (UboDirectHotEntry){dc->heap_gen, ubo_gen, addr, size, ok};
}

// --- Stage 1 clean-room: chunked dirty-range diff & unchanged-slot reuse for large (big=) UBOs ---
#define CBUF_BIG_CHUNK      1024u
#define CBUF_BIG_MAX_SIZE   (128u * 1024u)
#define CBUF_BIG_MAX_CHUNKS (CBUF_BIG_MAX_SIZE / CBUF_BIG_CHUNK)
#define CBUF_BIG_SLOTS      8u
#define CBUF_BIG_MAX_RANGES 16u

typedef struct {
    uint32_t off;
    uint32_t len;
} CbufByteRange;

typedef struct {
    uint64_t gen;
    uint64_t seq;
    uint64_t addr;
    uint64_t size;
    uint64_t buf;
    uint64_t off;
    uint32_t chunk_idx;
    uint32_t nchunks;
    uint64_t chunk_hash[CBUF_BIG_MAX_CHUNKS];
} CbufBigEntry;

typedef struct {
    CbufBigEntry slots[CBUF_BIG_SLOTS];
    uint32_t next;
    uint64_t gen;
} CbufBigCache;

static inline uint64_t cbuf_chunk_hash64(const void *data, uint64_t size) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h0 = 0x9E3779B97F4A7C15ull ^ size;
    uint64_t h1 = 0xBF58476D1CE4E5B9ull;
    uint64_t i = 0;
    while (i + 16u <= size) {
        uint64_t w0, w1;
        memcpy(&w0, p + i, 8);
        memcpy(&w1, p + i + 8, 8);
        h0 = (h0 ^ w0) * 0x9E3779B97F4A7C15ull;
        h1 = (h1 ^ w1) * 0xC2B2AE3D27D4EB4Full;
        h0 = (h0 << 23) | (h0 >> 41);
        h1 = (h1 << 29) | (h1 >> 35);
        i += 16u;
    }
    while (i + 8u <= size) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h0 = (h0 ^ w) * 0xD6E8FEB86659FD93ull;
        i += 8u;
    }
    uint64_t tail = 0, sh = 0;
    while (i < size) {
        tail |= ((uint64_t)p[i]) << sh;
        sh += 8u;
        i++;
    }
    if (sh) h1 ^= tail;
    return cbuf_mix64(h0 ^ (h1 + size));
}

static inline void cbuf_big_hash_chunks(const void *data, uint64_t size, uint64_t *hashes, uint32_t *out_nchunks) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t n = 0;
    for (uint64_t off = 0; off < size && n < CBUF_BIG_MAX_CHUNKS; off += CBUF_BIG_CHUNK) {
        uint64_t len = size - off < CBUF_BIG_CHUNK ? size - off : CBUF_BIG_CHUNK;
        hashes[n++] = cbuf_chunk_hash64(p + off, len);
    }
    *out_nchunks = n;
}

static inline void cbuf_big_invalidate_all(CbufBigCache *bc) {
    bc->gen++;
    if (bc->gen == 0) {
        memset(bc->slots, 0, sizeof bc->slots);
        bc->gen = 1;
    }
}

static inline void cbuf_big_invalidate_range(CbufBigCache *bc, uint64_t lo, uint64_t hi) {
    if (!bc->gen || hi <= lo) return;
    for (uint32_t i = 0; i < CBUF_BIG_SLOTS; i++) {
        CbufBigEntry *e = &bc->slots[i];
        if (e->gen == bc->gen && e->addr < hi && lo < e->addr + e->size) e->gen = 0;
    }
}

static inline CbufBigEntry *cbuf_big_find(CbufBigCache *bc, uint64_t addr, uint64_t size) {
    if (!bc->gen || size <= CBUF_HASH_MAX_SIZE || size > CBUF_BIG_MAX_SIZE) return NULL;
    for (uint32_t i = 0; i < CBUF_BIG_SLOTS; i++) {
        CbufBigEntry *e = &bc->slots[i];
        if (e->gen == bc->gen && e->addr == addr && e->size == size) return e;
    }
    return NULL;
}

typedef struct {
    bool found;
    bool overflow;
    uint32_t ndirty;
    uint32_t nclean;
    uint64_t dirty_bytes;
    CbufByteRange dirty[CBUF_BIG_MAX_RANGES];
    CbufByteRange clean[CBUF_BIG_MAX_RANGES];
} CbufBigDiff;

// Diff live guest bytes against a cached large UBO slot in 1 KiB chunks, writing new chunk hashes into `new_hashes`.
static inline CbufBigDiff cbuf_big_diff(CbufBigCache *bc, uint64_t addr, uint64_t size,
                                        const void *data, uint64_t *new_hashes, uint32_t *out_nchunks,
                                        CbufBigEntry **out_slot) {
    CbufBigDiff d;
    memset(&d, 0, sizeof d);
    cbuf_big_hash_chunks(data, size, new_hashes, out_nchunks);
    CbufBigEntry *e = cbuf_big_find(bc, addr, size);
    if (out_slot) *out_slot = e;
    if (!e || e->nchunks != *out_nchunks) {
        d.dirty_bytes = size;
        return d;
    }
    d.found = true;
    bool in_dirty = false;
    bool has_open = false;
    uint32_t cur_off = 0, cur_len = 0;
    for (uint32_t i = 0; i < *out_nchunks; i++) {
        uint32_t off = i * CBUF_BIG_CHUNK;
        uint32_t len = (uint32_t)(size - off < CBUF_BIG_CHUNK ? size - off : CBUF_BIG_CHUNK);
        bool dirty = new_hashes[i] != e->chunk_hash[i];
        if (dirty) d.dirty_bytes += len;
        if (!has_open) {
            in_dirty = dirty;
            cur_off = off;
            cur_len = len;
            has_open = true;
        } else if (dirty == in_dirty) {
            cur_len += len;
        } else {
            if (in_dirty) {
                if (d.ndirty < CBUF_BIG_MAX_RANGES) d.dirty[d.ndirty++] = (CbufByteRange){cur_off, cur_len};
                else d.overflow = true;
            } else {
                if (d.nclean < CBUF_BIG_MAX_RANGES) d.clean[d.nclean++] = (CbufByteRange){cur_off, cur_len};
                else d.overflow = true;
            }
            in_dirty = dirty;
            cur_off = off;
            cur_len = len;
        }
    }
    if (has_open) {
        if (in_dirty) {
            if (d.ndirty < CBUF_BIG_MAX_RANGES) d.dirty[d.ndirty++] = (CbufByteRange){cur_off, cur_len};
            else d.overflow = true;
        } else {
            if (d.nclean < CBUF_BIG_MAX_RANGES) d.clean[d.nclean++] = (CbufByteRange){cur_off, cur_len};
            else d.overflow = true;
        }
    }
    return d;
}

static inline void cbuf_big_store(CbufBigCache *bc, CbufBigEntry *existing, uint64_t seq, uint64_t addr, uint64_t size,
                                  uint64_t buf, uint64_t off, uint32_t chunk_idx,
                                  const uint64_t *hashes, uint32_t nchunks) {
    if (size <= CBUF_HASH_MAX_SIZE || size > CBUF_BIG_MAX_SIZE || nchunks > CBUF_BIG_MAX_CHUNKS) return;
    if (!bc->gen) bc->gen = 1;
    CbufBigEntry *e = existing;
    if (!e) {
        e = &bc->slots[bc->next & (CBUF_BIG_SLOTS - 1u)];
        bc->next = (bc->next + 1u) & (CBUF_BIG_SLOTS - 1u);
    }
    e->gen = bc->gen;
    e->seq = seq;
    e->addr = addr;
    e->size = size;
    e->buf = buf;
    e->off = off;
    e->chunk_idx = chunk_idx;
    e->nchunks = nchunks;
    memcpy(e->chunk_hash, hashes, (size_t)nchunks * sizeof(uint64_t));
}
