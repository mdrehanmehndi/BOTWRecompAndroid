// Zero-drag 1-in-16 sampled per-frame CPU breakdown for [vk-xray].
// Pure C11 (zero Vulkan/Android header dependency) so host tests compile with clang -std=c11 -Werror.
// Default ON; opt-out via LARECOMP_VK_CPU_SPLIT=0.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    bool enabled;
    uint64_t sampled_frames;
    uint64_t last_sampled_frame;
    uint64_t exec_ns;
    uint64_t draw_ns;
    uint64_t pass_ns;
    uint64_t sets_ns;
    uint64_t dsw_ns;
    uint64_t img_ns;
    uint64_t cbuf_ns;
    uint64_t vtx_ns;
    uint64_t fb_ns;
    uint64_t sub_ns;
} VkCpuSplit;

static inline bool vk_cpu_split_env_enabled(const char *env_val) {
    if (env_val && *env_val) return atoi(env_val) != 0;
    return true;
}

static inline void vk_cpu_split_init(VkCpuSplit *cs, bool enabled) {
    memset(cs, 0, sizeof *cs);
    cs->enabled = enabled;
    cs->last_sampled_frame = ~0ull;
}

static inline bool vk_cpu_split_should_sample(const VkCpuSplit *cs, uint64_t frame) {
    return cs->enabled && ((frame & 15u) == 0u);
}

static inline void vk_cpu_split_note_frame(VkCpuSplit *cs, uint64_t frame) {
    if (frame != cs->last_sampled_frame) {
        cs->last_sampled_frame = frame;
        cs->sampled_frames++;
    }
}

static inline double vk_cpu_split_ms(uint64_t ns, uint64_t sampled_frames) {
    return sampled_frames ? ((double)ns / 1e6 / (double)sampled_frames) : 0.0;
}

static inline void vk_cpu_split_reset(VkCpuSplit *cs) {
    bool en = cs->enabled;
    uint64_t last = cs->last_sampled_frame;
    memset(cs, 0, sizeof *cs);
    cs->enabled = en;
    cs->last_sampled_frame = last;
}
