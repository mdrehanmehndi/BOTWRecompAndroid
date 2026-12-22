// Clean-room framepace policy helpers (Phase 4.1b).
// Fixes Rune-Wheel (pause=4) close 1-2s slow-motion and present-interval 2<->3 thrashing
// between BOTW 1.9.0 callers (lr 0x1011267c4 vs lr 0x101281018).
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Clamp ANY caller of nvnWindowSetPresentInterval to agree with the runtime VFR clock interval
// so secondary callers (e.g. 1.9.0 lr 0x101281018) cannot fight the main frame loop (0x1011267c4)
// between interval=2 and interval=3 every frame.
static inline int framepace_clamp_present_interval(int raw_iv, uint32_t vfr_iv, int fps_mode) {
    if (vfr_iv == 3u) return 3;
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
