// Clean-room feedback snapshot coalescing policy (Phase 4.1b).
// Fixes 50-61 fbcopy/f rain & bomb GPU stalls on Adreno 750 / Turnip while strictly
// preserving #129 protection for depth-writing color self-reads (always copied on barrier).
#pragma once
#include <stdbool.h>
#include <stdint.h>

// opt_mode:
//   0 = kill-switch (LARECOMP_VK_VFX_FEEDBACK_OPT=0): exact legacy copy on every CMD_BARRIER
//   1 = conservative: coalesce read-only depth + single-RT (ncolor <= 1) non-depth-writing VFX color
//   2 = default (Phase 4.2): also coalesce MRT (ncolor >= 2) non-depth-writing draws
static inline bool fb_snap_policy_should_coalesce(int opt_mode, bool is_depth, bool depth_write,
                                                  int ncolor, bool is_large_snap) {
    if (opt_mode <= 0 || is_large_snap) return false;
    // Read-only depth snapshot: depth is not modified, so reusing the snapshot across
    // CMD_BARRIER within the same pass is mathematically exact.
    if (is_depth && !depth_write) return true;
    // Strict Adreno 750 #129 guard: depth-writing color self-reads ALWAYS copy fresh on barrier.
    if (!is_depth && depth_write) return false;
    // Non-depth-writing color self-reads (rain streaks, ripples, bomb shockwaves, soft particles):
    // separate valid VkImage snapshot (zero undefined feedback loop, zero terrain striping).
    if (!is_depth && !depth_write) {
        if (ncolor <= 1) return true;
        return opt_mode >= 2;
    }
    return false;
}

// Return true only when a draw can actually modify stored depth values.
// NVN compare ops: 1 = NEVER (never passes), 3 = EQUAL (writes the identical depth value).
static inline bool fb_draw_modifies_depth(bool has_depth, bool dt_on, bool dw_on, uint8_t nvn_cmp_op) {
    if (!has_depth || !dt_on || !dw_on) return false;
    if (nvn_cmp_op == 1u || nvn_cmp_op == 3u) return false;
    return true;
}

// On CMD_BARRIER, preserve an existing snapshot with snap_barrier_seen=true in opt_mode >= 2
// so non-depth-writing MRT VFX draws can reuse a snapshot just made by a depth-writing draw,
// while any subsequent depth-writing draw still sees snap_barrier_seen=true and copies fresh (#129 safe).
static inline bool fb_barrier_preserve_snap(int opt_mode, bool snap_coalesce) {
    if (opt_mode <= 0) return false;
    return snap_coalesce || opt_mode >= 2;
}

// Track descriptor-bind count separation for diagnostics:
// set0 (non-pushed) uses vkCmdBindDescriptorSets; set1 (pushed) uses vkCmdPushDescriptorSetKHR.
static inline bool set0_bind_cache_need_bind(bool ss_on, bool same_layout, uint32_t valid_mask,
                                             uint64_t cached_set0, uint64_t cur_set0,
                                             uint32_t cached_ndyn, uint32_t cur_ndyn,
                                             bool dyn_equal) {
    if (!ss_on || !same_layout || !(valid_mask & 1u)) return true;
    if (cached_set0 != cur_set0 || cached_ndyn != cur_ndyn) return true;
    return !dyn_equal;
}
