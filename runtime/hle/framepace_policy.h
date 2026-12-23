// Clean-room framepace policy helpers (Phase 4.1b).
// Fixes Rune-Wheel (pause=4) close 1-2s slow-motion and present-interval 2<->3 thrashing
// between BOTW 1.9.0 callers (lr 0x1011267c4 vs lr 0x101281018).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

// Opt-out env guard for clamping gameplay present interval <= 2 in high-FPS modes (>30 FPS).
// LARECOMP_ALLOW_IV3=1 restores legacy drops to interval=3 (20 FPS cap).
static inline bool framepace_allow_iv3_env(const char *env_val) {
    if (env_val && *env_val) return atoi(env_val) != 0;
    return false;
}

// True when gameplay must stay at interval <= 2 (never snapping down to 20 FPS slow-mo pacing):
// active whenever target FPS > 30 (or 0=unlimited), not in fixed 20/30 mode, not in a scripted
// cutscene/event/movie, and LARECOMP_ALLOW_IV3 != 1.
static inline bool framepace_block_iv3(int fps_mode, int target_fps, bool in_event_or_movie, bool allow_iv3) {
    if (allow_iv3 || fps_mode == 3 || fps_mode == 1 || in_event_or_movie) return false;
    return target_fps > 30 || target_fps == 0;
}

// Clamp ANY caller of nvnWindowSetPresentInterval to agree with the runtime VFR clock interval
// so secondary callers (e.g. 1.9.0 lr 0x101281018) cannot fight the main frame loop (0x1011267c4)
// between interval=2 and interval=3 every frame.
static inline int framepace_clamp_present_interval(int raw_iv, uint32_t vfr_iv, int fps_mode) {
    if (vfr_iv == 3u) return 3;
    if (fps_mode == 4) return 1;
    if (raw_iv > 2) return 2;
    return raw_iv < 1 ? 1 : raw_iv;
}

static inline int framepace_clamp_present_interval_ex(int raw_iv, uint32_t vfr_iv, int fps_mode,
                                                      int target_fps, bool in_event_or_movie, bool allow_iv3) {
    bool block3 = framepace_block_iv3(fps_mode, target_fps, in_event_or_movie, allow_iv3);
    if (vfr_iv == 3u && !block3) return 3;
    if (fps_mode == 4) return 1;
    if (raw_iv > 2) return 2;
    return raw_iv < 1 ? 1 : raw_iv;
}

// Compute post-pause VFR recovery decision on the paused -> unpaused edge.
// Returning true indicates callers should snap smooth/last_step/owed back to `period`
// and escape a transient interval=3 lock (when not in fixed 20 fps mode).
static inline bool framepace_should_snap_unpause(bool was_paused, bool now_paused,
                                                 uint32_t *iv_io, int fps_mode, double work_ms) {
    if (!(was_paused && !now_paused)) return false;
    if (iv_io && *iv_io == 3u && fps_mode != 3) {
        *iv_io = ((fps_mode == 2 || fps_mode == 4 || fps_mode == 5) && work_ms > 0.0 && work_ms < 14.0) ? 1u : 2u;
    }
    return true;
}

// Guard CONTROLLER_STEP / paused ratio from collapsing to 0.25 at 120 Hz when catch-up fires
// on frames whose real wall-time interval is much slower (e.g. 30-35 FPS).
static inline float framepace_effective_step(bool is_120_mode, bool on_grid,
                                             float grid_step, float real_step) {
    float step = (is_120_mode && on_grid && grid_step < real_step * 0.65f) ? real_step : grid_step;
    return step < 0.1f ? 0.1f : step > 1.5f ? 1.5f : step;
}

// Detect non-gameplay loading/transition screens so high refresh modes (e.g. 120 Hz) do not
// spin at 116-118 FPS and pre-heat the SoC before gameplay begins.
static inline bool framepace_is_loading_screen(uint64_t now_frame, uint64_t scene_frame,
                                               bool on_title, bool in_menu_flag,
                                               bool loading_tip_active, bool in_event_flag) {
    if (on_title || in_menu_flag || in_event_flag) return false;
    if (loading_tip_active) return true;
    if (scene_frame == 0u) return now_frame > 30u;
    return (now_frame > scene_frame) && (now_frame - scene_frame >= 10u);
}

static inline int framepace_apply_loading_cap(int fps, int cap_fps, bool is_loading) {
    if (!is_loading || cap_fps <= 0) return fps;
    return (fps == 0 || fps > cap_fps) ? cap_fps : fps;
}
