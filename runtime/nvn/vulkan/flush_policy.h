// Clean-room smart mid-frame flush coalescing policy & cause accounting.
// Zero Vulkan/Android dependencies so host unit tests compile with clang -std=c11 -Werror.
// Opt-out env guard: LARECOMP_VK_COALESCE_FLUSH=0 (default ON).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    VK_FL_PRESENT = 0, // end=: swapchain present submit
    VK_FL_KICK,        // kick=: early first-kickoff submit so the GPU starts shading mid-frame
    VK_FL_CNT,         // cnt=: command-list end / chunk threshold submit
    VK_FL_SYNC,        // sync=: fence / QueueFinish / readback / ReportCounter / copy sync
    VK_FL_BAR,         // bar=: barrier / pass-chunk / long-pass / post-fx split
    VK_FL_OTHER,       // other=: any other explicit submit
    VK_FL_CAUSE_N
} VkFlushCause;

// Smart coalescing defaults: keep early kickoff at >=150 draws or >=2 passes, then coalesce tiny
// back-to-back pure push-buffer lists until a meaningful chunk accumulates (targeting ~3-6 submits/frame).
#define VK_COALESCE_KICK_DRAWS       150u
#define VK_COALESCE_KICK_PASSES      2u
#define VK_COALESCE_MIN_DRAWS        450u
#define VK_COALESCE_MIN_PASSES       8u
#define VK_COALESCE_MIN_DISPATCHES   16u
#define VK_COALESCE_MAX_LISTS        6u

typedef struct {
    bool enabled;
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

static inline void vk_flush_policy_init(VkFlushPolicy *p, bool enabled) {
    memset(p, 0, sizeof *p);
    p->enabled = enabled;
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

// Decide whether to submit right now for a command-list end (VK_FL_CNT) or forced cause.
// When returning true, `*out_effective_cause` reports VK_FL_KICK if this was the frame's early kickoff.
static inline bool vk_flush_policy_decide(VkFlushPolicy *p, VkFlushCause cause, bool list_has_sync_or_counter,
                                          bool has_pending_cmds, VkFlushCause *out_effective_cause) {
    if (out_effective_cause) *out_effective_cause = cause;
    if (cause != VK_FL_CNT) return true;
    if (!has_pending_cmds) return false;
    if (!p->enabled || list_has_sync_or_counter) {
        if (list_has_sync_or_counter && out_effective_cause) *out_effective_cause = VK_FL_SYNC;
        return true;
    }
    // Always preserve the early first-kickoff submit so the GPU begins shading while the CPU records.
    if (!p->kick_sent &&
        (p->frame_draws >= VK_COALESCE_KICK_DRAWS || p->frame_passes >= VK_COALESCE_KICK_PASSES)) {
        if (out_effective_cause) *out_effective_cause = VK_FL_KICK;
        return true;
    }
    // Submit once a meaningful batch of draws/passes/dispatches or coalesced lists has accumulated.
    if (p->draws_since_submit >= VK_COALESCE_MIN_DRAWS ||
        p->passes_since_submit >= VK_COALESCE_MIN_PASSES ||
        p->dispatches_since_submit >= VK_COALESCE_MIN_DISPATCHES ||
        p->coalesced_lists >= VK_COALESCE_MAX_LISTS) {
        return true;
    }
    p->coalesced_lists++;
    p->coalesced_total++;
    return false;
}

static inline void vk_flush_policy_reset_stats(VkFlushPolicy *p) {
    memset(p->causes, 0, sizeof p->causes);
    p->coalesced_total = 0;
}
