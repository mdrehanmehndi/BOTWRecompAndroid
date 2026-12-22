// Zero-root automated AnTuTu benchmark driver (Phase 4.2).
// Uses real v1.9.0 ScreenMgr screen IDs; writes compact bench_result.json.
// Triggered solely by /storage/emulated/0/Log/bench_run.txt; deletes triggers before _exit(0).
#include "bench_runner.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>

#define BENCH_TRIGGER_PATH  "/storage/emulated/0/Log/bench_run.txt"
#define BENCH_SHOT_NOW_PATH "/storage/emulated/0/Log/bench_shot_now.txt"
#define BENCH_RESULT_PATH   "/storage/emulated/0/Log/bench_result.json"
#define BENCH_THERMAL_ZONE  "/sys/class/thermal/thermal_zone10/temp"

extern bool framepace_screen_active_190(int sid);
extern uint64_t renderer_present_count(void);
extern int g_present_interval;
extern void log_line_raw(const char *s) __attribute__((weak));

typedef struct {
    int fps_mode, target, grid_streak;
    float ratio, new_ratio, gstep, pstep;
    uint32_t vfr_iv, game_iv, ovr;
    bool paused, in_ev, valid;
    double raw_ms, smooth_ms, owed_ms;
} BenchVfrDiag;

static BenchVfrDiag g_vfr_rain, g_vfr_bomb, g_vfr_last;

typedef struct {
    double fps_sum, p1_min, gpu_sum, fb_sum, up_sum, ud_sum, temp_max;
    double k0_sum, game_sum, hit_sum;
    uint64_t iv3_sum, c_dw_sum, c_mrt_sum, c_nodw_sum, reused_sum, samples;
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

static double bm_read_temp_c(double fallback_c) {
    FILE *f = fopen(BENCH_THERMAL_ZONE, "r");
    if (!f) return fallback_c;
    long raw = 0;
    bool ok = (fscanf(f, "%ld", &raw) == 1);
    fclose(f);
    if (!ok || raw <= 0) return fallback_c;
    return (raw > 200) ? ((double)raw / 1000.0) : (double)raw;
}

static void bm_log(const char *msg) {
    if (log_line_raw) log_line_raw(msg);
    fprintf(stderr, "%s", msg);
}

static void bm_create_shot_flag(void) {
    FILE *f = fopen(BENCH_SHOT_NOW_PATH, "w");
    if (f) {
        fputs("1\n", f);
        fflush(f);
        fclose(f);
    }
}

static int bm_bucket(int phase) {
    if (phase == BENCH_PHASE_RAIN_IDLE) return 0;
    if (phase == BENCH_PHASE_BOMB_1 || phase == BENCH_PHASE_BOMB_2) return 1;
    if (phase == BENCH_PHASE_RUNE_WHEEL) return 2;
    return -1;
}

static void bm_agg_add(BenchAgg *a, double fps, double p1, double gpu, double fb,
                       double up, double ud, uint64_t iv3, double temp,
                       uint64_t c_dw, uint64_t c_mrt, uint64_t c_nodw, uint64_t reused,
                       double k0_mb, double game_mb, double hit_pct) {
    a->fps_sum += fps;
    if (a->samples == 0 || (p1 > 0 && p1 < a->p1_min)) a->p1_min = p1;
    a->gpu_sum += gpu;
    a->fb_sum += fb;
    a->up_sum += up;
    a->ud_sum += ud;
    a->iv3_sum += iv3;
    a->c_dw_sum += c_dw;
    a->c_mrt_sum += c_mrt;
    a->c_nodw_sum += c_nodw;
    a->reused_sum += reused;
    a->k0_sum += k0_mb;
    a->game_sum += game_mb;
    a->hit_sum += hit_pct;
    if (temp > a->temp_max) a->temp_max = temp;
    a->samples++;
}

static const char *bm_phase_name(int p) {
    switch (p) {
    case BENCH_PHASE_BOOT_WAIT: return "boot_wait";
    case BENCH_PHASE_TITLE_CONTINUE: return "title_continue";
    case BENCH_PHASE_LOAD_MENU: return "load_menu";
    case BENCH_PHASE_LOADING_WAIT: return "loading_wait";
    case BENCH_PHASE_SETTLE_WORLD: return "settle_world";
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
    double end_temp = bm_read_temp_c(0.0);
    FILE *f = fopen(BENCH_RESULT_PATH, "w");
    if (f) {
        fprintf(f, "{\n  \"entered_world\": %s,\n", g_sm.entered_world ? "true" : "false");
        for (int i = 0; i < 4; i++) {
            const BenchAgg *a = &g_agg[i];
            double n = a->samples ? (double)a->samples : 1.0;
            double tc = a->temp_max > 0.0 ? a->temp_max : end_temp;
            fprintf(f,
                    "  \"%s\": {\"n\": %llu, \"avg_fps\": %.2f, \"p1_fps\": %.2f, \"botw_gpu_ms\": %.2f, "
                    "\"fbcopy_f\": %.2f, \"fb_c_dw\": %llu, \"fb_c_mrt_nodw\": %llu, \"fb_c_nodw\": %llu, \"fb_reused\": %llu, "
                    "\"upload_mb_f\": %.2f, \"up_cbuf_k0_mb\": %.2f, \"up_cbuf_game_mb\": %.2f, \"cbuf_hit_pct\": %.1f, "
                    "\"us_draw\": %.2f, \"iv3\": %llu, \"temp_c\": %.1f}%s\n",
                    names[i], (unsigned long long)a->samples,
                    a->fps_sum / n, a->p1_min, a->gpu_sum / n,
                    a->fb_sum / n, (unsigned long long)a->c_dw_sum,
                    (unsigned long long)a->c_mrt_sum, (unsigned long long)a->c_nodw_sum,
                    (unsigned long long)a->reused_sum,
                    a->up_sum / n, a->k0_sum / n, a->game_sum / n, a->hit_sum / n,
                    a->ud_sum / n, (unsigned long long)a->iv3_sum, tc,
                    i < 3 ? "," : ",");
        }
        const BenchVfrDiag *vd = g_vfr_rain.valid ? &g_vfr_rain : &g_vfr_last;
        fprintf(f,
                "  \"vfr_rain\": {\"mode\": %d, \"target\": %d, \"ratio\": %.3f, \"new_ratio\": %.3f, \"vfr_iv\": %u, \"game_iv\": %u, \"ovr\": %u, \"paused\": %d, \"in_ev\": %d, \"gstep\": %.3f, \"pstep\": %.3f, \"raw_ms\": %.1f, \"smooth_ms\": %.1f, \"owed_ms\": %.1f, \"grid\": %d},\n",
                vd->fps_mode, vd->target, vd->ratio, vd->new_ratio, vd->vfr_iv, vd->game_iv,
                vd->ovr, vd->paused ? 1 : 0, vd->in_ev ? 1 : 0, vd->gstep, vd->pstep,
                vd->raw_ms, vd->smooth_ms, vd->owed_ms, vd->grid_streak);
        const BenchVfrDiag *vb = g_vfr_bomb.valid ? &g_vfr_bomb : &g_vfr_last;
        fprintf(f,
                "  \"vfr_bomb\": {\"ratio\": %.3f, \"vfr_iv\": %u, \"game_iv\": %u, \"ovr\": %u, \"paused\": %d, \"in_ev\": %d, \"gstep\": %.3f, \"raw_ms\": %.1f, \"smooth_ms\": %.1f, \"owed_ms\": %.1f}",
                vb->ratio, vb->vfr_iv, vb->game_iv, vb->ovr, vb->paused ? 1 : 0, vb->in_ev ? 1 : 0,
                vb->gstep, vb->raw_ms, vb->smooth_ms, vb->owed_ms);
        extern void vk_vfx_proof_write_json(FILE *f) __attribute__((weak));
        if (vk_vfx_proof_write_json) vk_vfx_proof_write_json(f);
        fprintf(f, "\n}\n");
        fflush(f);
        fclose(f);
    }
    char line[256];
    const BenchAgg *ov = &g_agg[3];
    double n = ov->samples ? (double)ov->samples : 1.0;
    snprintf(line, sizeof line,
             "[bench-summary] entered_world=%d fps=%.2f gpu=%.2f fbcopy/f=%.2f up_mb/f=%.2f (k0=%.2f game=%.2f hit=%.1f%%) temp=%.1fC\n",
             g_sm.entered_world ? 1 : 0, ov->fps_sum / n, ov->gpu_sum / n, ov->fb_sum / n,
             ov->up_sum / n, ov->k0_sum / n, ov->game_sum / n, ov->hit_sum / n,
             ov->temp_max > 0.0 ? ov->temp_max : end_temp);
    bm_log(line);
    unlink(BENCH_TRIGGER_PATH);
    unlink(BENCH_SHOT_NOW_PATH);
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
            g_sm.phase = BENCH_PHASE_BOOT_WAIT;
            bm_log("[bench] trigger detected: auto-starting v1.9.0 screen-ID Faron Tower bench\n");
        }
    }
    bool on = g_bm_init == 1 && g_sm.phase != BENCH_PHASE_OFF;
    pthread_mutex_unlock(&g_bm_lock);
    return on;
}

int bench_runner_phase(void) {
    if (!bench_runner_active()) return BENCH_PHASE_OFF;
    pthread_mutex_lock(&g_bm_lock);
    int p = g_sm.phase;
    pthread_mutex_unlock(&g_bm_lock);
    return p;
}

bool bench_runner_tick_input(uint64_t *out_btn, int32_t *out_lx, int32_t *out_ly,
                             int32_t *out_rx, int32_t *out_ry) {
    if (!bench_runner_active()) return false;
    pthread_mutex_lock(&g_bm_lock);
    BenchScreens sc = {
        .sid1  = framepace_screen_active_190(1),
        .sid29 = framepace_screen_active_190(29),
        .sid30 = framepace_screen_active_190(30),
        .sid37 = framepace_screen_active_190(37),
        .sid56 = framepace_screen_active_190(56),
        .sid78 = framepace_screen_active_190(78),
    };
    bool override = bench_sm_step(&g_sm, bm_now_ns(), &sc, out_btn, out_lx, out_ly, out_rx, out_ry);
    bool take_shot = g_sm.want_shot;
    g_sm.want_shot = false;
    if (g_sm.phase != g_last_logged_phase) {
        g_last_logged_phase = g_sm.phase;
        char line[160];
        snprintf(line, sizeof line, "[bench] phase -> %s (frame %llu, sids=%d%d%d%d%d%d)\n",
                 bm_phase_name(g_sm.phase), (unsigned long long)renderer_present_count(),
                 sc.sid1 ? 1 : 0, sc.sid29 ? 1 : 0, sc.sid30 ? 1 : 0,
                 sc.sid37 ? 1 : 0, sc.sid56 ? 1 : 0, sc.sid78 ? 1 : 0);
        bm_log(line);
    }
    bool finish = g_sm.finished;
    pthread_mutex_unlock(&g_bm_lock);
    if (take_shot) bm_create_shot_flag();
    if (finish) bm_write_and_exit();
    return override;
}

void bench_runner_note_vfr(int fps_mode, int target, float ratio, float new_ratio,
                           uint32_t vfr_iv, uint32_t ovr, bool paused, bool in_ev,
                           float gstep, float pstep, double raw_ms, double smooth_ms,
                           double owed_ms, int grid_streak) {
    if (!bench_runner_active()) return;
    pthread_mutex_lock(&g_bm_lock);
    BenchVfrDiag d = {
        .fps_mode = fps_mode, .target = target, .grid_streak = grid_streak,
        .ratio = ratio, .new_ratio = new_ratio, .gstep = gstep, .pstep = pstep,
        .vfr_iv = vfr_iv, .game_iv = (uint32_t)g_present_interval, .ovr = ovr,
        .paused = paused, .in_ev = in_ev, .valid = true,
        .raw_ms = raw_ms, .smooth_ms = smooth_ms, .owed_ms = owed_ms,
    };
    g_vfr_last = d;
    if (g_sm.phase == BENCH_PHASE_RAIN_IDLE) g_vfr_rain = d;
    else if (g_sm.phase == BENCH_PHASE_BOMB_1 || g_sm.phase == BENCH_PHASE_BOMB_2) g_vfr_bomb = d;
    pthread_mutex_unlock(&g_bm_lock);
}

void bench_runner_note_window(double avg_fps, double p1_fps, double botw_gpu_ms,
                              double fbcopy_f, double upload_mb_f, double us_draw,
                              uint64_t iv3_frames, double temp_c,
                              uint64_t fb_c_dw, uint64_t fb_c_mrt_nodw,
                              uint64_t fb_c_nodw, uint64_t fb_reused,
                              double up_cbuf_k0_mb, double up_cbuf_game_mb,
                              double cbuf_hit_pct) {
    if (!bench_runner_active()) return;
    double t = bm_read_temp_c(temp_c);
    pthread_mutex_lock(&g_bm_lock);
    int b = bm_bucket(g_sm.phase);
    if (b >= 0) {
        bm_agg_add(&g_agg[b], avg_fps, p1_fps, botw_gpu_ms, fbcopy_f, upload_mb_f, us_draw,
                   iv3_frames, t, fb_c_dw, fb_c_mrt_nodw, fb_c_nodw, fb_reused,
                   up_cbuf_k0_mb, up_cbuf_game_mb, cbuf_hit_pct);
        bm_agg_add(&g_agg[3], avg_fps, p1_fps, botw_gpu_ms, fbcopy_f, upload_mb_f, us_draw,
                   iv3_frames, t, fb_c_dw, fb_c_mrt_nodw, fb_c_nodw, fb_reused,
                   up_cbuf_k0_mb, up_cbuf_game_mb, cbuf_hit_pct);
    }
    pthread_mutex_unlock(&g_bm_lock);
}
