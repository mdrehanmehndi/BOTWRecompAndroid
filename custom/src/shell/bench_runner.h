// Zero-root automated AnTuTu benchmark state machine (Phase 4.2).
// Uses real v1.9.0 ScreenMgr screen IDs (framepace_screen_active_190).
// 100% dormant unless /storage/emulated/0/Log/bench_run.txt exists at boot.
// Never opens Pause/Save menus so the user's Faron Tower rain save is never overwritten.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Switch Npad button bits matching runtime/hle/input.c
enum {
    BENCH_BTN_A  = 1ull << 0,
    BENCH_BTN_L  = 1ull << 6,
    BENCH_BTN_UP = 1ull << 13, // D-Pad Up (Rune Wheel)
};

typedef enum {
    BENCH_PHASE_OFF = 0,
    BENCH_PHASE_BOOT_WAIT,
    BENCH_PHASE_TITLE_CONTINUE,
    BENCH_PHASE_LOAD_MENU,
    BENCH_PHASE_LOADING_WAIT,
    BENCH_PHASE_SETTLE_WORLD,
    BENCH_PHASE_RAIN_IDLE,
    BENCH_PHASE_BOMB_1,
    BENCH_PHASE_BOMB_2,
    BENCH_PHASE_RUNE_WHEEL,
    BENCH_PHASE_DONE,
} BenchPhase;

typedef struct {
    bool sid1;   // Title
    bool sid29;  // In-world HUD
    bool sid30;  // In-world HUD
    bool sid37;  // In-world HUD
    bool sid56;  // Load Menu
    bool sid78;  // Loading screen
} BenchScreens;

typedef struct {
    int phase;
    uint64_t phase_start_ns;
    uint32_t sid1_streak;
    uint32_t world_frames;
    bool entered_world;
    bool shot_fired;
    bool want_shot;
    bool finished;
    bool cleanup_done;
} BenchSm;

static inline bool bench_in_world_sids(const BenchScreens *sc) {
    return sc->sid29 && sc->sid30 && sc->sid37 && !sc->sid1 && !sc->sid56 && !sc->sid78;
}

// Pure-C state machine step (host unit-testable, zero Android/SDL deps).
// Returns true when inputs should be overridden with (out_btn, out_lx, out_ly, out_rx, out_ry).
static inline bool bench_sm_step(BenchSm *sm, uint64_t now_ns, const BenchScreens *sc,
                                 uint64_t *out_btn, int32_t *out_lx, int32_t *out_ly,
                                 int32_t *out_rx, int32_t *out_ry) {
    *out_btn = 0; *out_lx = 0; *out_ly = 0; *out_rx = 0; *out_ry = 0;
    if (!sm || !sc || sm->phase == BENCH_PHASE_OFF || sm->phase == BENCH_PHASE_DONE) return false;
    if (!sm->phase_start_ns) sm->phase_start_ns = now_ns;
    uint64_t elapsed_ms = (now_ns >= sm->phase_start_ns) ? (now_ns - sm->phase_start_ns) / 1000000ull : 0ull;

    switch (sm->phase) {
    case BENCH_PHASE_BOOT_WAIT:
        // Wait until Title (sid=1) is active for 30 consecutive frames.
        if (sc->sid1) {
            sm->sid1_streak++;
            if (sm->sid1_streak >= 30u) {
                sm->phase = BENCH_PHASE_TITLE_CONTINUE;
                sm->phase_start_ns = now_ns;
            }
        } else {
            sm->sid1_streak = 0;
        }
        return true;

    case BENCH_PHASE_TITLE_CONTINUE:
        // While sid=1 && !sid=56, tap A (120 ms hold, 900 ms cooldown = 1020 ms period).
        if (sc->sid56) {
            sm->phase = BENCH_PHASE_LOAD_MENU;
            sm->phase_start_ns = now_ns;
            return true;
        }
        if (bench_in_world_sids(sc)) {
            sm->entered_world = true;
            sm->world_frames = 1;
            sm->phase = BENCH_PHASE_SETTLE_WORLD;
            sm->phase_start_ns = now_ns;
            return true;
        }
        if (sc->sid1 && (elapsed_ms % 1020ull) < 120ull) {
            *out_btn |= BENCH_BTN_A;
        }
        return true;

    case BENCH_PHASE_LOAD_MENU:
        // While sid=56, tap A (120 ms hold, 1100 ms cooldown = 1220 ms period) until sid=56 closes.
        if (!sc->sid56) {
            sm->phase = BENCH_PHASE_LOADING_WAIT;
            sm->phase_start_ns = now_ns;
            return true;
        }
        if ((elapsed_ms % 1220ull) < 120ull) {
            *out_btn |= BENCH_BTN_A;
        }
        return true;

    case BENCH_PHASE_LOADING_WAIT:
        // Wait (no input, up to 45 s) until in-world HUD screens are active and title/load/loading are gone.
        if (bench_in_world_sids(sc)) {
            sm->entered_world = true;
            sm->world_frames = 1;
            sm->phase = BENCH_PHASE_SETTLE_WORLD;
            sm->phase_start_ns = now_ns;
        } else if (elapsed_ms >= 45000ull) {
            sm->phase = BENCH_PHASE_DONE;
            sm->phase_start_ns = now_ns;
            sm->finished = true;
        }
        return true;

    case BENCH_PHASE_SETTLE_WORLD:
        if (bench_in_world_sids(sc)) sm->world_frames++;
        if (sm->world_frames >= 45u || elapsed_ms >= 8000ull) {
            sm->phase = BENCH_PHASE_RAIN_IDLE;
            sm->phase_start_ns = now_ns;
        }
        return true;

    case BENCH_PHASE_RAIN_IDLE:
        // Stand completely still for 4 s on Faron Tower to measure pure rain fbcopy/f & GPU ms.
        if (elapsed_ms >= 4000ull) {
            sm->phase = BENCH_PHASE_BOMB_1;
            sm->phase_start_ns = now_ns;
        }
        return true;

    case BENCH_PHASE_BOMB_1:
    case BENCH_PHASE_BOMB_2:
        // L (spawn) -> 600ms -> A (drop) -> 400ms -> L (detonate!) -> 2.5s settle.
        // bomb_1 fires bench_shot_now.txt 250ms post-blast (1250ms).
        if (elapsed_ms < 150ull) {
            *out_btn |= BENCH_BTN_L;
        } else if (elapsed_ms >= 600ull && elapsed_ms < 750ull) {
            *out_btn |= BENCH_BTN_A;
        } else if (elapsed_ms >= 1000ull && elapsed_ms < 1150ull) {
            *out_btn |= BENCH_BTN_L;
        }
        if (sm->phase == BENCH_PHASE_BOMB_1 && !sm->shot_fired && elapsed_ms >= 1250ull) {
            sm->shot_fired = true;
            sm->want_shot = true;
        }
        if (elapsed_ms >= 3500ull) {
            sm->phase = (sm->phase == BENCH_PHASE_BOMB_1) ? BENCH_PHASE_BOMB_2 : BENCH_PHASE_RUNE_WHEEL;
            sm->phase_start_ns = now_ns;
        }
        return true;

    case BENCH_PHASE_RUNE_WHEEL:
        // Hold LStick Up (run) + hold D-Pad Up 650ms (open Rune Wheel) -> release -> run 2.5s.
        *out_ly = 32767;
        if (elapsed_ms < 650ull) {
            *out_btn |= BENCH_BTN_UP;
        } else if (elapsed_ms >= 3150ull) {
            sm->phase = BENCH_PHASE_DONE;
            sm->phase_start_ns = now_ns;
            sm->finished = true;
        }
        return true;

    default:
        return false;
    }
}

bool bench_runner_active(void);
bool bench_runner_tick_input(uint64_t *out_btn, int32_t *out_lx, int32_t *out_ly,
                             int32_t *out_rx, int32_t *out_ry);
void bench_runner_note_window(double avg_fps, double p1_fps, double botw_gpu_ms,
                              double fbcopy_f, double upload_mb_f, double us_draw,
                              uint64_t iv3_frames, double temp_c,
                              uint64_t fb_c_dw, uint64_t fb_c_mrt_nodw,
                              uint64_t fb_c_nodw, uint64_t fb_reused,
                              double up_cbuf_k0_mb, double up_cbuf_game_mb,
                              double cbuf_hit_pct);

#ifdef __cplusplus
}
#endif
