// Zero-drag hardware-counter CPU breakdown for [vk-xray].
// Pure C11 (zero Vulkan/Android header dependency) so host tests compile with clang -std=c11 -Werror.
// - On aarch64, reads cntvct_el0 / cntfrq_el0 directly (~3 ns, zero syscall/vDSO overhead).
// - Draw-level buckets (draw, pre, pipe, dyn, sets, dsw, img, cbuf, vtx, call) sample 1 in 16 draws
//   ((draw_idx & 15u) == 0u) scaled x16, eliminating the 16th-frame hitch and 1.36x clock inflation.
// - Frame-level buckets (exec, sub, pass, fb) sample every call at ~3 ns with cntvct_el0.
// Default ON; opt-out via LARECOMP_VK_CPU_SPLIT=0.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if !defined(__aarch64__)
#include <time.h>
#endif

typedef struct {
    bool enabled;
    uint64_t freq;          // counter frequency in Hz (cntfrq_el0 on aarch64)
    uint64_t draw_idx;      // running draw index for 1-in-16 draw sampling
    uint64_t sampled_draws; // number of sampled draws in current window
    // Unscaled (1x) per-frame/per-pass ticks:
    uint64_t exec_ticks;
    uint64_t sub_ticks;
    uint64_t pass_ticks;
    uint64_t fb_ticks;
    // 1-in-16 draw-sampled ticks (scaled x16 on accumulate):
    uint64_t draw_ticks;
    uint64_t pre_ticks;
    uint64_t pipe_ticks;
    uint64_t dyn_ticks;
    uint64_t sets_ticks;
    uint64_t dsw_ticks;
    uint64_t img_ticks;
    uint64_t cbuf_ticks;
    uint64_t vtx_ticks;
    uint64_t call_ticks;
} VkCpuSplit;

static inline uint64_t vk_cpu_split_freq(void) {
#if defined(__aarch64__)
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 1000000000ull;
#else
    return 1000000000ull;
#endif
}

static inline uint64_t vk_cpu_split_ticks(void) {
#if defined(__aarch64__)
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#elif defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    return 0;
#else
    return 0;
#endif
}

static inline uint64_t vk_cpu_split_ticks_to_ns(uint64_t ticks, uint64_t freq) {
    if (!ticks || !freq) return 0;
    if (freq == 1000000000ull) return ticks;
#if defined(__SIZEOF_INT128__)
    return (uint64_t)(((__uint128_t)ticks * 1000000000ull) / freq);
#else
    uint64_t q = ticks / freq;
    uint64_t r = ticks % freq;
    return q * 1000000000ull + (r * 1000000000ull) / freq;
#endif
}

static inline bool vk_cpu_split_env_enabled(const char *env_val) {
    if (env_val && *env_val) return atoi(env_val) != 0;
    return true;
}

static inline void vk_cpu_split_init(VkCpuSplit *cs, bool enabled) {
    memset(cs, 0, sizeof *cs);
    cs->enabled = enabled;
    cs->freq = vk_cpu_split_freq();
}

static inline bool vk_cpu_split_should_sample_draw(VkCpuSplit *cs) {
    uint64_t idx = cs->draw_idx++;
    if (!cs->enabled || (idx & 15u) != 0u) return false;
    cs->sampled_draws++;
    return true;
}

static inline double vk_cpu_split_ms(uint64_t ticks, uint64_t freq, uint64_t frames) {
    if (!ticks || !freq || !frames) return 0.0;
    return ((double)ticks * 1000.0) / ((double)freq * (double)frames);
}

static inline void vk_cpu_split_reset(VkCpuSplit *cs) {
    bool en = cs->enabled;
    uint64_t freq = cs->freq;
    uint64_t draw_idx = cs->draw_idx;
    memset(cs, 0, sizeof *cs);
    cs->enabled = en;
    cs->freq = freq;
    cs->draw_idx = draw_idx;
}
