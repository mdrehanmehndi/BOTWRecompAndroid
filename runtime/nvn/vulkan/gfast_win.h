// Helper for placed-heap GMap descriptor windows on Android GPUs whose maxStorageBufferRange
// is smaller than the guest heap (e.g., 2047 MB vs 3120 MB on Adreno).
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint64_t lo, hi;
} GfastWinRange;

// Build a descriptor window [out_base, out_base + out_reach) and populate gmap_tab from sorted,
// non-overlapping, heap-relative ranges. Any ranges completely inside [0, full_reach) are already
// reachable via gmem_, so if the full span from ranges[0].lo exceeds the window reach, the window
// anchors at the first range whose end exceeds full_reach.
static inline int gfast_win_build(const GfastWinRange *ranges, int m, uint64_t gmem_size, uint64_t max_range,
                                  uint64_t align, int gmap_max, uint32_t *gmap_tab, uint64_t *out_base,
                                  uint64_t *out_reach) {
    uint64_t max_r = max_range & ~3ull;
    uint64_t full_reach = gmem_size < max_r ? gmem_size : max_r;
    uint64_t al = align == 0 ? 256ull : (align < 4 ? 4ull : align);
    if (!ranges || m <= 0 || gmap_max <= 0 || !gmem_size || !max_r) {
        if (gmap_tab && gmap_max >= 0) gmap_tab[gmap_max * 4] = 0;
        if (out_base) *out_base = 0;
        if (out_reach) *out_reach = full_reach;
        return 0;
    }
    int start = 0;
    uint64_t base = (ranges[0].lo / al) * al;
    uint64_t win_reach = (gmem_size - base) < max_r ? (gmem_size - base) : max_r;
    if (ranges[m - 1].hi - base > win_reach) {
        for (int i = 0; i < m; i++) {
            if (ranges[i].hi > full_reach) {
                start = i;
                base = (ranges[start].lo / al) * al;
                win_reach = (gmem_size - base) < max_r ? (gmem_size - base) : max_r;
                break;
            }
        }
    }
    int k = 0;
    bool complete = true;
    for (int i = start; i < m; i++) {
        if (ranges[i].hi <= base || ranges[i].lo < base) continue;
        if (k >= gmap_max || ranges[i].hi - base > win_reach) {
            complete = false;
            break;
        }
        gmap_tab[k * 4 + 0] = (uint32_t)ranges[i].lo;
        gmap_tab[k * 4 + 1] = (uint32_t)(ranges[i].hi - ranges[i].lo);
        gmap_tab[k * 4 + 2] = (uint32_t)((ranges[i].lo - base) >> 2);
        k++;
    }
    if (!complete || k == 0) {
        gmap_tab[gmap_max * 4] = 0;
        if (out_base) *out_base = 0;
        if (out_reach) *out_reach = full_reach;
        return 0;
    }
    gmap_tab[gmap_max * 4] = (uint32_t)k;
    if (out_base) *out_base = base;
    if (out_reach) *out_reach = win_reach;
    return k;
}

typedef struct {
    uint64_t lo, hi;
    bool writable;
} GfastCopyRange;

typedef struct {
    uint64_t src_off, dst_off, size;
    bool writable;
} GfastCopyOp;

// Diagnostic reason codes for gfast_win_build_ex():
// 0 = OK, 1 = empty, 2 = GMAP_MAX exceeded, 3 = span > win_reach (e.g. 128 MB on Adreno 750)
static inline int gfast_win_build_ex(const GfastWinRange *ranges, int m, uint64_t gmem_size, uint64_t max_range,
                                     uint64_t align, int gmap_max, uint32_t *gmap_tab, uint64_t *out_base,
                                     uint64_t *out_reach, int *out_reason) {
    uint64_t max_r = max_range & ~3ull;
    uint64_t full_reach = gmem_size < max_r ? gmem_size : max_r;
    uint64_t al = align == 0 ? 256ull : (align < 4 ? 4ull : align);
    if (out_reason) *out_reason = 0;
    if (!ranges || m <= 0 || gmap_max <= 0 || !gmem_size || !max_r) {
        if (gmap_tab && gmap_max >= 0) gmap_tab[gmap_max * 4] = 0;
        if (out_base) *out_base = 0;
        if (out_reach) *out_reach = full_reach;
        if (out_reason) *out_reason = 1;
        return 0;
    }
    int start = 0;
    uint64_t base = (ranges[0].lo / al) * al;
    uint64_t win_reach = (gmem_size - base) < max_r ? (gmem_size - base) : max_r;
    if (ranges[m - 1].hi - base > win_reach) {
        for (int i = 0; i < m; i++) {
            if (ranges[i].hi > full_reach) {
                start = i;
                base = (ranges[start].lo / al) * al;
                win_reach = (gmem_size - base) < max_r ? (gmem_size - base) : max_r;
                break;
            }
        }
    }
    int k = 0;
    int reason = 0;
    for (int i = start; i < m; i++) {
        if (ranges[i].hi <= base || ranges[i].lo < base) continue;
        if (k >= gmap_max) { reason = 2; break; }
        if (ranges[i].hi - base > win_reach) { reason = 3; break; }
        gmap_tab[k * 4 + 0] = (uint32_t)ranges[i].lo;
        gmap_tab[k * 4 + 1] = (uint32_t)(ranges[i].hi - ranges[i].lo);
        gmap_tab[k * 4 + 2] = (uint32_t)((ranges[i].lo - base) >> 2);
        k++;
    }
    if (reason != 0 || k == 0) {
        gmap_tab[gmap_max * 4] = 0;
        if (out_base) *out_base = 0;
        if (out_reach) *out_reach = full_reach;
        if (out_reason) *out_reason = reason ? reason : 1;
        return 0;
    }
    gmap_tab[gmap_max * 4] = (uint32_t)k;
    if (out_base) *out_base = base;
    if (out_reach) *out_reach = win_reach;
    return k;
}

// Merge sorted copy ranges (keeping writable=true if any overlapping/adjacent range is writable)
// and build gfast_buf copy ops + GMap table. Read-only UBO ranges (writable=false) are copied IN
// so nn::vfx shaders can resolve cb8..cb15 pointers via cb0 LDG even when gfast_win_build() fails
// on 128 MB maxStorageBufferRange GPUs (Adreno 750), and are NEVER copied back on finish.
static inline int gfast_copy_build(const GfastCopyRange *ranges, int m, uint64_t gfast_size,
                                   int gmap_max, uint32_t *gmap_tab, GfastCopyOp *out_ops,
                                   uint64_t *out_bytes) {
    if (out_bytes) *out_bytes = 0;
    if (!ranges || m <= 0 || m > gmap_max || !gfast_size) return 0;
    uint64_t off = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = ranges[i].hi - ranges[i].lo;
        if (!len || off + len > gfast_size) return 0;
        if (out_ops) {
            out_ops[i].src_off = ranges[i].lo;
            out_ops[i].dst_off = off;
            out_ops[i].size = len;
            out_ops[i].writable = ranges[i].writable;
        }
        gmap_tab[i * 4 + 0] = (uint32_t)ranges[i].lo;
        gmap_tab[i * 4 + 1] = (uint32_t)len;
        gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        off += (len + 255ull) & ~255ull;
    }
    gmap_tab[gmap_max * 4] = (uint32_t)m;
    if (out_bytes) *out_bytes = off;
    return m;
}

// Decide whether direct VK_KHR_buffer_device_address compute heap access should be enabled.
// Active by default on placed-heap GPUs with bda=1 whose maxStorageBufferRange < guest_heap_size
// (e.g. Adreno 750's 128 MB limit), unless explicitly disabled via LARECOMP_VK_CS_BDA=0.
static inline bool gmem_cs_bda_want(bool bda_cap, uint64_t heap_size, uint64_t max_sbuf_range, const char *env) {
    if (!bda_cap || !heap_size || heap_size <= max_sbuf_range) return false;
    if (env && *env && env[0] == '0' && env[1] == '\0') return false;
    return true;
}

// Compute 4-byte-aligned BDA word address for guest offset `ga` with strict heap bounds clamping.
// Returns false if out of bounds (caller must emit 0 on read and skip on write).
static inline bool gmem_cs_bda_addr(uint64_t bda_base, uint64_t heap_size, uint64_t ga,
                                    uint32_t nbytes, uint64_t *out_addr) {
    if (!bda_base || !heap_size || nbytes == 0u) return false;
    uint64_t aligned_ga = ga & ~3ull;
    if (ga >= heap_size || nbytes > heap_size - ga || aligned_ga + 4ull > heap_size) return false;
    if (out_addr) *out_addr = bda_base + aligned_ga;
    return true;
}
