// Clean-room VFX / compute snapshot coherency guard (Phase 4.1, Upstream #272).
// Tracks in-flight GPU-written guest heap ranges so translation-time compute snapshots
// (cs_snap_prepare in exec.c) fix slow rain/bomb/nn::vfx simulation on placed-heap
// Turnip/Adreno 750 without ever overwriting uncompleted GPU writes with stale CPU bytes.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define VFX_GUARD_SLOTS 64u

typedef struct {
    uint64_t lo, hi, seq;
    bool valid;
} VfxGuardRange;

typedef struct {
    VfxGuardRange slots[VFX_GUARD_SLOTS];
    uint32_t next;
    uint32_t active;
    uint64_t min_lo, max_hi;
    uint64_t overflow_seq; // if ring wraps while older entries remain in-flight
} VfxGpuWriteGuard;

static inline void vfx_guard_reset(VfxGpuWriteGuard *g) {
    memset(g, 0, sizeof *g);
}

// Decide whether cs_snap is enabled for placed-heap global memory (gwin_mode).
// Default OFF (Phase 4.1b: cs_snap was not the rain slow-mo root cause; 50-55 fbcopy/f was).
// LARECOMP_VK_CS_SNAP=1 opts in (protected by VfxGpuWriteGuard).
static inline bool vfx_cs_snap_enabled(bool gwin_mode, const char *env_val) {
    if (!gwin_mode) return false;
    if (env_val && *env_val) return atoi(env_val) != 0;
    return false;
}

// Record that a GPU draw or compute dispatch submitted as `seq` may write [lo, hi) in heap offsets.
static inline void vfx_guard_mark_write(VfxGpuWriteGuard *g, uint64_t lo, uint64_t hi, uint64_t seq) {
    if (hi <= lo || !seq) return;
    // Coalesce into an existing valid overlapping/adjacent slot if possible.
    for (uint32_t i = 0; i < VFX_GUARD_SLOTS; i++) {
        VfxGuardRange *r = &g->slots[i];
        if (!r->valid) continue;
        if (lo <= r->hi && hi >= r->lo) {
            if (lo < r->lo) r->lo = lo;
            if (hi > r->hi) r->hi = hi;
            if (seq > r->seq) r->seq = seq;
            if (r->lo < g->min_lo) g->min_lo = r->lo;
            if (r->hi > g->max_hi) g->max_hi = r->hi;
            return;
        }
    }
    VfxGuardRange *dst = &g->slots[g->next];
    if (dst->valid && dst->seq > g->overflow_seq) {
        // Conservatively remember the evicted slot's seq so snapshot checks stay safe.
        g->overflow_seq = dst->seq;
    }
    if (!dst->valid) {
        if (!g->active) { g->min_lo = lo; g->max_hi = hi; }
        g->active++;
    }
    if (lo < g->min_lo) g->min_lo = lo;
    if (hi > g->max_hi) g->max_hi = hi;
    dst->lo = lo;
    dst->hi = hi;
    dst->seq = seq;
    dst->valid = true;
    g->next = (g->next + 1u) % VFX_GUARD_SLOTS;
}

// Return true iff [lo, hi) has no in-flight GPU write (seq > completed_seq).
// Safe to call before taking a CPU-side snapshot of compute storage inputs.
static inline bool vfx_guard_can_snapshot(const VfxGpuWriteGuard *g, uint64_t lo, uint64_t hi, uint64_t completed_seq) {
    if (hi <= lo) return true;
    if (g->overflow_seq > completed_seq) return false;
    if (!g->active || hi <= g->min_lo || lo >= g->max_hi) return true;
    for (uint32_t i = 0; i < VFX_GUARD_SLOTS; i++) {
        const VfxGuardRange *r = &g->slots[i];
        if (!r->valid || r->seq <= completed_seq) continue;
        if (lo < r->hi && hi > r->lo) return false;
    }
    return true;
}

// Reclaim entries whose GPU submission has already finished.
static inline void vfx_guard_retire(VfxGpuWriteGuard *g, uint64_t completed_seq) {
    if (g->overflow_seq <= completed_seq) g->overflow_seq = 0;
    if (!g->active) return;
    uint32_t active = 0;
    uint64_t min_lo = ~0ull, max_hi = 0;
    for (uint32_t i = 0; i < VFX_GUARD_SLOTS; i++) {
        VfxGuardRange *r = &g->slots[i];
        if (!r->valid) continue;
        if (r->seq <= completed_seq) {
            r->valid = false;
        } else {
            active++;
            if (r->lo < min_lo) min_lo = r->lo;
            if (r->hi > max_hi) max_hi = r->hi;
        }
    }
    g->active = active;
    g->min_lo = active ? min_lo : 0;
    g->max_hi = active ? max_hi : 0;
}
