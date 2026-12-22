// Zero-root automated AnTuTu benchmark state machine (Phase 4.1b).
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
    BENCH_BTN_A      = 1ull << 0,
    BENCH_BTN_L      = 1ull << 6,
    BENCH_BTN_UP     = 1ull << 13, // D-Pad Up (Rune Wheel)
};

typedef enum {
    BENCH_PHASE_OFF = 0,
    BENCH_PHASE_TITLE,
    BENCH_PHASE_WAIT_WORLD,
    BENCH_PHASE_RAIN_IDLE,
    BENCH_PHASE_BOMB_1,
    BENCH_PHASE_BOMB_2,
    BENCH_PHASE_RUNE_WHEEL,
    BENCH_PHASE_DONE,
} BenchPhase;

typedef struct {
    int phase;
    uint64_t phase_start_ns;
    uint64_t world_frames;
    uint64_t total_frames;
    uint64_t interval3_frames;
    bool finished;
    bool cleanup_done;
} BenchSm;

// Pure-C state machine step (host unit-testable, zero Android/SDL deps).
// Returns true when inputs should be overridden with (out_btn, out_lx, out_ly, out_rx, out_ry).
static inline bool bench_sm_step(BenchSm *sm, uint64_t now_ns, bool on_title, bool in_world,
                                 uint64_t *out_btn, int32_t *out_lx, int32_t *out_ly,
                                 int32_t *out_rx, int32_t *out_ry) {
    *out_btn = 0; *out_lx = 0; *out_ly = 0; *out_rx = 0; *out_ry = 0;
    if (!sm || sm->phase == BENCH_PHASE_OFF || sm->phase == BENCH_PHASE_DONE) return false;
    if (!sm->phase_start_ns) sm->phase_start_ns = now_ns;
    uint64_t elapsed_ms = (now_ns >= sm->phase_start_ns) ? (now_ns - sm->phase_start_ns) / 1000000ull : 0ull;

    switch (sm->phase) {
    case BENCH_PHASE_TITLE:
        // Periodically tap A on the title screen to load Continue (never opens Pause/Save).
        if (on_title && (elapsed_ms % 1200ull) >= 600ull && (elapsed_ms % 1200ull) < 780ull) {
            *out_btn |= BENCH_BTN_A;
        }
        if (in_world && !on_title) {
            sm->phase = BENCH_PHASE_WAIT_WORLD;
            sm->phase_start_ns = now_ns;
            sm->world_frames = 0;
        }
        return true;

    case BENCH_PHASE_WAIT_WORLD:
        if (in_world) sm->world_frames++;
        if (sm->world_frames >= 30u || elapsed_ms >= 8000ull) {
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
        // Spawn fresh Round Bomb: L (spawn) -> 500ms -> A (drop) -> 350ms -> L (detonate!) -> 2.5s settle.
        if (elapsed_ms < 160ull) {
            *out_btn |= BENCH_BTN_L;
        } else if (elapsed_ms >= 500ull && elapsed_ms < 660ull) {
            *out_btn |= BENCH_BTN_A;
        } else if (elapsed_ms >= 850ull && elapsed_ms < 1010ull) {
            *out_btn |= BENCH_BTN_L;
        } else if (elapsed_ms >= 3350ull) {
            sm->phase = (sm->phase == BENCH_PHASE_BOMB_1) ? BENCH_PHASE_BOMB_2 : BENCH_PHASE_RUNE_WHEEL;
            sm->phase_start_ns = now_ns;
        }
        return true;

    case BENCH_PHASE_RUNE_WHEEL:
        // Hold LStick Up (run) + hold D-Pad Up 600ms (open Rune Wheel) -> release -> run 2.5s.
        *out_ly = 32767;
        if (elapsed_ms < 600ull) {
            *out_btn |= BENCH_BTN_UP;
        } else if (elapsed_ms >= 3100ull) {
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
                              uint64_t iv3_frames, double temp_c);

#ifdef __cplusplus
}
#endif
