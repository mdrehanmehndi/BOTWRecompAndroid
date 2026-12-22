// Clean-room delta push-descriptor & vertex-buffer bind-skip caches (Phase 4.1).
// Eliminates redundant descriptor pushes and vkCmdBindVertexBuffers calls across
// consecutive terrain/particle/VFX draws without relying on proprietary or GPL code.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define PUSH_DESC_MAX_SLOTS 32u
#define VTX_CACHE_MAX_SLOTS 17u

typedef struct {
    uint32_t binding;
    uint32_t desc_type; // VkDescriptorType value
    uint64_t a;         // buffer handle or sampler handle
    uint64_t b;         // buffer offset or imageView handle
    uint64_t c;         // buffer range  or imageLayout
} PushDescSlot;

typedef struct {
    uint64_t layout;    // VkPipelineLayout cast to uint64_t
    int32_t  set;       // descriptor set index (-1 = invalid)
    uint32_t count;     // number of cached slots
    PushDescSlot slots[PUSH_DESC_MAX_SLOTS];
} PushDescCache;

static inline void push_desc_cache_invalidate(PushDescCache *c) {
    c->layout = 0;
    c->set = -1;
    c->count = 0;
}

static inline bool push_desc_slot_equal(const PushDescSlot *x, const PushDescSlot *y) {
    return x->binding == y->binding && x->desc_type == y->desc_type &&
           x->a == y->a && x->b == y->b && x->c == y->c;
}

// Choose which graphics set (1 = fragment, 0 = vertex, -1 = none) should use push descriptors.
// Prefers set 1 (fragment) when it fits within max_push_desc, else set 0 (vertex).
static inline int push_desc_select_set(uint32_t set0_count, uint32_t set1_count, uint32_t max_push_desc, bool enabled) {
    if (!enabled || max_push_desc == 0) return -1;
    uint32_t cap = max_push_desc < PUSH_DESC_MAX_SLOTS ? max_push_desc : PUSH_DESC_MAX_SLOTS;
    if (set1_count > 0 && set1_count <= cap) return 1;
    if (set0_count > 0 && set0_count <= cap) return 0;
    return -1;
}

// Compare `new_slots[0..count-1]` against the cached descriptors for `(layout, set)`.
// Writes the dirty-slot indices into `dirty_idx[0..*dirty_count-1]` and updates the cache.
// Returns the number of unchanged (skipped) slots.
static inline uint32_t push_desc_cache_diff_and_update(PushDescCache *c, uint64_t layout, int32_t set,
                                                       const PushDescSlot *new_slots, uint32_t count,
                                                       uint32_t *dirty_idx, uint32_t *dirty_count) {
    uint32_t nd = 0, skipped = 0;
    if (count > PUSH_DESC_MAX_SLOTS) count = PUSH_DESC_MAX_SLOTS;
    bool same_scope = (c->layout == layout && c->set == set && c->count == count && layout != 0 && set >= 0);
    for (uint32_t i = 0; i < count; i++) {
        if (same_scope && push_desc_slot_equal(&c->slots[i], &new_slots[i])) {
            skipped++;
        } else {
            dirty_idx[nd++] = i;
            c->slots[i] = new_slots[i];
        }
    }
    if (!same_scope) {
        c->layout = layout;
        c->set = set;
        c->count = count;
    }
    *dirty_count = nd;
    return skipped;
}

typedef struct {
    uint32_t valid_mask;
    uint64_t buf[VTX_CACHE_MAX_SLOTS];
    uint64_t offset[VTX_CACHE_MAX_SLOTS];
    uint32_t stride[VTX_CACHE_MAX_SLOTS];
} VtxBindCache;

static inline void vtx_bind_cache_reset(VtxBindCache *c) {
    c->valid_mask = 0;
}

// Returns true if vkCmdBindVertexBuffers must be issued for `slot` (and updates cache).
// Returns false if `(buf, offset, stride)` matches the previously bound vertex stream.
static inline bool vtx_bind_cache_need_bind(VtxBindCache *c, uint32_t slot, uint64_t buf, uint64_t offset, uint32_t stride) {
    if (slot >= VTX_CACHE_MAX_SLOTS) return true;
    uint32_t bit = 1u << slot;
    if ((c->valid_mask & bit) && c->buf[slot] == buf && c->offset[slot] == offset && c->stride[slot] == stride) {
        return false;
    }
    c->valid_mask |= bit;
    c->buf[slot] = buf;
    c->offset[slot] = offset;
    c->stride[slot] = stride;
    return true;
}

// Guard helper for ReShade depth snapshot blits: strictly skip copy/barrier unless
// gfx mods are enabled, not bypassed, AND an active shader actually reads depth.
static inline bool reshade_depth_snap_needed(bool gfx_mods_enabled, bool gfx_mods_bypass, bool active_shader_reads_depth) {
    return gfx_mods_enabled && !gfx_mods_bypass && active_shader_reads_depth;
}
