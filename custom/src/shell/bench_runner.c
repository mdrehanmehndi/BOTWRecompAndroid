// Zero-root automated AnTuTu benchmark driver (Phase 4.1b).
// Triggered solely by /storage/emulated/0/Log/bench_run.txt; deletes trigger before _exit(0).
#include "bench_runner.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <math.h>
#include <pthread.h>

#define BENCH_TRIGGER_PATH "/storage/emulated/0/Log/bench_run.txt"
#define BENCH_RESULT_PATH  "/storage/emulated/0/Log/bench_result.json"

extern bool framepace_on_title(void);
extern bool framepace_in_menu(void);
extern uint64_t renderer_present_count(void);
extern void log_line_raw(const char *s) __attribute__((weak));

typedef struct {
    double fps_sum, p1_min, gpu_sum, fb_sum, up_sum, ud_sum, temp_max;
    uint64_t iv3_sum, samples;
} BenchAgg;

static pthread_mutex_t g_bm_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_bm_init = -1;
static BenchSm g_sm;
static BenchAgg g_agg[4]; // 0=rain_idle, 1=bomb_blast, 2=rune_wheel, 3=overall
static int g_last_logged_phase = -1;

static uint64_t bm_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void bm_log(const char *msg) {
    if (log_line_raw) log_line_raw(msg);
    fprintf(stderr, "%s", msg);
}

static int bm_bucket(int phase) {
    if (phase == BENCH_PHASE_RAIN_IDLE) return 0;
    if (phase == BENCH_PHASE_BOMB_1 || phase == BENCH_PHASE_BOMB_2) return 1;
    if (phase == BENCH_PHASE_RUNE_WHEEL) return 2;
    return -1;
}

static void bm_agg_add(BenchAgg *a, double fps, double p1, double gpu, double fb,
                       double up, double ud, uint64_t iv3, double temp) {
    a->fps_sum += fps;
    if (a->samples == 0 || (p1 > 0 && p1 < a->p1_min)) a->p1_min = p1;
    a->gpu_sum += gpu;
    a->fb_sum += fb;
    a->up_sum += up;
    a->ud_sum += ud;
    a->iv3_sum += iv3;
    if (temp > a->temp_max) a->temp_max = temp;
    a->samples++;
}

static const char *bm_phase_name(int p) {
    switch (p) {
    case BENCH_PHASE_TITLE: return "title";
    case BENCH_PHASE_WAIT_WORLD: return "wait_world";
    case BENCH_PHASE_RAIN_IDLE: return "rain_idle";
    case BENCH_PHASE_BOMB_1: return "bomb_1";
    case BENCH_PHASE_BOMB_2: return "bomb_2";
    case BENCH_PHASE_RUNE_WHEEL: return "rune_wheel";
    case BENCH_PHASE_DONE: return "done";
    default: return "off";
    }
}

static void bm_write_and_exit(void) {
    if (g_sm.cleanup_done) return;
    g_sm.cleanup_done = true;
    const char *names[4] = {"rain_idle", "bomb_blast", "rune_wheel", "overall"};
    FILE *f = fopen(BENCH_RESULT_PATH, "w");
    if (f) {
        fprintf(f, "{\n");
        for (int i = 0; i < 4; i++) {
            const BenchAgg *a = &g_agg[i];
            double n = a->samples ? (double)a->samples : 1.0;
            fprintf(f, "  \"%s\": {\"samples\": %llu, \"avg_fps\": %.2f, \"p1_fps\": %.2f, \"botw_gpu_ms\": %.2f, "
                       "\"fbcopy_f\": %.2f, \"upload_mb_f\": %.2f, \"us_draw\": %.2f, \"interval3_frames\": %llu, \"temp_c\": %.1f}%s\n",
                    names[i], (unsigned long long)a->samples,
                    a->fps_sum / n, a->p1_min, a->gpu_sum / n,
                    a->fb_sum / n, a->up_sum / n, a->ud_sum / n,
                    (unsigned long long)a->iv3_sum, a->temp_max, i < 3 ? "," : "");
        }
        fprintf(f, "}\n");
        fflush(f);
        fclose(f);
    }
    for (int i = 0; i < 4; i++) {
        const BenchAgg *a = &g_agg[i];
        double n = a->samples ? (double)a->samples : 1.0;
        char line[320];
        snprintf(line, sizeof line,
                 "[bench-summary] %s avg_fps=%.2f p1_fps=%.2f botw_gpu_ms=%.2f fbcopy_f=%.2f upload_mb_f=%.2f us_draw=%.2f interval3_frames=%llu temp_c=%.1f\n",
                 names[i], a->fps_sum / n, a->p1_min, a->gpu_sum / n, a->fb_sum / n,
                 a->up_sum / n, a->ud_sum / n, (unsigned long long)a->iv3_sum, a->temp_max);
        bm_log(line);
    }
    unlink(BENCH_TRIGGER_PATH);
    fflush(NULL);
    _exit(0);
}

bool bench_runner_active(void) {
    pthread_mutex_lock(&g_bm_lock);
    if (g_bm_init < 0) {
        g_bm_init = (access(BENCH_TRIGGER_PATH, F_OK) == 0) ? 1 : 0;
        if (g_bm_init) {
            memset(&g_sm, 0, sizeof g_sm);
            memset(g_agg, 0, sizeof g_agg);
            g_sm.phase = BENCH_PHASE_TITLE;
            bm_log("[bench] trigger detected: auto-starting Faron Tower rain/bomb/wheel bench\n");
        }
    }
    bool on = g_bm_init == 1 && g_sm.phase != BENCH_PHASE_OFF;
    pthread_mutex_unlock(&g_bm_lock);
    return on;
}

bool bench_runner_tick_input(uint64_t *out_btn, int32_t *out_lx, int32_t *out_ly,
                             int32_t *out_rx, int32_t *out_ry) {
    if (!bench_runner_active()) return false;
    pthread_mutex_lock(&g_bm_lock);
    bool on_title = framepace_on_title();
    bool in_world = !on_title && !framepace_in_menu() && renderer_present_count() > 20;
    bool override = bench_sm_step(&g_sm, bm_now_ns(), on_title, in_world, out_btn, out_lx, out_ly, out_rx, out_ry);
    if (g_sm.phase != g_last_logged_phase) {
        g_last_logged_phase = g_sm.phase;
        char line[128];
        snprintf(line, sizeof line, "[bench] phase -> %s (frame %llu)\n",
                 bm_phase_name(g_sm.phase), (unsigned long long)renderer_present_count());
        bm_log(line);
    }
    bool finish = g_sm.finished;
    pthread_mutex_unlock(&g_bm_lock);
    if (finish) bm_write_and_exit();
    return override;
}

void bench_runner_note_window(double avg_fps, double p1_fps, double botw_gpu_ms,
                              double fbcopy_f, double upload_mb_f, double us_draw,
                              uint64_t iv3_frames, double temp_c) {
    if (!bench_runner_active()) return;
    pthread_mutex_lock(&g_bm_lock);
    int b = bm_bucket(g_sm.phase);
    if (b >= 0) {
        bm_agg_add(&g_agg[b], avg_fps, p1_fps, botw_gpu_ms, fbcopy_f, upload_mb_f, us_draw, iv3_frames, temp_c);
        bm_agg_add(&g_agg[3], avg_fps, p1_fps, botw_gpu_ms, fbcopy_f, upload_mb_f, us_draw, iv3_frames, temp_c);
    }
    pthread_mutex_unlock(&g_bm_lock);
}
