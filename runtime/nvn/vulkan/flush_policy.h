// Clean-room smart mid-frame flush coalescing policy & cause accounting.
// Zero Vulkan/Android dependencies so host unit tests compile with clang -std=c11 -Werror.
// Opt-out env guards:
//   LARECOMP_VK_COALESCE_FLUSH=0  (default ON)
//   LARECOMP_VK_KEEP_BAR_SUBMIT=1 (default OFF: coalesce mid-frame pass/long-pass VK_FL_BAR splits into one CB)
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    VK_FL_PRESENT = 0, // end=: swapchain present submit
    VK_FL_KICK,        // kick=: early first-kickoff submit so the GPU starts shading mid-frame
    VK_FL_CNT,         // cnt=: command-list end / safety-cap submit
    VK_FL_SYNC,        // sync=: fence / QueueFinish / readback / ReportCounter / copy sync
    VK_FL_BAR,         // bar=: barrier / pass-chunk / long-pass / post-fx split
    VK_FL_OTHER,       // other=: any other explicit submit
    VK_FL_CAUSE_N
} VkFlushCause;

// Smart coalescing defaults: keep 1 early kickoff at >=300 draws or >=5 passes, then record across
// mid-frame passes/barriers inside the same VkCommandBuffer until present or the safety cap
// (>=4000 draws or >=200 passes) to target ~2-3 total vkQueueSubmits/frame.
#define VK_COALESCE_KICK_DRAWS       300u
#define VK_COALESCE_KICK_PASSES      5u
#define VK_COALESCE_SAFETY_DRAWS     4000u
#define VK_COALESCE_SAFETY_PASSES    200u

typedef struct {
    bool enabled;
    bool keep_bar_submit;
    bool kick_sent;
    bool have_work;
    uint32_t draws_since_submit;
    uint32_t passes_since_submit;
    uint32_t dispatches_since_submit;
    uint32_t frame_draws;
    uint32_t frame_passes;
    uint32_t coalesced_lists;
    uint64_t causes[VK_FL_CAUSE_N];
    uint64_t coalesced_total;
} VkFlushPolicy;

static inline bool vk_flush_env_enabled(const char *env_val) {
    if (env_val && *env_val) return atoi(env_val) != 0;
    return true;
}

static inline bool vk_flush_keep_bar_env(const char *env_val) {
    if (env_val && *env_val) return atoi(env_val) != 0;
    return false;
}

static inline void vk_flush_policy_init_ex(VkFlushPolicy *p, bool enabled, bool keep_bar_submit) {
    memset(p, 0, sizeof *p);
    p->enabled = enabled;
    p->keep_bar_submit = keep_bar_submit;
}

static inline void vk_flush_policy_init(VkFlushPolicy *p, bool enabled) {
    vk_flush_policy_init_ex(p, enabled, false);
}

static inline void vk_flush_policy_note_work(VkFlushPolicy *p, uint32_t draws, uint32_t passes, uint32_t dispatches) {
    p->draws_since_submit += draws;
    p->passes_since_submit += passes;
    p->dispatches_since_submit += dispatches;
    p->frame_draws += draws;
    p->frame_passes += passes;
    if (draws || passes || dispatches) p->have_work = true;
}

static inline void vk_flush_policy_on_submitted(VkFlushPolicy *p, VkFlushCause cause) {
    if ((unsigned)cause < VK_FL_CAUSE_N) p->causes[cause]++;
    p->have_work = false;
    p->draws_since_submit = 0;
    p->passes_since_submit = 0;
    p->dispatches_since_submit = 0;
    p->coalesced_lists = 0;
    if (cause == VK_FL_PRESENT) {
        p->kick_sent = false;
        p->frame_draws = 0;
        p->frame_passes = 0;
    } else {
        p->kick_sent = true;
    }
}

static inline bool vk_flush_policy_safety_cap_hit(const VkFlushPolicy *p) {
    return p->draws_since_submit >= VK_COALESCE_SAFETY_DRAWS ||
           p->passes_since_submit >= VK_COALESCE_SAFETY_PASSES;
}

static inline bool vk_flush_policy_kick_ready(const VkFlushPolicy *p) {
    return !p->kick_sent &&
           (p->frame_draws >= VK_COALESCE_KICK_DRAWS || p->frame_passes >= VK_COALESCE_KICK_PASSES);
}

// Decide whether to submit right now for a command-list end (VK_FL_CNT) or forced cause.
// When returning true, `*out_effective_cause` reports VK_FL_KICK for the frame's early kickoff,
// or VK_FL_SYNC for sync/readback/counter lists.
static inline bool vk_flush_policy_decide(VkFlushPolicy *p, VkFlushCause cause, bool list_has_sync_or_counter,
                                          bool has_pending_cmds, VkFlushCause *out_effective_cause) {
    if (out_effective_cause) *out_effective_cause = cause;
    if (cause != VK_FL_CNT) return true;
    if (!has_pending_cmds) return false;
    if (!p->enabled || list_has_sync_or_counter) {
        if (list_has_sync_or_counter && out_effective_cause) *out_effective_cause = VK_FL_SYNC;
        return true;
    }
    // Always preserve 1 early first-kickoff submit so the GPU begins shading while the CPU records.
    if (vk_flush_policy_kick_ready(p)) {
        if (out_effective_cause) *out_effective_cause = VK_FL_KICK;
        return true;
    }
    // Submit mid-frame only on the generous safety cap to bound per-CB memory.
    if (vk_flush_policy_safety_cap_hit(p)) {
        return true;
    }
    p->coalesced_lists++;
    p->coalesced_total++;
    return false;
}

// Decide whether a mid-frame time-based pass boundary (is_long_pass=false) or long-pass split
// (is_long_pass=true) should actually end the VkCommandBuffer and call vkQueueSubmit.
// By default (keep_bar_submit=false), ending a pass or emitting a barrier stays inside the same CB,
// submitting only for the single early kickoff (VK_FL_KICK) or the safety cap (VK_FL_CNT) at pass boundaries.
static inline bool vk_flush_policy_decide_bar(VkFlushPolicy *p, bool has_pending_cmds, bool is_long_pass,
                                              VkFlushCause *out_effective_cause) {
    if (out_effective_cause) *out_effective_cause = VK_FL_BAR;
    if (!has_pending_cmds) return false;
    if (p->keep_bar_submit || !p->enabled) return true;
    if (!is_long_pass) {
        if (vk_flush_policy_kick_ready(p)) {
            if (out_effective_cause) *out_effective_cause = VK_FL_KICK;
            return true;
        }
        if (vk_flush_policy_safety_cap_hit(p)) {
            if (out_effective_cause) *out_effective_cause = VK_FL_CNT;
            return true;
        }
    }
    p->coalesced_total++;
    return false;
}

static inline void vk_flush_policy_reset_stats(VkFlushPolicy *p) {
    memset(p->causes, 0, sizeof p->causes);
    p->coalesced_total = 0;
}

// Tracks the last submission containing game commands (work_seq) across smart flush coalescing.
// Before coalescing, vk_execute_now() always submitted before clearing game_pending, so REQ_FENCE
// could safely return work_seq (avoiding the swapchain present submit's compositor latency).
// With coalescing, vk_execute_now() leaves passes 6..end (including nn::vfx draws) unsubmitted
// when clearing game_pending. When REQ_FENCE later calls renderer_submit_if_pending(), game_pending
// is already false, so without game_dirty work_seq stayed stuck at the early kickoff submission
// (passes 1..5) and nvnSyncWait() returned while the GPU was still reading 2-slot guest-RAM buffers.
// Opt-out env guard: LARECOMP_VK_FENCE_WORK_SEQ=0 (default ON).
typedef struct {
    uint64_t submit_seq;
    uint64_t work_seq;
    bool game_pending;
    bool game_dirty;
    bool fence_present;
    bool fix_on;
} VkFenceWorkState;

static inline bool vk_fence_work_env_enabled(const char *env_val) {
    if (env_val && *env_val) return atoi(env_val) != 0;
    return true;
}

static inline void vk_fence_work_on_exec_end(VkFenceWorkState *s, bool has_pending_cmds) {
    if (s->fix_on && has_pending_cmds) s->game_dirty = true;
    s->game_pending = false;
}

static inline void vk_fence_work_on_submitted(VkFenceWorkState *s, uint64_t new_submit_seq) {
    s->submit_seq = new_submit_seq;
    if (s->game_pending || (s->fix_on && s->game_dirty)) {
        s->work_seq = new_submit_seq;
        s->game_dirty = false;
    }
}

static inline uint64_t vk_fence_work_query_seq(const VkFenceWorkState *s, bool has_pending_cmds) {
    uint64_t q = s->submit_seq + (has_pending_cmds ? 1 : 0);
    if (!s->game_pending && s->work_seq && !s->fence_present && !(s->fix_on && s->game_dirty))
        q = s->work_seq;
    return q;
}
