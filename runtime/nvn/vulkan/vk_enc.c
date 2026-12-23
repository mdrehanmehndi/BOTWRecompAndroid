// Clean-room 2-thread Vulkan encoder implementation.
// Pure C11 + pthread + stdatomic (zero Vulkan/Android header dependency).
#include "vk_enc.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__linux__) || defined(__ANDROID__)
#include "../../platform/thread_name.h"
#endif

static uint64_t enc_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

bool vk_enc_env_enabled(const char *env_val) {
    if (env_val && *env_val) return atoi(env_val) != 0;
    return true;
}

// ---- Ring state (cache-line separated producer vs consumer) ----
static _Alignas(64) VkEncCmd  g_ring[VK_ENC_RING_CAP];
static _Alignas(64) uint8_t  *g_pay_buf;  // 8 MiB sideband payload arena (allocated lazily when threaded)

// Shared atomic cursors
static _Alignas(64) _Atomic uint64_t g_prod_head;      // published by producer
static _Alignas(64) _Atomic uint64_t g_cons_tail;      // published by consumer
static _Alignas(64) _Atomic uint64_t g_cons_pay_tail;  // monotonic byte cursor published by consumer

// Producer-private state
static _Alignas(64) uint64_t g_prod_local_head;
static uint64_t g_prod_cached_tail;
static uint64_t g_pay_head;
static uint64_t g_pay_cached_tail;
static uint32_t g_prod_unpub;
static uint64_t g_planned_seq;
static uint64_t g_next_drain_seq;

// Consumer-private state
static _Alignas(64) uint64_t g_cons_local_tail;
static uint64_t g_cons_cached_head;
static uint32_t g_cons_unpub;
static uint64_t g_cons_pay_local;

// Synchronization & lifecycle
static _Alignas(64) pthread_mutex_t g_wait_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cons_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_prod_cv = PTHREAD_COND_INITIALIZER;
static _Alignas(64) _Atomic int g_cons_sleeping;
static _Alignas(64) _Atomic int g_prod_sleeping;
static _Alignas(64) _Atomic uint64_t g_submitted_seq;
static _Alignas(64) _Atomic uint64_t g_drain_done_seq;
static _Alignas(64) _Atomic bool g_shutdown;

// Telemetry (2-second window)
static _Alignas(64) _Atomic uint64_t g_stat_enc_ns;
static _Alignas(64) _Atomic uint64_t g_stat_cmds;
static _Alignas(64) _Atomic uint32_t g_stat_qmax;
static _Alignas(64) _Atomic uint64_t g_stat_stalls;
static _Alignas(64) _Atomic uint32_t g_stat_pay_max_b;

static VkEncOps  g_ops;
static bool      g_inited;
static bool      g_threaded;
static pthread_t g_enc_thread;

static inline void note_qmax(uint64_t occ) {
    uint32_t q = occ > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)occ;
    uint32_t cur = atomic_load_explicit(&g_stat_qmax, memory_order_relaxed);
    while (q > cur && !atomic_compare_exchange_weak_explicit(&g_stat_qmax, &cur, q,
                                                             memory_order_relaxed, memory_order_relaxed)) {}
}

static inline void note_paymax(uint64_t used) {
    uint32_t u = used > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)used;
    uint32_t cur = atomic_load_explicit(&g_stat_pay_max_b, memory_order_relaxed);
    while (u > cur && !atomic_compare_exchange_weak_explicit(&g_stat_pay_max_b, &cur, u,
                                                             memory_order_relaxed, memory_order_relaxed)) {}
}

static inline void wake_consumer(void) {
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&g_cons_sleeping, memory_order_relaxed)) {
        pthread_mutex_lock(&g_wait_lock);
        pthread_cond_signal(&g_cons_cv);
        pthread_mutex_unlock(&g_wait_lock);
    }
}

static inline void wake_producer(void) {
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&g_prod_sleeping, memory_order_relaxed)) {
        pthread_mutex_lock(&g_wait_lock);
        pthread_cond_broadcast(&g_prod_cv);
        pthread_mutex_unlock(&g_wait_lock);
    }
}

static void publish_prod_batch(void) {
    if (g_prod_unpub) {
        atomic_store_explicit(&g_prod_head, g_prod_local_head, memory_order_release);
        g_prod_unpub = 0;
        wake_consumer();
    }
}

static void publish_cons_batch(void) {
    if (g_cons_unpub) {
        atomic_store_explicit(&g_cons_pay_tail, g_cons_pay_local, memory_order_release);
        atomic_store_explicit(&g_cons_tail, g_cons_local_tail, memory_order_release);
        g_cons_unpub = 0;
        wake_producer();
    }
}

// ---- Consumer thread ----
static void *vk_enc_main(void *arg) {
    (void)arg;
#if defined(__linux__) || defined(__ANDROID__)
    plat_set_thread_name("vk-enc");
#endif
    if (g_ops.on_thread_start) g_ops.on_thread_start(g_ops.ctx);

    for (;;) {
        uint64_t head = g_cons_cached_head;
        if (g_cons_local_tail == head) {
            head = atomic_load_explicit(&g_prod_head, memory_order_acquire);
            g_cons_cached_head = head;
            if (g_cons_local_tail == head) {
                // Publish any pending tail advances before going to sleep.
                publish_cons_batch();
                if (atomic_load_explicit(&g_shutdown, memory_order_acquire)) break;
                pthread_mutex_lock(&g_wait_lock);
                atomic_store_explicit(&g_cons_sleeping, 1, memory_order_relaxed);
                atomic_thread_fence(memory_order_seq_cst);
                head = atomic_load_explicit(&g_prod_head, memory_order_acquire);
                g_cons_cached_head = head;
                if (g_cons_local_tail == head && !atomic_load_explicit(&g_shutdown, memory_order_acquire)) {
                    pthread_cond_wait(&g_cons_cv, &g_wait_lock);
                }
                atomic_store_explicit(&g_cons_sleeping, 0, memory_order_relaxed);
                pthread_mutex_unlock(&g_wait_lock);
                continue;
            }
        }

        uint64_t t0 = enc_now_ns();
        uint64_t executed = 0;
        while (g_cons_local_tail < head) {
            const VkEncCmd *cmd = &g_ring[g_cons_local_tail & VK_ENC_RING_MASK];
            const void *pay = cmd->pay_len ? (const void *)(g_pay_buf + cmd->pay_off) : NULL;
            uint16_t op = cmd->op;
            uint64_t pay_next = cmd->pay_next;
            uint64_t drain_id = (op == ENC_OP_DRAIN) ? cmd->a[0] : 0;
            uint64_t sub_seq  = (op == ENC_OP_SUBMIT) ? cmd->a[0] : 0;

            if (op == ENC_OP_RESET_SEQS) {
                // Synchronously reset consumer-visible sequence counters at this exact FIFO point.
                pthread_mutex_lock(&g_wait_lock);
                atomic_store_explicit(&g_submitted_seq, 0, memory_order_release);
                pthread_cond_broadcast(&g_prod_cv);
                pthread_mutex_unlock(&g_wait_lock);
            } else if (op != ENC_OP_DRAIN && op != ENC_OP_NOP) {
                if (g_ops.dispatch) g_ops.dispatch(g_ops.ctx, cmd, pay);
                executed++;
            }

            if (cmd->pay_len) g_cons_pay_local = pay_next;
            g_cons_local_tail++;
            g_cons_unpub++;

            if (op == ENC_OP_SUBMIT && sub_seq) {
                pthread_mutex_lock(&g_wait_lock);
                atomic_store_explicit(&g_submitted_seq, sub_seq, memory_order_release);
                pthread_cond_broadcast(&g_prod_cv);
                pthread_mutex_unlock(&g_wait_lock);
                publish_cons_batch();
            } else if (op == ENC_OP_DRAIN) {
                publish_cons_batch();
                pthread_mutex_lock(&g_wait_lock);
                atomic_store_explicit(&g_drain_done_seq, drain_id, memory_order_release);
                pthread_cond_broadcast(&g_prod_cv);
                pthread_mutex_unlock(&g_wait_lock);
            } else if (g_cons_unpub >= VK_ENC_BATCH_PUB) {
                publish_cons_batch();
            }
        }
        publish_cons_batch();
        if (executed) {
            uint64_t dt = enc_now_ns() - t0;
            atomic_fetch_add_explicit(&g_stat_enc_ns, dt, memory_order_relaxed);
            atomic_fetch_add_explicit(&g_stat_cmds, executed, memory_order_relaxed);
        }
    }
    return NULL;
}

// ---- Lifecycle ----
bool vk_enc_init(const VkEncOps *ops, bool threaded) {
    if (g_inited) return g_threaded;
    g_ops = *ops;
    g_threaded = threaded;

    atomic_store_explicit(&g_prod_head, 0, memory_order_relaxed);
    atomic_store_explicit(&g_cons_tail, 0, memory_order_relaxed);
    atomic_store_explicit(&g_cons_pay_tail, 0, memory_order_relaxed);
    g_prod_local_head = g_prod_cached_tail = 0;
    g_pay_head = g_pay_cached_tail = 0;
    g_prod_unpub = 0;
    g_planned_seq = 0;
    g_next_drain_seq = 0;
    g_cons_local_tail = g_cons_cached_head = 0;
    g_cons_unpub = 0;
    g_cons_pay_local = 0;
    atomic_store_explicit(&g_cons_sleeping, 0, memory_order_relaxed);
    atomic_store_explicit(&g_prod_sleeping, 0, memory_order_relaxed);
    atomic_store_explicit(&g_submitted_seq, 0, memory_order_relaxed);
    atomic_store_explicit(&g_drain_done_seq, 0, memory_order_relaxed);
    atomic_store_explicit(&g_shutdown, false, memory_order_relaxed);
    atomic_store_explicit(&g_stat_enc_ns, 0, memory_order_relaxed);
    atomic_store_explicit(&g_stat_cmds, 0, memory_order_relaxed);
    atomic_store_explicit(&g_stat_qmax, 0, memory_order_relaxed);
    atomic_store_explicit(&g_stat_stalls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_stat_pay_max_b, 0, memory_order_relaxed);

    if (g_threaded) {
        g_pay_buf = (uint8_t *)malloc(VK_ENC_PAY_CAP);
        if (!g_pay_buf) {
            g_threaded = false;
        } else if (pthread_create(&g_enc_thread, NULL, vk_enc_main, NULL) != 0) {
            free(g_pay_buf);
            g_pay_buf = NULL;
            g_threaded = false;
        }
    }
    g_inited = true;
    return g_threaded;
}

void vk_enc_shutdown(void) {
    if (!g_inited) return;
    if (g_threaded) {
        vk_enc_drain();
        pthread_mutex_lock(&g_wait_lock);
        atomic_store_explicit(&g_shutdown, true, memory_order_release);
        pthread_cond_signal(&g_cons_cv);
        pthread_mutex_unlock(&g_wait_lock);
        pthread_join(g_enc_thread, NULL);
        free(g_pay_buf);
        g_pay_buf = NULL;
    }
    g_threaded = false;
    g_inited = false;
}

bool vk_enc_is_threaded(void) { return g_inited && g_threaded; }

bool vk_enc_is_enc_thread(void) {
    return g_inited && g_threaded && pthread_equal(pthread_self(), g_enc_thread);
}

// ---- Sequences ----
uint64_t vk_enc_planned_seq(void) { return g_planned_seq; }
uint64_t vk_enc_next_seq(void) { return g_planned_seq + 1; }
uint64_t vk_enc_submitted_seq(void) {
    return atomic_load_explicit(&g_submitted_seq, memory_order_acquire);
}

void vk_enc_mark_submitted_inline(uint64_t seq) {
    g_planned_seq = seq;
    atomic_store_explicit(&g_submitted_seq, seq, memory_order_release);
}

void vk_enc_wait_submitted(uint64_t seq) {
    if (!g_threaded || !seq) return;
    if (atomic_load_explicit(&g_submitted_seq, memory_order_acquire) >= seq) return;
    // Ensure the queued submit command is actually published to vk-enc before sleeping!
    publish_prod_batch();
    pthread_mutex_lock(&g_wait_lock);
    atomic_store_explicit(&g_prod_sleeping, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    while (atomic_load_explicit(&g_submitted_seq, memory_order_acquire) < seq &&
           !atomic_load_explicit(&g_shutdown, memory_order_acquire)) {
        pthread_cond_signal(&g_cons_cv);
        pthread_cond_wait(&g_prod_cv, &g_wait_lock);
    }
    atomic_store_explicit(&g_prod_sleeping, 0, memory_order_relaxed);
    pthread_mutex_unlock(&g_wait_lock);
}

// ---- Producer helpers ----
static void wait_ring_space(void) {
    uint64_t tail = atomic_load_explicit(&g_cons_tail, memory_order_acquire);
    g_prod_cached_tail = tail;
    if (g_prod_local_head - tail < VK_ENC_RING_CAP) return;

    atomic_fetch_add_explicit(&g_stat_stalls, 1, memory_order_relaxed);
    publish_prod_batch();
    pthread_mutex_lock(&g_wait_lock);
    atomic_store_explicit(&g_prod_sleeping, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    for (;;) {
        tail = atomic_load_explicit(&g_cons_tail, memory_order_acquire);
        g_prod_cached_tail = tail;
        if (g_prod_local_head - tail < VK_ENC_RING_CAP) break;
        pthread_cond_signal(&g_cons_cv);
        pthread_cond_wait(&g_prod_cv, &g_wait_lock);
    }
    atomic_store_explicit(&g_prod_sleeping, 0, memory_order_relaxed);
    pthread_mutex_unlock(&g_wait_lock);
}

static void *reserve_pay_ring(uint32_t need_raw, uint32_t *out_off, uint64_t *out_next) {
    uint64_t need = vk_enc_align8((uint64_t)need_raw);
    if (need > VK_ENC_PAY_CAP) {
        fprintf(stderr, "vk_enc: payload %u exceeds arena %u\n", need_raw, VK_ENC_PAY_CAP);
        abort();
    }
    for (int attempt = 0;; attempt++) {
        uint64_t off = g_pay_head & VK_ENC_PAY_MASK;
        uint64_t skip = (VK_ENC_PAY_CAP - off < need) ? (VK_ENC_PAY_CAP - off) : 0;
        uint64_t total = skip + need;
        uint64_t used = g_pay_head - g_pay_cached_tail;
        if (used + total <= VK_ENC_PAY_CAP) {
            uint64_t actual_off = skip ? 0 : off;
            uint64_t next = g_pay_head + total;
            g_pay_head = next;
            note_paymax(used + total);
            *out_off = (uint32_t)actual_off;
            *out_next = next;
            return g_pay_buf + actual_off;
        }
        uint64_t tail = atomic_load_explicit(&g_cons_pay_tail, memory_order_acquire);
        g_pay_cached_tail = tail;
        used = g_pay_head - tail;
        if (used + total <= VK_ENC_PAY_CAP) continue;

        if (attempt > 0) {
            atomic_fetch_add_explicit(&g_stat_stalls, 1, memory_order_relaxed);
        }
        publish_prod_batch();
        pthread_mutex_lock(&g_wait_lock);
        atomic_store_explicit(&g_prod_sleeping, 1, memory_order_relaxed);
        atomic_thread_fence(memory_order_seq_cst);
        for (;;) {
            tail = atomic_load_explicit(&g_cons_pay_tail, memory_order_acquire);
            g_pay_cached_tail = tail;
            if ((g_pay_head - tail) + total <= VK_ENC_PAY_CAP) break;
            pthread_cond_signal(&g_cons_cv);
            pthread_cond_wait(&g_prod_cv, &g_wait_lock);
        }
        atomic_store_explicit(&g_prod_sleeping, 0, memory_order_relaxed);
        pthread_mutex_unlock(&g_wait_lock);
    }
}

void vk_enc_flush_batch(void) {
    if (!g_threaded) return;
    publish_prod_batch();
}

static void enqueue_slot(const VkEncCmd *cmd, bool force_publish) {
    if (g_prod_local_head - g_prod_cached_tail >= VK_ENC_RING_CAP) {
        wait_ring_space();
    }
    g_ring[g_prod_local_head & VK_ENC_RING_MASK] = *cmd;
    g_prod_local_head++;
    g_prod_unpub++;

    uint64_t occ = g_prod_local_head - g_prod_cached_tail;
    note_qmax(occ);
    if (force_publish || g_prod_unpub >= VK_ENC_BATCH_PUB ||
        occ > (VK_ENC_RING_CAP * 3u) / 4u) {
        publish_prod_batch();
    }
}

void vk_enc_push(const VkEncCmd *cmd) {
    VkEncCmd c = *cmd;
    if (c.op == ENC_OP_SUBMIT) {
        uint64_t seq = ++g_planned_seq;
        c.a[0] = seq;
    }
    if (!g_threaded) {
        if (c.op == ENC_OP_RESET_SEQS) {
            g_planned_seq = 0;
            atomic_store_explicit(&g_submitted_seq, 0, memory_order_release);
            return;
        }
        if (c.op == ENC_OP_DRAIN || c.op == ENC_OP_NOP) return;
        uint64_t t0 = enc_now_ns();
        if (g_ops.dispatch) g_ops.dispatch(g_ops.ctx, &c, NULL);
        atomic_fetch_add_explicit(&g_stat_enc_ns, enc_now_ns() - t0, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_stat_cmds, 1, memory_order_relaxed);
        if (c.op == ENC_OP_SUBMIT) {
            atomic_store_explicit(&g_submitted_seq, c.a[0], memory_order_release);
        }
        return;
    }
    bool force = (c.op == ENC_OP_SUBMIT) || (c.op == ENC_OP_DRAIN) || (c.flags & ENC_FLAG_PRESENT) != 0;
    enqueue_slot(&c, force);
}

void vk_enc_push_pay(const VkEncCmd *cmd, const void *payload, uint32_t pay_len) {
    if (!pay_len) {
        vk_enc_push(cmd);
        return;
    }
    if (!g_threaded) {
        VkEncCmd c = *cmd;
        c.pay_off = 0;
        c.pay_len = pay_len;
        c.pay_next = 0;
        uint64_t t0 = enc_now_ns();
        if (g_ops.dispatch) g_ops.dispatch(g_ops.ctx, &c, payload);
        atomic_fetch_add_explicit(&g_stat_enc_ns, enc_now_ns() - t0, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_stat_cmds, 1, memory_order_relaxed);
        return;
    }
    VkEncCmd c = *cmd;
    uint32_t off = 0;
    uint64_t next = 0;
    void *dst = reserve_pay_ring(pay_len, &off, &next);
    memcpy(dst, payload, pay_len);
    c.pay_off = off;
    c.pay_len = pay_len;
    c.pay_next = next;
    bool force = (c.op == ENC_OP_SUBMIT) || (c.op == ENC_OP_DRAIN) || (c.flags & ENC_FLAG_PRESENT) != 0;
    enqueue_slot(&c, force);
}

void *vk_enc_pay_reserve(uint32_t need, uint32_t *out_off, uint64_t *out_next, uint8_t *out_mode,
                         void *inline_buf, uint32_t inline_cap) {
    if (!g_threaded) {
        *out_off = 0;
        *out_next = 0;
        if (need <= inline_cap && inline_buf) {
            *out_mode = 0;
            return inline_buf;
        }
        *out_mode = 2;
        return malloc(need);
    }
    *out_mode = 1;
    return reserve_pay_ring(need, out_off, out_next);
}

void vk_enc_commit_reserved(VkEncCmd *cmd, void *payload_ptr, uint32_t pay_len, uint8_t mode) {
    if (!g_threaded) {
        cmd->pay_off = 0;
        cmd->pay_len = pay_len;
        cmd->pay_next = 0;
        uint64_t t0 = enc_now_ns();
        if (g_ops.dispatch) g_ops.dispatch(g_ops.ctx, cmd, payload_ptr);
        atomic_fetch_add_explicit(&g_stat_enc_ns, enc_now_ns() - t0, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_stat_cmds, 1, memory_order_relaxed);
        if (mode == 2) free(payload_ptr);
        return;
    }
    cmd->pay_len = pay_len;
    bool force = (cmd->op == ENC_OP_SUBMIT) || (cmd->op == ENC_OP_DRAIN) || (cmd->flags & ENC_FLAG_PRESENT) != 0;
    enqueue_slot(cmd, force);
}

void vk_enc_drain(void) {
    if (!g_threaded || vk_enc_is_enc_thread()) return;
    // Fast path: already completely idle?
    if (g_prod_unpub == 0 &&
        g_prod_local_head == atomic_load_explicit(&g_cons_tail, memory_order_acquire)) {
        return;
    }
    uint64_t id = ++g_next_drain_seq;
    VkEncCmd c = {0};
    c.op = ENC_OP_DRAIN;
    c.a[0] = id;
    enqueue_slot(&c, true);

    pthread_mutex_lock(&g_wait_lock);
    atomic_store_explicit(&g_prod_sleeping, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    while (atomic_load_explicit(&g_drain_done_seq, memory_order_acquire) < id &&
           !atomic_load_explicit(&g_shutdown, memory_order_acquire)) {
        pthread_cond_signal(&g_cons_cv);
        pthread_cond_wait(&g_prod_cv, &g_wait_lock);
    }
    atomic_store_explicit(&g_prod_sleeping, 0, memory_order_relaxed);
    pthread_mutex_unlock(&g_wait_lock);
}

void vk_enc_reset_seqs(void) {
    g_planned_seq = 0;
    if (!g_threaded) {
        atomic_store_explicit(&g_submitted_seq, 0, memory_order_release);
        return;
    }
    VkEncCmd c = {0};
    c.op = ENC_OP_RESET_SEQS;
    enqueue_slot(&c, true);
    vk_enc_drain();
}

void vk_enc_stats_take(VkEncStats *out) {
    out->threaded = g_threaded;
    out->enc_ns = atomic_exchange_explicit(&g_stat_enc_ns, 0, memory_order_relaxed);
    out->cmds = atomic_exchange_explicit(&g_stat_cmds, 0, memory_order_relaxed);
    out->qmax = atomic_exchange_explicit(&g_stat_qmax, 0, memory_order_relaxed);
    out->stalls = atomic_exchange_explicit(&g_stat_stalls, 0, memory_order_relaxed);
    out->pay_max_kb = atomic_exchange_explicit(&g_stat_pay_max_b, 0, memory_order_relaxed) >> 10;
}
