// Stage 1 pure C11 host unit tests:
// - PR #743 thread_name.h safety & kernel comm check
// - PR #743 + PR #801 cmdbuf bulk copy & bounded reusable scratch (nested/oversized/reset)
// - PR #742 audio_recovery.h state machine
// - Smart flush coalescing policy (flush_policy.h)
// - Clean-room cbuf_dedup.h hot micro-cache, ubo_direct memo, and chunked big-UBO dirty diff
// - vfx_snap_guard.h O(1) bounding envelope
// - tegra.c 8-row GOB band deswizzle/swizzle round-trip (>= 512 KiB & < 512 KiB)
//
// Build & run:
//   clang -std=c11 -Wall -Wextra -Werror -O2 tools/test_stage1_cpu.c runtime/nvn/tegra.c -o /tmp/test_stage1_cpu && /tmp/test_stage1_cpu
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__) || defined(__ANDROID__)
#include <sys/prctl.h>
#endif

#include "../runtime/platform/thread_name.h"
#include "../runtime/services/audio_recovery.h"
#include "../runtime/hle/framepace_policy.h"
#include "../runtime/nvn/vulkan/cbuf_dedup.h"
#include "../runtime/nvn/vulkan/flush_policy.h"
#include "../runtime/nvn/vulkan/cpu_split.h"
#include "../runtime/nvn/vulkan/draw_opt.h"
#include "../runtime/nvn/vulkan/sets_opt.h"
#include "../runtime/nvn/vulkan/vfx_snap_guard.h"
#include "../runtime/nvn/tegra.h"

// ---- 1. Thread naming (PR #743) ----
static void test_thread_names(void) {
    plat_set_thread_name(NULL);
    plat_set_thread_name("");
    plat_set_thread_name_fmt(NULL);
    plat_set_thread_name_fmt("");
    plat_set_thread_name("vk-render");
#if defined(__linux__) || defined(__ANDROID__)
    char comm[32] = {0};
    assert(prctl(PR_GET_NAME, (unsigned long)comm, 0, 0, 0) == 0);
    assert(strcmp(comm, "vk-render") == 0);
#endif
    plat_set_thread_name("very-long-thread-name-exceeding-limit");
#if defined(__linux__) || defined(__ANDROID__)
    memset(comm, 0, sizeof comm);
    assert(prctl(PR_GET_NAME, (unsigned long)comm, 0, 0, 0) == 0);
    assert(strlen(comm) == 15 && strcmp(comm, "very-long-threa") == 0);
#endif
    plat_set_thread_name_fmt("hos-c%d-t%u", 1, 88u);
#if defined(__linux__) || defined(__ANDROID__)
    memset(comm, 0, sizeof comm);
    assert(prctl(PR_GET_NAME, (unsigned long)comm, 0, 0, 0) == 0);
    assert(strcmp(comm, "hos-c1-t88") == 0);
#endif
}

// ---- 2. Audio recovery state machine (PR #742) ----
static void test_audio_recovery(void) {
    AudioRecoverySignals sig;
    audio_recovery_signals_reset(&sig);
    AudioRecovery ar;
    audio_recovery_state_init(&ar, &sig, true);

    bool in_bg = false;
    uint32_t rgen = 0, dgen = 0;

    // Stall escalation: 350ms -> resume kick once, 750ms -> reopen
    AudioRecoveryInput in = {.has_stream = true, .stalled = true, .now_ns = 1000000000ull};
    assert(audio_recovery_eval(&ar, &in).action == AUDIO_RECOVERY_NONE);
    in.now_ns = 1350000000ull;
    assert(audio_recovery_eval(&ar, &in).action == AUDIO_RECOVERY_RESUME_KICK);
    in.now_ns = 1500000000ull;
    assert(audio_recovery_eval(&ar, &in).action == AUDIO_RECOVERY_NONE);
    in.now_ns = 1750000000ull;
    AudioRecoveryDecision dec = audio_recovery_eval(&ar, &in);
    assert(dec.action == AUDIO_RECOVERY_REOPEN && dec.reset_drain);

    // Device removal during background is preserved until foreground resume
    audio_recovery_signal_background(&sig, true);
    audio_recovery_signal_device_removed(&sig);
    audio_recovery_load_signals(&sig, &in_bg, &rgen, &dgen);
    assert(in_bg);
    in.in_bg = in_bg;
    in.resume_gen = rgen;
    in.removed_gen = dgen;
    in.now_ns = 5000000000ull;
    assert(audio_recovery_eval(&ar, &in).action == AUDIO_RECOVERY_NONE);

    audio_recovery_signal_background(&sig, false);
    audio_recovery_load_signals(&sig, &in.in_bg, &in.resume_gen, &in.removed_gen);
    in.now_ns = 6000000000ull;
    dec = audio_recovery_eval(&ar, &in);
    assert(dec.kick_on_resume && dec.action == AUDIO_RECOVERY_REOPEN);
    assert(strcmp(dec.reason, "device removed") == 0);

    // Kill switches
    assert(!audio_recovery_env_disabled(NULL, NULL));
    assert(audio_recovery_env_disabled("1", "1"));
    assert(audio_recovery_env_disabled("0", "0"));
}

// ---- 3. Smart flush coalescing policy & VK_FL_BAR in-CB coalescing ----
static void test_flush_policy(void) {
    assert(vk_flush_env_enabled(NULL) == true);
    assert(vk_flush_env_enabled("1") == true);
    assert(vk_flush_env_enabled("0") == false);
    assert(vk_flush_keep_bar_env(NULL) == false);
    assert(vk_flush_keep_bar_env("0") == false);
    assert(vk_flush_keep_bar_env("1") == true);

    VkFlushPolicy p;
    vk_flush_policy_init_ex(&p, true, false);
    VkFlushCause eff = VK_FL_OTHER;

    // Synthetic BOTW dense frame: 200 passes, 3,700 draws, 12 mid-frame VK_FL_BAR pass splits
    // + 2 long-pass splits across 20 lists -> MUST compress to 2-3 submits/frame with bar=0 and kick=1!
    uint32_t submits = 0;
    uint32_t bar_splits = 0;
    for (int i = 0; i < 20; i++) {
        uint32_t list_draws = (i == 0) ? 320u : 178u;
        uint32_t list_passes = (i == 0) ? 5u : 10u;
        if (i == 19) list_passes = 15u; // total = 5 + 18*10 + 15 = 200 passes, 320 + 19*178 = 3,702 draws
        vk_flush_policy_note_work(&p, list_draws, list_passes, 2);
        // Simulate mid-frame GP_PASS_CHUNK (VK_FL_BAR) every pass list (12 times)
        if (i < 12) {
            bar_splits++;
            if (vk_flush_policy_decide_bar(&p, true, false, &eff)) {
                vk_flush_policy_on_submitted(&p, eff);
                submits++;
            }
        }
        // Simulate 2 mid-pass GP_LONG_PASS splits (must never split a tiler pass when !keep_bar_submit)
        if (i == 3 || i == 9) {
            assert(vk_flush_policy_decide_bar(&p, true, true, &eff) == false);
        }
        // End of command list
        if (vk_flush_policy_decide(&p, VK_FL_CNT, false, true, &eff)) {
            vk_flush_policy_on_submitted(&p, eff);
            submits++;
        }
    }
    // Present always flushes
    assert(vk_flush_policy_decide(&p, VK_FL_PRESENT, false, true, &eff) == true);
    assert(eff == VK_FL_PRESENT);
    vk_flush_policy_on_submitted(&p, eff);
    submits++;

    assert(bar_splits == 12);
    assert(submits >= 2 && submits <= 3);
    assert(p.causes[VK_FL_BAR] == 0);
    assert(p.causes[VK_FL_KICK] == 1);
    assert(p.causes[VK_FL_PRESENT] == 1);
    assert(p.coalesced_total >= 12);
    assert(p.kick_sent == false); // reset after present

    // Sync/counter/fence list MUST flush immediately even with 1 draw
    vk_flush_policy_note_work(&p, 1, 0, 0);
    assert(vk_flush_policy_decide(&p, VK_FL_CNT, true, true, &eff) == true);
    assert(eff == VK_FL_SYNC);
    vk_flush_policy_on_submitted(&p, eff);

    // Safety cap (>= 4000 draws or >= 200 passes) MUST trigger VK_FL_CNT submit mid-frame
    assert(VK_COALESCE_SAFETY_DRAWS == 4000u);
    assert(VK_COALESCE_SAFETY_PASSES == 200u);
    vk_flush_policy_init_ex(&p, true, false);
    vk_flush_policy_note_work(&p, VK_COALESCE_KICK_DRAWS, VK_COALESCE_KICK_PASSES, 0);
    assert(vk_flush_policy_decide_bar(&p, true, false, &eff) == true && eff == VK_FL_KICK);
    vk_flush_policy_on_submitted(&p, eff);
    vk_flush_policy_note_work(&p, VK_COALESCE_SAFETY_DRAWS - 1u, VK_COALESCE_SAFETY_PASSES - 1u, 0);
    assert(vk_flush_policy_decide_bar(&p, true, false, &eff) == false);
    vk_flush_policy_note_work(&p, 1u, 0u, 0);
    assert(vk_flush_policy_decide_bar(&p, true, false, &eff) == true && eff == VK_FL_CNT);
    vk_flush_policy_on_submitted(&p, eff);
    // Also verify pass-only cap hits at exactly 200 passes
    vk_flush_policy_note_work(&p, 10u, VK_COALESCE_SAFETY_PASSES - 1u, 0);
    assert(vk_flush_policy_decide_bar(&p, true, false, &eff) == false);
    vk_flush_policy_note_work(&p, 0u, 1u, 0);
    assert(vk_flush_policy_decide_bar(&p, true, false, &eff) == true && eff == VK_FL_CNT);
    vk_flush_policy_on_submitted(&p, eff);

    // Opt-out LARECOMP_VK_KEEP_BAR_SUBMIT=1 restores legacy VK_FL_BAR pass & long-pass splits
    vk_flush_policy_init_ex(&p, true, true);
    vk_flush_policy_note_work(&p, 10, 1, 0);
    assert(vk_flush_policy_decide_bar(&p, true, false, &eff) == true && eff == VK_FL_BAR);
    assert(vk_flush_policy_decide_bar(&p, true, true, &eff) == true && eff == VK_FL_BAR);

    // Opt-out LARECOMP_VK_COALESCE_FLUSH=0 submits every non-empty list
    vk_flush_policy_init(&p, false);
    vk_flush_policy_note_work(&p, 1, 0, 0);
    assert(vk_flush_policy_decide(&p, VK_FL_CNT, false, true, &eff) == true);
    assert(eff == VK_FL_CNT);
}

// ---- 3b. Present interval=3 (20 FPS trap) clamp in high-FPS modes ----
static void test_framepace_iv3_clamp(void) {
    assert(framepace_allow_iv3_env(NULL) == false);
    assert(framepace_allow_iv3_env("0") == false);
    assert(framepace_allow_iv3_env("1") == true);

    // Gameplay with target FPS > 30 (40/45, 60, 120, unlimited=0): NEVER drops to interval=3
    assert(framepace_clamp_present_interval_ex(3, 3, 5, 120, false, false) == 2); // 120 fps
    assert(framepace_clamp_present_interval_ex(3, 2, 5, 120, false, false) == 2); // 120 fps secondary caller
    assert(framepace_clamp_present_interval_ex(3, 3, 2, 60, false, false) == 2);  // 60 fps
    assert(framepace_clamp_present_interval_ex(3, 3, 4, 40, false, false) == 1);  // 40/45 fps stays iv=1
    assert(framepace_clamp_present_interval_ex(3, 3, 0, 0, false, false) == 2);   // unlimited
    assert(framepace_clamp_present_interval_ex(1, 1, 5, 120, false, false) == 1); // fast frame stays iv=1

    // Opt-out LARECOMP_ALLOW_IV3=1 allows legacy interval=3
    assert(framepace_clamp_present_interval_ex(3, 3, 5, 120, false, true) == 3);
    assert(framepace_clamp_present_interval_ex(2, 3, 2, 60, false, true) == 3);

    // Cutscene / event / movie preserves locked interval=3
    assert(framepace_clamp_present_interval_ex(2, 3, 5, 120, true, false) == 3);
    assert(framepace_block_iv3(5, 120, true, false) == false);

    // Explicit 20 FPS mode (fps_mode=3) and 30 FPS mode (fps_mode=1 / target=30) keep legacy rules
    assert(framepace_block_iv3(3, 20, false, false) == false);
    assert(framepace_clamp_present_interval_ex(2, 3, 3, 20, false, false) == 3);
    assert(framepace_block_iv3(1, 30, false, false) == false);
    assert(framepace_clamp_present_interval_ex(2, 3, 1, 30, false, false) == 3);
    // Thermal cap dropping target from 120 -> 30 stops blocking iv=3
    assert(framepace_block_iv3(5, 30, false, false) == false);
    // Legacy 3-arg helper remains unchanged for compatibility
    assert(framepace_clamp_present_interval(2, 3, 2) == 3);
}

// ---- 4. Hot micro-cache, ubo_direct memo, and chunked big-UBO dirty diff ----
static void test_cbuf_caches_and_big_diff(void) {
    CbufHotCache hc;
    memset(&hc, 0, sizeof hc);
    uint64_t seq = 0, buf = 0, off = 0;
    uint32_t cidx = 0;
    cbuf_hot_store(&hc, 10, 42, 0x10000, 0x400, 0xABC, 0x800, 3);
    assert(cbuf_hot_lookup(&hc, 10, 0x10000, 0x400, &seq, &buf, &off, &cidx));
    assert(seq == 42 && buf == 0xABC && off == 0x800 && cidx == 3);
    assert(!cbuf_hot_lookup(&hc, 11, 0x10000, 0x400, &seq, &buf, &off, &cidx)); // frame mismatch
    cbuf_hot_invalidate_range(&hc, 0x10200, 0x10300);
    assert(!cbuf_hot_lookup(&hc, 10, 0x10000, 0x400, &seq, &buf, &off, &cidx)); // range invalidated
    cbuf_hot_store(&hc, 10, 43, 0x20000, 0x100, 0xDEF, 0x1000, 1);
    cbuf_hot_invalidate_all(&hc);
    assert(!cbuf_hot_lookup(&hc, 10, 0x20000, 0x100, &seq, &buf, &off, &cidx)); // remap wipe

    UboDirectHotCache dc;
    memset(&dc, 0, sizeof dc);
    bool ok = false;
    ubo_direct_hot_store(&dc, 7, 0x30000, 0x200, true);
    assert(ubo_direct_hot_lookup(&dc, 7, 0x30000, 0x200, &ok) && ok);
    assert(!ubo_direct_hot_lookup(&dc, 8, 0x30000, 0x200, &ok)); // ubo_gen bumped
    ubo_direct_hot_invalidate_all(&dc);
    assert(!ubo_direct_hot_lookup(&dc, 7, 0x30000, 0x200, &ok)); // heap remap wipe

    // Chunked big-UBO diff (64 KiB buffer, 1 KiB chunks)
    const uint64_t sz = 65536u;
    uint8_t *data = calloc(1, sz);
    assert(data);
    for (uint64_t i = 0; i < sz; i++) data[i] = (uint8_t)(i * 13u + 7u);

    CbufBigCache bc;
    memset(&bc, 0, sizeof bc);
    uint64_t hashes[CBUF_BIG_MAX_CHUNKS];
    uint32_t nchunks = 0;
    CbufBigEntry *slot = NULL;
    CbufBigDiff d = cbuf_big_diff(&bc, 0x500000, sz, data, hashes, &nchunks, &slot);
    assert(!d.found && nchunks == 64 && d.dirty_bytes == sz);
    cbuf_big_store(&bc, slot, 1, 0x500000, sz, 0x1234, 0x400, 2, hashes, nchunks);

    // Unchanged -> 0 dirty bytes!
    d = cbuf_big_diff(&bc, 0x500000, sz, data, hashes, &nchunks, &slot);
    assert(d.found && !d.overflow && d.dirty_bytes == 0 && d.ndirty == 0 && d.nclean == 1);
    assert(d.clean[0].off == 0 && d.clean[0].len == sz);

    // Modify two non-adjacent chunks (chunk 2..3 and chunk 40) -> 3 KiB dirty, 61 KiB clean
    data[2 * 1024 + 17] ^= 0xFF;
    data[3 * 1024 + 99] ^= 0x55;
    data[40 * 1024 + 512] ^= 0xAA;
    d = cbuf_big_diff(&bc, 0x500000, sz, data, hashes, &nchunks, &slot);
    assert(d.found && !d.overflow);
    assert(d.dirty_bytes == 3 * 1024u);
    assert(d.ndirty == 2 && d.dirty[0].off == 2048u && d.dirty[0].len == 2048u);
    assert(d.dirty[1].off == 40960u && d.dirty[1].len == 1024u);
    assert(d.nclean == 3);
    assert(d.clean[0].off == 0 && d.clean[0].len == 2048u);
    assert(d.clean[1].off == 4096u && d.clean[1].len == 36864u);
    assert(d.clean[2].off == 41984u && d.clean[2].len == sz - 41984u);

    // Range invalidation drops overlapping slot
    cbuf_big_invalidate_range(&bc, 0x508000, 0x508100);
    assert(cbuf_big_find(&bc, 0x500000, sz) == NULL);
    free(data);
}

// ---- 5. VfxGpuWriteGuard O(1) bounding envelope ----
static void test_vfx_guard(void) {
    VfxGpuWriteGuard g;
    vfx_guard_reset(&g);
    assert(vfx_guard_can_snapshot(&g, 0x1000, 0x2000, 0));
    vfx_guard_mark_write(&g, 0x1000, 0x2000, 5);
    vfx_guard_mark_write(&g, 0x8000, 0x9000, 7);
    assert(g.active == 2 && g.min_lo == 0x1000 && g.max_hi == 0x9000);
    assert(vfx_guard_can_snapshot(&g, 0x0, 0x1000, 4));     // below min_lo -> O(1) true
    assert(vfx_guard_can_snapshot(&g, 0x9000, 0xA000, 4));  // above max_hi -> O(1) true
    assert(!vfx_guard_can_snapshot(&g, 0x1500, 0x1600, 4)); // overlaps seq 5
    assert(vfx_guard_can_snapshot(&g, 0x1500, 0x1600, 5));  // seq 5 completed
    vfx_guard_retire(&g, 5);
    assert(g.active == 1 && g.min_lo == 0x8000 && g.max_hi == 0x9000);
    vfx_guard_retire(&g, 7);
    assert(g.active == 0 && g.min_lo == 0 && g.max_hi == 0);
}

// ---- 6. tegra.c 8-row GOB band round-trip (>= 512 KiB & < 512 KiB) ----
static void test_tegra_gob_bands(void) {
    // Large surface >= 512 KiB: 512 x 256 x 4 = 524,288 bytes (exact threshold) + odd width tail test
    const uint32_t wb = 516, hb = 256, d = 1, bpb = 4; // row_bytes = 2064 (not multiple of 64!)
    const size_t nbytes = (size_t)wb * hb * d * bpb;
    uint8_t *orig = malloc(nbytes);
    uint8_t *swiz = calloc(1, nbytes * 2);
    uint8_t *out = calloc(1, nbytes);
    assert(orig && swiz && out);
    for (size_t i = 0; i < nbytes; i++) orig[i] = (uint8_t)((i * 37u + (i >> 8) * 17u) & 0xFFu);

    tegra_swizzle(orig, swiz, wb, hb, d, bpb, 2, 0);
    tegra_deswizzle(swiz, out, wb, hb, d, bpb, 2, 0);
    assert(memcmp(orig, out, nbytes) == 0);

    // Small surface < 512 KiB
    const uint32_t swb = 64, shb = 32;
    const size_t snbytes = (size_t)swb * shb * 4;
    memset(swiz, 0, snbytes * 2);
    memset(out, 0, snbytes);
    tegra_swizzle(orig, swiz, swb, shb, 1, 4, 1, 0);
    tegra_deswizzle(swiz, out, swb, shb, 1, 4, 1, 0);
    assert(memcmp(orig, out, snbytes) == 0);

    free(out);
    free(swiz);
    free(orig);
}

// ---- 7. Zero-drag cntvct 1-in-16 draw-sampled CPU breakdown math ----
static void test_cpu_split(void) {
    assert(vk_cpu_split_env_enabled(NULL) == true);
    assert(vk_cpu_split_env_enabled("") == true);
    assert(vk_cpu_split_env_enabled("1") == true);
    assert(vk_cpu_split_env_enabled("0") == false);

    // Hardware counter frequency & tick conversion (including non-GHz ARM cntfrq_el0 = 19.2 MHz / 24 MHz)
    uint64_t freq = vk_cpu_split_freq();
    assert(freq > 0);
    assert(vk_cpu_split_ticks_to_ns(19200000ull, 19200000ull) == 1000000000ull);
    assert(vk_cpu_split_ticks_to_ns(24000ull, 24000000ull) == 1000000ull);
    assert(vk_cpu_split_ticks_to_ns(5000000ull, 1000000000ull) == 5000000ull);
    assert(vk_cpu_split_ticks_to_ns(0, 19200000ull) == 0);
    assert(vk_cpu_split_ticks_to_ns(100, 0) == 0);

    // Live tick monotonicity smoke check
    uint64_t t0 = vk_cpu_split_ticks();
    uint64_t t1 = vk_cpu_split_ticks();
    assert(t1 >= t0);

    VkCpuSplit cs;
    vk_cpu_split_init(&cs, true);
    cs.freq = 19200000ull; // 19.2 MHz (typical Qualcomm Adreno/Snapdragon cntfrq_el0)
    assert(cs.sampled_draws == 0);
    assert(vk_cpu_split_ms(123456ull, cs.freq, 0) == 0.0); // no divide-by-zero

    // Simulate 4 frames x 160 draws = 640 draws: exactly 40 draws (1-in-16) should be sampled.
    // Suppose each draw takes 96 ticks (= 5.0 us @ 19.2 MHz), so 160 draws/frame = 0.80 ms/frame.
    uint64_t sampled = 0;
    for (uint64_t d = 0; d < 640; d++) {
        if (vk_cpu_split_should_sample_draw(&cs)) {
            sampled++;
            cs.draw_ticks += 96ull * 16u;
            cs.pre_ticks  += 24ull * 16u;
            cs.pipe_ticks += 16ull * 16u;
            cs.dyn_ticks  += 12ull * 16u;
            cs.sets_ticks += 20ull * 16u;
            cs.img_ticks  += 10ull * 16u;
            cs.vtx_ticks  += 8ull * 16u;
            cs.call_ticks += 6ull * 16u;
        }
    }
    assert(sampled == 40 && cs.sampled_draws == 40);
    double draw_ms = vk_cpu_split_ms(cs.draw_ticks, cs.freq, 4);
    double sum_ms = vk_cpu_split_ms(cs.pre_ticks + cs.pipe_ticks + cs.dyn_ticks + cs.sets_ticks +
                                    cs.img_ticks + cs.vtx_ticks + cs.call_ticks, cs.freq, 4);
    assert(draw_ms > 0.799 && draw_ms < 0.801);
    assert(sum_ms > 0.799 && sum_ms < 0.801);

    // Frame-level (1x) exec bucket: 192000 ticks/frame @ 19.2 MHz = 10.0 ms/frame
    cs.exec_ticks = 192000ull * 4;
    double exec_ms = vk_cpu_split_ms(cs.exec_ticks, cs.freq, 4);
    assert(exec_ms > 9.999 && exec_ms < 10.001);

    // Reset keeps enabled flag, freq, and rolling draw_idx; zeroes accumulators
    uint64_t prev_idx = cs.draw_idx;
    vk_cpu_split_reset(&cs);
    assert(cs.enabled == true && cs.freq == 19200000ull && cs.draw_idx == prev_idx);
    assert(cs.sampled_draws == 0 && cs.exec_ticks == 0 && cs.draw_ticks == 0 && cs.pre_ticks == 0);

    // Opt-out LARECOMP_VK_CPU_SPLIT=0 never samples any draw
    vk_cpu_split_init(&cs, vk_cpu_split_env_enabled("0"));
    for (uint64_t d = 0; d < 64; d++) {
        assert(!vk_cpu_split_should_sample_draw(&cs));
    }
}

// ---- 8. Pass 2 draw-path opts (env guard, scissor memo invalidation, k=0 drv hot memo) ----
static void test_draw_opt(void) {
    assert(draw_opt_env_enabled(NULL) == true);
    assert(draw_opt_env_enabled("") == true);
    assert(draw_opt_env_enabled("1") == true);
    assert(draw_opt_env_enabled("0") == false);

    DrawScissorCache sc;
    memset(&sc, 0, sizeof sc);
    int32_t ox = 0, oy = 0;
    uint32_t ow = 0, oh = 0;
    assert(!draw_scissor_cache_lookup(&sc, 0, 0, 1280, 720, 1280, 720, 1.0f, 1.0f, 0.0f, 0.0f, 1, &ox, &oy, &ow, &oh));
    draw_scissor_cache_store(&sc, 0, 0, 1280, 720, 1280, 720, 1.0f, 1.0f, 0.0f, 0.0f, 1, 0, 0, 1280, 720);
    assert(draw_scissor_cache_lookup(&sc, 0, 0, 1280, 720, 1280, 720, 1.0f, 1.0f, 0.0f, 0.0f, 1, &ox, &oy, &ow, &oh));
    assert(ox == 0 && oy == 0 && ow == 1280 && oh == 720);
    // Any key mutation misses
    assert(!draw_scissor_cache_lookup(&sc, 1, 0, 1280, 720, 1280, 720, 1.0f, 1.0f, 0.0f, 0.0f, 1, &ox, &oy, &ow, &oh));
    assert(!draw_scissor_cache_lookup(&sc, 0, 0, 1280, 720, 1920, 1080, 1.0f, 1.0f, 0.0f, 0.0f, 1, &ox, &oy, &ow, &oh));
    assert(!draw_scissor_cache_lookup(&sc, 0, 0, 1280, 720, 1280, 720, 1.5f, 1.0f, 0.0f, 0.0f, 1, &ox, &oy, &ow, &oh));
    assert(!draw_scissor_cache_lookup(&sc, 0, 0, 1280, 720, 1280, 720, 1.0f, 1.0f, 0.0f, 0.0f, 2, &ox, &oy, &ow, &oh));
    draw_scissor_cache_invalidate(&sc);
    assert(!draw_scissor_cache_lookup(&sc, 0, 0, 1280, 720, 1280, 720, 1.0f, 1.0f, 0.0f, 0.0f, 1, &ox, &oy, &ow, &oh));

    CbufDrvHotMemo hm;
    cbuf_drv_hot_reset(&hm);
    uint64_t seq = 0, buf = 0, off = 0;
    assert(!cbuf_drv_hot_lookup(&hm, 0, 10, 1, 0x800, &seq, &buf, &off));
    cbuf_drv_hot_store(&hm, 0, 10, 1, 0x800, 42, 0xDEAD, 0x200);
    assert(cbuf_drv_hot_lookup(&hm, 0, 10, 1, 0x800, &seq, &buf, &off));
    assert(seq == 42 && buf == 0xDEAD && off == 0x200);
    // Mutation of frame, sbuf_gen, size, or stage misses cleanly
    assert(!cbuf_drv_hot_lookup(&hm, 0, 11, 1, 0x800, &seq, &buf, &off));
    assert(!cbuf_drv_hot_lookup(&hm, 0, 10, 2, 0x800, &seq, &buf, &off));
    assert(!cbuf_drv_hot_lookup(&hm, 0, 10, 1, 0x400, &seq, &buf, &off));
    assert(!cbuf_drv_hot_lookup(&hm, 1, 10, 1, 0x800, &seq, &buf, &off));
    cbuf_drv_hot_reset(&hm);
    assert(!cbuf_drv_hot_lookup(&hm, 0, 10, 1, 0x800, &seq, &buf, &off));
}

// ---- 9. Pass 3 pre/sets/cbuf fast-skip memos (RT/tex/UBO/snapshot/ss_forget invalidation) ----
static void test_sets_opt(void) {
    assert(sets_opt_env_enabled(NULL) == true);
    assert(sets_opt_env_enabled("") == true);
    assert(sets_opt_env_enabled("1") == true);
    assert(sets_opt_env_enabled("0") == false);

    // PreFbMemo tests
    PreFbMemo pm;
    memset(&pm, 0, sizeof pm);
    uint32_t dw = 0;
    bool cdw = false;
    const void *prog_a = (const void *)(uintptr_t)0x1000;
    const void *prog_b = (const void *)(uintptr_t)0x2000;

    assert(!pre_fb_memo_lookup(&pm, prog_a, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, true, false, 0, &dw, &cdw));
    pre_fb_memo_store(&pm, prog_a, false, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, true, false, 0, 0x103u, true);
    // Exact hit + non-bindless ignores ubuf_gen change
    assert(pre_fb_memo_lookup(&pm, prog_a, 1, 1, 1, 1, 99, 88, 1, 1, 0, 0, true, false, 0, &dw, &cdw));
    assert(dw == 0x103u && cdw == true);
    // Mutations miss cleanly: prog, RT, dsw, tex, snap, view, pass_written, rt_dirty, naliases
    assert(!pre_fb_memo_lookup(&pm, prog_b, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, true, false, 0, &dw, &cdw));
    assert(!pre_fb_memo_lookup(&pm, prog_a, 2, 1, 1, 1, 1, 1, 1, 1, 0, 0, true, false, 0, &dw, &cdw)); // RT change
    assert(!pre_fb_memo_lookup(&pm, prog_a, 1, 2, 1, 1, 1, 1, 1, 1, 0, 0, true, false, 0, &dw, &cdw)); // dsw change
    assert(!pre_fb_memo_lookup(&pm, prog_a, 1, 1, 2, 1, 1, 1, 1, 1, 0, 0, true, false, 0, &dw, &cdw)); // VS tex change
    assert(!pre_fb_memo_lookup(&pm, prog_a, 1, 1, 1, 2, 1, 1, 1, 1, 0, 0, true, false, 0, &dw, &cdw)); // FS tex change
    assert(!pre_fb_memo_lookup(&pm, prog_a, 1, 1, 1, 1, 1, 1, 2, 1, 0, 0, true, false, 0, &dw, &cdw)); // snapshot change
    assert(!pre_fb_memo_lookup(&pm, prog_a, 1, 1, 1, 1, 1, 1, 1, 2, 0, 0, true, false, 0, &dw, &cdw)); // view change
    assert(!pre_fb_memo_lookup(&pm, prog_a, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, true, false, 0, &dw, &cdw)); // pass_written change
    assert(!pre_fb_memo_lookup(&pm, prog_a, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, true, true, 0, &dw, &cdw));  // rt_dirty
    assert(!pre_fb_memo_lookup(&pm, prog_a, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, true, false, 1, &dw, &cdw)); // naliases
    // Bindless DOES miss on ubuf_gen change
    pre_fb_memo_store(&pm, prog_a, true, 1, 1, 1, 1, 5, 6, 1, 1, 0, 0, true, false, 0, 0x1u, false);
    assert(pre_fb_memo_lookup(&pm, prog_a, 1, 1, 1, 1, 5, 6, 1, 1, 0, 0, true, false, 0, &dw, &cdw));
    assert(!pre_fb_memo_lookup(&pm, prog_a, 1, 1, 1, 1, 7, 6, 1, 1, 0, 0, true, false, 0, &dw, &cdw));
    assert(!pre_fb_memo_lookup(&pm, prog_a, 1, 1, 1, 1, 5, 8, 1, 1, 0, 0, true, false, 0, &dw, &cdw));
    pre_fb_memo_invalidate(&pm); // ss_forget()
    assert(!pre_fb_memo_lookup(&pm, prog_a, 1, 1, 1, 1, 5, 6, 1, 1, 0, 0, true, false, 0, &dw, &cdw));

    // StageFastMemo tests (set & push)
    StageFastMemo sm;
    memset(&sm, 0, sizeof sm);
    uint32_t dyn_in[3] = {256, 512, 1024};
    uint32_t dyn_out[3] = {0, 0, 0};
    uint64_t ds_out = 0;
    uint32_t ndyn_out = 0;
    float rs0[4] = {1.0f, 1.0f, 0.0f, 0.0f};
    float rs1[4] = {1.5f, 1.0f, 0.0f, 0.0f};

    stage_fast_set_store(&sm, 1, prog_a, 1, 10, 1, 2, 3, 4, 5, 6, 7, rs0, 0.0f, 0xCAFEull, dyn_in, 3);
    assert(stage_fast_set_lookup(&sm, 1, prog_a, 1, 10, 1, 2, 3, 4, 5, 6, 7, rs0, 0.0f, &ds_out, dyn_out, &ndyn_out));
    assert(ds_out == 0xCAFEull && ndyn_out == 3 && dyn_out[0] == 256 && dyn_out[2] == 1024);
    // Any mutation misses cleanly
    assert(!stage_fast_set_lookup(&sm, 0, prog_a, 1, 10, 1, 2, 3, 4, 5, 6, 7, rs0, 0.0f, &ds_out, dyn_out, &ndyn_out)); // wrong stage
    assert(!stage_fast_set_lookup(&sm, 1, prog_b, 1, 10, 1, 2, 3, 4, 5, 6, 7, rs0, 0.0f, &ds_out, dyn_out, &ndyn_out)); // prog
    assert(!stage_fast_set_lookup(&sm, 1, prog_a, 1, 11, 1, 2, 3, 4, 5, 6, 7, rs0, 0.0f, &ds_out, dyn_out, &ndyn_out)); // seq
    assert(!stage_fast_set_lookup(&sm, 1, prog_a, 1, 10, 9, 2, 3, 4, 5, 6, 7, rs0, 0.0f, &ds_out, dyn_out, &ndyn_out)); // tex_gen
    assert(!stage_fast_set_lookup(&sm, 1, prog_a, 1, 10, 1, 9, 3, 4, 5, 6, 7, rs0, 0.0f, &ds_out, dyn_out, &ndyn_out)); // ubuf_gen
    assert(!stage_fast_set_lookup(&sm, 1, prog_a, 1, 10, 1, 2, 9, 4, 5, 6, 7, rs0, 0.0f, &ds_out, dyn_out, &ndyn_out)); // sbuf_gen
    assert(!stage_fast_set_lookup(&sm, 1, prog_a, 1, 10, 1, 2, 3, 9, 5, 6, 7, rs0, 0.0f, &ds_out, dyn_out, &ndyn_out)); // pool_gen
    assert(!stage_fast_set_lookup(&sm, 1, prog_a, 1, 10, 1, 2, 3, 4, 9, 6, 7, rs0, 0.0f, &ds_out, dyn_out, &ndyn_out)); // snap_gen
    assert(!stage_fast_set_lookup(&sm, 1, prog_a, 1, 10, 1, 2, 3, 4, 5, 9, 7, rs0, 0.0f, &ds_out, dyn_out, &ndyn_out)); // view_gen
    assert(!stage_fast_set_lookup(&sm, 1, prog_a, 1, 10, 1, 2, 3, 4, 5, 6, 9, rs0, 0.0f, &ds_out, dyn_out, &ndyn_out)); // ubo_marks_gen
    assert(!stage_fast_set_lookup(&sm, 1, prog_a, 1, 10, 1, 2, 3, 4, 5, 6, 7, rs1, 0.0f, &ds_out, dyn_out, &ndyn_out)); // rscale
    assert(!stage_fast_set_lookup(&sm, 1, prog_a, 1, 10, 1, 2, 3, 4, 5, 6, 7, NULL, 0.0f, &ds_out, dyn_out, &ndyn_out)); // rscale null
    assert(!stage_fast_set_lookup(&sm, 1, prog_a, 1, 10, 1, 2, 3, 4, 5, 6, 7, rs0, 1.0f, &ds_out, dyn_out, &ndyn_out)); // mirror_w

    stage_fast_push_store(&sm, 0, prog_a, 0, 10, 1, 2, 3, 4, 5, 6, 7, NULL, 0.0f);
    assert(stage_fast_push_lookup(&sm, 0, prog_a, 0, 10, 1, 2, 3, 4, 5, 6, 7, NULL, 0.0f));
    assert(!stage_fast_push_lookup(&sm, 0, prog_a, 0, 10, 2, 2, 3, 4, 5, 6, 7, NULL, 0.0f));
    stage_fast_memo_invalidate_all(&sm); // ss_forget()
    assert(!stage_fast_set_lookup(&sm, 1, prog_a, 1, 10, 1, 2, 3, 4, 5, 6, 7, rs0, 0.0f, &ds_out, dyn_out, &ndyn_out));
    assert(!stage_fast_push_lookup(&sm, 0, prog_a, 0, 10, 1, 2, 3, 4, 5, 6, 7, NULL, 0.0f));
}

// ---- 11. Async fence work_seq tracking across coalesced submits (nn::vfx 2-slot buffer safety) ----
static void test_fence_work_seq(void) {
    assert(vk_fence_work_env_enabled(NULL) == true);
    assert(vk_fence_work_env_enabled("1") == true);
    assert(vk_fence_work_env_enabled("0") == false);

    // Repro: with fix_on=false, REQ_FENCE flushing a coalesced tail leaves work_seq at the early kick (seq 101),
    // letting nvnSyncWait() return while the GPU is still executing seq 102 (passes 6..50, nn::vfx slot N%2).
    VkFenceWorkState old_s = {.submit_seq = 100, .work_seq = 99, .fix_on = false};
    old_s.game_pending = true;
    vk_fence_work_on_submitted(&old_s, 101);     // early kick (passes 1..5)
    vk_fence_work_on_exec_end(&old_s, true);     // passes 6..50 coalesced
    vk_fence_work_on_submitted(&old_s, 102);     // REQ_FENCE renderer_submit_if_pending()
    assert(vk_fence_work_query_seq(&old_s, false) == 101); // reproduces the bug!

    // With fix_on=true across 10 consecutive GPU-bound frames with 2-slot buffer reuse:
    // fence[N] MUST cover the coalesced VK_FL_SYNC submit (passes 6..50) and strictly exclude present.
    VkFenceWorkState s = {.submit_seq = 100, .work_seq = 99, .fix_on = true};
    uint64_t fence_seq[10] = {0}, vfx_submit[10] = {0}, present_submit[10] = {0};
    for (int f = 0; f < 10; f++) {
        s.game_pending = true;
        vk_fence_work_on_submitted(&s, ++s.submit_seq);    // early kick (passes 1..5)
        vk_fence_work_on_exec_end(&s, true);               // passes 6..50 coalesced (nn::vfx slot f%2)
        // Even before REQ_FENCE submits, querying directly returns submit_seq + 1, never stale kick.
        assert(vk_fence_work_query_seq(&s, true) == s.submit_seq + 1);
        uint64_t tail_seq = ++s.submit_seq;
        vk_fence_work_on_submitted(&s, tail_seq);          // REQ_FENCE flushes coalesced tail
        vfx_submit[f] = tail_seq;
        fence_seq[f] = vk_fence_work_query_seq(&s, false);
        assert(fence_seq[f] == vfx_submit[f]);
        uint64_t pres_seq = ++s.submit_seq;
        vk_fence_work_on_submitted(&s, pres_seq);          // REQ_PRESENT (no game_dirty)
        present_submit[f] = pres_seq;
        assert(s.work_seq == vfx_submit[f]);               // compositor present never stalls fences
        assert(vk_fence_work_query_seq(&s, false) == vfx_submit[f]);
        if (f >= 2) {
            assert(fence_seq[f - 2] >= vfx_submit[f - 2]); // 2-slot buffer idle before CPU writes f
            assert(fence_seq[f - 2] < present_submit[f - 2]);
        }
    }

    // Small frame with no early kick: coalesced tail flushed by REQ_FENCE must advance past previous frame.
    uint64_t prev_work = s.work_seq;
    s.game_pending = true;
    vk_fence_work_on_exec_end(&s, true);
    uint64_t small_tail = ++s.submit_seq;
    vk_fence_work_on_submitted(&s, small_tail);
    assert(s.work_seq == small_tail && s.work_seq > prev_work);
    assert(vk_fence_work_query_seq(&s, false) == small_tail);

    // Coalesced EXEC followed directly by PRESENT (no REQ_FENCE in between): present carries game work.
    s.game_pending = true;
    vk_fence_work_on_exec_end(&s, true);
    uint64_t fused_pres = ++s.submit_seq;
    vk_fence_work_on_submitted(&s, fused_pres);
    assert(!s.game_dirty && s.work_seq == fused_pres);

    // CMD_FENCE_SYNC inside exec_list (game_pending == true): returns submit_seq + 1 and commits on submit.
    s.game_pending = true;
    assert(vk_fence_work_query_seq(&s, true) == s.submit_seq + 1);
    uint64_t sync_list = ++s.submit_seq;
    vk_fence_work_on_submitted(&s, sync_list);
    vk_fence_work_on_exec_end(&s, false);
    assert(!s.game_dirty && s.work_seq == sync_list);
}

int main(void) {
    test_thread_names();
    test_audio_recovery();
    test_flush_policy();
    test_framepace_iv3_clamp();
    test_cbuf_caches_and_big_diff();
    test_vfx_guard();
    test_tegra_gob_bands();
    test_cpu_split();
    test_draw_opt();
    test_sets_opt();
    test_fence_work_seq();
    puts("PASS: test_stage1_cpu (thread_name, audio_recovery, flush_policy, framepace_iv3, cbuf_hot/big_diff, vfx_guard, tegra_bands, cpu_split, draw_opt, sets_opt, fence_work_seq)");
    return 0;
}
