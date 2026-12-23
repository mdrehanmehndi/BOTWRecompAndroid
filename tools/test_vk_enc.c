// Host C11 stress test for runtime/nvn/vulkan/vk_enc.c (2-thread SPSC ring + 8 MiB sideband payload arena).
//
// Build & run:
//   clang -std=c11 -Wall -Wextra -Werror -O2 -pthread tools/test_vk_enc.c runtime/nvn/vulkan/vk_enc.c -o /tmp/test_vk_enc && /tmp/test_vk_enc
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/vulkan/vk_enc.h"

typedef struct {
    _Atomic uint64_t cmds_seen;
    _Atomic uint64_t expected_seq;
    _Atomic uint64_t last_submit_seq;
    _Atomic uint64_t pay_checks;
    _Atomic uint64_t pay_errors;
    _Atomic uint64_t callbacks;
    _Atomic uint64_t resets;
    _Atomic uint64_t thread_started;
    pthread_t enc_tid;
    pthread_t main_tid;
    bool expect_threaded;
    uint32_t expected_tag;
} MockState;

static uint64_t hash_bytes(const void *p, size_t n, uint64_t seed) {
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 0xcbf29ce484222325ull ^ seed;
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

static void mock_on_thread_start(void *ctx) {
    MockState *m = (MockState *)ctx;
    m->enc_tid = pthread_self();
    atomic_store_explicit(&m->thread_started, 1, memory_order_release);
}

static void mock_cb(uint32_t target, uint32_t sub_idx, const void *data, uint32_t len) {
    assert(target == ENC_TARGET_MAIN || target == ENC_TARGET_UPLOAD);
    assert(sub_idx < VK_ENC_MAX_SUBS);
    assert(len >= sizeof(uint64_t));
    uint64_t v = 0;
    memcpy(&v, data, sizeof v);
    MockState *m = (MockState *)(uintptr_t)v;
    atomic_fetch_add_explicit(&m->callbacks, 1, memory_order_relaxed);
}

static void mock_dispatch(void *ctx, const VkEncCmd *cmd, const void *pay) {
    MockState *m = (MockState *)ctx;
    if (m->expect_threaded) {
        assert(!pthread_equal(pthread_self(), m->main_tid));
    }

    uint64_t idx = atomic_fetch_add_explicit(&m->cmds_seen, 1, memory_order_relaxed);
    switch (cmd->op) {
    case ENC_OP_DRAW: {
        // Strict FIFO check: cmd->a[3] holds monotonically increasing marker!
        uint64_t seq = cmd->a[3];
        uint64_t exp = atomic_fetch_add_explicit(&m->expected_seq, 1, memory_order_relaxed);
        assert(seq == exp);
        break;
    }
    case ENC_OP_SUBMIT: {
        uint64_t prev = atomic_exchange_explicit(&m->last_submit_seq, cmd->a[0], memory_order_relaxed);
        assert(cmd->a[0] == prev + 1);
        break;
    }
    case ENC_OP_RESET_SLOT:
        assert(cmd->sub_idx < VK_ENC_MAX_SUBS);
        atomic_fetch_add_explicit(&m->resets, 1, memory_order_relaxed);
        break;
    case ENC_OP_PUSH_DESC_SET: {
        assert(pay != NULL);
        assert(((uintptr_t)pay & 7u) == 0);  // 8-byte alignment guaranteed
        const VkEncPushDescPayload *h = (const VkEncPushDescPayload *)pay;
        assert(h->write_count > 0 && h->write_size == 64);
        const uint8_t *raw = (const uint8_t *)(h + 1);
        uint32_t data_len = cmd->pay_len - (uint32_t)sizeof(*h);
        uint64_t got = hash_bytes(raw, data_len, h->layout);
        if (got != cmd->a[0]) {
            atomic_fetch_add_explicit(&m->pay_errors, 1, memory_order_relaxed);
        }
        atomic_fetch_add_explicit(&m->pay_checks, 1, memory_order_relaxed);
        break;
    }
    case ENC_OP_CALLBACK: {
        const VkEncCallbackPayload *h = (const VkEncCallbackPayload *)pay;
        VkEncCallbackFn fn = (VkEncCallbackFn)(uintptr_t)h->fn_ptr;
        fn(cmd->target, cmd->sub_idx, h + 1, h->data_len);
        break;
    }
    case ENC_OP_MEM_BARRIER2:
        assert(cmd->target == ENC_TARGET_MAIN || cmd->target == ENC_TARGET_UPLOAD);
        assert(cmd->a[0] != 0 && cmd->a[2] != 0);
        break;
    case ENC_OP_COPY_BUF: {
        assert(pay != NULL);
        assert(((uintptr_t)pay & 7u) == 0);
        const VkEncCopyBufPayload *h = (const VkEncCopyBufPayload *)pay;
        const uint8_t *raw = (const uint8_t *)(h + 1);
        assert(hash_bytes(raw, h->count * h->reg_size, h->src ^ h->dst) == cmd->a[0]);
        atomic_fetch_add_explicit(&m->pay_checks, 1, memory_order_relaxed);
        break;
    }
    case ENC_OP_BEGIN_CB:
    case ENC_OP_SET_VIEWPORT1:
    case ENC_OP_SET_SCISSOR1:
    case ENC_OP_BIND_PIPELINE:
    case ENC_OP_BIND_VERTEX_BUF1:
        (void)idx;
        break;
    default:
        fprintf(stderr, "unexpected op %u\n", cmd->op);
        abort();
    }
}

static void run_stress(bool threaded) {
    MockState m;
    memset(&m, 0, sizeof m);
    m.main_tid = pthread_self();
    m.expect_threaded = threaded;

    VkEncOps ops = {.ctx = &m, .on_thread_start = mock_on_thread_start, .dispatch = mock_dispatch};
    bool is_threaded = vk_enc_init(&ops, threaded);
    assert(is_threaded == threaded);
    assert(vk_enc_is_threaded() == threaded);

    const uint32_t frames = 40;
    const uint32_t draws_per_frame = 6500;  // 260,000 draws total, >500,000 commands total!
    uint64_t draw_marker = 0;
    uint32_t cur_sub = 0;
    uint64_t expected_callbacks = 0;
    uint64_t expected_pay = 0;

    for (uint32_t f = 0; f < frames; f++) {
        // Begin main & upload CB
        VkEncCmd bmain = {.op = ENC_OP_BEGIN_CB, .target = ENC_TARGET_MAIN, .sub_idx = cur_sub};
        VkEncCmd bup   = {.op = ENC_OP_BEGIN_CB, .target = ENC_TARGET_UPLOAD, .sub_idx = cur_sub};
        vk_enc_push(&bmain);
        vk_enc_push(&bup);

        // Upload barrier + copy with payload
        VkEncCmd ubar = {.op = ENC_OP_MEM_BARRIER2, .target = ENC_TARGET_UPLOAD, .sub_idx = cur_sub,
                         .a = {1, 2, 4, 8, 0}};
        vk_enc_push(&ubar);

        for (uint32_t d = 0; d < draws_per_frame; d++) {
            // Alternate inline state + sideband payload (forces multiple 8 MiB arena wrap-arounds!)
            if ((d & 3u) == 0u) {
                uint32_t nbytes = 256u + ((d * 37u) % 4096u);  // variable size to stress wrap-to-zero padding!
                uint32_t need = (uint32_t)sizeof(VkEncPushDescPayload) + nbytes;
                uint8_t inline_buf[sizeof(VkEncPushDescPayload) + 4096u + 64u];
                uint32_t off = 0;
                uint64_t next = 0;
                uint8_t mode = 0;
                uint8_t *dst = (uint8_t *)vk_enc_pay_reserve(need, &off, &next, &mode, inline_buf, sizeof inline_buf);
                VkEncPushDescPayload *h = (VkEncPushDescPayload *)dst;
                memset(h, 0, sizeof *h);
                h->layout = (uint64_t)(f * 100000u + d);
                h->write_count = 1;
                h->write_size = 64;
                uint8_t *body = dst + sizeof *h;
                for (uint32_t i = 0; i < nbytes; i++) body[i] = (uint8_t)((d + i * 17u + f * 3u) & 0xFFu);
                VkEncCmd pc = {.op = ENC_OP_PUSH_DESC_SET, .target = ENC_TARGET_MAIN, .sub_idx = cur_sub,
                               .pay_off = off, .pay_next = next};
                pc.a[0] = hash_bytes(body, nbytes, h->layout);
                vk_enc_commit_reserved(&pc, dst, need, mode);
                expected_pay++;
            }
            if ((d & 63u) == 0u) {
                uint8_t buf[sizeof(VkEncCopyBufPayload) + 128u];
                VkEncCopyBufPayload *cp = (VkEncCopyBufPayload *)buf;
                cp->src = 0x10000u + d;
                cp->dst = 0x90000u + f;
                cp->count = 4;
                cp->reg_size = 32;
                uint8_t *body = buf + sizeof *cp;
                for (uint32_t i = 0; i < 128u; i++) body[i] = (uint8_t)((d * 13u + i) & 0xFFu);
                VkEncCmd cc = {.op = ENC_OP_COPY_BUF, .target = ENC_TARGET_UPLOAD, .sub_idx = cur_sub};
                cc.a[0] = hash_bytes(body, 128u, cp->src ^ cp->dst);
                vk_enc_push_pay(&cc, buf, sizeof buf);
                expected_pay++;
            }
            if ((d & 511u) == 0u) {
                uint8_t cbuf[sizeof(VkEncCallbackPayload) + sizeof(uint64_t)];
                VkEncCallbackPayload *cb = (VkEncCallbackPayload *)cbuf;
                cb->fn_ptr = (uint64_t)(uintptr_t)mock_cb;
                cb->data_len = sizeof(uint64_t);
                uint64_t mp = (uint64_t)(uintptr_t)&m;
                memcpy(cbuf + sizeof *cb, &mp, sizeof mp);
                VkEncCmd cc = {.op = ENC_OP_CALLBACK, .target = ENC_TARGET_MAIN, .sub_idx = cur_sub};
                vk_enc_push_pay(&cc, cbuf, sizeof cbuf);
                expected_callbacks++;
            }
            VkEncCmd vp = {.op = ENC_OP_SET_VIEWPORT1, .target = ENC_TARGET_MAIN, .sub_idx = cur_sub};
            vp.a[0] = vk_enc_pack_f32x2(0.0f, 0.0f);
            vp.a[1] = vk_enc_pack_f32x2(1920.0f, -1080.0f);
            vp.a[2] = vk_enc_pack_f32x2(0.0f, 1.0f);
            vk_enc_push(&vp);

            VkEncCmd dr = {.op = ENC_OP_DRAW, .target = ENC_TARGET_MAIN, .sub_idx = cur_sub};
            dr.a[0] = 36; dr.a[1] = 1; dr.a[2] = 0; dr.a[3] = draw_marker++;
            vk_enc_push(&dr);

            // Mid-frame early kickoff submit (simulates VK_FL_KICK)
            if (d == 300u) {
                VkEncCmd sc = {.op = ENC_OP_SUBMIT, .target = ENC_TARGET_MAIN, .sub_idx = cur_sub};
                vk_enc_push(&sc);
                cur_sub = (cur_sub + 1u) % VK_ENC_MAX_SUBS;
                uint64_t ps = vk_enc_planned_seq();
                if (ps > 2u) vk_enc_wait_submitted(ps - 2u);
                VkEncCmd rc = {.op = ENC_OP_RESET_SLOT, .sub_idx = cur_sub};
                vk_enc_push(&rc);
            }
        }

        // End-of-frame present submit
        VkEncCmd pr = {.op = ENC_OP_SUBMIT, .target = ENC_TARGET_MAIN, .sub_idx = cur_sub,
                       .flags = ENC_FLAG_PRESENT};
        vk_enc_push(&pr);
        cur_sub = (cur_sub + 1u) % VK_ENC_MAX_SUBS;

        // Every 5th frame, exercise drain + seq reset (simulating reboot/RT_ON_RESET)
        if ((f % 10u) == 9u) {
            vk_enc_drain();
            assert(vk_enc_submitted_seq() == vk_enc_planned_seq());
        }
    }

    vk_enc_drain();
    assert(atomic_load(&m.expected_seq) == draw_marker);
    assert(atomic_load(&m.pay_checks) == expected_pay);
    assert(atomic_load(&m.pay_errors) == 0);
    assert(atomic_load(&m.callbacks) == expected_callbacks);
    assert(atomic_load(&m.last_submit_seq) == vk_enc_planned_seq());
    assert(atomic_load(&m.resets) == frames);
    if (threaded) assert(atomic_load(&m.thread_started) == 1);

    // Test reset_seqs (reboot path) + post-reset submit
    vk_enc_reset_seqs();
    assert(vk_enc_planned_seq() == 0);
    assert(vk_enc_submitted_seq() == 0);
    atomic_store(&m.last_submit_seq, 0);
    VkEncCmd after = {.op = ENC_OP_SUBMIT, .target = ENC_TARGET_MAIN, .sub_idx = 0};
    vk_enc_push(&after);
    vk_enc_drain();
    assert(vk_enc_planned_seq() == 1);
    assert(vk_enc_submitted_seq() == 1);
    assert(atomic_load(&m.last_submit_seq) == 1);

    VkEncStats st;
    vk_enc_stats_take(&st);
    assert(st.threaded == threaded);
    assert(st.cmds > 500000u);

    vk_enc_shutdown();
    printf("PASS: vk_enc (%s) cmds=%llu draws=%llu pay_checks=%llu qmax=%u stalls=%llu pay_max_kb=%u\n",
           threaded ? "2-thread" : "inline",
           (unsigned long long)st.cmds,
           (unsigned long long)draw_marker,
           (unsigned long long)expected_pay,
           st.qmax,
           (unsigned long long)st.stalls,
           st.pay_max_kb);
}

int main(void) {
    assert(sizeof(VkEncCmd) == 64);
    assert(vk_enc_env_enabled(NULL) == true);
    assert(vk_enc_env_enabled("1") == true);
    assert(vk_enc_env_enabled("0") == false);

    // Verify pack/unpack helpers
    float a = 0, b = 0;
    vk_enc_unpack_f32x2(vk_enc_pack_f32x2(1920.0f, -1080.0f), &a, &b);
    assert(a == 1920.0f && b == -1080.0f);
    uint32_t u = 0, v = 0;
    vk_enc_unpack_u32x2(vk_enc_pack_u32x2(0x12345678u, 0x9ABCDEF0u), &u, &v);
    assert(u == 0x12345678u && v == 0x9ABCDEF0u);

    // 1. Threaded 2-thread SPSC stress test (500k+ commands, 260k draws, multi-wrap 8 MiB arena)
    run_stress(true);
    // 2. Inline fallback mode (LARECOMP_VK_ENC_THREAD=0)
    run_stress(false);
    puts("PASS: test_vk_enc");
    return 0;
}
