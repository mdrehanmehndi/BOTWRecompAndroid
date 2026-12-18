#include <sys/stat.h>
#include <stdatomic.h>
#include <time.h>
// Running the game's own ARM64 code on the phone's CPU (LARECOMP_NATIVE=1, a prototype: docs/EXECUCAO-NATIVA.md).
//
// The modules are loaded and relocated at their guest addresses as always (loader.c); guest addresses are host
// addresses, so the game's code can run there as it is. Only what can't run outside the Switch is rewritten, in place:
//   svc #n              -> a stub (in a patch area after the module) that calls native_svc_gate: the registers go into
//                          the thread's Cpu, rt_svc runs on the host stack, the registers come back
//   mrs/msr tpidr_el0   -> the guest's TPIDR_EL0 in its Cpu (bionic's TLS stays in the real register)
//   mrs tpidrro_el0     -> the guest's TPIDRRO_EL0 (its ThreadLocalRegion) from its Cpu
//   mrs cntpct_el0      -> mrs cntvct_el0 (the virtual counter: readable by apps; 19.2 MHz on Snapdragon, as the Switch)
// x18 is left alone: the game uses it as an ordinary register (~38,000 places), and Linux keeps it across context
// switches; the gates give the host its own x18 back while C runs (bionic's shadow call stack lives there).
// Host functions (HLE: NVN, rtld's callbacks, imports) keep their fake addresses at HLE_BASE, now real code: each
// 16-byte slot jumps to native_hle_gate with its index. A stub finds the thread's Cpu from TPIDR_EL0 through
// g_native_tab (native_gate.S). Everything the runtime does with a Cpu (kernel.c, services, NVN) is unchanged.
#if defined(__aarch64__) && defined(__ANDROID__)
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include <pthread.h>

#include "hle.h"
#include "kernel.h"
#include "codemods.h"
#include "rt.h"
#include "settings.h"

typedef struct { uint64_t tp; Cpu *cpu; } NativeTabEnt;
// Open addressing from the hashed slot (native_gate.S: the same hash; up to 64 probes, past the end: no wrap). tp 0:
// never used, 1: a thread that ended (probing goes on past it). One slot per thread collided within a minute.
#define TAB_N 4096
#define TAB_PROBES 64
__attribute__((visibility("hidden"), aligned(64))) NativeTabEnt g_native_tab[TAB_N + TAB_PROBES];
static pthread_mutex_t tab_lock = PTHREAD_MUTEX_INITIALIZER;

void native_enter(Cpu *c, uint64_t addr);  // native_gate.S
extern char native_svc_gate[], native_hle_gate[];

// Chosen per boot (main.c boot): the setting (Native game code), or LARECOMP_NATIVE=0/1 over it
static bool g_on;
bool native_wanted(void) {
    const char *e = getenv("LARECOMP_NATIVE");
    return e ? atoi(e) != 0 : g_settings.native_code;
}
void native_begin_boot(void) { g_on = native_wanted(); }
bool native_on(void) { return g_on; }

static uint64_t tp_now(void) { uint64_t v; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v)); return v; }
static unsigned tab_idx(uint64_t tp) { return (unsigned)(((tp ^ (tp >> 12)) >> 12) & 4095); }

// The calling host thread runs guest code with this Cpu (its slot: the thread's TPIDR_EL0)
static NativeTabEnt *tab_find(uint64_t tp) {
    NativeTabEnt *e = &g_native_tab[tab_idx(tp)];
    for (int k = 0; k < TAB_PROBES && e[k].tp; k++)
        if (e[k].tp == tp) return &e[k];
    return NULL;
}
static void native_bind(Cpu *c) {
    uint64_t tp = tp_now();
    NativeTabEnt *e = tab_find(tp);
    if (e && e->cpu == c) return;
    pthread_mutex_lock(&tab_lock);
    if (!e) {
        NativeTabEnt *s = &g_native_tab[tab_idx(tp)];
        for (int k = 0; k < TAB_PROBES && !e; k++)
            if (s[k].tp <= 1) e = &s[k];  // (never used, or a thread that ended)
        if (!e) FATAL("[native] no free slot for a thread (%d probes)\n", TAB_PROBES);
    }
    e->cpu = c;
    __atomic_store_n(&e->tp, tp, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&tab_lock);
}
void native_thread_end(void) {
    if (!native_on()) return;
    pthread_mutex_lock(&tab_lock);
    NativeTabEnt *e = tab_find(tp_now());
    if (e) __atomic_store_n(&e->tp, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&tab_lock);
}

void guest_call(Cpu *c, uint64_t addr);
void native_call(Cpu *c, uint64_t addr) {
    native_bind(c);
    uint64_t lr = c->x[30];
    native_enter(c, addr);
    c->x[30] = lr;
}

// ---- the gates' C side (on the host stack; c holds the guest's registers)
void native_svc_c(Cpu *c, uint32_t imm) { rt_svc(c, imm, c->x[30]); }

// (hidden: called for every call into the runtime, and a call through the PLT cost ~1% of the game's threads)
__attribute__((visibility("hidden"))) HostFn hle_slot_fn(uint64_t pc);  // dispatch.c
__attribute__((visibility("hidden"))) void kernel_hle_enter(Cpu *c), kernel_hle_leave(Cpu *c);  // kernel.c (a core's turn owed by a wait in the call)
void native_hle_c(Cpu *c, uint32_t i) {
    if (__builtin_expect(g_rt_unwind, 0)) rt_unwind_point();
    HostFn f = hle_slot_fn(HLE_BASE + 16ull * i);
    kernel_hle_enter(c);
    f(c);
    kernel_hle_leave(c);
}

// ---- the rewriter
static uint32_t enc_b(uint64_t from, uint64_t to) {
    int64_t d = (int64_t)(to - from);
    if (d & 3 || d < -(1ll << 27) || d >= (1ll << 27)) FATAL("[native] branch %llx -> %llx out of range\n", from, to);
    return 0x14000000u | ((uint32_t)(d >> 2) & 0x3FFFFFFu);
}
static uint32_t enc_ldr_lit(int rt, uint64_t from, uint64_t to) { return 0x58000000u | (((uint32_t)((to - from) >> 2) & 0x7FFFF) << 5) | rt; }
static uint32_t enc_stp_pre(int t1, int t2, int n, int off) { return 0xA9800000u | (((uint32_t)(off / 8) & 0x7F) << 15) | (t2 << 10) | (n << 5) | t1; }
static uint32_t enc_ldp_post(int t1, int t2, int n, int off) { return 0xA8C00000u | (((uint32_t)(off / 8) & 0x7F) << 15) | (t2 << 10) | (n << 5) | t1; }
static uint32_t enc_stp(int t1, int t2, int n, int off) { return 0xA9000000u | (((uint32_t)(off / 8) & 0x7F) << 15) | (t2 << 10) | (n << 5) | t1; }
static uint32_t enc_ldp(int t1, int t2, int n, int off) { return 0xA9400000u | (((uint32_t)(off / 8) & 0x7F) << 15) | (t2 << 10) | (n << 5) | t1; }
static uint32_t enc_str(int t, int n, int off) { return 0xF9000000u | ((uint32_t)(off / 8) << 10) | (n << 5) | t; }
static uint32_t enc_ldr(int t, int n, int off) { return 0xF9400000u | ((uint32_t)(off / 8) << 10) | (n << 5) | t; }
#define SP 31
#define MRS_TPIDR 0xD53BD040u
#define MRS_TPIDRRO 0xD53BD060u
#define MSR_TPIDR 0xD51BD040u
#define MRS_CNTPCT 0xD53BE020u
#define MRS_CNTVCT 0xD53BE040u

// One stub per site, 80 bytes (16-aligned: the literal at +40 / +72). The svc's frame: [sp] x16, x17, [sp + 16] x30,
// [sp + 24] the svc number, [sp + 32] a third register for native_svc_gate.
static uint64_t stub_svc(uint32_t *s, uint64_t at, uint64_t site, uint32_t imm) {
    s[0] = 0xD100C3FFu;                    // sub sp, sp, #48
    s[1] = enc_stp(16, 17, SP, 0);         // stp x16, x17, [sp]
    s[2] = enc_str(30, SP, 16);            // str x30, [sp, #16]
    s[3] = 0xD2800011u | (imm << 5);       // movz x17, #imm
    s[4] = enc_ldr_lit(16, at + 16, at + 40);
    s[5] = 0xD63F0200u;                    // blr x16
    s[6] = enc_ldp(16, 17, SP, 0);         // ldp x16, x17, [sp]
    s[7] = enc_ldr(30, SP, 16);            // ldr x30, [sp, #16]
    s[8] = 0x9100C3FFu;                    // add sp, sp, #48
    s[9] = enc_b(at + 36, site + 4);
    memcpy(&s[10], &(uint64_t){(uint64_t)(uintptr_t)native_svc_gate}, 8);
    return 80;
}
// mrs xN, tpidr_el0 / tpidrro_el0 (load) or msr tpidr_el0, xN (store): xN <-> [Cpu + off], the Cpu from g_native_tab
static uint64_t stub_tls(uint32_t *s, uint64_t at, uint64_t site, int n, int off, bool store) {
    int t[3], k = 0;  // (three temporaries, none of them xN)
    for (int r = 14; r <= 17 && k < 3; r++)
        if (r != n) t[k++] = r;
    int a = t[0], b = t[1], c = t[2];
    s[0] = enc_stp_pre(a, b, SP, -32);
    s[1] = enc_str(c, SP, 16);
    s[2] = MRS_TPIDR | a;                                        // mrs xa, tpidr_el0 (the host's: the key)
    s[3] = 0xCA400000u | (a << 16) | (12 << 10) | (a << 5) | b;  // eor xb, xa, xa, lsr #12
    s[4] = 0xD3400000u | (12 << 16) | (23 << 10) | (b << 5) | b;  // ubfx xb, xb, #12, #12
    s[5] = enc_ldr_lit(c, at + 20, at + 72);                    // ldr xc, =g_native_tab
    s[6] = 0x8B000000u | (b << 16) | (4 << 10) | (c << 5) | b;   // add xb, xc, xb, lsl #4
    s[7] = enc_ldr(c, b, 0);                                    // 1: ldr xc, [xb] (the slot's thread)
    s[8] = 0xCA000000u | (a << 16) | (c << 5) | c;              // eor xc, xc, xa
    s[9] = 0xB4000000u | (3 << 5) | c;                          // cbz xc, 2f (+12)
    s[10] = 0x91004000u | (b << 5) | b;                         // add xb, xb, #16
    s[11] = 0x17FFFFFCu;                                        // b 1b (-16)
    s[12] = enc_ldr(a, b, 8);                                   // 2: ldr xa, [xb, #8] (the Cpu)
    s[13] = store ? enc_str(n, a, off) : enc_ldr(n, a, off);
    s[14] = enc_ldr(c, SP, 16);
    s[15] = enc_ldp_post(a, b, SP, 32);
    s[16] = enc_b(at + 64, site + 4);
    s[17] = 0xD503201Fu;                                        // nop (the literal 8-aligned)
    memcpy(&s[18], &(uint64_t){(uint64_t)(uintptr_t)g_native_tab}, 8);
    return 80;
}

// ---- the Switch's tick rate. The game counts the system counter at 19.2 MHz (the sdk reads it inline, svc
// GetSystemTick answers it: rt_ticks). Snapdragon's counter runs at that rate, MediaTek's at 13 MHz (POCO X8 Pro Max's
// Dimensity, 2026-11-13 log): read as they are, every span the game measured came out 0.68 of its length. Where the
// counter's rate differs, each read is scaled to 19.2 MHz (counter x g_tick_mul >> 32) and cntfrq_el0 answers 19.2 MHz,
// as MKWDroid's guest_ticks does on its own clock. LARECOMP_TICK_HZ=<Hz> (a test): take the counter for that rate and
// scale with it, 19200000 included (the scaling path, with no change of rate).
#define SWITCH_HZ 19200000ull
#define MRS_CNTFRQ 0xD53BE000u
static uint64_t g_tick_mul;  // (0: read as they are)
static void tick_init(void) {
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    const char *e = getenv("LARECOMP_TICK_HZ");
    bool forced = e && strtoull(e, NULL, 0) > 0;
    if (forced) f = strtoull(e, NULL, 0);
    g_tick_mul = forced || (f && f != SWITCH_HZ) ? (uint64_t)(((__uint128_t)SWITCH_HZ << 32) / (f ? f : SWITCH_HZ)) : 0;
    LOG("[native] the game's code runs on the CPU (counter %llu Hz%s%s)\n", (unsigned long long)f,
        f == SWITCH_HZ ? ", as the Switch's" : ": not the Switch's 19.2 MHz - its reads are scaled to it",
        forced ? ", LARECOMP_TICK_HZ" : "");
}
// mrs xN, cntpct_el0 / cntvct_el0 -> the counter scaled: xN = (cntvct x mul) >> 32 (three temporaries, none of them xN)
static uint64_t stub_cnt(uint32_t *s, uint64_t at, uint64_t site, int n) {
    int t[3], k = 0;
    for (int r = 14; r <= 17 && k < 3; r++)
        if (r != n) t[k++] = r;
    int a = t[0], b = t[1], c = t[2];
    s[0] = enc_stp_pre(a, b, SP, -32);
    s[1] = enc_str(c, SP, 16);
    s[2] = MRS_CNTVCT | a;                                       // mrs xa, cntvct_el0
    s[3] = enc_ldr_lit(b, at + 12, at + 40);                     // ldr xb, =mul
    s[4] = 0x9BC07C00u | (b << 16) | (a << 5) | c;               // umulh xc, xa, xb
    s[5] = 0x9B007C00u | (b << 16) | (a << 5) | a;               // mul xa, xa, xb
    s[6] = 0x93C00000u | (a << 16) | (32 << 10) | (c << 5) | n;  // extr xN, xc, xa, #32
    s[7] = enc_ldr(c, SP, 16);
    s[8] = enc_ldp_post(a, b, SP, 32);
    s[9] = enc_b(at + 36, site + 4);
    memcpy(&s[10], &g_tick_mul, 8);
    return 48;
}
// mrs xN, cntfrq_el0 -> xN = 19200000 (the rate the scaled reads count at)
static uint64_t stub_frq(uint32_t *s, uint64_t at, uint64_t site, int n) {
    s[0] = 0xD2800000u | ((uint32_t)(SWITCH_HZ & 0xFFFF) << 5) | n;          // movz xN, #0xf800
    s[1] = 0xF2A00000u | ((uint32_t)(SWITCH_HZ >> 16) << 5) | n;             // movk xN, #0x124, lsl #16
    s[2] = enc_b(at + 8, site + 4);
    s[3] = 0xD503201Fu;
    return 16;
}

// ---- the game's fixes (tools/patches.py, the same ones at the same addresses: there they are C in place of one
// instruction of the generated code). Here a stub calls native_patch_gate with the fix's number; its handler works on
// the Cpu and says how to go on: 0 run the original instruction (from the stub) and go on after it, 1 the fix's
// other address, 2 return from the function (ret), 3 go on after the instruction without running it.
extern char native_patch_gate[];
int64_t rt_frame_ticks(int64_t ticks);      // nvn/objects.c
int rt_frame_wait(void);                    // hle/framepace.c
void rt_vfr_update(uint64_t vfr);
void rt_persp_update(uint64_t proj);        // hle/widescreen.c
uint32_t rt_persp_aspect(uint64_t proj);
uint32_t rt_persp_fovy(uint64_t proj, uint32_t orig_s0);
static int fix_clustered_100(Cpu *c) {  // act::ClusteredRenderer's teardown with a null display-list heap
    if (c->x[0]) return 0;
    c->x[21] = c->x[20] + 0xc60;
    return 1;
}
static int fix_clustered_160(Cpu *c) {
    if (c->x[0]) return 0;
    c->x[8] = *(const uint32_t *)(uintptr_t)(c->x[20] + 0xc9c);
    return 1;
}
static int fix_ticks_100(Cpu *c) { c->x[9] = (uint64_t)rt_frame_ticks(*(const int64_t *)(uintptr_t)(c->x[19] + 0x240)); return 3; }
static int fix_ticks_160(Cpu *c) { c->x[8] = (uint64_t)rt_frame_ticks(*(const int64_t *)(uintptr_t)(c->x[19] + 0x248)); return 3; }
static int fix_frame_wait(Cpu *c) { (void)c; return rt_frame_wait() ? 2 : 0; }
void rt_coop_frame(Cpu *c);  // (runtime/coop.c: co-op's game frame, on the game's main thread)
static void eui_sync_rune_shortcut_hide(void);
static void native_bow_equip_tick(Cpu *c);
static void native_rune_shortcut_sync_tick(Cpu *c);
static void native_hud_truth_tick(Cpu *c);
static int fix_vfr(Cpu *c) {
    rt_vfr_update(c->x[19]);
    rt_coop_frame(c);
    eui_sync_rune_shortcut_hide();
    native_hud_truth_tick(c);
    native_rune_shortcut_sync_tick(c);
    eui_sync_rune_shortcut_hide();
    native_bow_equip_tick(c);
    return 0;
}

__attribute__((visibility("default"))) void rt_vfr_frame_tick_190(Cpu *c) {
    if (g_game_version != 190 || !MAIN_BASE || !c) return;
    eui_sync_rune_shortcut_hide();
    native_hud_truth_tick(c);
    native_rune_shortcut_sync_tick(c);
    eui_sync_rune_shortcut_hide();
    native_bow_equip_tick(c);
}
// 1.6.0 (tools/patches.py, the same sites): vsync wait & VFR update
static int fix_frame_wait_160(Cpu *c) { (void)c; return rt_frame_wait() ? 1 : 0; }
static int fix_vfr_160(Cpu *c) {
    rt_vfr_update(c->x[0]);
    rt_coop_frame(c);
    c->v[1] = *(const uint32_t *)(uintptr_t)(c->x[0] + 0x3c);
    return 0;
}
static int fix_persp_matrix(Cpu *c) { rt_persp_update(c->x[0]); return 0; }
int rt_coop_lookat(uint64_t cam, uint64_t dst);  // (coop_looks.inc + widescreen.c: view camera matrix & co-op names)
static int fix_lookat(Cpu *c) { return rt_coop_lookat(c->x[0], c->x[1]) ? 2 : 0; }
static int fix_persp_aspect(Cpu *c) { c->v[0] = rt_persp_aspect(c->x[0]); return 3; }
static int fix_persp_fovy(Cpu *c) { c->v[10] = rt_persp_fovy(c->x[0], (uint32_t)c->v[0]); return 3; }
// An actor's tag check (`if (!a) return 0; return hasTag(a->[0x570]->[0x88], hash)`) reached with the actor's +0x570
// still null - a rune's target (Magnesis, Stasis) being made or let go: the game read address 0x88 and Native mode
// crashed (#235, #241, #248). The same answer as for no actor. Not only null: opening the Slate's camera it was -1
// (#247, 1.8.2) - anything outside the game's memory.
static int fix_tag_null(Cpu *c) {
    if (c->x[8] >= GUEST_LO && c->x[8] < GUEST_HI) return 0;
    c->x[0] = 0;
    return 2;
}
// A stale actor (tools/patches.py STALE_ACTOR_SITES, the same sites and the same check; SavageWindRecomp's, #415 #596):
// an actor already gone, or its link (+ 0x570) or the link's + 0x88, outside the game's heap (hle/framepace.c
// rt_actor_link_valid, which logs it). fix_tag_null above only saw the link, one instruction after the
// `ldr x8, [x0, #0x570]` that crashed on such an actor (#611: 1.8.2 Native, guest pc 1010f7eb4); on 1.8.2 and 1.9.0
// these take its place, so the helper still costs one trip through the gate a call, not two.
int rt_actor_link_valid(uint64_t actor);   // hle/framepace.c
// At the helper's `cbz x0, <none>` (the link, its second copy: answers 0) and the kind's (whose <none> answers for
// itself): no actor or a stale one goes to <none> (the alt address), else on to the `ldr x8, [x0, #0x570]`.
static int fix_stale_cbz_clear(Cpu *c) {
    if (c->x[0] && rt_actor_link_valid(c->x[0])) return 3;
    c->x[0] = 0;
    return 1;
}
static int fix_stale_cbz_keep(Cpu *c) { return c->x[0] && rt_actor_link_valid(c->x[0]) ? 3 : 1; }
// At `ldr x8, [x19, #0x570]` (x19 not null there): the camera target's copy of the helper leaves by its path of "no
// target", the checks of an actor's flag by name by their "no such flag" (the alt address).
static int fix_stale_link(Cpu *c) { return rt_actor_link_valid(c->x[19]) ? 0 : 1; }
// At an AI message's `ldr x20, [x1, #0x5f0]`: a link whose actor is null sends nothing (its `strb wzr, [x0, #0x14]`,
// then the function's false).
static int fix_stale_ai_msg(Cpu *c) {
    if (c->x[1]) return 0;
    *(uint8_t *)(uintptr_t)(c->x[0] + 0x14) = 0;
    return 1;
}
// The touch controls' direct camera (hle/touch_cam.c; tools/patches.py _cam_*, the same sites): the cameras' stick
// input, the chase-like ones' squared pitch, the aiming ones' pitch scale, the game's camera inversion options.
int rt_cam_stick(uint64_t out);
int rt_cam_pitch(float *y);
uint32_t rt_cam_pitch_scale(uint32_t lat, uint32_t lng);
void rt_cam_reverse(int axis, int inverted);
void rt_cam_speed(float s);
static int fix_cam_speed(Cpu *c) { float s; memcpy(&s, &c->v[0], 4); rt_cam_speed(s); return 0; }  // (its end: s0)
static int fix_cam_stick(Cpu *c) { return rt_cam_stick(c->x[0]) ? 2 : 0; }  // (the function's first instruction)
static int fix_cam_pitch(Cpu *c) {  // fnmul s3, s0, s0 (fmul s1, s0, s0 just above)
    float y;
    memcpy(&y, &c->v[0], 4);
    if (!rt_cam_pitch(&y)) return 0;
    c->v[1] = c->v[3] = 0;
    memcpy(&c->v[1], &y, 4), memcpy(&c->v[3], &y, 4);
    return 3;
}
static int cam_pitch_scale(Cpu *c, uint64_t lng_at) {  // ldr s1, [x8]; the next parameter's pointer: lngStickScale's
    c->v[1] = rt_cam_pitch_scale(*(const uint32_t *)(uintptr_t)c->x[8],
                                 *(const uint32_t *)(uintptr_t)*(const uint64_t *)(uintptr_t)(c->x[19] + lng_at));
    return 3;
}
static int fix_cam_pitch_aim(Cpu *c) { return cam_pitch_scale(c, 0x2d0); }
static int fix_cam_pitch_item(Cpu *c) { return cam_pitch_scale(c, 0x2c0); }
// At the `tbz w0, #0, <not inverted>` after the option's getter (the alt address: where that goes)
static int fix_cam_reverse_x(Cpu *c) { rt_cam_reverse(0, c->x[0] & 1); return c->x[0] & 1 ? 3 : 1; }
static int fix_cam_reverse_y(Cpu *c) { rt_cam_reverse(1, c->x[0] & 1); return c->x[0] & 1 ? 3 : 1; }
// #333: observe the task's registered queue node before setup consumes it and before
// cancellation removes it. Opt-in only; replay the original instructions unchanged.
typedef struct { uint64_t before, after, thread, when; unsigned phase; int core; } Task160Event;
typedef struct { uint64_t task; unsigned sequence; Task160Event events[4]; } Task160History;
static Task160History task160_history[2048];
static pthread_mutex_t task160_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned task160_slot(uint64_t task) { return (unsigned)((task >> 4) ^ (task >> 16)) & 2047; }
static int trace_task160_write(uint64_t task, uint64_t after, unsigned phase) {
    if (task < GUEST_LO || task > GUEST_HI - 0x198) return 0;
    uint64_t before = *(const uint64_t *)(uintptr_t)(task + 0x128);
    KThread *t = kernel_current_thread();
    Task160Event e = {before, after, t ? t->id : 0, plat_now_ns(), phase,
                     t ? __atomic_load_n(&t->core, __ATOMIC_ACQUIRE) : -1};
    pthread_mutex_lock(&task160_lock);
    Task160History *h = &task160_history[task160_slot(task)];
    if (h->task != task) { h->task = task; h->sequence = 0; }
    h->events[h->sequence++ & 3] = e;
    pthread_mutex_unlock(&task160_lock);
    return 0;
}
static void trace_task160_history(uint64_t task) {
    Task160History h;
    pthread_mutex_lock(&task160_lock);
    h = task160_history[task160_slot(task)];
    pthread_mutex_unlock(&task160_lock);
    if (h.task != task) { LOG("[task160] node history unavailable (no record or slot reused)\n"); return; }
    for (unsigned i = h.sequence > 4 ? h.sequence - 4 : 0; i < h.sequence; i++) {
        Task160Event e = h.events[i & 3];
        LOG("[task160] node history task=%llx phase=%u before=%llx after=%llx thread=%llu core=%d time=%llu\n",
            (unsigned long long)task, e.phase, (unsigned long long)e.before, (unsigned long long)e.after,
            (unsigned long long)e.thread, e.core, (unsigned long long)e.when);
    }
}
static int trace_task160_reset(Cpu *c) { return trace_task160_write(c->x[19], 0, 1); }
static int trace_task160_assign(Cpu *c) { return trace_task160_write(c->x[28] - 0x128, c->x[26], 2); }
static void trace_task160_rejection(Cpu *c, const char *phase) {
    uint64_t task = c->x[19];
    uint32_t request[8] = {0}; uint64_t node = 0, node_fields[12] = {0};
    if (task >= GUEST_LO && task <= GUEST_HI - 0x198) {
        memcpy(request, (const void *)(uintptr_t)(task + 0x130), sizeof request);
        memcpy(&node, (const void *)(uintptr_t)(task + 0x128), sizeof node);
    }
    if (node >= GUEST_LO && node <= GUEST_HI - sizeof node_fields)
        memcpy(node_fields, (const void *)(uintptr_t)node, sizeof node_fields);
    KThread *t = kernel_current_thread();
    LOG("[task160] rejection %s task=%llx node=%llx manager=%llx list=%llx thread=%llu core=%d\n",
        phase, (unsigned long long)task, (unsigned long long)node, (unsigned long long)c->x[21],
        (unsigned long long)c->x[25], (unsigned long long)(t ? t->id : 0),
        t ? __atomic_load_n(&t->core, __ATOMIC_ACQUIRE) : -1);
    LOG("[task160] request +130=%x/%x/%x/%x/%x/%x/%x/%x; x8-x15=%llx/%llx/%llx/%llx/%llx/%llx/%llx/%llx\n",
        request[0], request[1], request[2], request[3], request[4], request[5], request[6], request[7],
        (unsigned long long)c->x[8], (unsigned long long)c->x[9], (unsigned long long)c->x[10],
        (unsigned long long)c->x[11], (unsigned long long)c->x[12], (unsigned long long)c->x[13],
        (unsigned long long)c->x[14], (unsigned long long)c->x[15]);
    for (unsigned i = 0; i < 12; i += 4)
        LOG("[task160] node +%x=%llx/%llx/%llx/%llx\n", i * 8,
            (unsigned long long)node_fields[i], (unsigned long long)node_fields[i+1],
            (unsigned long long)node_fields[i+2], (unsigned long long)node_fields[i+3]);
}
static int trace_task160_reject(Cpu *c) { trace_task160_rejection(c, "before removal"); return 0; }
static int trace_task160_evict(Cpu *c) {
    trace_task160_rejection(c, "before zeroing");
    return trace_task160_write(c->x[28] - 0x128, 0, 3);
}
static int trace_task160_remove(Cpu *c) { return trace_task160_write(c->x[20], 0, 4); }
static int trace_task160_destroy(Cpu *c) { return trace_task160_write(c->x[19], 0, 5); }
static void trace_task160(uint64_t manager, uint64_t task, uint64_t lr, const char *phase) {
    static unsigned count;
    if (task < GUEST_LO || task > GUEST_HI - 0x198) return;
    uint64_t node = *(const uint64_t *)(uintptr_t)(task + 0x128);
    if (__atomic_fetch_add(&count, 1, __ATOMIC_RELAXED) < 40 || !node)
        LOG("[task160] %s manager=%llx task=%llx node=%llx owner=%llx flags=%x lr=%llx\n", phase,
            (unsigned long long)manager, (unsigned long long)task, (unsigned long long)node,
            (unsigned long long)*(const uint64_t *)(uintptr_t)(task + 0x150),
            *(const uint8_t *)(uintptr_t)(task + 0x192), (unsigned long long)lr);
    if (!node) trace_task160_history(task);
}
static int trace_task160_setup(Cpu *c) { trace_task160(c->x[21], c->x[19], c->x[30], "setup"); return 0; }
static int trace_task160_cancel(Cpu *c) { trace_task160(c->x[0], c->x[1], c->x[30], "cancel"); return 0; }
typedef struct { uint64_t descriptor, buffer, caller; int bound; } Output160History;
static Output160History output160_history[1024];
static pthread_mutex_t output160_lock = PTHREAD_MUTEX_INITIALIZER;
static void output160_event(uint64_t descriptor, uint64_t buffer, uint64_t caller, int bound) {
    unsigned slot = (unsigned)((descriptor >> 4) ^ (descriptor >> 16)) & 1023;
    pthread_mutex_lock(&output160_lock);
    output160_history[slot] = (Output160History){descriptor, buffer, caller, bound};
    pthread_mutex_unlock(&output160_lock);
}
static int trace_output160_construct(Cpu *c) { output160_event(c->x[19], 0, c->x[30], 0); return 0; }
static int trace_output160_bind(Cpu *c) { output160_event(c->x[0], c->x[1], c->x[30], 1); return 0; }
typedef struct { Cpu *cpu; uint64_t sp, descriptor, input, target; } Cursor160History;
static Cursor160History cursor160_history[1024];
// Bounded observation only: preserve the game's pool selection/release behavior.
typedef struct { uint64_t pool, buffer, index, cpu; unsigned phase; } Pool160Event;
static Pool160Event pool160_events[64];
static unsigned pool160_sequence;
static void trace_pool160_event(Cpu *c, uint64_t pool, uint64_t buffer, uint64_t index, unsigned phase) {
    Pool160Event recent[64];
    unsigned total = 0;
    int count = 0; uint64_t buffers = 0, flags = 0;
    if (pool < GUEST_LO || pool > GUEST_HI - 0x92) return;
    const uint8_t *p = (const uint8_t *)(uintptr_t)pool;
    memcpy(&count, p + 0x58, 4);
    // A pool of zero means this object needs no scratch buffer; zero is normal.
    bool failed = !buffer && phase == 1 && count > 0;
    pthread_mutex_lock(&output160_lock);
    pool160_events[pool160_sequence++ & 63] = (Pool160Event){pool, buffer, index, (uint64_t)(uintptr_t)c, phase};
    if (failed) {
        total = pool160_sequence < 64 ? pool160_sequence : 64;
        for (unsigned i = 0; i < total; i++) recent[i] = pool160_events[(pool160_sequence - total + i) & 63];
    }
    pthread_mutex_unlock(&output160_lock);
    if (!total) return;
    if (pool >= GUEST_LO && pool <= GUEST_HI - 0x92) {
        memcpy(&buffers, p + 0x50, 8); memcpy(&flags, p + 0x60, 8);
        LOG("[pool160] null selection pool=%llx count=%d buffers=%llx flags=%llx cpu=%llx\n",
            (unsigned long long)pool, count, (unsigned long long)buffers,
            (unsigned long long)flags, (unsigned long long)(uintptr_t)c);
        if (count > 0 && count <= 64 && buffers >= GUEST_LO && buffers <= GUEST_HI - (uint64_t)count * 8 &&
            flags >= GUEST_LO && flags <= GUEST_HI - (uint64_t)count)
            for (int i = 0; i < count; i++) {
                uint64_t b; memcpy(&b, (const void *)(uintptr_t)(buffers + (uint64_t)i * 8), 8);
                LOG("[pool160] slot=%d buffer=%llx busy=%u\n", i, (unsigned long long)b,
                    *(const uint8_t *)(uintptr_t)(flags + i));
            }
    }
    for (unsigned i = 0; i < total; i++) if (recent[i].pool == pool)
        LOG("[pool160] history phase=%u pool=%llx buffer=%llx index=%llu cpu=%llx\n", recent[i].phase,
            (unsigned long long)pool, (unsigned long long)recent[i].buffer,
            (unsigned long long)recent[i].index, (unsigned long long)recent[i].cpu);
}
static int trace_pool160_select(Cpu *c) { trace_pool160_event(c, c->x[19], c->x[8], c->x[22], 1); return 0; }
static int trace_pool160_release(Cpu *c) { trace_pool160_event(c, c->x[20], c->x[21], c->x[9], 2); return 0; }
static int trace_pool160_configure(Cpu *c) { trace_pool160_event(c, c->x[0], c->x[1], c->x[2], 3); return 0; }
// Experimental #333 guard: keep one workspace owner's configure/use/release
// transaction together. Only installed with LARECOMP_FIX_WORKSPACE160=1.
// Bounded stripes may serialize unrelated owners on a hash collision.
#define WORKSPACE160_GUARDS 256
void kernel_blocking_begin(void);
void kernel_blocking_end(void);
static pthread_mutex_t workspace160_guards[WORKSPACE160_GUARDS];
static pthread_once_t workspace160_once = PTHREAD_ONCE_INIT;
static void workspace160_init(void) {
    pthread_mutexattr_t attr;
    if (pthread_mutexattr_init(&attr) || pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE))
        FATAL("workspace160: cannot initialize guard attributes\n");
    for (unsigned i = 0; i < WORKSPACE160_GUARDS; i++)
        if (pthread_mutex_init(&workspace160_guards[i], &attr)) FATAL("workspace160: cannot initialize guard\n");
    pthread_mutexattr_destroy(&attr);
}
static pthread_mutex_t *workspace160_guard(uint64_t owner) {
    return &workspace160_guards[((owner >> 4) ^ (owner >> 16)) & (WORKSPACE160_GUARDS - 1)];
}
static int fix_workspace160_enter(Cpu *c) {
    pthread_once(&workspace160_once, workspace160_init);
    pthread_mutex_t *guard = workspace160_guard(c->x[0]);
    int err = pthread_mutex_trylock(guard);
    if (err == EBUSY) {
        // A thread waiting here must not retain guest core 0: the current
        // workspace owner may need that core to finish and release the guard.
        kernel_blocking_begin();
        err = pthread_mutex_lock(guard);
        kernel_blocking_end();
        static unsigned waits;
        unsigned n = __atomic_fetch_add(&waits, 1, __ATOMIC_RELAXED);
        if (n < 16 || !(n & 255))
            LOG("[workspace160] serialized overlap owner=%llx waits=%u\n", (unsigned long long)c->x[0], n + 1);
    }
    if (err) FATAL("workspace160: cannot acquire guard (%d)\n", err);
    return 0;
}
static int fix_workspace160_leave(Cpu *c) {
    // x19 still holds the owner here, before the epilogue restores registers.
    int err = pthread_mutex_unlock(workspace160_guard(c->x[19]));
    if (err) FATAL("workspace160: cannot release guard (%d)\n", err);
    return 0;
}
// Observe the indirect-call family reached after the workspace candidate. Do
// not replace the target or suppress an invalid call; preserve the evidence.
static int trace_virtual160(Cpu *c, uint64_t object, const char *phase) {
    static unsigned samples;
    uint64_t target = c->x[8];
    bool suspect = !((target >= MAIN_BASE && target < SDK_BASE + 0x1000000) ||
                     (target >= HLE_BASE && target < HLE_BASE + 0x14000));
    if (!suspect && __atomic_fetch_add(&samples, 1, __ATOMIC_RELAXED) >= 16) return 0;
    KThread *t = kernel_current_thread();
    uint64_t fields[4] = {0};
    if (object >= GUEST_LO && object <= GUEST_HI - sizeof fields)
        memcpy(fields, (const void *)(uintptr_t)object, sizeof fields);
    LOG("[virtual160] %s suspect=%d object=%llx target=%llx fields=%llx/%llx/%llx/%llx owner=%llx lr=%llx thread=%llu core=%d\n",
        phase, suspect, (unsigned long long)object, (unsigned long long)target,
        (unsigned long long)fields[0], (unsigned long long)fields[1],
        (unsigned long long)fields[2], (unsigned long long)fields[3],
        (unsigned long long)c->x[19], (unsigned long long)c->x[30],
        (unsigned long long)(t ? t->id : 0), t ? __atomic_load_n(&t->core, __ATOMIC_ACQUIRE) : -1);
    return 0;
}
static int trace_virtual160_create(Cpu *c) { return trace_virtual160(c, c->x[21], "create"); }
static int trace_virtual160_start(Cpu *c) { return trace_virtual160(c, c->x[0], "start"); }
static int trace_virtual160_drop(Cpu *c) { return trace_virtual160(c, c->x[20], "drop"); }
static int trace_virtual160_update(Cpu *c) { return trace_virtual160(c, c->x[20], "update"); }
static int trace_cursor160_entry(Cpu *c) {
    if (!c->x[2]) LOG("[cursor160] null workspace object=%llx owner=%llx caller=%llx\n",
        (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[30]);
    return 0;
}
static int trace_cursor160_before(Cpu *c) {
    unsigned slot = (unsigned)((uintptr_t)c >> 6) & 1023;
    pthread_mutex_lock(&output160_lock);
    cursor160_history[slot] = (Cursor160History){c, c->sp, c->x[0], c->x[20], c->x[8]};
    pthread_mutex_unlock(&output160_lock);
    return 0;
}
static int trace_cursor160_after(Cpu *c) {
    if (c->x[0]) return 0;
    unsigned slot = (unsigned)((uintptr_t)c >> 6) & 1023;
    pthread_mutex_lock(&output160_lock);
    Cursor160History h = cursor160_history[slot];
    pthread_mutex_unlock(&output160_lock);
    if (h.cpu == c && h.sp == c->sp)
        LOG("[cursor160] zero result descriptor=%llx input=%llx target=%llx\n",
            (unsigned long long)h.descriptor, (unsigned long long)h.input, (unsigned long long)h.target);
    else LOG("[cursor160] zero result: call history unavailable\n");
    return 0;
}
static void trace_output160(uint64_t descriptor, uint64_t source, uint64_t lr, const char *phase) {
    static unsigned count;
    if (descriptor < GUEST_LO || descriptor > GUEST_HI - 0x24) {
        LOG("[output160] %s invalid descriptor=%llx lr=%llx\n", phase,
            (unsigned long long)descriptor, (unsigned long long)lr);
        return;
    }
    const uint64_t *d = (const uint64_t *)(uintptr_t)descriptor;
    uint64_t output = d[2];
    if (!output) {
        unsigned slot = (unsigned)((descriptor >> 4) ^ (descriptor >> 16)) & 1023;
        pthread_mutex_lock(&output160_lock);
        Output160History h = output160_history[slot];
        pthread_mutex_unlock(&output160_lock);
        LOG("[output160] null history descriptor=%llx last=%s buffer=%llx caller=%llx\n",
            (unsigned long long)descriptor, h.descriptor != descriptor ? "unknown (not recorded or slot reused)"
            : h.bound ? "buffer assigned" : "constructed, no later assignment recorded",
            (unsigned long long)(h.descriptor == descriptor ? h.buffer : 0),
            (unsigned long long)(h.descriptor == descriptor ? h.caller : 0));
    }
    if (__atomic_fetch_add(&count, 1, __ATOMIC_RELAXED) < 16 || !output)
        LOG("[output160] %s descriptor=%llx source=%llx output=%llx fields=%llx/%llx/%llx/%x lr=%llx\n",
            phase, (unsigned long long)descriptor, (unsigned long long)source, (unsigned long long)output,
            (unsigned long long)d[0], (unsigned long long)d[1], (unsigned long long)d[3],
            *(const uint32_t *)(uintptr_t)(descriptor + 0x20), (unsigned long long)lr);
}
static int trace_output160_entry(Cpu *c) { trace_output160(c->x[2], c->x[0], c->x[30], "entry"); return 0; }
static int trace_output160_load(Cpu *c) { trace_output160(c->x[20], c->x[24], c->x[30], "load (x30 is scratch)"); return 0; }
static _Alignas(16) float g_eui_hit_pos[2];
static uint64_t g_eui_logged_scrs[48];
static int g_eui_logged_n = 0;
static uint64_t g_eui_down_hm = 0;
static uint64_t g_eui_down_hb = 0;
static float g_eui_down_bx0 = 0.0f, g_eui_down_bx1 = 0.0f;
static uint64_t g_eui_rel_done_frame = 0;
static uint64_t g_pause_scr_190 = 0;
static uint64_t g_last_sync_frame = 0;
static bool g_link_yaw_saved = false;
static float g_link_yaw_orig0 = 0.0f, g_link_yaw_orig1 = 0.0f;
static uint64_t g_bg_logged_scrs[8];
static int g_bg_logged_n = 0;

static int fix_slate_tab_190(Cpu *c) {
    extern int dt_native_take_slate_target(void);
    int tgt = dt_native_take_slate_target();
    if (tgt >= 0 && tgt <= 3 && c->x[0] >= GUEST_LO && c->x[0] + 0x40 < GUEST_HI) {
        uint32_t cur = *(const uint32_t *)(uintptr_t)(c->x[0] + 0x28);
        c->x[1] = (uint64_t)tgt;
        if (c->x[2] != 0) c->x[2] = (tgt > (int)cur) ? 1ull : 2ull;
        LOG("[slate-native] direct tab jump %u -> %d (dir=%llu)\n",
            cur, tgt, (unsigned long long)c->x[2]);
    }
    return 0;
}

static volatile int g_pause_snap_once      = 0;
static volatile int g_native_pause_settled = 0;

bool native_pause_tab_settled(void) {
    return __atomic_load_n(&g_native_pause_settled, __ATOMIC_ACQUIRE) != 0;
}

static int fix_pause_open_tab_190(Cpu *c) {
    extern int dt_native_take_pause_target(void);
    extern void sid30_latch_pause_eng_190(int eng);
    extern void dt_native_set_pause_live(int vis_tab, int inv_cat, int inv_page);
    extern void dt_native_reset_link_rot(void);
    uint64_t pscr = c->x[19];
    if (pscr >= GUEST_LO && pscr + 0x3c00 < GUEST_HI) {
        g_pause_scr_190 = pscr;
        dt_native_reset_link_rot();
        int tgt = dt_native_take_pause_target();
        if (tgt >= 0 && tgt <= 2) sid30_latch_pause_eng_190(tgt);
        if (tgt >= 0 && tgt <= 2) {
            *(uint32_t *)(uintptr_t)(pscr + 0x3a48) = (uint32_t)tgt;
            *(uint32_t *)(uintptr_t)(pscr + 0x3a4c) = (uint32_t)tgt;
            int vis = (tgt == 2) ? 0 : (tgt == 0) ? 1 : 2;
            dt_native_set_pause_live(vis, -1, -1);
            LOG("[pause-native] pre-layout open tab -> %d (0=Inv,1=Sys,2=Log)\n", tgt);
        } else {
            uint32_t cur_open = *(const uint32_t *)(uintptr_t)(pscr + 0x3a48);
            if (cur_open <= 2) *(uint32_t *)(uintptr_t)(pscr + 0x3a4c) = cur_open;
        }
        __atomic_store_n(&g_native_pause_settled, 1, __ATOMIC_RELEASE);
    }
    return 0;
}

static int fix_pause_tab_switch_190(Cpu *c) {
    extern int dt_native_take_pause_target(void);
    extern void sid30_latch_pause_eng_190(int eng);
    extern void dt_native_set_pause_live(int vis_tab, int inv_cat, int inv_page);
    uint64_t pscr = c->x[19];
    if (pscr >= GUEST_LO && pscr + 0x3c00 < GUEST_HI) {
        g_pause_scr_190 = pscr;
        uint32_t cur = *(const uint32_t *)(uintptr_t)(pscr + 0x3a48);
        int tgt = dt_native_take_pause_target();
        if (tgt >= 0 && tgt <= 2) sid30_latch_pause_eng_190(tgt);
        if (tgt >= 0 && tgt <= 2) {
            *(uint32_t *)(uintptr_t)(pscr + 0x3a4c) = (uint32_t)tgt;
            int snap = ((cur == 1 && tgt == 2) || (cur == 2 && tgt == 1)) ? 1 : 0;
            if (snap) __atomic_store_n(&g_pause_snap_once, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&g_native_pause_settled, 0, __ATOMIC_RELEASE);
            int vis = (tgt == 2) ? 0 : (tgt == 0) ? 1 : 2;
            dt_native_set_pause_live(vis, -1, -1);
            LOG("[pause-native] direct in-menu tab switch %u -> %d (snap=%d)\n", cur, tgt, snap);
        } else {
            __atomic_store_n(&g_native_pause_settled, 0, __ATOMIC_RELEASE);
        }
    }
    return 0;
}

static int fix_pause_tab_snap_190(Cpu *c) {
    // Hooked at 0x7000e3fd68 (ldp x29, x30, [sp], #0x30) right before `b 0xd66ee8`:
    // Forces w1=1 so 0xd66ee8 snaps current_x = target_x cleanly without scrolling across Inventory.
    if (__atomic_exchange_n(&g_pause_snap_once, 0, __ATOMIC_ACQ_REL) != 0) {
        c->x[1] = 1;
    }
    return 0;
}

static int fix_eui_force_slate_hit_190(Cpu *c) {
    // Hooked at 0x7000e45e8c (ldr x8, [x8, #0x20]) with alt=0x7000e45ee8:
    // Forces Runes(31), Album(32), Compendium(33), Shop(19), Talk(74) straight to HitMgr::calcHit!
    uint64_t scr = c->x[19];
    if (scr >= GUEST_LO && scr + 0x100 < GUEST_HI && *(const uint8_t *)(uintptr_t)(scr + 0xfe) == 2) {
        uint32_t sid = *(const uint32_t *)(uintptr_t)(scr + 0xc0);
        extern bool framepace_paused(void);
        extern int framepace_slate_tab_190(void);
        if (sid == 42) return (framepace_paused() && framepace_slate_tab_190() == 1) ? 1 : 0;
        extern bool framepace_screen_active_190(int);
        if (sid == 17 || sid == 74 || sid == 76) return framepace_screen_active_190(68) ? 1 : 0;
        if (sid == 4 || sid == 19 || sid == 20 || sid == 21 || sid == 23 ||
            sid == 31 || sid == 32 || sid == 33 || sid == 34 ||
            sid == 46 || sid == 48 || sid == 49 || sid == 50 || sid == 52 || sid == 53 ||
            sid == 55 || sid == 56 || sid == 57 || sid == 59 || sid == 60 || sid == 61 ||
            sid == 62 || sid == 63 || sid == 97 || sid == 98) return 1;
    }
    return 0;
}

static int fix_eui_bypass_hid_190(Cpu *c) {
    // Hooked at 0x7000e45e98 (ldrb w8, [x19, #0x104]) with alt=0x7000e45ee8:
    // NEVER allow BOTW to jump to 0xe46050 (raw stretched 16:9 Switch HID touch); always enter fix_eui_hit_190!
    (void)c;
    return 1;
}

static bool eui_pane_rect(uint64_t pane, float *x0, float *y0, float *x1, float *y1, float *cx_out, float *cy_out) {
    if (pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return false;
    float w  = *(const float *)(uintptr_t)(pane + 0x50);
    float h  = *(const float *)(uintptr_t)(pane + 0x54);
    float sx = *(const float *)(uintptr_t)(pane + 0x70);
    float tx = *(const float *)(uintptr_t)(pane + 0x7c);
    float sy = *(const float *)(uintptr_t)(pane + 0x84);
    float ty = *(const float *)(uintptr_t)(pane + 0x8c);
    if (!isfinite(w) || !isfinite(h) || !isfinite(sx) || !isfinite(sy) || !isfinite(tx) || !isfinite(ty)) return false;
    float hw = fabsf(w * sx) * 0.5f;
    float hh = fabsf(h * sy) * 0.5f;
    uint8_t bp = *(const uint8_t *)(uintptr_t)(pane + 0x5b);
    uint8_t bx = bp & 3u, by = (bp >> 2) & 3u;
    float cx = (bx == 1) ? (tx + hw) : (bx == 2) ? (tx - hw) : tx;
    float cy = (by == 1) ? (ty - hh) : (by == 2) ? (ty + hh) : ty;
    *x0 = cx - hw; *x1 = cx + hw;
    *y0 = cy - hh; *y1 = cy + hh;
    if (cx_out) *cx_out = cx;
    if (cy_out) *cy_out = cy;
    return true;
}

static const char *eui_find_pane_name(uint64_t pane, char out[32]) {
    out[0] = 0;
    if (pane < GUEST_LO || pane + 0x100 >= GUEST_HI) return "?";
    // Scan safe nn::ui2d::Pane name region (+0x98..+0xd8) for standard BOTW pane prefix
    for (int off = 0x98; off <= 0xd0; off += 4) {
        const char *p = (const char *)(uintptr_t)(pane + off);
        if ((p[0] >= 'A' && p[0] <= 'Z') && (p[1] == '_' || (p[1] >= 'a' && p[1] <= 'z'))) {
            int len = 0;
            while (len < 24 && p[len] >= 0x20 && p[len] < 0x7f) len++;
            if (len >= 3 && p[len] == 0) {
                memcpy(out, p, len); out[len] = 0;
                return out;
            }
        }
    }
    return "?";
}

static void eui_hide_fullscreen_bg_walk(uint32_t sid, uint64_t pane, uint64_t root, int depth, int *visited, bool do_log) {
    if (depth > 7 || *visited >= 180 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return;
    (*visited)++;
    if (pane != root) {
        float w  = *(const float *)(uintptr_t)(pane + 0x50);
        float h  = *(const float *)(uintptr_t)(pane + 0x54);
        float m00 = *(const float *)(uintptr_t)(pane + 0x70);
        float m01 = *(const float *)(uintptr_t)(pane + 0x74);
        float m10 = *(const float *)(uintptr_t)(pane + 0x80);
        float m11 = *(const float *)(uintptr_t)(pane + 0x84);
        if (isfinite(w) && isfinite(h) && isfinite(m00) && isfinite(m11)) {
            float aw = fabsf(w) * hypotf(m00, m01);
            float ah = fabsf(h) * hypotf(m10, m11);
            char pnm[32]; eui_find_pane_name(pane, pnm);
            bool bg_name = (strstr(pnm, "BG") || strstr(pnm, "Bg") || strstr(pnm, "Base") || strstr(pnm, "Paper"));
            if ((aw >= 1000.0f && ah >= 540.0f) || (sid == 47 && aw >= 600.0f && ah >= 400.0f && bg_name)) {
                uint8_t *fl = (uint8_t *)(uintptr_t)(pane + 0x58);
                uint8_t *al = (uint8_t *)(uintptr_t)(pane + 0x59);
                uint8_t *ga = (uint8_t *)(uintptr_t)(pane + 0x5a);
                if ((*fl & 1u) != 0 || *al != 0 || *ga != 0) {
                    *fl &= (uint8_t)~1u;
                    *al = 0;
                    *ga = 0;
                    if (do_log) LOG("[bg-hide] sid=%u name=%s pane=%llx wh=(%.0f,%.0f) gwh=(%.0f,%.0f)\n",
                                    sid, pnm, (unsigned long long)pane, w, h, aw, ah);
                }
                return;
            }
        }
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        eui_hide_fullscreen_bg_walk(sid, link - 0x08, root, depth + 1, visited, do_log);
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
}

static uint64_t g_rguide_logged_scrs[8];
static int g_rguide_logged_n = 0;

static bool native_want_sid30_sheikah_bg_190(void);
static void sid30_apply_sheikah_bg_walk(uint64_t pane, uint64_t root, int depth, bool hide_borders);
static void sid30_force_hide_walk(uint64_t pane, uint64_t root, int depth);
static void sid30_force_hide_cached(void);
static volatile int g_native_flurry_on;

static void eui_hide_rstick_guides_walk(uint32_t sid, uint64_t pane, uint64_t root, int depth, int *visited,
                                        bool do_log, bool map_open, int pause_tab,
                                        bool in_sensor, bool in_scanline, int *sensor_state) {
    if (depth > 14 || *visited >= 8000 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return;
    (*visited)++;
    if (pane != root) {
        char pnm[32];
        eui_find_pane_name(pane, pnm);
        uint8_t *fl = (uint8_t *)(uintptr_t)(pane + 0x58);
        uint8_t *al = (uint8_t *)(uintptr_t)(pane + 0x59);
        uint8_t *ga = (uint8_t *)(uintptr_t)(pane + 0x5a);

        // 1. AppMapDungeon_00 (sid 34): widen N_Scissor_00 (1100x720 -> 1920x1080) while full 3D map is open
        if (sid == 34 && !strcmp(pnm, "N_Scissor_00")) {
            float *pw = (float *)(uintptr_t)(pane + 0x50);
            float *ph = (float *)(uintptr_t)(pane + 0x54);
            if (map_open) {
                *pw = 1920.0f;
                *ph = 1080.0f;
            } else if (*pw > 1200.0f) {
                *pw = 1100.0f;
                *ph = 720.0f;
            }
        }

        // Skip massive 100%-save AppMap_00 pin/korok/shrine/name subtrees so Pa_SensorIcon_00 is always reached
        if (sid == 42 && !in_sensor &&
            (!strncmp(pnm, "Pa_MapIcon", 10) || !strncmp(pnm, "Pa_Pin", 6) || !strncmp(pnm, "Pa_Stamp", 8) ||
             !strncmp(pnm, "Pa_Name", 7) || !strncmp(pnm, "N_MapIcon", 9) || !strncmp(pnm, "N_Pin", 5) ||
             !strncmp(pnm, "N_Stamp", 7) || !strncmp(pnm, "N_PlaceName", 11) || !strncmp(pnm, "N_Korok", 7))) {
            return;
        }

        // 2. Map Sheikah Sensor (Pa_SensorIcon_00): read live Lv1/Lv2 ON/OFF state & hide corner icon on Map
        bool is_map_sid = (sid == 34 || sid == 42);
        if (is_map_sid && !strcmp(pnm, "Pa_SensorIcon_00")) {
            if (map_open && ((*fl & 1u) != 0) && *al > 0) {
                in_sensor = true;
                if (*sensor_state < 1) *sensor_state = 1;
            } else if (!map_open) {
                in_sensor = true;  // allow restoring N_InOut_00 when returning to live world HUD
            }
        } else if (in_sensor) {
            if (map_open) {
                bool loc_vis = ((*fl & 1u) != 0) && (*al > 0);
                if (loc_vis) {
                    if (!strcmp(pnm, "N_Icon2_00") || !strcmp(pnm, "N_Icon2_01")) *sensor_state = 4;
                    else if (!strcmp(pnm, "N_Icon1_00") || !strcmp(pnm, "N_Icon1_01")) {
                        if (*sensor_state != 4) *sensor_state = 2;
                    } else if (!strcmp(pnm, "N_Icon2Off_00") || !strcmp(pnm, "N_Icon2Off_01") ||
                               !strcmp(pnm, "N_Icon2Off_02") || !strcmp(pnm, "N_Icon2Off_03")) {
                        if (*sensor_state < 2) *sensor_state = 3;
                    } else if (!strcmp(pnm, "N_Icon1Off_00") || !strcmp(pnm, "N_Icon1Off_01")) {
                        if (*sensor_state < 2) *sensor_state = 1;
                    }
                }
                if (!strcmp(pnm, "N_InOut_00") || !strcmp(pnm, "N_Capture_00")) {
                    *fl &= (uint8_t)~1u;
                    *al = 0;
                    *ga = 0;
                    // Still recurse so child local visibility (mFlag/mAlpha) updates sensor_state cleanly
                }
            } else {
                if (!strcmp(pnm, "N_InOut_00") || !strcmp(pnm, "N_Capture_00")) {
                    *fl |= 1u;
                    if (*al == 0) *al = 255;
                }
            }
        }
        // 2b. DoCommand_00 (sid 12): keep W_BaseY_00 + T_GuideY_* ("Flurry Rush" pill & text)
        //     explicitly unhidden during act==19, while suppressing ONLY vanilla Nt_KeyTexY_00/01 quads
        //     so custom_hud.cpp renders pulsing action_sword + action_sword_glow cleanly in-place.
        if (sid == 12) {
            static uint64_t s_flurry_hid_p[2] = {0, 0};
            bool flurry_now = __atomic_load_n(&g_native_flurry_on, __ATOMIC_ACQUIRE) != 0;
            if (!strcmp(pnm, "Nt_KeyTexY_00") || !strcmp(pnm, "Nt_KeyTexY_01")) {
                int yi = !strcmp(pnm, "Nt_KeyTexY_01") ? 1 : 0;
                if (flurry_now) {
                    s_flurry_hid_p[yi] = pane;
                    *fl &= (uint8_t)~1u;
                    *al = 0;
                    *ga = 0;
                } else if (s_flurry_hid_p[yi] == pane) {
                    s_flurry_hid_p[yi] = 0;
                    *fl |= 1u;
                    *al = 255;
                    *ga = 255;
                }
            } else if (flurry_now && (!strcmp(pnm, "N_Y_00") || !strcmp(pnm, "Pa_Y_00") ||
                                      !strcmp(pnm, "N_BtnX_00") || !strcmp(pnm, "W_BaseY_00") ||
                                      !strcmp(pnm, "T_GuideY_01") || !strcmp(pnm, "T_GuideY_00"))) {
                *fl |= 1u;
                if (*al == 0) *al = (!strcmp(pnm, "W_BaseY_00")) ? 200 : 255;
            }
        }

        // 3. Duplicate native header titles behind our GTA-style Unified Hub top header:
        //    a) Sheikah Slate screens (Map, Album, Compendium, Runes) inside Pa_ScanningLine_00
        bool is_slate_sid = (sid == 30 || sid == 44);
        // 3b. Expand SeekPadMenuBG_00's W_Shadow_00 (1280x608) vignette to full screen height/width (all aspects)
        if (is_slate_sid && !strcmp(pnm, "W_Shadow_00")) {
            extern float widescreen_factor(void);
            float g = widescreen_factor();
            if (!isfinite(g) || g < 0.55f) g = 0.55f;
            if (g > 2.2f) g = 2.2f;
            float *pw = (float *)(uintptr_t)(pane + 0x50);
            float *ph = (float *)(uintptr_t)(pane + 0x54);
            *pw = (g > 1.001f) ? (1280.0f * g + 24.0f) : 1280.0f;
            *ph = (g < 0.999f) ? fmaxf(744.0f, 720.0f / g + 24.0f) : 744.0f;
        }
        // 3c. MainScreen_00 (sid 37): only descend into N_All_00 -> Pa_CameraPointer_00 (Scope), skip unrelated HUD
        if (sid == 37) {
            if (depth == 1 && strcmp(pnm, "N_All_00")) return;
            if (depth == 2 && strcmp(pnm, "Pa_CameraPointer_00")) return;
            if (!strcmp(pnm, "W_Shadow_00")) {
                extern float widescreen_factor(void);
                float g = widescreen_factor();
                if (!isfinite(g) || g < 0.55f) g = 0.55f;
                if (g > 2.2f) g = 2.2f;
                *(float *)(uintptr_t)(pane + 0x50) = (g > 1.001f) ? (1280.0f * g + 120.0f) : 1280.0f;
                *(float *)(uintptr_t)(pane + 0x54) = (g < 0.999f) ? fmaxf(760.0f, 720.0f / g + 80.0f) : 760.0f;
            }
        }
        // 3d. AppCamera_00(4) & SeekPadMenuBG_00(44): keep W_Shadow_00 height at 608 on wide so black top/bottom footer stays visible!
        if (sid == 4 && !strncmp(pnm, "Nt_CameraShotPart_", 18)) {
            extern float widescreen_factor(void);
            float g = widescreen_factor();
            if (isfinite(g) && g > 1.001f && g < 2.2f) {
                float s = 960.0f * g + 160.0f;
                *(float *)(uintptr_t)(pane + 0x50) = s;
                *(float *)(uintptr_t)(pane + 0x54) = s;
            }
        }
        if (sid == 42 && (!strcmp(pnm, "N_Cut_00") || !strcmp(pnm, "N_Cut_01"))) {
            // Only widen AppMap_00 N_Cut while full Map is open; restore native minimap bounds in gameplay/Scope
            static uint64_t s_ncut_p[2] = {0, 0};
            static float s_ncut_w[2] = {0.0f, 0.0f}, s_ncut_h[2] = {0.0f, 0.0f};
            int ci = !strcmp(pnm, "N_Cut_01") ? 1 : 0;
            float *pw = (float *)(uintptr_t)(pane + 0x50);
            float *ph = (float *)(uintptr_t)(pane + 0x54);
            extern bool framepace_paused(void), framepace_screen_active_190(int);
            bool keep_map_cut = map_open || (framepace_paused() && framepace_screen_active_190(44));
            if (keep_map_cut) {
                if (s_ncut_p[ci] != pane && *pw > 1.0f && *pw < 1450.0f) {
                    s_ncut_p[ci] = pane;
                    s_ncut_w[ci] = *pw;
                    s_ncut_h[ci] = *ph;
                }
                extern float widescreen_factor(void);
                float g = widescreen_factor();
                if (!isfinite(g) || g < 0.55f) g = 0.55f;
                if (g > 2.2f) g = 2.2f;
                float base_h = ci ? 1500.0f : 960.0f;
                *pw = fmaxf(1500.0f, 1280.0f * fmaxf(1.0f, g) + 240.0f);
                *ph = fmaxf(base_h, 720.0f / fminf(1.0f, g) + 240.0f);
            } else if (s_ncut_p[ci] == pane && s_ncut_w[ci] > 1.0f) {
                *pw = s_ncut_w[ci];
                *ph = s_ncut_h[ci];
            }
        } else if (sid == 42 && !strcmp(pnm, "W_Shadow_00")) {
            extern float widescreen_factor(void);
            float g = widescreen_factor();
            if (!isfinite(g) || g < 0.55f) g = 0.55f;
            if (g > 2.2f) g = 2.2f;
            *(float *)(uintptr_t)(pane + 0x50) = fmaxf(1500.0f, 1280.0f * fmaxf(1.0f, g) + 240.0f);
            *(float *)(uintptr_t)(pane + 0x54) = (g < 0.999f) ? fmaxf(960.0f, 720.0f / g + 240.0f) : 960.0f;
        }
        if ((sid == 4 && (!strcmp(pnm, "W_Shadow_00") || !strcmp(pnm, "N_Scissor_00"))) ||
            (sid == 44 && (!strcmp(pnm, "P_BG_02") || !strcmp(pnm, "P_BG_03") || !strcmp(pnm, "P_Abstract_05"))) ||
            ((sid == 52 || sid == 55 || sid == 56) &&
             (!strcmp(pnm, "W_Shadow_00") || !strcmp(pnm, "W_BlackBG_00") || !strcmp(pnm, "P_BlackBG_00") ||
              !strcmp(pnm, "W_Bg_00") || !strcmp(pnm, "P_Bg_00") || !strcmp(pnm, "P_Base_00")))) {
            extern float widescreen_factor(void);
            float g = widescreen_factor();
            if (!isfinite(g) || g < 0.55f) g = 0.55f;
            if (g > 2.2f) g = 2.2f;
            float *pw = (float *)(uintptr_t)(pane + 0x50);
            float *ph = (float *)(uintptr_t)(pane + 0x54);
            if (sid == 4 || sid == 44 || (*pw >= 1200.0f && *ph >= 600.0f)) {
                *pw = fmaxf(1500.0f, 1280.0f * fmaxf(1.0f, g) + 240.0f);
                *ph = fmaxf(960.0f, 720.0f / fminf(1.0f, g) + 240.0f);
            }
        } else if (sid == 44 && !strcmp(pnm, "W_Shadow_00")) {
            // Hide SeekPadMenuBG_00 W_Shadow_00 top/bottom dark footer vignette on Map & Slate
            *fl &= (uint8_t)~1u;
            *al = 0;
            *ga = 0;
            return;
        }

        if ((is_slate_sid || sid == 4 || sid == 37) && !strcmp(pnm, "Pa_ScanningLine_00")) {
            in_scanline = true;
        } else if (in_scanline) {
            // Widen the 10 horizontal Sheikah bezel connecting strips by +2*dx on ultrawide so left/right corners stay joined
            if (sid == 4 || sid == 37 || is_slate_sid) {
                extern float widescreen_factor(void);
                float g = widescreen_factor();
                float dx2 = (isfinite(g) && g > 1.001f && g < 2.2f) ? (1280.0f * (g - 1.0f)) : 0.0f;
                float orig_w = 0.0f;
                if      (!strcmp(pnm, "P_Alb_02"))    orig_w = 855.0f;
                else if (!strcmp(pnm, "P_Alb_09"))    orig_w = 908.0f;
                else if (!strcmp(pnm, "P_Core_01"))   orig_w = 997.0f;
                else if (!strcmp(pnm, "P_Core_06"))   orig_w = 1098.0f;
                else if (!strcmp(pnm, "P_BlurSh_01")) orig_w = 979.0f;
                else if (!strcmp(pnm, "P_BlurSh_06")) orig_w = 1082.0f;
                else if (!strcmp(pnm, "P_Abst_01"))   orig_w = 979.0f;
                else if (!strcmp(pnm, "P_Abst_06"))   orig_w = 1082.0f;
                else if (!strcmp(pnm, "P_Ind_02"))    orig_w = 832.0f;
                else if (!strcmp(pnm, "P_Ind_08"))    orig_w = 1086.0f;
                if (orig_w > 0.0f) {
                    *(float *)(uintptr_t)(pane + 0x50) = orig_w + dx2;
                } else if (is_slate_sid && !strcmp(pnm, "P_ScanningLine_00")) {
                    // Expand subtle scanlines across the entire viewport so no +-304 edge line ever appears
                    float gw = (isfinite(g) && g >= 0.55f && g <= 2.2f) ? g : 1.0f;
                    *(float *)(uintptr_t)(pane + 0x50) = fmaxf(1500.0f, 1280.0f * fmaxf(1.0f, gw) + 240.0f);
                    *(float *)(uintptr_t)(pane + 0x54) = fmaxf(960.0f, 720.0f / fminf(1.0f, gw) + 240.0f);
                } else if ((sid == 4 || sid == 37 || is_slate_sid) && dx2 > 0.0f &&
                           (!strcmp(pnm, "P_ScanningLine_00") || !strcmp(pnm, "P_WallU_00") || !strcmp(pnm, "P_WallD_00") ||
                            !strcmp(pnm, "P_MoyaU_00") || !strcmp(pnm, "P_MoyaD_00") ||
                            !strcmp(pnm, "P_MoyaU_01") || !strcmp(pnm, "P_MoyaD_01") ||
                            !strcmp(pnm, "T_DecoU_00") || !strcmp(pnm, "T_DecoD_00"))) {
                    *(float *)(uintptr_t)(pane + 0x50) = 1280.0f + dx2 + 64.0f;
                } else if (is_slate_sid && isfinite(g) && g >= 0.55f && g < 0.999f &&
                           (!strcmp(pnm, "P_WallL_00") || !strcmp(pnm, "P_WallR_00") ||
                            !strcmp(pnm, "P_MoyaL_00") || !strcmp(pnm, "P_MoyaR_00"))) {
                    *(float *)(uintptr_t)(pane + 0x54) = fmaxf(720.0f, 720.0f / g + 64.0f);
                }
            }
            if (is_slate_sid &&
                (!strcmp(pnm, "N_CaptureText_01") || !strcmp(pnm, "N_Capture_01") ||
                 !strcmp(pnm, "P_Sh_00") || !strcmp(pnm, "P_Text_00") ||
                 !strcmp(pnm, "T_Title_00") || !strcmp(pnm, "T_LeftText_00") || !strcmp(pnm, "T_RightText_00") ||
                 !strcmp(pnm, "Pa_BtnZL_00") || !strcmp(pnm, "Pa_BtnZR_00") ||
                 !strcmp(pnm, "N_Deco_00") || !strcmp(pnm, "P_WallU_00") || !strcmp(pnm, "P_WallD_00") ||
                 !strcmp(pnm, "P_MoyaU_00") || !strcmp(pnm, "P_MoyaD_00") ||
                 !strcmp(pnm, "P_MoyaU_01") || !strcmp(pnm, "P_MoyaD_01"))) {
                // Hide broken native ±452 border fragments on Slate; authentic viewport-locked frame renders via custom_hud
                *fl &= (uint8_t)~1u;
                *al = 0;
                *ga = 0;
                return;
            }
        }
        // Widen fullscreen scissor/cut panes on Runes (31) / Album (32) / Slate (44) so Sheikah Eye VFX never clips to 16:9
        if ((sid == 31 || sid == 32 || sid == 44) &&
            (!strcmp(pnm, "N_Scissor_00") || !strcmp(pnm, "N_Cut_00") || !strcmp(pnm, "N_Cut_01"))) {
            float *pw = (float *)(uintptr_t)(pane + 0x50);
            float *ph = (float *)(uintptr_t)(pane + 0x54);
            if (*pw >= 1200.0f && *ph >= 600.0f) {
                extern float widescreen_factor(void);
                float g = widescreen_factor();
                if (!isfinite(g) || g < 0.55f) g = 0.55f;
                if (g > 2.2f) g = 2.2f;
                *pw = fmaxf(1500.0f, 1280.0f * fmaxf(1.0f, g) + 240.0f);
                *ph = fmaxf(960.0f, 720.0f / fminf(1.0f, g) + 240.0f);
            }
        }
        // Album (sid 32) & Compendium (sid 33): hide unused sensor icon (33) & position < > arrows outside outer columns universally
        if (sid == 33 || sid == 32) {
            if (sid == 33 && (!strcmp(pnm, "N_MapPos_00") || !strcmp(pnm, "Pa_SensorIcon_00"))) {
                *fl &= (uint8_t)~1u;
                *al = 0;
                *ga = 0;
                return;
            }
            if (!strcmp(pnm, "Pa_ArrowL_00") || !strcmp(pnm, "Pa_ArrowR_00")) {
                *(float *)(uintptr_t)(pane + 0x30) = (pnm[8] == 'L') ? -598.0f : 598.0f;
            }
        }
        //    a2) MainShortCut_00 (sid 45): widen P_Grad_00 dark vignette past all aspect edges (4:3, 7:5, 16:9, 20:9, 21:9)
        if (sid == 45 && !strcmp(pnm, "P_Grad_00")) {
            extern float widescreen_factor(void);
            float g = widescreen_factor();
            if (!isfinite(g) || g < 0.55f) g = 1.0f;
            if (g > 2.2f) g = 2.2f;
            float span = fmaxf(1500.0f, fmaxf(1280.0f * fmaxf(1.0f, g), 720.0f / fminf(1.0f, g)) + 320.0f);
            *(float *)(uintptr_t)(pane + 0x50) = span;
            *(float *)(uintptr_t)(pane + 0x54) = span;
        }
        //    b) PauseMenuInfo_00 (sid 47): ALWAYS keep T_Title_01 hidden (no double "Inventory");
        //       hide Hearts, Rupee icon (P_Icon_00) & Rupee count (T_Rupee_00) on Adventure Log & System, keep ONLY on Inventory
        if (sid == 46 && (!strcmp(pnm, "N_CaptureSlideR_00") || !strcmp(pnm, "N_CaptureSlideR_01") ||
                          !strcmp(pnm, "P_CaptureSlideR_00") || !strcmp(pnm, "P_CaptureSlideR_01"))) {
            *fl &= (uint8_t)~1u;
            *al = 0;
            *ga = 0;
            return;
        }
        if (sid == 47) {
            if (!strcmp(pnm, "T_Title_01") ||
                !strcmp(pnm, "N_CaptureSlideInfoR_00") || !strcmp(pnm, "N_CaptureSlideInfoR_01") ||
                !strcmp(pnm, "P_CaptureSlideR_00") || !strcmp(pnm, "P_CaptureSlideR_01") ||
                ((!strcmp(pnm, "W_Base_01") || !strcmp(pnm, "W_Base_02")) && *(const float *)(uintptr_t)(pane + 0x50) >= 650.0f)) {
                *fl &= (uint8_t)~1u;
                *al = 0;
                *ga = 0;
                return;
            }
            bool is_info_chrome = (!strcmp(pnm, "N_InOut_01") || !strcmp(pnm, "N_Align_01") ||
                                   !strcmp(pnm, "P_Icon_00") || !strcmp(pnm, "T_Rupee_00") ||
                                   !strcmp(pnm, "T_Title_00") || !strcmp(pnm, "N_TitleBar_00") ||
                                   !strncmp(pnm, "Pa_Heart", 8));
            if (is_info_chrome) {
                extern int dt_native_peek_pause_target(void);
                int pt = dt_native_peek_pause_target();
                bool hide_info = (pt == 1 || pt == 2) || (pt < 0 && (pause_tab == 0 || pause_tab == 2));
                if (hide_info) {
                    *fl &= (uint8_t)~1u;
                    *al = 0;
                    *ga = 0;
                    return;
                } else if (pt == 0 || pause_tab == 1) {
                    *fl |= 1u;
                    if (*al == 0) *al = (!strcmp(pnm, "T_Title_00") ? 200 : 255);
                }
            }
        }

        // 4. Existing right-stick / L-R / Back button guide suppression
        bool is_rguide = (!strncmp(pnm, "N_RGuide", 8) ||
                          !strncmp(pnm, "Sd_RstickArrow", 14) ||
                          !strncmp(pnm, "Pa_RGuide", 9) ||
                          !strncmp(pnm, "Pa_RotateGuide", 14) ||
                          !strncmp(pnm, "N_RStick", 8) ||
                          !strncmp(pnm, "P_RStick", 8) ||
                          !strncmp(pnm, "Pa_RStick", 9) ||
                          !strncmp(pnm, "Pa_Rstick", 9) ||
                          ((sid == 46 || sid == 47) &&
                           (!strncmp(pnm, "Pa_BtnL_", 8) || !strncmp(pnm, "Pa_BtnR_", 8) ||
                            !strncmp(pnm, "Pa_BtnZL", 8) || !strncmp(pnm, "Pa_BtnZR", 8) ||
                            !strncmp(pnm, "T_BtnL_", 7)  || !strncmp(pnm, "T_BtnR_", 7)  ||
                            !strncmp(pnm, "T_LeftText", 10) || !strncmp(pnm, "T_RightText", 11) ||
                            (sid == 47 && (!strncmp(pnm, "P_ScrollBar_00", 14) || !strncmp(pnm, "P_Shadow_0", 10))))) ||
                          ((sid == 19 || sid == 20 || sid == 21 || sid == 23) && !strncmp(pnm, "Pa_BackBtn", 10)));
        if (do_log && sid == 33 && (strstr(pnm, "Guide") || strstr(pnm, "Stick") || strstr(pnm, "Arw"))) {
            LOG("[rguide-probe] sid=33 name=%s pane=%llx\n", pnm, (unsigned long long)pane);
        }
        if (is_rguide) {
            *fl &= (uint8_t)~1u;
            *al = 0;
            *ga = 0;
            return;
        }
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        eui_hide_rstick_guides_walk(sid, link - 0x08, root, depth + 1, visited, do_log,
                                    map_open, pause_tab, in_sensor, in_scanline, sensor_state);
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
}

static void eui_hide_rstick_guides(void) {
    extern bool framepace_paused(void), framepace_screen_active_190(int sid);
    extern int framepace_slate_tab_190(void), dt_native_get_pause_tab(void);
    extern void widescreen_set_map_sensor_state(int st);

    uint64_t sm_ptr = MAIN_BASE + 0x1d66d58ull;
    if (sm_ptr < GUEST_LO || sm_ptr + 8 >= GUEST_HI) return;
    uint64_t holder = *(const uint64_t *)(uintptr_t)sm_ptr;
    if (holder < GUEST_LO || holder + 8 >= GUEST_HI) return;
    uint64_t sm = *(const uint64_t *)(uintptr_t)holder;
    if (sm < GUEST_LO || sm + 0x38 >= GUEST_HI) return;
    uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
    uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
    if (cnt <= 47 || arr < GUEST_LO || arr + (47 + 1) * 8ull >= GUEST_HI) return;

    bool map_open = framepace_paused() && framepace_screen_active_190(44) && (framepace_slate_tab_190() == 1);
    int pause_tab = dt_native_get_pause_tab();
    int sensor_state = 0;

    const uint32_t sids[20] = {4, 12, 19, 20, 21, 23, 30, 31, 32, 33, 34, 37, 42, 44, 45, 46, 47, 52, 55, 56};
    for (int k = 0; k < 20; k++) {
        uint32_t sid = sids[k];
        if (sid >= cnt || arr + (sid + 1) * 8ull >= GUEST_HI) continue;
        uint64_t scr = *(const uint64_t *)(uintptr_t)(arr + sid * 8ull);
        if (scr < GUEST_LO || scr + 0x100 >= GUEST_HI) continue;
        uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
        if (st != 1 && st != 2 && !(sid == 30 && st == 3)) continue;
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt < GUEST_LO || lyt + 0x20 >= GUEST_HI) continue;
        uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
        bool do_log = true;
        for (int i = 0; i < g_rguide_logged_n; i++) if (g_rguide_logged_scrs[i] == scr) { do_log = false; break; }
        if (do_log && g_rguide_logged_n < 8) g_rguide_logged_scrs[g_rguide_logged_n++] = scr;
        if (sid == 30) {
            extern uint64_t g_sid30_root_cache_ref(uint64_t r);
            (void)g_sid30_root_cache_ref(root);
            if (native_want_sid30_sheikah_bg_190())
                sid30_apply_sheikah_bg_walk(root, root, 0, false);
            else
                sid30_force_hide_walk(root, root, 0);
            continue;
        }
        int visited = 0;
        eui_hide_rstick_guides_walk(sid, root, root, 0, &visited, do_log, map_open, pause_tab, false, false, &sensor_state);
    }
    widescreen_set_map_sensor_state(map_open ? sensor_state : 0);
}

static void eui_strip_pause_white_bg(void) {
    uint64_t sm_ptr = MAIN_BASE + 0x1e374b8ull;
    if (sm_ptr < GUEST_LO || sm_ptr + 8 >= GUEST_HI) return;
    uint64_t sm = *(const uint64_t *)(uintptr_t)sm_ptr;
    if (sm < GUEST_LO || sm + 0x38 >= GUEST_HI) return;
    uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
    uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
    if (cnt <= 47 || arr < GUEST_LO || arr + 48 * 8 >= GUEST_HI) return;

    const uint32_t sids[2] = {47, 46};
    for (int k = 0; k < 2; k++) {
        uint64_t scr = *(const uint64_t *)(uintptr_t)(arr + sids[k] * 8ull);
        if (scr < GUEST_LO || scr + 0x100 >= GUEST_HI) continue;
        uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
        if (st != 1 && st != 2) continue;
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt < GUEST_LO || lyt + 0x20 >= GUEST_HI) continue;
        uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
        bool do_log = true;
        for (int i = 0; i < g_bg_logged_n; i++) if (g_bg_logged_scrs[i] == scr) { do_log = false; break; }
        if (do_log && g_bg_logged_n < 8) g_bg_logged_scrs[g_bg_logged_n++] = scr;
        int visited = 0;
        eui_hide_fullscreen_bg_walk(sids[k], root, root, 0, &visited, do_log);
    }
}

static int eui_button_rect(uint32_t sid, uint64_t hb, float *bx0, float *by0, float *bx1, float *by1,
                           float *spoof_x, float *spoof_y) {
    uint64_t hit_pane = *(const uint64_t *)(uintptr_t)(hb + 0x58);
    float hx0, hy0, hx1, hy1, hcx, hcy;
    if (!eui_pane_rect(hit_pane, &hx0, &hy0, &hx1, &hy1, &hcx, &hcy)) return 0;
    *spoof_x = hcx;
    *spoof_y = hcy;

    if (hx1 >= -650.0f && hx0 <= 650.0f && hy1 >= -370.0f && hy0 <= 370.0f &&
        (hx1 - hx0) >= 20.0f && (hy1 - hy0) >= 16.0f) {
        *bx0 = hx0; *by0 = hy0; *bx1 = hx1; *by1 = hy1;
        return 1;
    }
    if (sid == 1 && hcx > 650.0f && hcy <= 20.0f && hcy >= -260.0f) {
        *bx0 = 330.0f; *bx1 = 625.0f;
        *by0 = hcy - 19.5f; *by1 = hcy + 19.5f;
        return 3;
    }
    uint64_t layout = *(const uint64_t *)(uintptr_t)(hb + 0x20);
    if (layout >= GUEST_LO && layout + 0x20 < GUEST_HI) {
        uint64_t root = *(const uint64_t *)(uintptr_t)(layout + 0x18);
        float rx0, ry0, rx1, ry1;
        if (eui_pane_rect(root, &rx0, &ry0, &rx1, &ry1, NULL, NULL) &&
            rx1 >= -650.0f && rx0 <= 650.0f && ry1 >= -370.0f && ry0 <= 370.0f &&
            (rx1 - rx0) >= 20.0f && (rx1 - rx0) <= 620.0f &&
            (ry1 - ry0) >= 16.0f && (ry1 - ry0) <= 180.0f) {
            *bx0 = rx0; *by0 = ry0; *bx1 = rx1; *by1 = ry1;
            return 2;
        }
    }
    return 0;
}

static void eui_cap_dump_pane(FILE *f, uint64_t pane, int depth, int *cnt) {
    if (depth > 8 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return;
       float _cw = *(const float *)(uintptr_t)(pane + 0x50);
       float _ch = *(const float *)(uintptr_t)(pane + 0x54);
       bool _big = (isfinite(_cw) && isfinite(_ch) && fabsf(_cw) >= 480.0f && fabsf(_ch) >= 280.0f);
       if (*cnt >= 220 && !_big) return;
    (*cnt)++;
    float w = *(const float *)(uintptr_t)(pane + 0x50);
    float h = *(const float *)(uintptr_t)(pane + 0x54);
    float m00 = *(const float *)(uintptr_t)(pane + 0x70), tx = *(const float *)(uintptr_t)(pane + 0x7c);
    float m11 = *(const float *)(uintptr_t)(pane + 0x84), ty = *(const float *)(uintptr_t)(pane + 0x8c);
    uint8_t fl = *(const uint8_t *)(uintptr_t)(pane + 0x58);
    uint8_t al = *(const uint8_t *)(uintptr_t)(pane + 0x59);
    uint8_t ga = *(const uint8_t *)(uintptr_t)(pane + 0x5a);
    char pnm[32]; eui_find_pane_name(pane, pnm);
    if ((fl & 1u) && (al > 0 || depth <= 2)) {
        for (int k = 0; k < depth; k++) fputs("  ", f);
        fprintf(f, "pane=%llx name=%-24s wh=(%.0f,%.0f) pos=(%.0f,%.0f) sc=(%.2f,%.2f) fl=0x%02x a=%u/%u\n",
                (unsigned long long)pane, pnm, w, h, tx, ty, m00, m11, fl, al, ga);
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        eui_cap_dump_pane(f, link - 0x08, depth + 1, cnt);
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
}

static void eui_cap_scan_textures(FILE *f, uint64_t scr) {
    // Scan the screen's BNTX/bflyt resource buffer if accessible via Layout -> ResourceAccessor
    uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
    if (lyt < GUEST_LO || lyt + 0x50 >= GUEST_HI) return;
    // Check first 8 pointers in Layout for any BNTX / bflim / png / tga / sblarc strings
    int found = 0;
    for (int off = 0x10; off <= 0x48 && found < 24; off += 8) {
        uint64_t ptr = *(const uint64_t *)(uintptr_t)(lyt + off);
        if (ptr < GUEST_LO || ptr + 0x400 >= GUEST_HI) continue;
        const uint8_t *p = (const uint8_t *)(uintptr_t)ptr;
        if (memcmp(p, "FLYT", 4) == 0 || memcmp(p, "BNTX", 4) == 0) {
            fprintf(f, "  [res_blob] lyt+0x%x -> %.4s @ %llx\n", off, (const char *)p, (unsigned long long)ptr);
            found++;
        }
    }
}

static void eui_check_capture_dump(uint64_t pf) {
    extern bool dt_screen_cap_take(void);
    extern void dt_screen_cap_set_toast(const char *msg);
    extern int framepace_slate_tab_190(void);
    extern bool framepace_paused(void);
    if (!dt_screen_cap_take()) return;

    const char *root_dir = "/storage/emulated/0/Download/BOTWRecompHotfix/captures";
    mkdir(root_dir, 0755);
    char cap_dir[256], rep_path[300], toast[64];
    time_t ts = time(NULL);
    snprintf(cap_dir, sizeof cap_dir, "%s/cap_%lld", root_dir, (long long)ts);
    mkdir(cap_dir, 0755);
    snprintf(rep_path, sizeof rep_path, "%s/capture_report.txt", cap_dir);
    FILE *f = fopen(rep_path, "w");
    if (!f) { dt_screen_cap_set_toast("CAPTURE FAILED"); return; }

    fprintf(f, "=== BOTWRecompAndroid Screen Capture (pf=%llu, ts=%lld) ===\n",
            (unsigned long long)pf, (long long)ts);
    fprintf(f, "paused=%d slate_tab=%d pause_scr=%llx\n",
            framepace_paused() ? 1 : 0, framepace_slate_tab_190(), (unsigned long long)g_pause_scr_190);
    if (g_pause_scr_190 >= GUEST_LO && g_pause_scr_190 + 0x3c00 < GUEST_HI) {
        fprintf(f, "PauseMenu: tab(0x3a48)=%u cat(0x3a10)=%u page(0x365c)=%u\n",
                *(const uint32_t *)(uintptr_t)(g_pause_scr_190 + 0x3a48),
                *(const uint32_t *)(uintptr_t)(g_pause_scr_190 + 0x3a10),
                *(const uint32_t *)(uintptr_t)(g_pause_scr_190 + 0x365c));
    }

    uint64_t sm_ptr = MAIN_BASE + 0x1e374b8ull;
    uint64_t sm = (sm_ptr >= GUEST_LO && sm_ptr + 8 < GUEST_HI) ? *(const uint64_t *)(uintptr_t)sm_ptr : 0;
    if (sm >= GUEST_LO && sm + 0x38 < GUEST_HI) {
        uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
        uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
        if (cnt > 120) cnt = 120;
        for (uint32_t sid = 0; sid < cnt; sid++) {
            if (arr < GUEST_LO || arr + sid * 8 + 8 >= GUEST_HI) break;
            uint64_t scr = *(const uint64_t *)(uintptr_t)(arr + sid * 8ull);
            if (scr < GUEST_LO || scr + 0x1cf0 >= GUEST_HI) continue;
            uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
            if (st != 1 && st != 2) continue;
            uint8_t f104 = *(const uint8_t *)(uintptr_t)(scr + 0x104);
            uint8_t f1ce0 = *(const uint8_t *)(uintptr_t)(scr + 0x1ce0);
            fprintf(f, "\n--- SCREEN sid=%u state=%u scr=%llx f104=%u f1ce0=%u ---\n",
                    sid, st, (unsigned long long)scr, f104, f1ce0);
            eui_cap_scan_textures(f, scr);
            // Dump HitMgr buttons
            uint64_t hm = *(const uint64_t *)(uintptr_t)(scr + 0x38);
            if (hm >= GUEST_LO && hm + 0x40 < GUEST_HI) {
                uint64_t head = hm + 0x8, pend = *(const uint64_t *)(uintptr_t)(hm + 0x10);
                if (pend != head && pend >= GUEST_LO && pend < GUEST_HI) {
                    uint64_t cur = head; int bi = 0;
                    for (int g = 0; g < 128; g++) {
                        uint64_t nxt = *(const uint64_t *)(uintptr_t)cur;
                        if (!nxt || nxt == head || nxt < GUEST_LO || nxt + 0x60 >= GUEST_HI) break;
                        uint64_t hb = nxt - 0x8;
                        uint16_t fl = *(const uint16_t *)(uintptr_t)(hb + 0x3a);
                        float bx0, by0, bx1, by1, sx, sy;
                        int md = eui_button_rect(sid, hb, &bx0, &by0, &bx1, &by1, &sx, &sy);
                        if (md > 0 && bi < 48) {
                            fprintf(f, "  [BTN %2d] hb=%llx fl=0x%04x bit4=%d m=%d rect=(%.0f..%.0f, %.0f..%.0f) spoof=(%.0f,%.0f)\n",
                                    bi++, (unsigned long long)hb, fl, (fl & 0x10) ? 1 : 0, md, bx0, bx1, by0, by1, sx, sy);
                        }
                        if (nxt == pend) break;
                        cur = nxt;
                    }
                }
            }
            // Dump Pane tree for non-trivial screens (especially Pause, Map, Album, Compendium, Shop, Talk, Options)
            uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
            if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
                uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
                int pcnt = 0;
                eui_cap_dump_pane(f, root, 0, &pcnt);
            }
        }
    }
    fclose(f);
    snprintf(toast, sizeof toast, "CAPTURED: cap_%lld", (long long)ts);
    dt_screen_cap_set_toast(toast);
    LOG("[capture] saved %s\n", rep_path);
}

static bool eui_is_world_hud_sid(uint32_t sid) {
    return sid == 0 || sid == 2 || sid == 3 || sid == 12 || sid == 13 ||
           sid == 29 || sid == 30 || sid == 37 || sid == 45 ||
           sid == 68 || sid == 78 || sid == 82 || sid == 84;
}

static bool eui_is_non_closable_sid(uint32_t sid) {
    if (eui_is_world_hud_sid(sid)) return true;
    // Exclude Title(1), GameOver(4), Talk/Dialog(17,18,74,76), Tutorial(41),
    // Slate/Pause/Map(31..34,42,46,47), and Cutscene/Demo(69,75,86,89).
    return sid == 1 || sid == 4 ||
           sid == 11 || sid == 17 || sid == 18 || sid == 41 || sid == 51 || sid == 74 || sid == 76 ||
           sid == 31 || sid == 32 || sid == 33 || sid == 34 ||
           sid == 42 || sid == 46 || sid == 47 ||
           sid == 69 || sid == 75 || sid == 86 || sid == 89;
}

static void eui_sync_pause_and_link_yaw(void) {
    extern bool framepace_screen_active_190(int sid);
    extern void dt_native_set_pause_live(int vis_tab, int inv_cat, int inv_page);
    extern bool dt_native_get_link_rot(float *out_deg);

    {
        extern void dt_native_set_comp_cat(int cat);
        int ccat_val = -1;
        if (framepace_screen_active_190(33)) {
            uint64_t holder = *(const uint64_t *)(uintptr_t)(MAIN_BASE + 0x1d66d58ull);
            uint64_t mgr = (holder >= GUEST_LO && holder + 8 < GUEST_HI) ? *(const uint64_t *)(uintptr_t)holder : 0;
            if (mgr >= GUEST_LO && mgr + 0x40 < GUEST_HI) {
                uint32_t cnt = *(const uint32_t *)(uintptr_t)(mgr + 0x28);
                uint64_t arr = *(const uint64_t *)(uintptr_t)(mgr + 0x30);
                if (arr >= GUEST_LO && cnt > 33 && cnt < 128 && arr + 34 * 8 < GUEST_HI) {
                    uint64_t cscr = *(const uint64_t *)(uintptr_t)(arr + 33 * 8);
                    if (cscr >= GUEST_LO && cscr + 0x3680 < GUEST_HI && *(const uint8_t *)(uintptr_t)(cscr + 0xfe) == 2) {
                        uint64_t gctrl = *(const uint64_t *)(uintptr_t)(cscr + 0x3670);
                        if (gctrl >= GUEST_LO && gctrl + 0x2ec < GUEST_HI) {
                            uint32_t cc = *(const uint32_t *)(uintptr_t)(gctrl + 0x2e4);
                            if (cc <= 4) ccat_val = (int)cc;
                        }
                    }
                }
            }
        }
        dt_native_set_comp_cat(ccat_val);
        // Sync Compendium Sensor+ mode, Detail Card state (33 & Album 32), entry-registered targetability, and clear 0x1e2bc50 on tab jump
        int c_sensor = 0, c_detail = 0, a_detail = 0, s_lock = 0, has_sp = 0, c_can_tgt = 0;
        if (g_game_version == 190 && MAIN_BASE) {
            extern int dt_native_peek_slate_target(void), dt_native_peek_pause_target(void);
            uint64_t pb_mode_addr = MAIN_BASE + 0x1e2bc50ull;
            if ((dt_native_peek_slate_target() >= 0 || dt_native_peek_pause_target() >= 0) &&
                pb_mode_addr >= GUEST_LO && pb_mode_addr + 4 < GUEST_HI &&
                *(const uint32_t *)(uintptr_t)pb_mode_addr == 3u) {
                *(uint32_t *)(uintptr_t)pb_mode_addr = 0u;
            }
            if (framepace_screen_active_190(33)) {
                if (pb_mode_addr >= GUEST_LO && pb_mode_addr + 4 < GUEST_HI) {
                    if (*(const uint32_t *)(uintptr_t)pb_mode_addr == 3u) c_sensor = 1;
                }
                uint64_t holder = *(const uint64_t *)(uintptr_t)(MAIN_BASE + 0x1d66d58ull);
                uint64_t mgr = (holder >= GUEST_LO && holder + 8 < GUEST_HI) ? *(const uint64_t *)(uintptr_t)holder : 0;
                if (mgr >= GUEST_LO && mgr + 0x40 < GUEST_HI) {
                    uint32_t cnt = *(const uint32_t *)(uintptr_t)(mgr + 0x28);
                    uint64_t arr = *(const uint64_t *)(uintptr_t)(mgr + 0x30);
                    if (arr >= GUEST_LO && cnt > 33 && cnt < 128 && arr + 34 * 8 < GUEST_HI) {
                        uint64_t cscr = *(const uint64_t *)(uintptr_t)(arr + 33 * 8);
                        if (cscr >= GUEST_LO && cscr + 0x3650 < GUEST_HI) {
                            uint64_t anim = *(const uint64_t *)(uintptr_t)(cscr + 0x3640);
                            if (anim >= GUEST_LO && anim + 0x28 < GUEST_HI) {
                                float af = *(const float *)(uintptr_t)(anim + 0x20);
                                if (isfinite(af) && af > 0.01f) c_detail = 1;
                            }
                            if (c_detail) {
                                c_can_tgt = 1;
                            } else if (cscr + 0x3678 < GUEST_HI) {
                                uint64_t gctrl = *(const uint64_t *)(uintptr_t)(cscr + 0x3670);
                                if (gctrl >= GUEST_LO && gctrl + 0x2f8 < GUEST_HI) {
                                    int32_t gcat = *(const int32_t *)(uintptr_t)(gctrl + 0x2e4);
                                    int32_t git  = *(const int32_t *)(uintptr_t)(gctrl + 0x2ec);
                                    if (gcat >= 0 && gcat < 5 && git >= 0) {
                                        uint64_t base_addr = MAIN_BASE + 0x1e2afc8ull + (uint64_t)gcat * 4ull;
                                        if (base_addr >= GUEST_LO && base_addr + 4 < GUEST_HI) {
                                            uint32_t eidx = *(const uint32_t *)(uintptr_t)base_addr + (uint32_t)git;
                                            uint64_t reg_addr = MAIN_BASE + 0x1e2afe4ull + (uint64_t)eidx;
                                            if (eidx < 500u && reg_addr >= GUEST_LO && reg_addr + 1 < GUEST_HI &&
                                                *(const uint8_t *)(uintptr_t)reg_addr != 0u) {
                                                c_can_tgt = 1;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (framepace_screen_active_190(32)) {
                uint64_t holder = *(const uint64_t *)(uintptr_t)(MAIN_BASE + 0x1d66d58ull);
                uint64_t mgr = (holder >= GUEST_LO && holder + 8 < GUEST_HI) ? *(const uint64_t *)(uintptr_t)holder : 0;
                if (mgr >= GUEST_LO && mgr + 0x40 < GUEST_HI) {
                    uint32_t cnt = *(const uint32_t *)(uintptr_t)(mgr + 0x28);
                    uint64_t arr = *(const uint64_t *)(uintptr_t)(mgr + 0x30);
                    if (arr >= GUEST_LO && cnt > 32 && cnt < 128 && arr + 33 * 8 < GUEST_HI) {
                        uint64_t ascr = *(const uint64_t *)(uintptr_t)(arr + 32 * 8);
                        if (ascr >= GUEST_LO && ascr + 0x3658 < GUEST_HI) {
                            uint64_t anim = *(const uint64_t *)(uintptr_t)(ascr + 0x3648);
                            if (anim >= GUEST_LO && anim + 0x28 < GUEST_HI) {
                                float af = *(const float *)(uintptr_t)(anim + 0x20);
                                if (isfinite(af) && af > 0.01f) a_detail = 1;
                            }
                        }
                    }
                }
            }
            if (framepace_screen_active_190(33) && framepace_screen_active_190(44)) {
                uint64_t holder = *(const uint64_t *)(uintptr_t)(MAIN_BASE + 0x1d66d58ull);
                uint64_t mgr = (holder >= GUEST_LO && holder + 8 < GUEST_HI) ? *(const uint64_t *)(uintptr_t)holder : 0;
                if (mgr >= GUEST_LO && mgr + 0x40 < GUEST_HI) {
                    uint32_t cnt = *(const uint32_t *)(uintptr_t)(mgr + 0x28);
                    uint64_t arr = *(const uint64_t *)(uintptr_t)(mgr + 0x30);
                    if (arr >= GUEST_LO && cnt > 44 && cnt < 128 && arr + 45 * 8 < GUEST_HI) {
                        uint64_t sscr = *(const uint64_t *)(uintptr_t)(arr + 44 * 8);
                        if (sscr >= GUEST_LO && sscr + 0x3828 < GUEST_HI) {
                            uint32_t lk = *(const uint32_t *)(uintptr_t)(sscr + 0x3820);
                            if (lk == 11u) s_lock = 1;
                        }
                    }
                }
            }
            uint64_t mm_ptr = MAIN_BASE + 0x1e17ef8ull;
            if (mm_ptr >= GUEST_LO && mm_ptr + 8 < GUEST_HI) {
                uint64_t mm = *(const uint64_t *)(uintptr_t)mm_ptr;
                if (mm >= GUEST_LO && mm + 0x38b0 < GUEST_HI) {
                    if (*(const int32_t *)(uintptr_t)(mm + 0x38a4) == 1) has_sp = 1;
                }
            }
        }
        extern void dt_native_sync_slate_flags_internal(int cs, int cd, int ad, int sl, int sp, int ct);
        dt_native_sync_slate_flags_internal(c_sensor, c_detail, a_detail, s_lock, has_sp, has_sp && c_can_tgt ? 1 : 0);
    }
    bool pause_up = framepace_screen_active_190(46) || framepace_screen_active_190(47);
    // Native blurred gameplay snapshot preserved (do not hide N_Capture_00)
    extern bool widescreen_is_scope_active(void);
    if (pause_up || framepace_screen_active_190(4) || widescreen_is_scope_active() ||
        framepace_screen_active_190(44) || framepace_screen_active_190(45) ||
        framepace_screen_active_190(31) || framepace_screen_active_190(32) || framepace_screen_active_190(33) || framepace_screen_active_190(34) || framepace_screen_active_190(42) ||
        framepace_screen_active_190(19) || framepace_screen_active_190(20) ||
        framepace_screen_active_190(21) || framepace_screen_active_190(23) ||
        framepace_screen_active_190(52) || framepace_screen_active_190(55) || framepace_screen_active_190(56))
        eui_hide_rstick_guides();
    if (!native_want_sid30_sheikah_bg_190()) sid30_force_hide_cached();

    if (!pause_up) {
        __atomic_store_n(&g_native_pause_settled, 0, __ATOMIC_RELEASE);
    }
    if (pause_up && g_pause_scr_190 >= GUEST_LO && g_pause_scr_190 + 0x3c00 < GUEST_HI) {
        uint32_t eng  = *(const uint32_t *)(uintptr_t)(g_pause_scr_190 + 0x3a48);
        uint32_t nxt  = *(const uint32_t *)(uintptr_t)(g_pause_scr_190 + 0x3a4c);
        int settled = (eng <= 2 && (nxt > 2 || eng == nxt)) ? 1 : 0;
        __atomic_store_n(&g_native_pause_settled, settled, __ATOMIC_RELEASE);
        uint32_t cat  = *(const uint32_t *)(uintptr_t)(g_pause_scr_190 + 0x3a10);
        extern void dt_native_set_log_tab(int tab);
        uint32_t page = *(const uint32_t *)(uintptr_t)(g_pause_scr_190 + 0x365c);
        int ltab_val = -1;
        uint64_t qctrl = *(const uint64_t *)(uintptr_t)(g_pause_scr_190 + 0x3bb0);
        if (qctrl >= GUEST_LO && qctrl + 0x310 < GUEST_HI) {
            uint64_t qbar = *(const uint64_t *)(uintptr_t)(qctrl + 0x300);
            uint32_t lt = (qbar >= GUEST_LO && qbar + 0x2ec < GUEST_HI)
                          ? *(const uint32_t *)(uintptr_t)(qbar + 0x2e4)
                          : *(const uint32_t *)(uintptr_t)(qctrl + 0x308);
            if (lt <= 3) ltab_val = (int)lt;
        }
        int vis = (eng == 2) ? 0 : (eng == 0) ? 1 : (eng == 1) ? 2 : -1;
        dt_native_set_pause_live(vis, (cat <= 6) ? (int)cat : -1, (page < 64) ? (int)page : -1);
        dt_native_set_log_tab(ltab_val);

        uint64_t yaw_addr = MAIN_BASE + 0x1e15fa8ull;
        if (yaw_addr >= GUEST_LO && yaw_addr + 8 < GUEST_HI) {
            float *y0 = (float *)(uintptr_t)yaw_addr;
            float *y1 = (float *)(uintptr_t)(yaw_addr + 4);
            if (!g_link_yaw_saved && isfinite(*y0) && isfinite(*y1)) {
                g_link_yaw_orig0 = *y0;
                g_link_yaw_orig1 = *y1;
                g_link_yaw_saved = true;
            }
            float ddeg = 0.0f;
            if (g_link_yaw_saved && dt_native_get_link_rot(&ddeg)) {
                *y0 = g_link_yaw_orig0 + ddeg;
                *y1 = g_link_yaw_orig1 + ddeg;
            }
        }
    } else if (!pause_up && g_link_yaw_saved) {
        uint64_t yaw_addr = MAIN_BASE + 0x1e15fa8ull;
        if (yaw_addr >= GUEST_LO && yaw_addr + 8 < GUEST_HI) {
            *(float *)(uintptr_t)yaw_addr = g_link_yaw_orig0;
            *(float *)(uintptr_t)(yaw_addr + 4) = g_link_yaw_orig1;
        }
        g_link_yaw_saved = false;
    }
}

typedef struct { uint64_t pane; uint8_t fl, al, ga; } ScPaneBak;
static ScPaneBak        g_sc_bak[1024];
static int              g_sc_bak_n = 0;
static bool             g_sc_logged = false;
static pthread_mutex_t  g_sc_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint64_t         g_sc_skip_children_scr = 0;

static bool sc_is_capture_pane(uint64_t pane, const char *pnm) {
    (void)pane;
    // Keep ONLY the frozen 3D world snapshot panes; explicitly hide N_CaptureText_00,
    // N_CaptureTextBlur_00 (the 270x180 floating blur box), P_Grad_00, and N_All_00!
    return (!strncmp(pnm, "N_CaptureBG", 11) || !strncmp(pnm, "P_Capture_", 10));
}

static bool sc_subtree_has_capture(uint64_t pane, int depth, int *vis) {
    if (depth > 8 || *vis >= 260 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return false;
    (*vis)++;
    char pnm[32];
    eui_find_pane_name(pane, pnm);
    if (sc_is_capture_pane(pane, pnm)) return true;
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        if (sc_subtree_has_capture(link - 0x08, depth + 1, vis)) return true;
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
    return false;
}

static void sc_record_and_hide(uint64_t pane) {
    // Only clear visibility bit on top-level non-capture branch roots; NEVER touch al/ga or N_All_00 children
    for (int i = 0; i < g_sc_bak_n; i++) {
        if (g_sc_bak[i].pane == pane) {
            *(uint8_t *)(uintptr_t)(pane + 0x58) &= (uint8_t)~1u;
            return;
        }
    }
    if (g_sc_bak_n < (int)(sizeof(g_sc_bak) / sizeof(g_sc_bak[0]))) {
        g_sc_bak[g_sc_bak_n++] = (ScPaneBak){
            pane,
            *(const uint8_t *)(uintptr_t)(pane + 0x58),
            *(const uint8_t *)(uintptr_t)(pane + 0x59),
            *(const uint8_t *)(uintptr_t)(pane + 0x5a)
        };
    }
    *(uint8_t *)(uintptr_t)(pane + 0x58) &= (uint8_t)~1u;
}

static void sc_hide_non_capture_walk(uint64_t pane, uint64_t root, int depth, int *vis, bool do_log) {
    if (depth > 2 || *vis >= 64 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return;
    (*vis)++;
    char pnm[32];
    eui_find_pane_name(pane, pnm);
    if (do_log && depth <= 2) {
        float w = *(const float *)(uintptr_t)(pane + 0x50);
        float h = *(const float *)(uintptr_t)(pane + 0x54);
        LOG("[sc-pane] d=%d name=%s wh=(%.0f,%.0f) fl=0x%02x\n",
            depth, pnm, w, h, *(const uint8_t *)(uintptr_t)(pane + 0x58));
    }
    if (pane != root) {
        if (sc_is_capture_pane(pane, pnm)) return;  // Keep frozen 3D world snapshot 100% intact!
        int chk = 0;
        if (!sc_subtree_has_capture(pane, depth, &chk)) {
            sc_record_and_hide(pane);
            return;
        }
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        sc_hide_non_capture_walk(link - 0x08, root, depth + 1, vis, do_log);
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
}

static void sc_restore_all(void) {
    for (int i = 0; i < g_sc_bak_n; i++) {
        uint64_t p = g_sc_bak[i].pane;
        if (p >= GUEST_LO && p + 0x60 < GUEST_HI) {
            char pnm[32];
            eui_find_pane_name(p, pnm);
            // Restore visibility bit only (never overwrite live .bflan al/ga for Weapons/Bows/Arrows/Shields)
            if (!strcmp(pnm, "P_Grad_00") || !strcmp(pnm, "N_All_00") ||
                !strcmp(pnm, "N_CaptureText_00") || !strcmp(pnm, "N_CaptureTextBlur_00")) {
                *(uint8_t *)(uintptr_t)(p + 0x58) |= 1u;
            } else {
                *(uint8_t *)(uintptr_t)(p + 0x58) =
                    (*(const uint8_t *)(uintptr_t)(p + 0x58) & (uint8_t)~1u) | (g_sc_bak[i].fl & 1u);
            }
        }
    }
    g_sc_bak_n = 0;
}

static bool g_sc_latch_hide = false;
static int  g_sc_unhide_delay = 0;

static void eui_sync_rune_shortcut_hide(void) {
    extern bool custom_hud_rune_fan_open(void);
    extern bool framepace_paused(void);

    if (g_game_version != 190 || !MAIN_BASE) return;
    bool want_hide = custom_hud_rune_fan_open();
    bool paused = framepace_paused();

    // Locate MainShortCut_00Screen first so we know whether Mode 4 (Runes) is still active
    uint64_t sc_scr = 0;
    int32_t sc_mode = -1;
    uint64_t sm_ptr = MAIN_BASE + 0x1e374b8ull;
    if (sm_ptr >= GUEST_LO && sm_ptr + 8 < GUEST_HI) {
        uint64_t sm = *(const uint64_t *)(uintptr_t)sm_ptr;
        if (sm >= GUEST_LO && sm + 0x38 < GUEST_HI) {
            uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
            uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
            if (cnt == 0 || cnt > 120) cnt = 120;
            if (arr >= GUEST_LO && arr + cnt * 8ull < GUEST_HI) {
                uint64_t sc_vt = MAIN_BASE + 0x1cf51d8ull;
                for (uint32_t sid = 0; sid < cnt; sid++) {
                    uint64_t scr = *(const uint64_t *)(uintptr_t)(arr + sid * 8ull);
                    if (scr < GUEST_LO || scr + 0x100 >= GUEST_HI) continue;
                    if (*(const uint64_t *)(uintptr_t)scr != sc_vt) continue;
                    uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
                    if (st == 1 || st == 2) {
                        sc_scr = scr;
                        if (scr + 0x3740 < GUEST_HI)
                            sc_mode = *(const int32_t *)(uintptr_t)(scr + 0x3738);
                    }
                    break;
                }
            }
        }
    }

    pthread_mutex_lock(&g_sc_mtx);
    bool non_rune_picker = (sc_scr != 0 && sc_mode >= 0 && sc_mode <= 3);
    // MainShortCut_00 stays st==2 in live gameplay; only treat sc_mode==4/<0 as active rune hide while paused!
    bool rune_or_closing = (sc_scr != 0 && paused && (sc_mode == 4 || sc_mode < 0));
    if (want_hide || (g_sc_latch_hide && rune_or_closing)) {
        g_sc_latch_hide = true;
        g_sc_unhide_delay = 18;
    }
    if (!g_sc_latch_hide && g_sc_bak_n == 0) {
        pthread_mutex_unlock(&g_sc_mtx);
        return;
    }
    // Restore immediately ONLY for Weapon/Bow/Arrow/Shield pickers (mode 0..3) or non-shortcut pause menus
    if (!want_hide && (non_rune_picker || (paused && !rune_or_closing))) {
        if (g_sc_bak_n > 0) sc_restore_all();
        g_sc_latch_hide = false;
        g_sc_unhide_delay = 0;
        g_sc_skip_children_scr = 0;
        pthread_mutex_unlock(&g_sc_mtx);
        return;
    }
    // Never count down or unhide while MainShortCut_00 is still open/closing (st == 1 || st == 2)
    if (!want_hide && !paused && !rune_or_closing) {
        if (g_sc_unhide_delay > 0) {
            g_sc_unhide_delay--;
        } else {
            if (g_sc_bak_n > 0) sc_restore_all();
            g_sc_latch_hide = false;
            g_sc_skip_children_scr = 0;
            pthread_mutex_unlock(&g_sc_mtx);
            return;
        }
    }
    if (rune_or_closing) {
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(sc_scr + 0x30);
        if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
            uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
            if (root >= GUEST_LO && root + 0x60 < GUEST_HI) {
                int vis = 0;
                bool do_log = !g_sc_logged;
                g_sc_logged = true;
                sc_hide_non_capture_walk(root, root, 0, &vis, do_log);
            }
        }
    }
    pthread_mutex_unlock(&g_sc_mtx);
}

static uint64_t g_sid30_root_cache = 0;
uint64_t g_sid30_root_cache_ref(uint64_t r) { if (r) g_sid30_root_cache = r; return g_sid30_root_cache; }

static int g_sid30_latch_pause_eng = -1;
void sid30_latch_pause_eng_190(int eng) { g_sid30_latch_pause_eng = eng; }

static int native_live_pause_eng_190(void) {
    if (g_game_version != 190 || !MAIN_BASE) return -1;
    uint64_t scr = 0;
    uint64_t sm_ptr = MAIN_BASE + 0x1d66d58ull;
    if (sm_ptr >= GUEST_LO && sm_ptr + 8 < GUEST_HI) {
        uint64_t holder = *(const uint64_t *)(uintptr_t)sm_ptr;
        if (holder >= GUEST_LO && holder + 8 < GUEST_HI) {
            uint64_t sm = *(const uint64_t *)(uintptr_t)holder;
            if (sm >= GUEST_LO && sm + 0x38 < GUEST_HI) {
                uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
                uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
                if (cnt > 46 && arr >= GUEST_LO && arr + 47 * 8ull < GUEST_HI) {
                    uint64_t s46 = *(const uint64_t *)(uintptr_t)(arr + 46 * 8ull);
                    if (s46 >= GUEST_LO && s46 + 0x3a60 < GUEST_HI) {
                        uint8_t st = *(const uint8_t *)(uintptr_t)(s46 + 0xfe);
                        if (st == 1 || st == 2) scr = s46;
                    }
                }
            }
        }
    }
    if (!scr && g_pause_scr_190 >= GUEST_LO && g_pause_scr_190 + 0x3a60 < GUEST_HI) {
        uint8_t st = *(const uint8_t *)(uintptr_t)(g_pause_scr_190 + 0xfe);
        if (st == 1 || st == 2) scr = g_pause_scr_190;
    }
    if (!scr) return -1;
    uint32_t eng = *(const uint32_t *)(uintptr_t)(scr + 0x3a48);
    uint32_t nxt = *(const uint32_t *)(uintptr_t)(scr + 0x3a4c);
    // eng (+0x3a48) is authoritative on open (nxt can stay stale 0=Inv for 2-3 frames after Runes -> System/Log!)
    if (eng <= 2) return (int)eng;
    if (nxt <= 2) return (int)nxt;
    return -1;
}

static bool native_want_sid30_sheikah_bg_190(void) {
    extern bool framepace_paused(void), framepace_screen_active_190(int);
    extern bool widescreen_is_title_active(void);
    extern int framepace_slate_tab_190(void);
    extern int dt_native_get_pause_tab(void), dt_native_peek_pause_target(void), dt_native_peek_slate_target(void);
    if (!framepace_paused() || widescreen_is_title_active() || framepace_screen_active_190(4)) {
        g_sid30_latch_pause_eng = -1;
        return false;
    }
    int stgt = dt_native_peek_slate_target();
    int ptgt = dt_native_peek_pause_target();
    if (ptgt >= 0 && ptgt <= 2) g_sid30_latch_pause_eng = ptgt;
    if (stgt >= 0) g_sid30_latch_pause_eng = -1;

    // Immediate decision on pending PauseMenu transition (covers any 1-frame gap between sid=44 close & sid=46 open)
    if (ptgt == 1 || ptgt == 2) return true;
    if (ptgt == 0) return false;

    if (framepace_screen_active_190(34) && framepace_screen_active_190(44)) {
        return true;
    }
    if (framepace_screen_active_190(42)) {
        return (stgt == 0 || stgt == 2 || stgt == 3);
    }
    // Classic Sheikah Slate screens: Runes (31), Album (32), Compendium (33)
    if (framepace_screen_active_190(31) || framepace_screen_active_190(32) || framepace_screen_active_190(33))
        return true;
    if (framepace_screen_active_190(44)) {
        if (stgt == 1) return false;
        if (stgt == 0 || stgt == 2 || stgt == 3) return true;
        return framepace_slate_tab_190() != 1;
    }
    // In-game Saves / Load / Options / Ability Controls / DLC while paused
    if (framepace_screen_active_190(55) || framepace_screen_active_190(56) ||
        framepace_screen_active_190(52) || framepace_screen_active_190(53) ||
        framepace_screen_active_190(23))
        return true;
    // PauseMenu (sid=46/47): read live eng/nxt directly from ScreenMgr (zero lag before 68/HitMgr runs!)
    if (framepace_screen_active_190(46) || framepace_screen_active_190(47)) {
        int live_eng = native_live_pause_eng_190();  // 0=Inv, 1=Sys, 2=Log
        if (live_eng >= 0) {
            g_sid30_latch_pause_eng = live_eng;
            return (live_eng == 1 || live_eng == 2);
        }
        if (g_sid30_latch_pause_eng >= 0) return (g_sid30_latch_pause_eng == 1 || g_sid30_latch_pause_eng == 2);
        int ptab = dt_native_get_pause_tab();  // 0=Log, 1=Inv, 2=Sys
        return (ptab == 0 || ptab == 2);
    }
    // Bridge any 1-frame transition gap after ptgt was consumed before sid=46 becomes active
    if (g_sid30_latch_pause_eng == 1 || g_sid30_latch_pause_eng == 2) return true;
    return false;
}

static bool sid30_is_bg_or_border_name(const char *pnm) {
    return !strcmp(pnm, "W_Shadow_00") || !strcmp(pnm, "N_InOut_00") || !strcmp(pnm, "N_Bg_00") ||
           !strcmp(pnm, "P_BG_02") || !strcmp(pnm, "P_BG_03") || !strcmp(pnm, "P_Abstract_05") ||
           !strcmp(pnm, "Pa_ScanningLine_00") || !strcmp(pnm, "P_ScanningLine_00") ||
           !strncmp(pnm, "P_Wall", 6) || !strncmp(pnm, "P_Moya", 6) ||
           !strcmp(pnm, "T_DecoU_00") || !strcmp(pnm, "T_DecoD_00");
}

static void sid30_force_hide_walk(uint64_t pane, uint64_t root, int depth) {
    if (depth > 8 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return;
    if (pane != root) {
        char pnm[32];
        eui_find_pane_name(pane, pnm);
        if (sid30_is_bg_or_border_name(pnm)) {
            *(uint8_t *)(uintptr_t)(pane + 0x58) &= (uint8_t)~1u;
            *(uint8_t *)(uintptr_t)(pane + 0x59) = 0;
            *(uint8_t *)(uintptr_t)(pane + 0x5a) = 0;
            return;
        }
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        sid30_force_hide_walk(link - 0x08, root, depth + 1);
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
}

static void sid30_force_hide_cached(void) {
    if (g_sid30_root_cache >= GUEST_LO && g_sid30_root_cache + 0x98 < GUEST_HI) {
        sid30_force_hide_walk(g_sid30_root_cache, g_sid30_root_cache, 0);
    }
}

static void sid30_apply_sheikah_bg_walk(uint64_t pane, uint64_t root, int depth, bool in_scan) {
    if (depth > 10 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return;
    if (pane == root) {
        g_sid30_root_cache = root;
        *(uint8_t *)(uintptr_t)(root + 0x58) |= 1u;
        if (*(uint8_t *)(uintptr_t)(root + 0x59) == 0) *(uint8_t *)(uintptr_t)(root + 0x59) = 255;
        if (*(uint8_t *)(uintptr_t)(root + 0x5a) == 0) *(uint8_t *)(uintptr_t)(root + 0x5a) = 255;
    } else {
        char pnm[32];
        eui_find_pane_name(pane, pnm);
        uint8_t *fl = (uint8_t *)(uintptr_t)(pane + 0x58);
        uint8_t *al = (uint8_t *)(uintptr_t)(pane + 0x59);
        uint8_t *ga = (uint8_t *)(uintptr_t)(pane + 0x5a);
        if (!strcmp(pnm, "W_Shadow_00")) {
            *fl &= (uint8_t)~1u;
            *al = 0;
            *ga = 0;
            return;
        }
        if (!strcmp(pnm, "Pa_ScanningLine_00")) {
            // Keep sid=30 strictly to the blue Sheikah backdrop; authentic brown frame renders universally via custom_hud
            *fl &= (uint8_t)~1u;
            *al = 0;
            *ga = 0;
            return;
        } else if (in_scan) {
            if (!strcmp(pnm, "N_CaptureText_01") || !strcmp(pnm, "N_Capture_01") ||
                !strcmp(pnm, "P_Sh_00") || !strcmp(pnm, "P_Text_00") ||
                !strcmp(pnm, "T_Title_00") || !strcmp(pnm, "T_LeftText_00") || !strcmp(pnm, "T_RightText_00") ||
                !strcmp(pnm, "Pa_BtnZL_00") || !strcmp(pnm, "Pa_BtnZR_00")) {
                *fl &= (uint8_t)~1u;
                *al = 0;
                *ga = 0;
                return;
            }
            extern float widescreen_factor(void);
            float g = widescreen_factor();
            float dx2 = (isfinite(g) && g > 1.001f && g < 2.2f) ? (1280.0f * (g - 1.0f)) : 0.0f;
            float orig_w = 0.0f;
            if      (!strcmp(pnm, "P_Alb_02"))    orig_w = 855.0f;
            else if (!strcmp(pnm, "P_Alb_09"))    orig_w = 908.0f;
            else if (!strcmp(pnm, "P_Core_01"))   orig_w = 997.0f;
            else if (!strcmp(pnm, "P_Core_06"))   orig_w = 1098.0f;
            else if (!strcmp(pnm, "P_BlurSh_01")) orig_w = 979.0f;
            else if (!strcmp(pnm, "P_BlurSh_06")) orig_w = 1082.0f;
            else if (!strcmp(pnm, "P_Abst_01"))   orig_w = 979.0f;
            else if (!strcmp(pnm, "P_Abst_06"))   orig_w = 1082.0f;
            else if (!strcmp(pnm, "P_Ind_02"))    orig_w = 832.0f;
            else if (!strcmp(pnm, "P_Ind_08"))    orig_w = 1086.0f;
            if (orig_w > 0.0f) {
                *(float *)(uintptr_t)(pane + 0x50) = orig_w + dx2;
            } else if (dx2 > 0.0f &&
                       (!strcmp(pnm, "P_ScanningLine_00") || !strcmp(pnm, "P_WallU_00") || !strcmp(pnm, "P_WallD_00") ||
                        !strcmp(pnm, "P_MoyaU_00") || !strcmp(pnm, "P_MoyaD_00") ||
                        !strcmp(pnm, "P_MoyaU_01") || !strcmp(pnm, "P_MoyaD_01") ||
                        !strcmp(pnm, "T_DecoU_00") || !strcmp(pnm, "T_DecoD_00"))) {
                *(float *)(uintptr_t)(pane + 0x50) = 1280.0f + dx2 + 64.0f;
            } else if (isfinite(g) && g >= 0.55f && g < 0.999f &&
                       (!strcmp(pnm, "P_WallL_00") || !strcmp(pnm, "P_WallR_00") ||
                        !strcmp(pnm, "P_MoyaL_00") || !strcmp(pnm, "P_MoyaR_00"))) {
                *(float *)(uintptr_t)(pane + 0x54) = fmaxf(720.0f, 720.0f / g + 64.0f);
            }
            if (!strncmp(pnm, "P_Wall", 6) || !strncmp(pnm, "P_Moya", 6) ||
                !strcmp(pnm, "P_ScanningLine_00") || !strcmp(pnm, "T_DecoU_00") || !strcmp(pnm, "T_DecoD_00") ||
                !strncmp(pnm, "N_Wall", 6) || !strncmp(pnm, "N_Moya", 6) || !strncmp(pnm, "N_InOut", 7)) {
                *fl |= 1u;
                if (*al == 0) *al = 255;
                if (*ga == 0) *ga = 255;
            }
        } else if (!strcmp(pnm, "N_InOut_00") || !strcmp(pnm, "N_Bg_00")) {
            *fl |= 1u;
            *al = 255;
            *ga = 255;
            *(float *)(uintptr_t)(pane + 0x30) = 0.0f;
            *(float *)(uintptr_t)(pane + 0x34) = 0.0f;
            *(float *)(uintptr_t)(pane + 0x48) = 1.0f;
            *(float *)(uintptr_t)(pane + 0x4c) = 1.0f;
        } else if (!strcmp(pnm, "P_BG_02") || !strcmp(pnm, "P_BG_03") || !strcmp(pnm, "P_Abstract_05")) {
            extern float widescreen_factor(void);
            float g = widescreen_factor();
            if (!isfinite(g) || g < 0.55f) g = 0.55f;
            if (g > 2.2f) g = 2.2f;
            *(float *)(uintptr_t)(pane + 0x50) = fmaxf(1500.0f, 1280.0f * fmaxf(1.0f, g) + 240.0f);
            *(float *)(uintptr_t)(pane + 0x54) = fmaxf(960.0f, 720.0f / fminf(1.0f, g) + 240.0f);
            uint8_t tgt_a = !strcmp(pnm, "P_BG_03") ? 125u : !strcmp(pnm, "P_Abstract_05") ? 80u : 255u;
            *fl |= 1u;
            *al = tgt_a;
            *ga = tgt_a;
        }
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        sid30_apply_sheikah_bg_walk(link - 0x08, root, depth + 1, in_scan);
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
}

static bool eui_ascii_icontains(const char *hay, size_t hay_len, const char *needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    if (hay_len < nlen) return false;
    for (size_t i = 0; i <= hay_len - nlen; i++) {
        size_t j = 0;
        for (; j < nlen; j++) {
            char a = hay[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
            if (b >= 'A' && b <= 'Z') b = (char)(b + ('a' - 'A'));
            if (a != b) break;
        }
        if (j == nlen) return true;
    }
    return false;
}

static bool eui_is_energy_name(const char *nm) {
    if (!nm || !nm[0]) return false;
    size_t len = 0;
    while (len < 32 && nm[len]) len++;
    return eui_ascii_icontains(nm, len, "energy") ||
           eui_ascii_icontains(nm, len, "ganbari") ||
           eui_ascii_icontains(nm, len, "stamina");
}

static bool eui_lyt_has_flyt_energy_190(uint64_t lyt) {
    if (lyt < GUEST_LO || (lyt & 7ull) || lyt + 0x50ull > GUEST_HI) return false;
    static pthread_mutex_t s_flyt_mu = PTHREAD_MUTEX_INITIALIZER;
    static struct { uint64_t lyt; bool has_energy; bool used; } s_flyt_cache[16];
    static int s_flyt_next = 0;

    pthread_mutex_lock(&s_flyt_mu);
    for (int i = 0; i < 16; i++) {
        if (s_flyt_cache[i].used && s_flyt_cache[i].lyt == lyt) {
            bool res = s_flyt_cache[i].has_energy;
            pthread_mutex_unlock(&s_flyt_mu);
            return res;
        }
    }
    pthread_mutex_unlock(&s_flyt_mu);

    bool found = false;
    for (uint64_t off = 0x10; off <= 0x48 && !found; off += 8) {
        uint64_t p = *(const uint64_t *)(uintptr_t)(lyt + off);
        if (p < GUEST_LO || (p & 3ull) || p + 0x20ull > GUEST_HI) continue;
        if (*(const uint32_t *)(uintptr_t)p != 0x54594c46u) continue;  // "FLYT"
        uint32_t bsz = *(const uint32_t *)(uintptr_t)(p + 0x0cull);
        if (bsz < 0x20u) continue;
        if (bsz > 6144u) bsz = 6144u;
        if (p + (uint64_t)bsz > GUEST_HI) bsz = (uint32_t)(GUEST_HI - p);
        const char *buf = (const char *)(uintptr_t)p;
        if (eui_ascii_icontains(buf, bsz, "EnergyGauge") ||
            eui_ascii_icontains(buf, bsz, "Ganbari") ||
            eui_ascii_icontains(buf, bsz, "Stamina")) {
            found = true;
        }
    }

    pthread_mutex_lock(&s_flyt_mu);
    s_flyt_cache[s_flyt_next].lyt = lyt;
    s_flyt_cache[s_flyt_next].has_energy = found;
    s_flyt_cache[s_flyt_next].used = true;
    s_flyt_next = (s_flyt_next + 1) & 15;
    pthread_mutex_unlock(&s_flyt_mu);
    return found;
}

static uint64_t eui_parts_subroot_190(uint64_t pane) {
    if (pane < GUEST_LO || (pane & 7ull) || pane + 0x130ull > GUEST_HI) return 0;
    for (uint64_t off = 0xd0; off <= 0x120; off += 8) {
        uint64_t sub_lyt = *(const uint64_t *)(uintptr_t)(pane + off);
        if (sub_lyt < GUEST_LO || (sub_lyt & 7ull) || sub_lyt + 0x50ull > GUEST_HI) continue;
        bool has_flyt = false;
        for (uint64_t lo = 0x10; lo <= 0x48; lo += 8) {
            uint64_t f = *(const uint64_t *)(uintptr_t)(sub_lyt + lo);
            if (f >= GUEST_LO && !(f & 3ull) && f + 0x20ull <= GUEST_HI &&
                *(const uint32_t *)(uintptr_t)f == 0x54594c46u) {
                has_flyt = true;
                break;
            }
        }
        if (!has_flyt) continue;
        uint64_t sub_root = *(const uint64_t *)(uintptr_t)(sub_lyt + 0x18ull);
        if (sub_root >= GUEST_LO && !(sub_root & 7ull) && sub_root + 0xb0ull <= GUEST_HI) {
            return sub_root;
        }
    }
    return 0;
}

static int eui_collect_subtree_190(uint64_t start_pane, bool allow_parts_subroot,
                                   uint64_t *out_panes, int max_panes,
                                   float *cx_out, float *cy_out, float *bw_out, float *bh_out) {
    int count = 0, head = 0;
    out_panes[count++] = start_pane;
    float min_x = 1e9f, min_y = 1e9f, max_x = -1e9f, max_y = -1e9f;
    int vis_count = 0;
    while (head < count) {
        uint64_t p = out_panes[head++];
        if (p < GUEST_LO || (p & 7ull) || p + 0xb0ull > GUEST_HI) continue;
        uint8_t flag = *(const uint8_t *)(uintptr_t)(p + 0x58ull);
        uint8_t ga = *(const uint8_t *)(uintptr_t)(p + 0x5aull);
        float pw = *(const float *)(uintptr_t)(p + 0x50ull);
        float ph = *(const float *)(uintptr_t)(p + 0x54ull);
        float ptx = *(const float *)(uintptr_t)(p + 0x7cull);
        float pty = *(const float *)(uintptr_t)(p + 0x8cull);
        if ((flag & 1u) && ga > 0u && isfinite(pw) && isfinite(ph) &&
            isfinite(ptx) && isfinite(pty) && pw > 1.0f && ph > 1.0f && pw < 1000.0f && ph < 700.0f) {
            float sx = fabsf(*(const float *)(uintptr_t)(p + 0x70ull)) + fabsf(*(const float *)(uintptr_t)(p + 0x74ull));
            float sy = fabsf(*(const float *)(uintptr_t)(p + 0x80ull)) + fabsf(*(const float *)(uintptr_t)(p + 0x84ull));
            if (isfinite(sx) && isfinite(sy) && sx > 0.05f && sy > 0.05f) {
                float hw = pw * sx * 0.5f, hh = ph * sy * 0.5f;
                if (ptx - hw < min_x) min_x = ptx - hw;
                if (ptx + hw > max_x) max_x = ptx + hw;
                if (pty - hh < min_y) min_y = pty - hh;
                if (pty + hh > max_y) max_y = pty + hh;
                vis_count++;
            }
        }
        uint64_t sent = p + 0x20ull;
        uint64_t lk = *(const uint64_t *)(uintptr_t)(sent + 0x08ull);
        for (int n = 0; n < 48 && lk && lk != sent && count < max_panes; n++) {
            if (lk < GUEST_LO + 0x10ull || (lk & 7ull) || lk + 0x10ull > GUEST_HI) break;
            uint64_t ch = lk - 0x08ull;
            uint64_t nx = *(const uint64_t *)(uintptr_t)(lk + 0x08ull);
            bool dup = false;
            for (int k = 0; k < count; k++) {
                if (out_panes[k] == ch) { dup = true; break; }
            }
            if (!dup && ch >= GUEST_LO && !(ch & 7ull) && ch + 0xb0ull <= GUEST_HI) {
                out_panes[count++] = ch;
            }
            lk = nx;
        }
        if (allow_parts_subroot && count < max_panes) {
            uint64_t sub_root = eui_parts_subroot_190(p);
            if (sub_root) {
                bool dup = false;
                for (int k = 0; k < count; k++) {
                    if (out_panes[k] == sub_root) { dup = true; break; }
                }
                if (!dup) out_panes[count++] = sub_root;
            }
        }
    }
    if (vis_count == 0 || max_x <= min_x || max_y <= min_y) return 0;
    *cx_out = 0.5f * (min_x + max_x);
    *cy_out = 0.5f * (min_y + max_y);
    *bw_out = max_x - min_x;
    *bh_out = max_y - min_y;
    return count;
}

static void eui_apply_stamina_clearance_190(uint64_t scr, uint32_t sid) {
    extern bool widescreen_stamina_clearance_wanted(void);
    extern bool widescreen_stamina_clearance(float gauge_lx, float gauge_ly, float *out_dx, float *out_dy);
    extern bool framepace_paused(void);
    extern uint64_t renderer_present_count(void);
    if (framepace_paused() || sid == 4 || sid == 34 || sid == 44) return;
    if (!widescreen_stamina_clearance_wanted()) return;
    if (*(const uint8_t *)(uintptr_t)(scr + 0xfeull) != 2u) return;

    uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30ull);
    if (lyt < GUEST_LO || (lyt & 7ull) || lyt + 0x50ull > GUEST_HI) return;
    uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18ull);
    if (root < GUEST_LO || (root & 7ull) || root + 0xb0ull > GUEST_HI) return;

    // Find topmost named EnergyGauge / Ganbari / Stamina pane subtree cleanly (works even inside MainScreen_00).
    uint64_t bfs[96];
    int n_bfs = 0, qh = 0;
    bfs[n_bfs++] = root;
    uint64_t target_roots[4];
    int n_targets = 0;
    while (qh < n_bfs && n_targets < 4) {
        uint64_t p = bfs[qh++];
        if (p < GUEST_LO || (p & 7ull) || p + 0xb0ull > GUEST_HI) continue;
        char pnm[32];
        eui_find_pane_name(p, pnm);
        if (eui_is_energy_name(pnm)) {
            target_roots[n_targets++] = p;
            continue;  // Do not double-shift descendants of an already matched gauge subtree
        }
        uint64_t sent = p + 0x20ull;
        uint64_t lk = *(const uint64_t *)(uintptr_t)(sent + 0x08ull);
        for (int n = 0; n < 48 && lk && lk != sent && n_bfs < 96; n++) {
            if (lk < GUEST_LO + 0x10ull || (lk & 7ull) || lk + 0x10ull > GUEST_HI) break;
            uint64_t ch = lk - 0x08ull;
            uint64_t nx = *(const uint64_t *)(uintptr_t)(lk + 0x08ull);
            bool dup = false;
            for (int k = 0; k < n_bfs; k++) {
                if (bfs[k] == ch) { dup = true; break; }
            }
            if (!dup) bfs[n_bfs++] = ch;
            lk = nx;
        }
    }

    // Fallback ONLY for standalone EnergyGauge screens (never MainScreen_00 sid 37) matched by FLYT strings.
    bool standalone_fallback = false;
    if (n_targets == 0 && sid != 37 && eui_lyt_has_flyt_energy_190(lyt)) {
        target_roots[n_targets++] = root;
        standalone_fallback = true;
    }

    static pthread_mutex_t s_done_mu = PTHREAD_MUTEX_INITIALIZER;
    static struct { uint64_t pf, scr, root; float sh_cx, sh_cy; bool used; } s_done[8];
    static int s_done_next = 0;
    uint64_t pf = renderer_present_count();

    for (int ti = 0; ti < n_targets; ti++) {
        uint64_t panes[96];
        float cx = 0.0f, cy = 0.0f, bw = 0.0f, bh = 0.0f;
        int np = eui_collect_subtree_190(target_roots[ti], !standalone_fallback, panes, 96, &cx, &cy, &bw, &bh);
        if (np <= 0) continue;
        if (standalone_fallback && (bw > 360.0f || bh > 360.0f)) continue;

        bool already_shifted = false;
        pthread_mutex_lock(&s_done_mu);
        for (int i = 0; i < 8; i++) {
            if (s_done[i].used && s_done[i].pf == pf && s_done[i].scr == scr &&
                s_done[i].root == target_roots[ti] &&
                fabsf(cx - s_done[i].sh_cx) < 0.1f && fabsf(cy - s_done[i].sh_cy) < 0.1f) {
                already_shifted = true;
                break;
            }
        }
        pthread_mutex_unlock(&s_done_mu);
        if (already_shifted) continue;

        float dx = 0.0f, dy = 0.0f;
        if (!widescreen_stamina_clearance(cx, cy, &dx, &dy)) continue;
        for (int pi = 0; pi < np; pi++) {
            uint64_t qp = panes[pi];
            float *mtx = (float *)(uintptr_t)(qp + 0x70ull);
            if (isfinite(mtx[3]) && isfinite(mtx[7])) {
                mtx[3] += dx;  // mGlobalMatrix.tx (+0x7c)
                mtx[7] += dy;  // mGlobalMatrix.ty (+0x8c)
            }
        }

        pthread_mutex_lock(&s_done_mu);
        s_done[s_done_next].pf = pf;
        s_done[s_done_next].scr = scr;
        s_done[s_done_next].root = target_roots[ti];
        s_done[s_done_next].sh_cx = cx + dx;
        s_done[s_done_next].sh_cy = cy + dy;
        s_done[s_done_next].used = true;
        s_done_next = (s_done_next + 1) & 7;
        pthread_mutex_unlock(&s_done_mu);
    }
}

static int fix_sc_draw_190(Cpu *c) {
    // Hooked at 0x70013ed3ac (eui::Screen::draw entry) AFTER calc()/.bflan animations
    extern bool custom_hud_rune_fan_open(void), framepace_paused(void), framepace_screen_active_190(int);
    if (g_game_version != 190 || !MAIN_BASE) return 0;
    uint64_t scr = c->x[0];
    if (scr < GUEST_LO || scr + 0x100 >= GUEST_HI) return 0;
    uint32_t sid = *(const uint32_t *)(uintptr_t)(scr + 0xc0);
    eui_apply_stamina_clearance_190(scr, sid);
    bool want_s30 = native_want_sid30_sheikah_bg_190();
    if (sid == 29) {
        // Never let PauseMenuBG_00 (blurred gameplay) flash over Sheikah background on Runes -> System / Adventure Log
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
            uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
            if (root >= GUEST_LO && root + 0x60 < GUEST_HI) {
                uint8_t *rfl = (uint8_t *)(uintptr_t)(root + 0x58);
                uint8_t *ral = (uint8_t *)(uintptr_t)(root + 0x59);
                uint8_t *rga = (uint8_t *)(uintptr_t)(root + 0x5a);
                if (want_s30) {
                    *rfl &= (uint8_t)~1u;
                    *ral = 0;
                    *rga = 0;
                } else {
                    *rfl |= 1u;
                    if (*ral == 0) *ral = 255;
                    if (*rga == 0) *rga = 255;
                }
            }
        }
    }
    if (sid == 30) {
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
            uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
            if (root >= GUEST_LO && root + 0x98 < GUEST_HI) {
                g_sid30_root_cache = root;
                if (want_s30) sid30_apply_sheikah_bg_walk(root, root, 0, false);
                else sid30_force_hide_walk(root, root, 0);
            }
        }
    } else if (!want_s30) {
        sid30_force_hide_cached();
    }
    if (sid == 46) {
        // Hide off-screen right-edge slide capture masks (x=+666..+716) so they never draw black boxes on wide screens
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
            uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
            uint64_t stk[64];
            int sp = 0, vis = 0;
            if (root >= GUEST_LO && root + 0x98 < GUEST_HI) stk[sp++] = root;
            while (sp > 0 && vis < 96) {
                uint64_t p = stk[--sp];
                vis++;
                char pnm[32];
                eui_find_pane_name(p, pnm);
                if (!strcmp(pnm, "N_CaptureSlideR_00") || !strcmp(pnm, "N_CaptureSlideR_01") ||
                    !strcmp(pnm, "P_CaptureSlideR_00") || !strcmp(pnm, "P_CaptureSlideR_01")) {
                    *(uint8_t *)(uintptr_t)(p + 0x58) &= (uint8_t)~1u;
                    *(uint8_t *)(uintptr_t)(p + 0x59) = 0;
                    *(uint8_t *)(uintptr_t)(p + 0x5a) = 0;
                    continue;
                }
                if (p == root || !strcmp(pnm, "N_InOut_00") || !strcmp(pnm, "N_Cut_01")) {
                    uint64_t sent = p + 0x20;
                    uint64_t lnk = *(const uint64_t *)(uintptr_t)(p + 0x28);
                    for (int k = 0; k < 32 && lnk && lnk != sent && sp < 64; k++) {
                        if (lnk < GUEST_LO + 8 || lnk + 0x10 >= GUEST_HI) break;
                        stk[sp++] = lnk - 0x08;
                        lnk = *(const uint64_t *)(uintptr_t)(lnk + 0x08);
                    }
                }
            }
        }
    }
    if (sid == 47) {
        // Hide PauseMenuInfo_00 (Hearts, Rupee icon, Rupee count & duplicate title) on Adventure Log & System — even on frame 1 (47 s1);
        // show ONLY on Inventory and NEVER show T_Title_01 (eliminates doubled "Inventory" text).
        extern int dt_native_peek_pause_target(void), dt_native_peek_slate_target(void);
        int ptgt47 = dt_native_peek_pause_target();
        int stgt47 = dt_native_peek_slate_target();
        int live47 = native_live_pause_eng_190();  // 0=Inv, 1=Sys, 2=Log
        bool is_inv47 = (ptgt47 == 0) || (ptgt47 < 0 && (live47 == 0 || (live47 < 0 && g_sid30_latch_pause_eng == 0)));
        bool show47 = (stgt47 < 0 && !framepace_screen_active_190(44)) && is_inv47;
        if (!show47) g_sc_skip_children_scr = scr;
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
            uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
            uint64_t stk[96];
            int sp = 0, vis = 0;
            if (root >= GUEST_LO && root + 0x98 < GUEST_HI) stk[sp++] = root;
            while (sp > 0 && vis < 200) {
                uint64_t p = stk[--sp];
                vis++;
                char pnm[32];
                eui_find_pane_name(p, pnm);
                uint8_t *fl = (uint8_t *)(uintptr_t)(p + 0x58);
                uint8_t *al = (uint8_t *)(uintptr_t)(p + 0x59);
                uint8_t *ga = (uint8_t *)(uintptr_t)(p + 0x5a);
                if (!show47) {
                    if (p == root || !strcmp(pnm, "N_InOut_00") || !strcmp(pnm, "N_InOut_01") ||
                        !strcmp(pnm, "N_TitleBar_00") || !strcmp(pnm, "N_TitleBarUp_00") ||
                        !strcmp(pnm, "N_TitleBarDown_00") || !strcmp(pnm, "N_Align_01") ||
                        !strcmp(pnm, "P_Icon_00") || !strcmp(pnm, "T_Rupee_00") ||
                        !strcmp(pnm, "T_Title_00") || !strcmp(pnm, "T_Title_01") ||
                        !strncmp(pnm, "Pa_Heart", 8)) {
                        *fl &= (uint8_t)~1u;
                        *al = 0;
                        *ga = 0;
                    }
                } else {
                    if (!strcmp(pnm, "T_Title_01") ||
                        !strcmp(pnm, "N_CaptureSlideInfoR_00") || !strcmp(pnm, "N_CaptureSlideInfoR_01") ||
                        !strcmp(pnm, "P_CaptureSlideR_00") || !strcmp(pnm, "P_CaptureSlideR_01") ||
                        ((!strcmp(pnm, "W_Base_01") || !strcmp(pnm, "W_Base_02")) && *(const float *)(uintptr_t)(p + 0x50) >= 650.0f)) {
                        *fl &= (uint8_t)~1u;
                        *al = 0;
                        *ga = 0;
                        continue;
                    }
                    if (p == root || !strcmp(pnm, "N_InOut_00") || !strcmp(pnm, "N_InOut_01") ||
                        !strcmp(pnm, "N_TitleBar_00") || !strcmp(pnm, "N_TitleBarUp_00") ||
                        !strcmp(pnm, "N_Align_01") || !strcmp(pnm, "P_Icon_00") ||
                        !strcmp(pnm, "T_Rupee_00") || !strcmp(pnm, "Pa_HeartGauge_00") ||
                        !strcmp(pnm, "T_Title_00")) {
                        *fl |= 1u;
                        uint8_t want_a = !strcmp(pnm, "T_Title_00") ? 200u : 255u;
                        if (*al == 0) *al = want_a;
                        if (*ga == 0) *ga = want_a;
                    }
                }
                uint64_t sent = p + 0x20;
                uint64_t lnk = *(const uint64_t *)(uintptr_t)(p + 0x28);
                for (int k = 0; k < 48 && lnk && lnk != sent && sp < 96; k++) {
                    if (lnk < GUEST_LO + 8 || lnk + 0x10 >= GUEST_HI) break;
                    stk[sp++] = lnk - 0x08;
                    lnk = *(const uint64_t *)(uintptr_t)(lnk + 0x08);
                }
            }
        }
    }
    if (sid == 1) {
        // Hide misplaced 16:9 Title P_Light_00..06 & P_Blur_00..07 glow overlays on tall (7:5/IMAX) & wide screens
        extern float widescreen_factor(void);
        float wg = widescreen_factor();
        if (isfinite(wg) && fabsf(wg - 1.0f) > 0.005f) {
            uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
            if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
                uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
                uint64_t stk[128];
                int sp = 0;
                if (root >= GUEST_LO && root + 0x98 < GUEST_HI) stk[sp++] = root;
                int vis = 0;
                while (sp > 0 && vis < 300) {
                    uint64_t p = stk[--sp];
                    vis++;
                    char pnm[32];
                    eui_find_pane_name(p, pnm);
                    if (!strncmp(pnm, "P_Light_", 8) || (!strncmp(pnm, "P_Blur_", 7) && strcmp(pnm, "P_Blur_08"))) {
                        *(uint8_t *)(uintptr_t)(p + 0x58) &= (uint8_t)~1u;
                        *(uint8_t *)(uintptr_t)(p + 0x59) = 0;
                        *(uint8_t *)(uintptr_t)(p + 0x5a) = 0;
                        continue;
                    }
                    uint64_t sent = p + 0x20;
                    uint64_t lnk = *(const uint64_t *)(uintptr_t)(p + 0x28);
                    for (int k = 0; k < 64 && lnk && lnk != sent && sp < 128; k++) {
                        if (lnk < GUEST_LO + 8 || lnk + 0x10 >= GUEST_HI) break;
                        stk[sp++] = lnk - 0x08;
                        lnk = *(const uint64_t *)(uintptr_t)(lnk + 0x08);
                    }
                }
            }
        }
    }
    if (scr + 0x3740 >= GUEST_HI) return 0;
    if (*(const uint64_t *)(uintptr_t)scr != MAIN_BASE + 0x1cf51d8ull) return 0;

    int32_t mode = *(const int32_t *)(uintptr_t)(scr + 0x3738);
    bool non_rune_picker = (mode >= 0 && mode <= 3);
    pthread_mutex_lock(&g_sc_mtx);
    if (!non_rune_picker && (custom_hud_rune_fan_open() || g_sc_latch_hide)) {
        g_sc_latch_hide = true;
        g_sc_unhide_delay = 18;
        g_sc_skip_children_scr = scr;
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
            uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
            if (root >= GUEST_LO && root + 0x60 < GUEST_HI) {
                int vis = 0;
                sc_hide_non_capture_walk(root, root, 0, &vis, false);
            }
        }
    } else if (non_rune_picker) {
        g_sc_skip_children_scr = 0;
        if (g_sc_bak_n > 0) sc_restore_all();
        g_sc_latch_hide = false;
        g_sc_unhide_delay = 0;
        uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
        if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
            uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
            if (root >= GUEST_LO && root + 0x60 < GUEST_HI) {
                uint64_t sent = root + 0x20;
                uint64_t lnk = *(const uint64_t *)(uintptr_t)(root + 0x28);
                for (int i = 0; i < 32 && lnk && lnk != sent; i++) {
                    if (lnk < GUEST_LO + 8 || lnk + 0x10 >= GUEST_HI) break;
                    uint64_t ch = lnk - 0x08;
                    char cnm[32];
                    eui_find_pane_name(ch, cnm);
                    if (!strcmp(cnm, "P_Grad_00") || !strcmp(cnm, "N_All_00") ||
                        !strcmp(cnm, "N_CaptureText_00") || !strcmp(cnm, "N_CaptureTextBlur_00")) {
                        *(uint8_t *)(uintptr_t)(ch + 0x58) |= 1u;
                        if (!strcmp(cnm, "P_Grad_00")) {
                            extern float widescreen_factor(void);
                            float g = widescreen_factor();
                            if (!isfinite(g) || g < 0.55f) g = 1.0f;
                            if (g > 2.2f) g = 2.2f;
                            float span = fmaxf(1500.0f, fmaxf(1280.0f * fmaxf(1.0f, g), 720.0f / fminf(1.0f, g)) + 320.0f);
                            *(float *)(uintptr_t)(ch + 0x50) = span;
                            *(float *)(uintptr_t)(ch + 0x54) = span;
                        } else if (!strcmp(cnm, "N_All_00")) {
                            // Hide misaligned 16:9 N_Capture_00/01 & P_CaptureMask_00/01 (pos=+-273) on non-16:9 ratios
                            // so outer Weapon/Bow/Arrow/Shield slots never get a shifted background square pasted over them
                            extern float widescreen_factor(void);
                            float g = widescreen_factor();
                            bool non_16_9 = isfinite(g) && fabsf(g - 1.0f) > 0.005f;
                            uint64_t s1 = ch + 0x20, l1 = *(const uint64_t *)(uintptr_t)(ch + 0x28);
                            for (int a = 0; a < 16 && l1 && l1 != s1; a++) {
                                if (l1 < GUEST_LO + 8 || l1 + 0x10 >= GUEST_HI) break;
                                uint64_t p1 = l1 - 0x08;
                                char n1[32];
                                eui_find_pane_name(p1, n1);
                                if (!strcmp(n1, "N_ShortCutPos_00")) {
                                    uint64_t s2 = p1 + 0x20, l2 = *(const uint64_t *)(uintptr_t)(p1 + 0x28);
                                    for (int b = 0; b < 16 && l2 && l2 != s2; b++) {
                                        if (l2 < GUEST_LO + 8 || l2 + 0x10 >= GUEST_HI) break;
                                        uint64_t p2 = l2 - 0x08;
                                        char n2[32];
                                        eui_find_pane_name(p2, n2);
                                        if (!strcmp(n2, "N_Capture_00") || !strcmp(n2, "N_Capture_01") || !strcmp(n2, "N_Cut_01")) {
                                            if (false) {
                                                *(uint8_t *)(uintptr_t)(p2 + 0x58) &= (uint8_t)~1u;
                                                *(uint8_t *)(uintptr_t)(p2 + 0x59) = 0;
                                                *(uint8_t *)(uintptr_t)(p2 + 0x5a) = 0;
                                            } else {
                                                *(uint8_t *)(uintptr_t)(p2 + 0x58) |= 1u;
                                            }
                                            if (!strcmp(n2, "N_Cut_01")) {
                                                uint64_t s3 = p2 + 0x20, l3 = *(const uint64_t *)(uintptr_t)(p2 + 0x28);
                                                for (int d = 0; d < 8 && l3 && l3 != s3; d++) {
                                                    if (l3 < GUEST_LO + 8 || l3 + 0x10 >= GUEST_HI) break;
                                                    uint64_t p3 = l3 - 0x08;
                                                    if (non_16_9) {
                                                        *(uint8_t *)(uintptr_t)(p3 + 0x58) &= (uint8_t)~1u;
                                                        *(uint8_t *)(uintptr_t)(p3 + 0x59) = 0;
                                                        *(uint8_t *)(uintptr_t)(p3 + 0x5a) = 0;
                                                    } else {
                                                        *(uint8_t *)(uintptr_t)(p3 + 0x58) |= 1u;
                                                    }
                                                    l3 = *(const uint64_t *)(uintptr_t)(l3 + 0x08);
                                                }
                                            }
                                        }
                                        l2 = *(const uint64_t *)(uintptr_t)(l2 + 0x08);
                                    }
                                    break;
                                }
                                l1 = *(const uint64_t *)(uintptr_t)(l1 + 0x08);
                            }
                        }
                    }
                    lnk = *(const uint64_t *)(uintptr_t)(lnk + 0x08);
                }
            }
        }
    }
    pthread_mutex_unlock(&g_sc_mtx);
    return 0;
}

static int fix_sc_draw_skip_children_190(Cpu *c) {
    // Hooked at 0x70013ed3d0 (ldrsw x8, [x20, #0x268]): skip load & force x8=0 so native cbz at +4 skips child parts
    if (g_sc_skip_children_scr && c->x[20] == g_sc_skip_children_scr) {
        g_sc_skip_children_scr = 0;
        c->x[8] = 0;
        return 3;
    }
    return 0;
}



// Pure C native engine truth for Master Cycle Zero riding & Minimap visibility (Switch v1.9.0)
static volatile int g_native_riding_bike  = 0;
static volatile int g_native_minimap_vis  = 1;
static volatile int g_native_scope_on     = 0;
static volatile int g_native_flurry_on    = 0;
static volatile uint32_t g_native_flurry_lx_bits  = 0x42580000u; // 54.0f
static volatile uint32_t g_native_flurry_ly_bits  = 0xc35c0000u; // -220.0f
static volatile uint32_t g_native_flurry_lsz_bits = 0x42100000u; // 36.0f

static uint64_t find_pane_by_name_190(uint64_t pane, int depth, int *visited, const char *target) {
    if (depth > 8 || *visited >= 120 || pane < GUEST_LO || pane + 0x98 >= GUEST_HI) return 0;
    (*visited)++;
    if (depth > 0) {
        char pnm[32];
        eui_find_pane_name(pane, pnm);
        if (!strcmp(pnm, target)) return pane;
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 32 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        uint64_t found = find_pane_by_name_190(link - 0x08, depth + 1, visited, target);
        if (found) return found;
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
    return 0;
}

bool native_is_riding_motorcycle(void) {
    return __atomic_load_n(&g_native_riding_bike, __ATOMIC_ACQUIRE) != 0;
}

bool native_minimap_visible(void) {
    return __atomic_load_n(&g_native_minimap_vis, __ATOMIC_ACQUIRE) != 0;
}

bool native_is_scope_active(void) {
    return __atomic_load_n(&g_native_scope_on, __ATOMIC_ACQUIRE) != 0;
}

bool native_flurry_rush_prompt(float *out_lx, float *out_ly, float *out_lsz) {
    bool on = __atomic_load_n(&g_native_flurry_on, __ATOMIC_ACQUIRE) != 0;
    uint32_t bx = __atomic_load_n(&g_native_flurry_lx_bits, __ATOMIC_ACQUIRE);
    uint32_t by = __atomic_load_n(&g_native_flurry_ly_bits, __ATOMIC_ACQUIRE);
    uint32_t bs = __atomic_load_n(&g_native_flurry_lsz_bits, __ATOMIC_ACQUIRE);
    float fx, fy, fs;
    memcpy(&fx, &bx, 4);
    memcpy(&fy, &by, 4);
    memcpy(&fs, &bs, 4);
    if (out_lx) *out_lx = fx;
    if (out_ly) *out_ly = fy;
    if (out_lsz) *out_lsz = fs;
    return on;
}

static bool pane_chain_visible_190(uint64_t pane) {
    uint64_t cur = pane;
    for (int depth = 0; depth < 8; depth++) {
        if (cur < GUEST_LO || cur + 0x60 >= GUEST_HI) break;
        if ((*(const uint8_t *)(uintptr_t)(cur + 0x58) & 1u) == 0) return false;
        uint64_t parent = *(const uint64_t *)(uintptr_t)(cur + 0x18);
        if (parent < GUEST_LO || parent + 0x60 >= GUEST_HI) break;
        uint64_t pvt = *(const uint64_t *)(uintptr_t)parent;
        if (pvt < MAIN_BASE || pvt >= MAIN_BASE + 0x1e80000ull) break;
        cur = parent;
    }
    return true;
}

static void native_hud_truth_tick(Cpu *c) {
    if (g_game_version != 190 || !MAIN_BASE) return;

    // 1. Live Master Cycle Zero riding truth: MotorcycleMgr::isPlayerRiding(0xb36ee8)
    int riding_bike = 0;
    uint64_t a_is_mcz = MAIN_BASE + 0xb36ee8ull;
    uint64_t mc_slot  = MAIN_BASE + 0x1e0cec8ull;  // MotorcycleMgr::sInstance (exefs/main 0xcb9ec8)
    uint64_t pi_slot  = MAIN_BASE + 0x1e13ed0ull;  // PlayerInfo::sInstance    (exefs/main 0xd7f5c8)
    if (a_is_mcz >= GUEST_LO && a_is_mcz + 4 < GUEST_HI &&
        *(const uint32_t *)(uintptr_t)a_is_mcz == 0xA9BE7BFDu &&
        mc_slot >= GUEST_LO && mc_slot + 8 < GUEST_HI &&
        pi_slot >= GUEST_LO && pi_slot + 8 < GUEST_HI) {
        uint64_t mc_mgr = *(const uint64_t *)(uintptr_t)mc_slot;
        uint64_t pinfo  = *(const uint64_t *)(uintptr_t)pi_slot;
        if (mc_mgr >= GUEST_LO && mc_mgr + 0x180 < GUEST_HI &&
            pinfo  >= GUEST_LO && pinfo  + 0x68  < GUEST_HI) {
            uint64_t pa = *(const uint64_t *)(uintptr_t)(pinfo + 0x60);
            if (pa >= GUEST_LO && pa + 0x100 < GUEST_HI) {
                uint64_t vt = *(const uint64_t *)(uintptr_t)pa;
                if (vt >= GUEST_LO && vt + 0x418 < GUEST_HI) {
                    uint64_t fn410 = *(const uint64_t *)(uintptr_t)(vt + 0x410);
                    if (fn410 >= GUEST_LO && fn410 < GUEST_HI) {
                        Cpu saved = *c;
                        c->x[0] = mc_mgr;
                        c->x[1] = pa;
                        guest_call(c, a_is_mcz);
                        riding_bike = (int)(c->x[0] & 1u);
                        *c = saved;
                    }
                }
            }
        }
    }
    __atomic_store_n(&g_native_riding_bike, riding_bike, __ATOMIC_RELEASE);

    // 2. Live Scope (Binoculars) truth: RuneMgr+0x90 bit 5 (exefs/main 0xcb3d98 / 0xcd23a4)
    int scope_on = 0;
    uint64_t rm_got = MAIN_BASE + 0x1d690b0ull;
    if (rm_got >= GUEST_LO && rm_got + 8 < GUEST_HI) {
        uint64_t rm_slot = *(const uint64_t *)(uintptr_t)rm_got;
        if (rm_slot >= GUEST_LO && rm_slot + 8 < GUEST_HI) {
            uint64_t rm = *(const uint64_t *)(uintptr_t)rm_slot;
            if (rm >= GUEST_LO && rm + 0x98 < GUEST_HI) {
                uint32_t rfl = *(const uint32_t *)(uintptr_t)(rm + 0x90);
                if (rfl & 0x20u) scope_on = 1;
            }
        }
    }
    __atomic_store_n(&g_native_scope_on, scope_on, __ATOMIC_RELEASE);

    // 3. Live Minimap visibility truth: ScreenMgr -> MainScreen_00 (sid 37, vt 0x1cf4c20, N_MiniMap_00 +0x3650)
    //    & MainDungeon_00 (sid 38, vt 0x1d4cba0) & DoCommand_00 (sid 12, vt 0x1cedb48, act==19 Flurry Rush)
    int ms_active = 0;
    int mm_pane_vis = 0;
    int md_active = 0;
    int flurry_on = 0;
    float flurry_lx = 54.0f, flurry_ly = -220.0f, flurry_lsz = 32.64f;
    const char *flurry_src = "default";
    int flurry_base_vis = 0, flurry_btnx_vis = 0, flurry_ytex_vis = 0;
    uint8_t flurry_base_ga = 0;
    uint64_t sm_ptr = MAIN_BASE + 0x1e374b8ull;
    if (sm_ptr >= GUEST_LO && sm_ptr + 8 < GUEST_HI) {
        uint64_t sm = *(const uint64_t *)(uintptr_t)sm_ptr;
        if (sm >= GUEST_LO && sm + 0x38 < GUEST_HI) {
            uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
            uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
            if (cnt == 0 || cnt > 120) cnt = 120;
            if (arr >= GUEST_LO && arr + cnt * 8ull < GUEST_HI) {
                uint64_t ms_vt = MAIN_BASE + 0x1cf4c20ull;  // MainScreen_00 (sid=37)
                uint64_t md_vt = MAIN_BASE + 0x1d4cba0ull;  // MainDungeon_00 (sid=38)
                uint64_t dc_vt = MAIN_BASE + 0x1cedb48ull;  // DoCommand_00 (sid=12)
                for (uint32_t sid = 0; sid < cnt; sid++) {
                    uint64_t scr = *(const uint64_t *)(uintptr_t)(arr + sid * 8ull);
                    if (scr < GUEST_LO || scr + 0x100 >= GUEST_HI) continue;
                    uint64_t vt = *(const uint64_t *)(uintptr_t)scr;
                    if (vt == ms_vt) {
                        uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
                        if (st == 1 || st == 2) {
                            ms_active = 1;
                            if (scr + 0x3660 < GUEST_HI) {
                                uint64_t mm_pane = *(const uint64_t *)(uintptr_t)(scr + 0x3650);
                                if (mm_pane >= GUEST_LO && mm_pane + 0x60 < GUEST_HI) {
                                    mm_pane_vis = pane_chain_visible_190(mm_pane) ? 1 : 0;
                                } else {
                                    mm_pane_vis = 1;
                                }
                            } else {
                                mm_pane_vis = 1;
                            }
                        }
                    } else if (vt == md_vt) {
                        uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
                        if (st == 1 || st == 2) md_active = 1;
                    } else if (vt == dc_vt && scr + 0x3680 < GUEST_HI) {
                        uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
                        int32_t act = *(const int32_t *)(uintptr_t)(scr + 0x3678);
                        if ((st == 1 || st == 2) && act == 19) {
                            flurry_on = 1;
                            uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
                            if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
                                uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
                                int v0 = 0, v1 = 0, v2 = 0;
                                uint64_t pkey  = find_pane_by_name_190(root, 0, &v0, "Nt_KeyTexY_00");
                                uint64_t pwbase = find_pane_by_name_190(root, 0, &v1, "W_BaseY_00");
                                uint64_t pbtnx = find_pane_by_name_190(root, 0, &v2, "N_BtnX_00");
                                if (pwbase && pwbase + 0x60 < GUEST_HI) {
                                    flurry_base_vis = pane_chain_visible_190(pwbase) ? 1 : 0;
                                    flurry_base_ga = *(const uint8_t *)(uintptr_t)(pwbase + 0x5a);
                                }
                                if (pbtnx && pbtnx + 0x60 < GUEST_HI) {
                                    flurry_btnx_vis = pane_chain_visible_190(pbtnx) ? 1 : 0;
                                }
                                if (pkey && pkey + 0x60 < GUEST_HI) {
                                    flurry_ytex_vis = (*(const uint8_t *)(uintptr_t)(pkey + 0x58) & 1u) ? 1 : 0;
                                }
                                // Read Nt_KeyTexY_00 coords ignoring its hidden bit; fallback to visible W_BaseY_00 / N_BtnX_00
                                // so frame 2+ coordinates stay 100% valid after Nt_KeyTexY_00 is suppressed.
                                float x0, y0, x1, y1, cx, cy;
                                bool got_rect = false;
                                if (pkey && eui_pane_rect(pkey, &x0, &y0, &x1, &y1, &cx, &cy) &&
                                    cy > -500.0f && cy < 500.0f && fabsf(cx) < 700.0f) {
                                    float pw = fabsf(x1 - x0), ph = fabsf(y1 - y0);
                                    if (pw >= 12.0f && ph >= 12.0f) {
                                        flurry_lx = cx;
                                        flurry_ly = cy;
                                        flurry_lsz = fmaxf(pw, ph);
                                        flurry_src = "Nt_KeyTexY_00";
                                        got_rect = true;
                                    }
                                }
                                if (!got_rect && pwbase && eui_pane_rect(pwbase, &x0, &y0, &x1, &y1, &cx, &cy) &&
                                    cy > -500.0f && cy < 500.0f && fabsf(cx) < 700.0f) {
                                    float wsx = fabsf(*(const float *)(uintptr_t)(pwbase + 0x70));
                                    if (!isfinite(wsx) || wsx < 0.25f) wsx = 1.0f;
                                    flurry_lx = cx - 33.0f * wsx;
                                    flurry_ly = cy;
                                    flurry_lsz = 32.64f * wsx;
                                    flurry_src = "W_BaseY_00";
                                    got_rect = true;
                                }
                                if (!got_rect && pbtnx && eui_pane_rect(pbtnx, &x0, &y0, &x1, &y1, &cx, &cy) &&
                                    cy > -500.0f && cy < 500.0f && fabsf(cx) < 700.0f) {
                                    flurry_lx = cx;
                                    flurry_ly = cy;
                                    flurry_lsz = 32.64f;
                                    flurry_src = "N_BtnX_00";
                                    got_rect = true;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    int mm_vis = (!md_active && ms_active && mm_pane_vis) ? 1 : 0;
    __atomic_store_n(&g_native_minimap_vis, mm_vis, __ATOMIC_RELEASE);
    {
        uint32_t bx, by, bs;
        memcpy(&bx, &flurry_lx, 4);
        memcpy(&by, &flurry_ly, 4);
        memcpy(&bs, &flurry_lsz, 4);
        __atomic_store_n(&g_native_flurry_lx_bits, bx, __ATOMIC_RELEASE);
        __atomic_store_n(&g_native_flurry_ly_bits, by, __ATOMIC_RELEASE);
        __atomic_store_n(&g_native_flurry_lsz_bits, bs, __ATOMIC_RELEASE);
        __atomic_store_n(&g_native_flurry_on, flurry_on, __ATOMIC_RELEASE);
    }
    static int last_flurry_log = 0;
    if (flurry_on != last_flurry_log) {
        last_flurry_log = flurry_on;
        if (flurry_on) {
            LOG("[flurry-prompt] ON act=19 src=%s layout=(%.1f,%.1f,%.1f) vis=(base=%d btnx=%d ytex=%d ga=%u)\n",
                flurry_src, flurry_lx, flurry_ly, flurry_lsz,
                flurry_base_vis, flurry_btnx_vis, flurry_ytex_vis, (unsigned)flurry_base_ga);
        } else {
            LOG("[flurry-prompt] OFF\n");
        }
    }

    static int last_sig = -1;
    int sig = (scope_on << 4) | (riding_bike << 3) | (mm_vis << 2) | (ms_active << 1) | md_active;
    if (sig != last_sig) {
        last_sig = sig;
        LOG("[c-truth] bike=%d scope=%d mm_vis=%d ms37=%d pane=%d md=%d\n",
            riding_bike, scope_on, mm_vis, ms_active, mm_pane_vis, md_active);
    }
}

// Native C 1-tick Rune Wheel sync: directly calls MainShortCut_00Screen::onSelect(0xe2785c)
// for the hovered rune -> 1 exact vanilla mc_ShortCut_Change SFX per hover, zero stick flicks,
// zero post-release pause, and native mc_ItemDecide equip on release.
static void native_rune_shortcut_sync_tick(Cpu *c) {
    extern int  custom_hud_wheel_want_rune(void);
    extern void custom_hud_wheel_mark_synced(int rune);
    if (g_game_version != 190 || !MAIN_BASE) return;
    int want = custom_hud_wheel_want_rune();
    if (want < 0 || want >= 8) return;

    uint64_t a_on_select = MAIN_BASE + 0xe2785cull;
    if (a_on_select < GUEST_LO || a_on_select + 4 >= GUEST_HI) return;
    if (*(const uint32_t *)(uintptr_t)a_on_select != 0xA9BE7BFDu) return;  // stp x29, x30, [sp, #-0x20]!

    uint64_t sm_ptr = MAIN_BASE + 0x1e374b8ull;
    if (sm_ptr < GUEST_LO || sm_ptr + 8 >= GUEST_HI) return;
    uint64_t sm = *(const uint64_t *)(uintptr_t)sm_ptr;
    if (sm < GUEST_LO || sm + 0x38 >= GUEST_HI) return;
    uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
    uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
    if (cnt == 0 || cnt > 120) cnt = 120;
    if (arr < GUEST_LO || arr + cnt * 8ull >= GUEST_HI) return;

    uint64_t sc_vt = MAIN_BASE + 0x1cf51d8ull;  // MainShortCut_00Screen vtable
    for (uint32_t sid = 0; sid < cnt; sid++) {
        uint64_t scr = *(const uint64_t *)(uintptr_t)(arr + sid * 8ull);
        if (scr < GUEST_LO || scr + 0x38f0 >= GUEST_HI) continue;
        if (*(const uint64_t *)(uintptr_t)scr != sc_vt) continue;

        uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
        if (st != 1 && st != 2) return;
        int32_t mode = *(const int32_t *)(uintptr_t)(scr + 0x3738);
        if (mode != 4) return;  // Mode 4 = Runes only (never touch Weapon/Bow/Shield/Arrow)

        int32_t cap = *(const int32_t *)(uintptr_t)(scr + 0x3868);
        uint64_t rune_arr = *(const uint64_t *)(uintptr_t)(scr + 0x3870);
        int32_t list_cnt = *(const int32_t *)(uintptr_t)(scr + 0x3880);
        if (cap <= 0 || cap > 16 || rune_arr < GUEST_LO || rune_arr + (uint64_t)cap * 4ull >= GUEST_HI) return;
        if (list_cnt <= 0 || list_cnt > 21) list_cnt = 21;

        int target_li = -1, target_ai = -1;
        for (int li = 0; li < list_cnt; li++) {
            int32_t ai = *(const int32_t *)(uintptr_t)(scr + 0x3884 + (uint64_t)li * 4ull);
            if (ai < 0 || ai >= cap) continue;
            int32_t rid = *(const int32_t *)(uintptr_t)(rune_arr + (uint64_t)ai * 4ull);
            if (rid == want) {
                target_li = li;
                target_ai = ai;
                break;
            }
        }
        if (target_li < 0) return;

        int32_t cur_ai = *(const int32_t *)(uintptr_t)(scr + 0x387c);
        if (cur_ai != target_ai) {
            Cpu saved = *c;
            c->x[0] = scr;
            c->x[1] = (uint64_t)target_li;
            guest_call(c, a_on_select);
            *c = saved;
        }
        custom_hud_wheel_mark_synced(want);
        return;
    }
}

static void native_bow_equip_tick(Cpu *c) {
    extern bool custom_hud_take_bow_equip_req(void);
    extern bool framepace_paused(void);
    if (!custom_hud_take_bow_equip_req()) return;
    if (g_game_version != 190 || framepace_paused() || !MAIN_BASE) return;

    uint64_t a_get_p = MAIN_BASE + 0xcc6fd0ull;
    uint64_t a_can_bow = MAIN_BASE + 0xce709cull;
    uint64_t a_set_slot = MAIN_BASE + 0xcef0a0ull;
    if (a_get_p < GUEST_LO || a_set_slot + 4 >= GUEST_HI) return;
    if (*(const uint32_t *)(uintptr_t)a_get_p != 0xF9403001u ||
        *(const uint32_t *)(uintptr_t)a_can_bow != 0xA9BE7BFDu ||
        *(const uint32_t *)(uintptr_t)a_set_slot != 0xA9BE7BFDu) return;

    uint64_t pinfo_ptr = MAIN_BASE + 0x1e13ed0ull;
    if (pinfo_ptr < GUEST_LO || pinfo_ptr + 8 >= GUEST_HI) return;
    uint64_t pinfo = *(const uint64_t *)(uintptr_t)pinfo_ptr;
    if (pinfo < GUEST_LO || pinfo + 0x98 >= GUEST_HI) return;

    Cpu saved = *c;
    c->x[0] = pinfo;
    guest_call(c, a_get_p);
    uint64_t pa = c->x[0];
    if (pa >= GUEST_LO && pa + 0x2600 < GUEST_HI) {
        c->x[0] = pa;
        guest_call(c, a_can_bow);
        if ((int32_t)c->x[0] != 0) {
            c->x[0] = pa;
            c->x[1] = 3;  // Slot 3 = "Bow": pulls equipped bow into hand without firing/consuming an arrow
            guest_call(c, a_set_slot);
            LOG("[hud-native] Bow-in-hand switch applied cleanly (pa=%llx)\n", (unsigned long long)pa);
        }
    }
    *c = saved;
}

static bool eui_pane_tree_visible(uint64_t pane) {
    uint64_t p = pane;
    for (int hop = 0; hop < 12 && p; hop++) {
        if (p < GUEST_LO || p + 0x60 >= GUEST_HI) return false;
        if ((*(const uint8_t *)(uintptr_t)(p + 0x58) & 1u) == 0) return false;
        if (*(const uint8_t *)(uintptr_t)(p + 0x5a) == 0) return false;
        uint64_t par = *(const uint64_t *)(uintptr_t)(p + 0x18);
        if (par == p) break;
        p = par;
    }
    return pane >= GUEST_LO && pane + 0x60 < GUEST_HI;
}

static int eui_button_rect_ex(uint32_t sid, uint64_t hb, float *x0, float *y0, float *x1, float *y1, float *sx, float *sy) {
    int mode = eui_button_rect(sid, hb, x0, y0, x1, y1, sx, sy);
    if (mode == 0 && (sid == 17 || sid == 74 || sid == 76)) {
        uint64_t hp = *(const uint64_t *)(uintptr_t)(hb + 0x58);
        float hx0, hy0, hx1, hy1, hcx, hcy;
        if (eui_pane_rect(hp, &hx0, &hy0, &hx1, &hy1, &hcx, &hcy) &&
            hcx > 650.0f && hcx < 1200.0f && hcy > -360.0f && hcy < 360.0f) {
            // PaMessageBtn_00 parks 50x50 B_Hit_00 at local (+510, 0); visible Window_01 (260x64) sits at (hcx - 510, hcy)
            float vcx = hcx - 510.0f;
            *x0 = vcx - 135.0f; *x1 = vcx + 135.0f;
            *y0 = hcy - 32.0f;  *y1 = hcy + 32.0f;
            *sx = hcx; *sy = hcy;
            return 4;
        }
    }
    return mode;
}

extern uint64_t renderer_present_count(void);
static uint64_t g_opt_pending_scr = 0;
static uint32_t g_opt_pending_op = 3;
static uint64_t g_opt_pending_frame = 0;

static int fix_opt_decide_190(Cpu *c) {
    uint64_t scr = c->x[0];
    if (scr && scr == g_opt_pending_scr && g_opt_pending_op <= 2 && scr + 0x36d0 < GUEST_HI) {
        uint64_t pf = renderer_present_count() + 1;
        if (pf >= g_opt_pending_frame && pf - g_opt_pending_frame <= 8) {
            *(uint32_t *)(uintptr_t)(scr + 0x36c0) = g_opt_pending_op;
            LOG("[opt-decide] applied op=%u at 0xe30668 (dt=%llu frames)\n",
                g_opt_pending_op, (unsigned long long)(pf - g_opt_pending_frame));
        }
        g_opt_pending_op = 3;
    }
    return 0; // always execute original ldr w8, [x0, #0x36b0]
}

static int32_t  g_catgrid_pending_cat = -1;
static uint64_t g_catgrid_pending_frame = 0;
static uint64_t g_catgrid_last_trig_pf = 0;
static float    g_catgrid_pending_ux = 0.0f, g_catgrid_pending_uy = 0.0f;
static bool     g_catgrid_pending_xy = false;
static uint64_t g_msg74_choices_frame = 0;
bool dt_native_msg74_has_choices(void) {
    extern uint64_t renderer_present_count(void);
    extern bool framepace_screen_active_190(int);
    if (!framepace_screen_active_190(68)) return false;
    uint64_t pf = renderer_present_count() + 1;
    uint64_t cf = g_msg74_choices_frame;
    return cf != 0 && pf >= cf && (pf - cf) <= 3;
}

// Live nearest selectable icon on AppMap (sid=42) + Direct-Touch Tap & Native Magnet Glide + Compendium/Slate modal flags
static _Atomic float    g_map_near_x = 0.0f;
static _Atomic float    g_map_near_y = 0.0f;
static _Atomic float    g_map_near_dist = 9999.0f;
static _Atomic uint64_t g_map_near_pf = 0;

static _Atomic int      g_map_tap_pending = 0;
static _Atomic float    g_map_tap_ux = 0.0f;
static _Atomic float    g_map_tap_uy = 0.0f;
static _Atomic int      g_map_tap_a_ready = 0;
static uint64_t         g_map_tap_a_due_pf = 0;
static _Atomic int      g_map_magnet_active = 0;
static _Atomic int      g_map_cursor_free_flag = 0;

static _Atomic int      g_comp_sensor_mode_flag = 0;
static _Atomic int      g_comp_detail_open_flag = 0;
static _Atomic int      g_album_detail_open_flag = 0;
static _Atomic int      g_slate_tabs_locked_flag = 0;
static _Atomic int      g_has_sensor_plus_flag = 0;
static _Atomic int      g_comp_can_target_flag = 0;
static _Atomic int      g_comp_page_step_req = 0;
static _Atomic int      g_album_page_step_req = 0;
_Atomic int             g_native_title_pack_mode = 0;

int native_title_pack_mode(void) { return atomic_load_explicit(&g_native_title_pack_mode, memory_order_acquire); }

void dt_native_sync_slate_flags_internal(int cs, int cd, int ad, int sl, int sp, int ct) {
    atomic_store_explicit(&g_comp_sensor_mode_flag, cs, memory_order_release);
    atomic_store_explicit(&g_comp_detail_open_flag, cd, memory_order_release);
    atomic_store_explicit(&g_album_detail_open_flag, ad, memory_order_release);
    atomic_store_explicit(&g_slate_tabs_locked_flag, sl, memory_order_release);
    atomic_store_explicit(&g_has_sensor_plus_flag, sp, memory_order_release);
    atomic_store_explicit(&g_comp_can_target_flag, ct, memory_order_release);
}
bool dt_native_comp_sensor_mode(void)  { return atomic_load_explicit(&g_comp_sensor_mode_flag, memory_order_acquire) != 0; }
bool dt_native_comp_detail_open(void)  { return atomic_load_explicit(&g_comp_detail_open_flag, memory_order_acquire) != 0; }
bool dt_native_album_detail_open(void) { return atomic_load_explicit(&g_album_detail_open_flag, memory_order_acquire) != 0; }
bool dt_native_slate_tabs_locked(void) { return atomic_load_explicit(&g_slate_tabs_locked_flag, memory_order_acquire) != 0; }
bool dt_native_has_sensor_plus(void)   { return atomic_load_explicit(&g_has_sensor_plus_flag, memory_order_acquire) != 0; }
bool dt_native_comp_can_target(void)   { return atomic_load_explicit(&g_comp_can_target_flag, memory_order_acquire) != 0; }
void dt_native_comp_page_step(int dir) {
    if (dir != 0) atomic_store_explicit(&g_comp_page_step_req, dir > 0 ? 1 : -1, memory_order_release);
}
void dt_native_album_page_step(int dir) {
    if (dir != 0) atomic_store_explicit(&g_album_page_step_req, dir > 0 ? 1 : -1, memory_order_release);
}

void dt_native_map_request_tap(float ux, float uy) {
    atomic_store_explicit(&g_map_tap_ux, ux, memory_order_relaxed);
    atomic_store_explicit(&g_map_tap_uy, uy, memory_order_relaxed);
    atomic_store_explicit(&g_map_magnet_active, 0, memory_order_release);
    atomic_store_explicit(&g_map_tap_pending, 1, memory_order_release);
}
bool dt_native_map_take_tap_a_ready(void) {
    return atomic_exchange_explicit(&g_map_tap_a_ready, 0, memory_order_acq_rel) != 0;
}
void dt_native_map_set_magnet_active(bool on) {
    atomic_store_explicit(&g_map_magnet_active, on ? 1 : 0, memory_order_release);
}
bool dt_native_map_cursor_free(void) {
    return atomic_load_explicit(&g_map_cursor_free_flag, memory_order_acquire) != 0;
}

bool dt_native_get_map_nearest_icon(float *out_x, float *out_y, float *out_dist) {
    uint64_t now_pf = renderer_present_count() + 1;
    uint64_t pf = atomic_load_explicit(&g_map_near_pf, memory_order_acquire);
    if (pf == 0 || now_pf < pf || now_pf - pf > 4) return false;
    float d = atomic_load_explicit(&g_map_near_dist, memory_order_relaxed);
    if (!isfinite(d) || d >= 120.0f) return false;
    if (out_x) *out_x = atomic_load_explicit(&g_map_near_x, memory_order_relaxed);
    if (out_y) *out_y = atomic_load_explicit(&g_map_near_y, memory_order_relaxed);
    if (out_dist) *out_dist = d;
    return true;
}

static bool map_jump_to_190(Cpu *c, uint64_t map_mgr, float new_mx, float new_my) {
    if (!c || g_game_version != 190 || !MAIN_BASE) return false;
    if (!isfinite(new_mx) || !isfinite(new_my)) return false;
    uint64_t a_jump = MAIN_BASE + 0xd8c89cull;
    if (a_jump < GUEST_LO || a_jump + 4 >= GUEST_HI) return false;
    if (*(const uint32_t *)(uintptr_t)a_jump != 0xd100c3ffu) return false;
    uint64_t sp_pos = (c->sp - 0x20ull) & ~0xfull;
    if (sp_pos < GUEST_LO || sp_pos + 0x10 >= GUEST_HI) return false;
    Cpu saved = *c;
    *(float *)(uintptr_t)(sp_pos + 0) = new_mx;
    *(float *)(uintptr_t)(sp_pos + 4) = new_my;
    c->sp = sp_pos;
    c->x[0] = map_mgr;
    c->x[1] = sp_pos;
    guest_call(c, a_jump);
    *c = saved;
    return true;
}

static bool map_icon_selectable_190(Cpu *c, uint64_t icon) {
    // Exact match to BOTW 0xdb0814: icon+0x8 handler must exist and derive from selectable RTTI (MAIN_BASE + 0x1e19248)
    uint64_t h = *(const uint64_t *)(uintptr_t)(icon + 0x8);
    if (h < GUEST_LO || h + 8 >= GUEST_HI) return false;
    uint64_t vt = *(const uint64_t *)(uintptr_t)h;
    if (vt < GUEST_LO || vt + 8 >= GUEST_HI) return false;
    uint64_t fn = *(const uint64_t *)(uintptr_t)vt;
    if (fn < GUEST_LO || fn + 4 >= GUEST_HI) return false;
    Cpu saved = *c;
    c->x[0] = h;
    c->x[1] = MAIN_BASE + 0x1e19248ull;
    guest_call(c, fn);
    bool sel = (c->x[0] & 1u) != 0;
    *c = saved;
    return sel;
}

static bool map_scan_nearest_icon_190(Cpu *c, uint64_t map_mgr, float ref_x, float ref_y, float max_r,
                                      float *out_ix, float *out_iy, float *out_dist) {
    if (!c || g_game_version != 190 || !MAIN_BASE) return false;
    if (map_mgr < GUEST_LO || map_mgr + 0x680 >= GUEST_HI) return false;
    static const uint32_t kLists[4][2] = {
        { 0x5d8u, 1u },  // Locations (Shrines, Towers, Tech Labs, Divine Beasts, etc.)
        { 0x668u, 0u },  // Stamps
        { 0x620u, 0u },  // Pins
        { 0x280u, 0u },  // Travel Medallion, Horse, etc.
    };
    float best_d = max_r, best_ix = 0.0f, best_iy = 0.0f;
    bool found = false;
    for (int li = 0; li < 4; li++) {
        uint64_t sent = map_mgr + kLists[li][0];
        uint64_t nd = *(const uint64_t *)(uintptr_t)(sent + 8);
        for (int g = 0; g < 512 && nd && nd != sent; g++) {
            if (nd < GUEST_LO + 8 || nd + 0x10 >= GUEST_HI) break;
            uint64_t icon = *(const uint64_t *)(uintptr_t)(nd - 8);
            uint64_t nxt  = *(const uint64_t *)(uintptr_t)(nd + 8);
            if (icon >= GUEST_LO && icon + 0x90 < GUEST_HI) {
                bool ok = true;
                if (kLists[li][1]) {
                    uint32_t st = *(const uint32_t *)(uintptr_t)(icon + 0x80);
                    if (st != 1u && st != 2u) ok = false;
                }
                // Pure inline equivalent of 0xd7b4fc (MapIcon::isVisible) + bit 4 of icon+0x3c
                if (ok) {
                    uint32_t kind = *(const uint32_t *)(uintptr_t)(icon + 0x24);
                    if (kind >= 32u || (((0xFE7FFFFFu >> kind) & 1u) == 0u)) ok = false;
                }
                if (ok && ((*(const uint8_t *)(uintptr_t)(icon + 0x3c) & 0x10u) != 0)) {
                    float ix = *(const float *)(uintptr_t)(icon + 0x34);
                    float iy = *(const float *)(uintptr_t)(icon + 0x38);
                    if (isfinite(ix) && isfinite(iy) && fabsf(ix) < 638.0f && fabsf(iy) < 355.0f) {
                        float d = hypotf(ix - ref_x, iy - ref_y);
                        if (d < best_d && map_icon_selectable_190(c, icon)) {
                            best_d = d;
                            best_ix = ix;
                            best_iy = iy;
                            found = true;
                        }
                    }
                }
            }
            if (nxt == nd) break;
            nd = nxt;
        }
    }
    if (found) {
        if (out_ix) *out_ix = best_ix;
        if (out_iy) *out_iy = best_iy;
        if (out_dist) *out_dist = best_d;
    }
    return found;
}

static void grid_apply_page_step_190(Cpu *c, uint64_t scr, _Atomic int *req_ptr, bool detail_open, uint64_t gctrl_off) {
    int step = atomic_exchange_explicit(req_ptr, 0, memory_order_acq_rel);
    if (step == 0 || !c || g_game_version != 190 || !MAIN_BASE) return;
    if (detail_open) return;
    if (scr < GUEST_LO || scr + gctrl_off + 8 >= GUEST_HI) return;
    if (*(const uint8_t *)(uintptr_t)(scr + 0xfe) != 2u) return;
    uint64_t gctrl = *(const uint64_t *)(uintptr_t)(scr + gctrl_off);
    if (gctrl < GUEST_LO || gctrl + 0x320 >= GUEST_HI) return;
    uint64_t fn = MAIN_BASE + (step > 0 ? 0xd6c624ull : 0xd6c730ull);
    uint32_t exp = (step > 0) ? 0xa9be7bfdu : 0xf9414808u;
    if (fn < GUEST_LO || fn + 4 >= GUEST_HI) return;
    if (*(const uint32_t *)(uintptr_t)fn != exp) return;
    Cpu saved = *c;
    c->x[0] = gctrl;
    guest_call(c, fn);
    *c = saved;
}

// Fresh-save & full-save Inventory (PauseMenu_00, sid=46) live unlocked category icon hit-test
int dt_native_hit_inv_cat(float ux, float uy) {
    uint64_t sm_ptr = MAIN_BASE + 0x1d66d58ull;
    if (sm_ptr < GUEST_LO || sm_ptr + 8 >= GUEST_HI) return -1;
    uint64_t holder = *(const uint64_t *)(uintptr_t)sm_ptr;
    if (holder < GUEST_LO || holder + 8 >= GUEST_HI) return -1;
    uint64_t sm = *(const uint64_t *)(uintptr_t)holder;
    if (sm < GUEST_LO || sm + 0x38 >= GUEST_HI) return -1;
    uint32_t cnt = *(const uint32_t *)(uintptr_t)(sm + 0x28);
    uint64_t arr = *(const uint64_t *)(uintptr_t)(sm + 0x30);
    if (cnt <= 46 || arr < GUEST_LO || arr + 47 * 8 >= GUEST_HI) return -1;
    uint64_t scr = *(const uint64_t *)(uintptr_t)(arr + 46 * 8ull);
    if (scr < GUEST_LO || scr + 0x3a60 >= GUEST_HI) return -1;
    uint8_t st = *(const uint8_t *)(uintptr_t)(scr + 0xfe);
    if (st != 1 && st != 2) return -1;
    if (*(const int32_t *)(uintptr_t)(scr + 0x3a48) != 0) return -1; // 0 = Inventory

    int best_cat = -1;
    float best_d = 1e9f;
    for (int cat = 0; cat < 7; cat++) {
        uint64_t slot = scr + 0x3690ull + (uint64_t)cat * 0x80ull;
        int32_t start_pg = *(const int32_t *)(uintptr_t)(slot + 0x78ull); // +0x3708 + cat*0x80
        if (start_pg < 0) continue; // empty/locked category on fresh save!
        uint64_t pane = *(const uint64_t *)(uintptr_t)(slot + 0x20ull); // TabIcon(+0x36a8)->mPane(+0x08)
        float x0, y0, x1, y1, cx, cy;
        if (eui_pane_rect(pane, &x0, &y0, &x1, &y1, &cx, &cy)) {
            float hw = fmaxf(32.0f, (x1 - x0) * 0.65f);
            float hh = fmaxf(32.0f, (y1 - y0) * 0.65f);
            if (ux >= cx - hw && ux <= cx + hw && uy >= cy - hh && uy <= cy + hh) {
                float d = (ux - cx) * (ux - cx) + (uy - cy) * (uy - cy);
                if (best_cat < 0 || d < best_d) {
                    best_cat = cat;
                    best_d = d;
                }
            }
        }
    }
    if (best_cat >= 0) {
        LOG("[inv-cat-hit] ux=%.0f uy=%.0f -> unlocked cat=%d\n", ux, uy, best_cat);
    }
    return best_cat;
}

static int eui_parse_cat_pane_idx(const char *pnm) {
    static const char *const pfxs[] = {
        "Pa_CategoryS_", "Pa_Category_", "Pa_ChallengeCategory_", "Pa_QuestCategory_"
    };
    for (int i = 0; i < 4; i++) {
        size_t len = strlen(pfxs[i]);
        if (!strncmp(pnm, pfxs[i], len)) {
            char d0 = pnm[len], d1 = pnm[len + 1];
            if (d0 >= '0' && d0 <= '9') {
                int v = (d1 >= '0' && d1 <= '9') ? ((d0 - '0') * 10 + (d1 - '0')) : (d0 - '0');
                if (v >= 0 && v < 12) return v;
            }
        }
    }
    return -1;
}

static void eui_find_cat_pane_hit_walk(uint64_t pane, uint64_t root, int depth, int *visited,
                                       float ux, float uy, int *out_idx, float *out_dist) {
    if (depth > 14 || *visited >= 2400 || pane < GUEST_LO || pane + 0xa8 >= GUEST_HI) return;
    (*visited)++;
    if (pane != root) {
        uint8_t fl = *(const uint8_t *)(uintptr_t)(pane + 0x58);
        uint8_t ga = *(const uint8_t *)(uintptr_t)(pane + 0x5a);
        if ((fl & 1u) == 0 || ga == 0) return;
        char pnm[32];
        eui_find_pane_name(pane, pnm);
        int idx = eui_parse_cat_pane_idx(pnm);
        if (idx >= 0) {
            float x0, y0, x1, y1, cx, cy;
            if (eui_pane_rect(pane, &x0, &y0, &x1, &y1, &cx, &cy)) {
                // Only match actual top-row category icons (cy >= 145) with a tight 34x36 half-box around icon center
                if (cy >= 145.0f && cy <= 330.0f) {
                    float hw = 34.0f, hh = 36.0f;
                    if (ux >= cx - hw && ux <= cx + hw && uy >= cy - hh && uy <= cy + hh) {
                        float d = (ux - cx) * (ux - cx) + (uy - cy) * (uy - cy);
                        if (*out_idx < 0 || d < *out_dist) {
                            *out_idx = idx;
                            *out_dist = d;
                        }
                    }
                }
            }
        }
    }
    uint64_t sent = pane + 0x20;
    uint64_t link = *(const uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link && link != sent; i++) {
        if (link < GUEST_LO + 8 || link + 0x10 >= GUEST_HI) break;
        eui_find_cat_pane_hit_walk(link - 0x08, root, depth + 1, visited, ux, uy, out_idx, out_dist);
        link = *(const uint64_t *)(uintptr_t)(link + 0x08);
    }
}

static bool eui_try_native_cat_tap(uint64_t scr, uint32_t sid, float ux, float uy, uint64_t pf) {
    extern void dt_native_set_comp_target(int cat);
    extern void dt_native_set_log_target(int tab);
    extern void dt_native_set_inv_cat_target(int cat);
    if (uy < 135.0f || scr < GUEST_LO || scr + 0x40 >= GUEST_HI) return false;

    // PauseMenu_00 (sid 46): Inventory (eng=0) and Adventure Log (eng=2)
    if (sid == 46 && scr + 0x3a60 < GUEST_HI) {
        int32_t eng = *(const int32_t *)(uintptr_t)(scr + 0x3a48);
        if (eng == 0) {
            int hit = dt_native_hit_inv_cat(ux, uy);
            if (hit < 0) {
                uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
                if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
                    uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
                    int visited = 0, hi = -1; float bd = 1e9f;
                    eui_find_cat_pane_hit_walk(root, root, 0, &visited, ux, uy, &hi, &bd);
                    if (hi >= 0 && hi <= 6) {
                        int32_t spg = *(const int32_t *)(uintptr_t)(scr + 0x3690ull + (uint64_t)hi * 0x80ull + 0x78ull);
                        if (spg >= 0) hit = hi;
                    }
                }
            }
            if (hit >= 0 && hit <= 6) {
                dt_native_set_inv_cat_target(hit);
                LOG("[catgrid-tap] sid=46 INV ux=%.0f uy=%.0f -> cat=%d\n", ux, uy, hit);
                return true;
            }
            return false;
        }
        if (eng == 2) {
            uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
            if (lyt >= GUEST_LO && lyt + 0x20 < GUEST_HI) {
                uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
                int visited = 0, hi = -1; float bd = 1e9f;
                eui_find_cat_pane_hit_walk(root, root, 0, &visited, ux, uy, &hi, &bd);
                if (hi >= 0 && hi <= 3) {
                    dt_native_set_log_target(hi);
                    LOG("[catgrid-tap] sid=46 LOG ux=%.0f uy=%.0f -> tab=%d\n", ux, uy, hi);
                    return true;
                }
            }
            return false;
        }
        return false;
    }

    uint64_t lyt = *(const uint64_t *)(uintptr_t)(scr + 0x30);
    if (lyt < GUEST_LO || lyt + 0x20 >= GUEST_HI) return false;
    uint64_t root = *(const uint64_t *)(uintptr_t)(lyt + 0x18);
    int visited = 0, hit_idx = -1;
    float best_d = 1e9f;
    eui_find_cat_pane_hit_walk(root, root, 0, &visited, ux, uy, &hit_idx, &best_d);
    if (hit_idx >= 0) {
        if (sid == 33 && hit_idx <= 4) {
            dt_native_set_comp_target(hit_idx);
            LOG("[catgrid-tap] sid=33 COMP ux=%.0f uy=%.0f -> cat=%d\n", ux, uy, hit_idx);
            return true;
        }
        // Merchant Shop/Sell (sid 19, 20, 21, 23): cache BOTH (ux, uy) and pane idx for CategoryGrid 1-frame jump
        g_catgrid_pending_cat = hit_idx;
        g_catgrid_pending_ux = ux;
        g_catgrid_pending_uy = uy;
        g_catgrid_pending_xy = true;
        g_catgrid_pending_frame = pf;
        LOG("[catgrid-tap] sid=%u SHOP ux=%.0f uy=%.0f -> cat=%d\n", sid, ux, uy, hit_idx);
        return true;
    }
    return false;
}

static int fix_catgrid_update_190(Cpu *c) {
    extern bool dt_native_eui_poll(float *ux, float *uy, int *hold, int *trig, int *rel);
    extern void dt_native_note_eui_hit(uint64_t ms);
    extern void dt_native_set_down_hit(bool hit);
    uint64_t pf = renderer_present_count() + 1;
    uint64_t grid = c->x[0];
    if (grid < GUEST_LO || grid + 0x2f8 >= GUEST_HI) return 0;

    int32_t tab_cap = *(const int32_t *)(uintptr_t)(grid + 0x288);
    int32_t tab_cnt = *(const int32_t *)(uintptr_t)(grid + 0x2a8);
    uint64_t arr    = *(const uint64_t *)(uintptr_t)(grid + 0x290);
    if (tab_cnt < 2 || tab_cnt > 12 || tab_cnt > tab_cap || arr < GUEST_LO || arr + (uint64_t)tab_cnt * 8ull >= GUEST_HI)
        return 0;

    // Never hijack Shop/CategoryGrid taps while a MessageDialog(74) choice box is active
    if (g_msg74_choices_frame != 0 && pf >= g_msg74_choices_frame && pf - g_msg74_choices_frame <= 2)
        return 0;

    int32_t tgt = -1;

    // 1. Direct universal hit-test against every CategoryTab's own live icon pane ([[tab+0x2e0]+0x08])
    float ux = 0.0f, uy = 0.0f;
    int hold = 0, trig = 0, rel = 0;
    bool have_tap = false;
    if (pf != g_catgrid_last_trig_pf && dt_native_eui_poll(&ux, &uy, &hold, &trig, &rel) && trig) {
        have_tap = true;
    } else if (g_catgrid_pending_xy && pf >= g_catgrid_pending_frame && pf - g_catgrid_pending_frame <= 6) {
        ux = g_catgrid_pending_ux;
        uy = g_catgrid_pending_uy;
        have_tap = true;
    }
    if (have_tap && uy >= 135.0f) {
        int best_i = -1;
        float best_d = 1e9f;
        for (int i = 0; i < tab_cnt; i++) {
            uint64_t tab = *(const uint64_t *)(uintptr_t)(arr + (uint64_t)i * 8ull);
            if (tab < GUEST_LO || tab + 0x390 >= GUEST_HI) continue;
            uint8_t dis0 = *(const uint8_t *)(uintptr_t)(tab + 0x38c);
            uint8_t dis1 = *(const uint8_t *)(uintptr_t)(tab + 0x38d);
            if (dis0 | dis1) continue;
            uint64_t ticon = *(const uint64_t *)(uintptr_t)(tab + 0x2e0);
            if (ticon < GUEST_LO || ticon + 0x18 >= GUEST_HI)
                ticon = *(const uint64_t *)(uintptr_t)(tab + 0x2e8);
            if (ticon < GUEST_LO || ticon + 0x18 >= GUEST_HI) continue;
            uint64_t pane = *(const uint64_t *)(uintptr_t)(ticon + 0x08);
            if (pane < GUEST_LO || pane + 0x98 >= GUEST_HI) continue;
            uint8_t pfl = *(const uint8_t *)(uintptr_t)(pane + 0x58);
            uint8_t pga = *(const uint8_t *)(uintptr_t)(pane + 0x5a);
            if ((pfl & 1u) == 0 || pga == 0) continue;
            float x0, y0, x1, y1, cx, cy;
            if (eui_pane_rect(pane, &x0, &y0, &x1, &y1, &cx, &cy)) {
                float hw = 34.0f, hh = 38.0f;
                if (ux >= cx - hw && ux <= cx + hw && uy >= cy - hh && uy <= cy + hh) {
                    float d = (ux - cx) * (ux - cx) + (uy - cy) * (uy - cy);
                    if (best_i < 0 || d < best_d) {
                        best_i = i;
                        best_d = d;
                    }
                }
            }
        }
        if (best_i >= 0) {
            g_catgrid_last_trig_pf = pf;
            g_catgrid_pending_cat = -1;
            g_catgrid_pending_xy = false;
            dt_native_note_eui_hit(pf);
            dt_native_set_down_hit(true);
            tgt = best_i;
        }
    }

    // 2. Fallback from layout-tree Pa_Category* walk (handles ShopBtnList where pane index matches tab index)
    if (tgt < 0 && g_catgrid_pending_cat >= 0) {
        if (pf >= g_catgrid_pending_frame && pf - g_catgrid_pending_frame <= 6) {
            int want = g_catgrid_pending_cat;
            if (want < tab_cnt) tgt = want;
        }
        g_catgrid_pending_cat = -1;
        g_catgrid_pending_xy = false;
    }

    if (tgt >= 0 && tgt < tab_cnt) {
        uint64_t tab = *(const uint64_t *)(uintptr_t)(arr + (uint64_t)tgt * 8ull);
        if (tab >= GUEST_LO && tab + 0x390 < GUEST_HI) {
            uint8_t dis0 = *(const uint8_t *)(uintptr_t)(tab + 0x38c);
            uint8_t dis1 = *(const uint8_t *)(uintptr_t)(tab + 0x38d);
            int32_t cur_cat = *(const int32_t *)(uintptr_t)(grid + 0x2e8);
            if (!(dis0 | dis1) && tgt != cur_cat) {
                c->x[1] = 0;             // item 0 in target category
                c->x[2] = (uint64_t)tgt; // target category index
                LOG("[catgrid-native] 1-frame jump cur=%d -> cat=%d (n_tabs=%d)\n", cur_cat, tgt, tab_cnt);
                return 1; // jump to alt=0x7000d6c240 (full native CategoryGrid wrapper)
            }
        }
    }
    return 0;
}

static int fix_eui_hit_190(Cpu *c) {
    extern bool dt_native_eui_poll(float *ux, float *uy, int *hold, int *trig, int *rel);
    extern uint64_t renderer_present_count(void);
    extern bool framepace_title_has_subscreen(void);
    extern bool framepace_paused(void);
    extern bool framepace_screen_active_190(int sid);
    extern void dt_native_queue_opt_step(int dir);
    extern void dt_native_note_eui_hit(uint64_t ms);
    extern void dt_native_set_down_hit(bool hit);
    extern void dt_native_mark_modal_eui(uint64_t frame, uint32_t sid);

    uint64_t scr = c->x[19], hitmgr = c->x[0], vt = c->x[8];
    if (!scr || !hitmgr || !vt) return 0;
    if (scr < GUEST_LO || scr + 0x1cf0 >= GUEST_HI) return 0;
    if (hitmgr < GUEST_LO || hitmgr + 0x40 >= GUEST_HI) return 0;
    if (vt < GUEST_LO || vt + 0x18 >= GUEST_HI) return 0;

    uint64_t pf = renderer_present_count() + 1;
    if (pf != g_last_sync_frame) {
        g_last_sync_frame = pf;
        eui_sync_pause_and_link_yaw();
        eui_check_capture_dump(pf);
    }

    if (*(const uint8_t *)(uintptr_t)(scr + 0xfe) != 2) return 0;
    extern int framepace_slate_tab_190(void);
    uint32_t sid = *(const uint32_t *)(uintptr_t)(scr + 0xc0);
    if (eui_is_world_hud_sid(sid)) return 0;
    if (sid == 42 && (!framepace_paused() || framepace_slate_tab_190() != 1)) return 0;

    uint64_t head = hitmgr + 0x8;
    uint64_t prev_end = *(const uint64_t *)(uintptr_t)(hitmgr + 0x10);
    bool hm_empty = (prev_end == head || prev_end < GUEST_LO || prev_end >= GUEST_HI);

    // Auto-detect unpaused modal EUI strictly for genuine Shop/Talk/Dialog screens (never gameplay HUD/minimap!)
    bool is_modal_cand = (sid == 4 || sid == 17 || sid == 19 || sid == 20 || sid == 21 || sid == 23 ||
                          sid == 48 || sid == 49 || sid == 50 || sid == 52 || sid == 53 || sid == 55 ||
                          sid == 56 || sid == 57 || sid == 59 || sid == 60 || sid == 61 ||
                          sid == 62 || sid == 63 || sid == 74 || sid == 76 || sid == 97 || sid == 98);
    bool is_msg_dlg = (sid == 17 || sid == 74 || sid == 76);
    bool scr_hit_on = is_msg_dlg || (*(const uint8_t *)(uintptr_t)(scr + 0x1ce0) != 0);
    bool is_world_hud_sid = (sid == 0 || sid == 2 || sid == 3 || sid == 12 || sid == 13 || sid == 34 || sid == 37 || sid == 40 || sid == 41 || sid == 42 || sid == 45);
    if (!framepace_paused() && !is_world_hud_sid && is_modal_cand && !hm_empty && scr_hit_on) {
        uint64_t c0 = head;
        for (int g = 0; g < 48; g++) {
            uint64_t nx = *(const uint64_t *)(uintptr_t)c0;
            if (!nx || nx == head || nx < GUEST_LO || nx + 0x60 >= GUEST_HI) break;
            uint64_t hb0 = nx - 0x8;
            uint16_t fl0 = *(const uint16_t *)(uintptr_t)(hb0 + 0x3a);
            float tx0, ty0, tx1, ty1, sx0, sy0;
            bool ok = ((fl0 & 0x10u) != 0) || sid == 17 || sid == 19 || sid == 20 || sid == 21 || sid == 23 || sid == 74 || sid == 76;
            if (ok && eui_button_rect_ex(sid, hb0, &tx0, &ty0, &tx1, &ty1, &sx0, &sy0) > 0) {
                dt_native_mark_modal_eui(pf, sid);
                break;
            }
            if (nx == prev_end) break;
            c0 = nx;
        }
    }

    // Auto-detect ANY unpaused interactive menu (Buy/Sell/Dye/Stable/Fairy/unknown) for top-right X (TB_B)
    // Strictly excludes World HUD, Talk/Dialog, Cutscenes/Demos, Title, and Pause/Map.
    if (!framepace_paused() && !is_world_hud_sid && !eui_is_non_closable_sid(sid) && !hm_empty && scr_hit_on) {
        extern bool framepace_screen_active_190(int sid);
        extern void dt_native_mark_closable_menu(uint64_t frame, uint32_t sid);
        if (!framepace_screen_active_190(69) && !framepace_screen_active_190(75) &&
            !framepace_screen_active_190(86) && !framepace_screen_active_190(89)) {
            uint64_t c1 = head;
            for (int g = 0; g < 48; g++) {
                uint64_t nx = *(const uint64_t *)(uintptr_t)c1;
                if (!nx || nx == head || nx < GUEST_LO || nx + 0x60 >= GUEST_HI) break;
                uint64_t hb1 = nx - 0x8;
                float tx0, ty0, tx1, ty1, sx0, sy0;
                if (eui_button_rect_ex(sid, hb1, &tx0, &ty0, &tx1, &ty1, &sx0, &sy0) > 0 &&
                    (tx1 - tx0) >= 24.0f && (ty1 - ty0) >= 18.0f) {
                    dt_native_mark_closable_menu(pf, sid);
                    static uint32_t s_last_logged_closable = 0xFFFFFFFFu;
                    if (s_last_logged_closable != sid) {
                        s_last_logged_closable = sid;
                        LOG("[closable-menu] auto-X active on sid=%u\n", sid);
                    }
                    break;
                }
                if (nx == prev_end) break;
                c1 = nx;
            }
        }
    }

    if (!scr_hit_on &&
        !is_modal_cand && sid != 31 && sid != 32 && sid != 33 && sid != 34 && sid != 42 && sid != 46)
        return 0;

    // AppMap (sid=42): Native Direct-Touch Tap (tap icon -> snap & select; tap terrain -> jump & stamp) + Full 4-List Icon Magnetism
    bool map_free_now = false;
    if (sid == 42 && g_game_version == 190 && MAIN_BASE && !framepace_screen_active_190(34)) {
        uint64_t mm_ptr = MAIN_BASE + 0x1e17ef8ull;
        uint64_t mm = (mm_ptr >= GUEST_LO && mm_ptr + 8 < GUEST_HI) ? *(const uint64_t *)(uintptr_t)mm_ptr : 0;
        if (mm >= GUEST_LO && mm + 0x3900 < GUEST_HI) {
            bool cur_enabled = (*(const uint8_t *)(uintptr_t)(mm + 0x3885) != 0) &&
                               (*(const uint8_t *)(uintptr_t)(mm + 0x38c8) != 0);
            map_free_now = cur_enabled && !framepace_screen_active_190(68) && !framepace_screen_active_190(62);
            atomic_store_explicit(&g_map_cursor_free_flag, map_free_now ? 1 : 0, memory_order_release);
            float zoom = *(const float *)(uintptr_t)(mm + 0x888);
            if (map_free_now && isfinite(zoom) && zoom >= 0.01f && zoom <= 20.0f) {
                float cur_mx = *(const float *)(uintptr_t)(mm + 0x3868);
                float cur_my = *(const float *)(uintptr_t)(mm + 0x386c);
                float cur_cx = *(const float *)(uintptr_t)(mm + 0x3878);
                float cur_cy = *(const float *)(uintptr_t)(mm + 0x387c);
                // 1) Pending direct-touch tap on map
                if (atomic_exchange_explicit(&g_map_tap_pending, 0, memory_order_acq_rel) != 0) {
                    float tux = atomic_load_explicit(&g_map_tap_ux, memory_order_relaxed);
                    float tuy = atomic_load_explicit(&g_map_tap_uy, memory_order_relaxed);
                    float ix = tux, iy = tuy, id = 9999.0f;
                    bool hit_icon = map_scan_nearest_icon_190(c, mm, tux, tuy, 48.0f, &ix, &iy, &id);
                    float tx = hit_icon ? ix : tux;
                    float ty = hit_icon ? iy : tuy;
                    float dx = tx - cur_cx, dy = ty - cur_cy;
                    float dist = hypotf(dx, dy);
                    if (dist > 8.0f) {
                        map_jump_to_190(c, mm, cur_mx + dx / zoom, cur_my + dy / zoom);
                        // Immediately sync live cursor screen pos and clear stale hovered Stamp/Icon + MapScrollCtrl snap target
                        float nm_x = *(const float *)(uintptr_t)(mm + 0x3868);
                        float nm_y = *(const float *)(uintptr_t)(mm + 0x386c);
                        float sc_x = *(const float *)(uintptr_t)(mm + 0x880);
                        float sc_y = *(const float *)(uintptr_t)(mm + 0x884);
                        if (isfinite(nm_x) && isfinite(nm_y) && isfinite(sc_x) && isfinite(sc_y)) {
                            *(float *)(uintptr_t)(mm + 0x3878) = (nm_x + sc_x) * zoom;
                            *(float *)(uintptr_t)(mm + 0x387c) = (nm_y + sc_y) * zoom;
                        }
                        uint64_t mim_ptr = MAIN_BASE + 0x1e18eb8ull;
                        if (mim_ptr >= GUEST_LO && mim_ptr + 8 < GUEST_HI) {
                            uint64_t mim = *(const uint64_t *)(uintptr_t)mim_ptr;
                            if (mim >= GUEST_LO && mim + 0x420 < GUEST_HI) {
                                *(uint64_t *)(uintptr_t)(mim + 0x410) = 0;
                                *(uint64_t *)(uintptr_t)(mim + 0x408) = 0;
                            }
                        }
                        if (scr >= GUEST_LO && scr + 0x3630 < GUEST_HI) {
                            uint64_t mctrl = *(const uint64_t *)(uintptr_t)(scr + 0x3628);
                            if (mctrl >= GUEST_LO && mctrl + 0xb358 < GUEST_HI) {
                                *(uint8_t *)(uintptr_t)(mctrl + 0xb33a) = 0;
                                *(uint32_t *)(uintptr_t)(mctrl + 0xb350) = 0;
                            }
                        }
                        g_map_tap_a_due_pf = pf + 3;
                    } else {
                        g_map_tap_a_due_pf = pf;
                    }
                    atomic_store_explicit(&g_map_magnet_active, 0, memory_order_release);
                }
                if (g_map_tap_a_due_pf != 0 && pf >= g_map_tap_a_due_pf) {
                    g_map_tap_a_due_pf = 0;
                    atomic_store_explicit(&g_map_tap_a_ready, 1, memory_order_release);
                }
                // 2) Full 4-list nearest selectable icon around live cursor + smooth native magnetic glide
                float nix = 0.0f, niy = 0.0f, ndist = 9999.0f;
                if (map_scan_nearest_icon_190(c, mm, cur_cx, cur_cy, 96.0f, &nix, &niy, &ndist)) {
                    float dx = nix - cur_cx, dy = niy - cur_cy;
                    atomic_store_explicit(&g_map_near_x, dx, memory_order_relaxed);
                    atomic_store_explicit(&g_map_near_y, dy, memory_order_relaxed);
                    atomic_store_explicit(&g_map_near_dist, ndist, memory_order_relaxed);
                    atomic_store_explicit(&g_map_near_pf, pf, memory_order_release);
                    if (atomic_load_explicit(&g_map_magnet_active, memory_order_acquire) != 0 && g_map_tap_a_due_pf == 0) {
                        if (ndist <= 1.2f || ndist >= 86.0f) {
                            atomic_store_explicit(&g_map_magnet_active, 0, memory_order_release);
                        } else {
                            float frac = (ndist < 5.0f) ? 1.0f : 0.38f;
                            map_jump_to_190(c, mm, cur_mx + (dx * frac) / zoom, cur_my + (dy * frac) / zoom);
                        }
                    }
                } else {
                    atomic_store_explicit(&g_map_near_dist, 9999.0f, memory_order_relaxed);
                    atomic_store_explicit(&g_map_near_pf, pf, memory_order_release);
                    atomic_store_explicit(&g_map_magnet_active, 0, memory_order_release);
                }
            } else {
                g_map_tap_a_due_pf = 0;
                atomic_store_explicit(&g_map_tap_pending, 0, memory_order_release);
                atomic_store_explicit(&g_map_magnet_active, 0, memory_order_release);
                atomic_store_explicit(&g_map_near_dist, 9999.0f, memory_order_relaxed);
            }
        }
    }
    if (sid == 42 && map_free_now) return 0;
    if (sid == 33) grid_apply_page_step_190(c, scr, &g_comp_page_step_req, dt_native_comp_detail_open(), 0x3670);
    if (sid == 32) grid_apply_page_step_190(c, scr, &g_album_page_step_req, dt_native_album_detail_open(), 0x3650);

    float ux = 0.0f, uy = 0.0f;
    int hold = 0, trig = 0, rel = 0;
    if (!dt_native_eui_poll(&ux, &uy, &hold, &trig, &rel)) {
        g_eui_down_hm = 0;
        g_eui_down_hb = 0;
        return 0;
    }

    if (sid == 1 && framepace_title_has_subscreen()) return 0;
    if ((sid == 19 || sid == 20 || sid == 21 || sid == 23) &&
        g_msg74_choices_frame != 0 && pf >= g_msg74_choices_frame && pf - g_msg74_choices_frame <= 2)
        return 0;
    if (rel && g_eui_rel_done_frame == pf) return 0;
    if (g_eui_down_hm != 0 && g_eui_down_hm != hitmgr) return 0;

    if (hm_empty) return 0;

    bool do_log = true;
    for (int i = 0; i < g_eui_logged_n; i++) if (g_eui_logged_scrs[i] == scr) { do_log = false; break; }
    if (do_log && g_eui_logged_n < 48) g_eui_logged_scrs[g_eui_logged_n++] = scr;

    // Do NOT set scr+0x104 = 1 (keep BOTW out of 0xe46050!); only enable HitMgr hit bits
    *(uint32_t *)(uintptr_t)(hitmgr + 0x38) |= 0x6u;

    // Unlock native bit4=0 buttons (PauseMenu, Map Shrines, PicBook/Album, Shop/Stable, Talk 17/74/76); keep Options(52) bit4 strict!
    bool relax_bit4 = (sid == 17 || sid == 19 || sid == 20 || sid == 21 || sid == 23 ||
                       sid == 32 || sid == 33 || sid == 42 ||
                       sid == 74 || sid == 76);
    uint64_t matched_hb = 0;
    float matched_sx = ux, matched_sy = uy;
    float matched_x0 = 0.0f, matched_x1 = 0.0f;
    bool matched_bit4 = false;
    float best_d2 = 1e30f;
    int total_hm = 0, usable = 0;

    uint64_t cur = head;
    for (int guard = 0; guard < 128; guard++) {
        uint64_t nxt = *(const uint64_t *)(uintptr_t)cur;
        if (!nxt || nxt == head || nxt < GUEST_LO || nxt + 0x60 >= GUEST_HI) break;
        total_hm++;
        uint64_t hb = nxt - 0x8;
        uint16_t fl0 = *(const uint16_t *)(uintptr_t)(hb + 0x3a);
        bool is_b4 = (fl0 & 0x10u) != 0;
        bool vis_ok = true;
        if (relax_bit4) {
            uint64_t hp = *(const uint64_t *)(uintptr_t)(hb + 0x58);
            vis_ok = eui_pane_tree_visible(hp);
        }
        if (vis_ok && (relax_bit4 || is_b4)) {
            float bx0, by0, bx1, by1, sx, sy;
            int mode = eui_button_rect_ex(sid, hb, &bx0, &by0, &bx1, &by1, &sx, &sy);
            if (mode > 0) {
                float cx = 0.5f * (bx0 + bx1), cy = 0.5f * (by0 + by1);
                if (relax_bit4 && (cx < -645.0f || cx > 645.0f || cy < -365.0f || cy > 365.0f))
                    mode = 0;
                // PauseMenu(46) & Compendium(33) 32x32 top category icons: let live-tracked steppers handle them cleanly
                if (sid == 46 && !is_b4 && cy >= 165.0f && cy <= 220.0f && (bx1 - bx0) <= 44.0f && (by1 - by0) <= 44.0f)
                    mode = 0;
                if (sid == 33 && !is_b4 && cy >= 225.0f && cy <= 275.0f && (bx1 - bx0) <= 44.0f && (by1 - by0) <= 44.0f)
                    mode = 0;
                // Album(32) & Compendium(33): ignore peeking off-screen column cards behind < > scroll arrows (x=+-540..+-695)
                bool slate_grid_open = (sid == 33) || (sid == 32 && !dt_native_album_detail_open());
                if (slate_grid_open && fabsf(cx) > 535.0f && cy >= -255.0f && cy <= 255.0f)
                    mode = 0;
                if (slate_grid_open && fabsf(ux) >= 540.0f && uy >= -190.0f && uy <= 155.0f)
                    mode = 0;
                if (sid == 20 && !is_b4 && cy >= 265.0f && cy <= 320.0f && (bx1 - bx0) <= 44.0f && (by1 - by0) <= 44.0f)
                    mode = 0;
                // OptionWindow(52): N_SlideArea_00 shows 10 rows [-250..+200]; exclude ghost row at +250 & off-bottom at -300
                if (sid == 52 && (cy < -270.0f || cy > 220.0f))
                    mode = 0;
            }
            if (mode > 0) {
                if (do_log && usable < 16) {
                    LOG("[eui-rect] sid=%u [%d] hb=%llx fl=0x%04x m=%d rect=(%.0f..%.0f,%.0f..%.0f)\n",
                        sid, usable, (unsigned long long)hb, fl0, mode, bx0, bx1, by0, by1);
                }
                usable++;
                if (ux >= bx0 - 6.0f && ux <= bx1 + 6.0f &&
                    uy >= by0 - 4.0f && uy <= by1 + 4.0f) {
                    float cx = 0.5f * (bx0 + bx1), cy = 0.5f * (by0 + by1);
                    float dx = ux - cx, dy = uy - cy;
                    float d2 = dx * dx + dy * dy;
                    if (!matched_hb || (is_b4 && !matched_bit4) || (is_b4 == matched_bit4 && d2 < best_d2)) {
                        matched_bit4 = is_b4;
                        best_d2 = d2;
                        matched_hb = hb;
                        matched_sx = sx;
                        matched_sy = sy;
                        matched_x0 = bx0;
                        matched_x1 = bx1;
                    }
                }
            }
        }
        if (nxt == prev_end) break;
        cur = nxt;
    }
    if (do_log) LOG("[eui-diag] sid=%u total=%d usable=%d\n", sid, total_hm, usable);

    uint64_t fn = *(const uint64_t *)(uintptr_t)(vt + 0x10);
    if (!fn || fn < GUEST_LO || fn >= GUEST_HI) return 0;

    if ((sid == 17 || sid == 74 || sid == 76) && usable > 0)
        g_msg74_choices_frame = pf;
    if (trig && uy >= 135.0f && (sid == 19 || sid == 20 || sid == 21 || sid == 23 || sid == 33 || sid == 46)) {
        if (eui_try_native_cat_tap(scr, sid, ux, uy, pf)) {
            dt_native_set_down_hit(true);
            dt_native_note_eui_hit(pf);
            return 0;
        }
    }
    if (trig) {
        if (matched_hb != 0) {
            g_eui_down_hm = hitmgr;
            g_eui_down_hb = matched_hb;
            g_eui_down_bx0 = matched_x0;
            g_eui_down_bx1 = matched_x1;
            dt_native_set_down_hit(true);
            dt_native_note_eui_hit(pf);
        } else {
            return 0;
        }
    }

    uint64_t prev_hit = *(const uint64_t *)(uintptr_t)(hitmgr + 0x28);
    uint64_t target_hb = matched_hb;
    bool suppress_decide = false;
    if (rel) {
        if (g_eui_down_hm == hitmgr && g_eui_down_hb != 0) {
            target_hb = (matched_hb != 0) ? matched_hb : g_eui_down_hb;
            if (prev_hit != target_hb) *(uint64_t *)(uintptr_t)(hitmgr + 0x28) = target_hb;
            // Options(52) ARM64 0xe30668..0xe30a60: lookup exact row type (0=ON/OFF, 1=Slider/Mode, 2=Dialog)
            // and set [scr+0x36c0] (0=toggle, 1=step-, 2=step+) BEFORE HitMgr::calcHit fires 0xe30668!
            if (sid == 52 && target_hb >= GUEST_LO && target_hb + 0x60 < GUEST_HI && scr + 0x36d0 < GUEST_HI) {
                int32_t nopt = *(const int32_t *)(uintptr_t)(scr + 0x36b0);
                uint64_t arr = *(const uint64_t *)(uintptr_t)(scr + 0x36b8);
                uint32_t tbl_n = *(const uint32_t *)(uintptr_t)(MAIN_BASE + 0x1e2e610ull);
                uint64_t tbl_p = *(const uint64_t *)(uintptr_t)(MAIN_BASE + 0x1e2e618ull);
                int opt_type = -1;
                if (nopt > 0 && nopt <= 32 && arr >= GUEST_LO && arr + (uint64_t)nopt * 8 < GUEST_HI &&
                    tbl_p >= GUEST_LO && tbl_n > 0 && tbl_n < 64) {
                    for (int oi = 0; oi < nopt; oi++) {
                        uint64_t ent = *(const uint64_t *)(uintptr_t)(arr + (uint64_t)oi * 8);
                        if (ent < GUEST_LO || ent + 0x58 >= GUEST_HI) continue;
                        uint32_t oid = *(const uint32_t *)(uintptr_t)(ent + 0x50);
                        uint32_t idx = (tbl_n > oid) ? oid : 0;
                        uint32_t tp  = *(const uint32_t *)(uintptr_t)(tbl_p + (uint64_t)idx * 0x30 + 0x10);
                        uint64_t hb_off = (tp == 0) ? 0x18 : (tp == 1) ? 0x20 : (tp == 2) ? 0x28 : 0;
                        if (hb_off && *(const uint64_t *)(uintptr_t)(ent + hb_off) == target_hb) {
                            opt_type = (int)tp;
                            break;
                        }
                    }
                }
                uint32_t op = 3;
                if (opt_type == 0) {
                    op = 0; // native ON/OFF toggle at 0xe30768
                } else if (opt_type == 1) {
                    float mid = 0.5f * (g_eui_down_bx0 + g_eui_down_bx1);
                    op = (ux < mid) ? 1u : 2u; // native L/R step at 0xe309e4
                }
                if (op <= 2) {
                    *(uint32_t *)(uintptr_t)(scr + 0x36c0) = op;
                    g_opt_pending_scr = scr;
                    g_opt_pending_op = op;
                    g_opt_pending_frame = pf;
                }
                LOG("[opt-tap] type=%d op=%u ux=%.0f bx=(%.0f..%.0f)\n",
                    opt_type, op, ux, g_eui_down_bx0, g_eui_down_bx1);
            } else if (sid == 17 || sid == 74 || sid == 76) {
                int32_t maxq = (scr + 0x758 < GUEST_HI) ? *(const int32_t *)(uintptr_t)(scr + 0x750) : 0;
                int32_t curq = (scr + 0x758 < GUEST_HI) ? *(const int32_t *)(uintptr_t)(scr + 0x754) : 0;
                LOG("[msg-tap] sid=%u ux=%.0f uy=%.0f bx=(%.0f..%.0f) qty=%d/%d\n",
                    sid, ux, uy, g_eui_down_bx0, g_eui_down_bx1, curq, maxq);
                if (maxq > 1 && maxq <= 999 && uy >= -190.0f && uy <= -135.0f && (g_eui_down_bx1 - g_eui_down_bx0) >= 160.0f) {
                    if (ux < g_eui_down_bx0 + 82.0f) {
                        dt_native_queue_opt_step(-1);
                        suppress_decide = true;
                    } else if (ux >= g_eui_down_bx0 + 112.0f && ux <= g_eui_down_bx0 + 195.0f) {
                        dt_native_queue_opt_step(1);
                        suppress_decide = true;
                    }
                }
            }
            dt_native_note_eui_hit(pf);
            g_eui_rel_done_frame = pf;
        }
        g_eui_down_hm = 0;
        g_eui_down_hb = 0;
    }

    if (!suppress_decide && target_hb >= GUEST_LO && target_hb + 0x40 < GUEST_HI) {
        uint16_t *thfl = (uint16_t *)(uintptr_t)(target_hb + 0x3a);
        *thfl = (uint16_t)((*thfl | 0x5fu) & ~0x200u);
    }
    if (suppress_decide) *(uint64_t *)(uintptr_t)(hitmgr + 0x28) = 0;

    g_eui_hit_pos[0] = matched_hb ? matched_sx : ux;
    g_eui_hit_pos[1] = matched_hb ? matched_sy : uy;
    c->x[1] = (trig || hold) ? (uint64_t)(uintptr_t)g_eui_hit_pos : 0ull;
    c->x[2] = (uint64_t)(trig ? 1 : 0);
    c->x[3] = (uint64_t)((rel && !suppress_decide) ? 1 : 0);
    c->x[4] = (uint64_t)(hold ? 1 : 0);
    c->x[8] = fn;
    return 1;
}

static int fix_pause_null_item_190(Cpu *c) {
    uint64_t scr = c->x[19];
    if (scr >= GUEST_LO && scr + 0x3650 < GUEST_HI) {
        uint64_t item = *(const uint64_t *)(uintptr_t)(scr + 0x3648);
        if (item >= GUEST_LO && item + 0x38 < GUEST_HI) return 0;  // valid PouchItem*, run original ldr
    }
    LOG("[pause-guard] blocked NULL PouchItem* at 0xe3f4e0 (scr=%llx)\n", (unsigned long long)scr);
    return 1;  // jump cleanly to epilogue 0xe3f5c4
}

typedef struct { int version; uint64_t addr, alt; uint32_t word; int (*fn)(Cpu *); const char *what; } Fix;
static int fix_base_eui_bypass_hid_190(Cpu *c) {
    uint64_t scr = c->x[19];
    if (scr >= GUEST_LO && scr + 0x108 < GUEST_HI) {
        uint32_t sid = *(const uint32_t *)(uintptr_t)(scr + 0xc0);
        if (sid == 17 || sid == 74 || sid == 76) {
            extern bool framepace_screen_active_190(int);
            if (framepace_screen_active_190(68)) return 1; // only bypass HID while choice cursor(68) is active
        }
    }
    return 0; // untouched for Title(1), plain dialog, item-get cards, and Screen subclasses!
}

static int fix_base_eui_hit_190(Cpu *c) {
    uint64_t scr = c->x[19];
    if (scr >= GUEST_LO && scr + 0x108 < GUEST_HI) {
        uint32_t sid = *(const uint32_t *)(uintptr_t)(scr + 0xc0);
        if (sid == 17 || sid == 74 || sid == 76) {
            extern bool framepace_screen_active_190(int);
            if (framepace_screen_active_190(68)) return fix_eui_hit_190(c);
            // Choice cursor(68) is closed: scrub any stale pressed hitbox left in HitMgr so BTN_A is never blocked
            uint64_t hitmgr = c->x[0];
            if (g_eui_down_hm == hitmgr) { g_eui_down_hm = 0; g_eui_down_hb = 0; }
            if (hitmgr >= GUEST_LO && hitmgr + 0x38 < GUEST_HI) {
                uint64_t stuck = *(const uint64_t *)(uintptr_t)(hitmgr + 0x28);
                if (stuck) {
                    *(uint64_t *)(uintptr_t)(hitmgr + 0x28) = 0;
                    LOG("[elixir-fix] cleared stale sid=%u HitMgr+0x28=%llx\n", sid, (unsigned long long)stuck);
                }
            }
        }
    }
    return 0; // untouched when no choice cursor(68) is active
}

static const Fix fixes[] = {  // (canonical addresses, 0x7000000000 + the offset in main)
    {100, 0x70010c1aa0, 0x70010c1ad8, 0xf9400008, fix_clustered_100, "ClusteredRenderer teardown"},
    {100, 0x7000c4f4d4, 0, 0xf9412269, fix_ticks_100, "frame duration"},
    {100, 0x7000d5dce0, 0, 0xf9404500, fix_tag_null, "tag check, no target yet"},
    {160, 0x7001861440, 0x7001861470, 0xf9400008, fix_clustered_160, "ClusteredRenderer teardown"},
    {160, 0x700161495c, 0, 0xf9412668, fix_ticks_160, "frame duration"},
    {160, 0x700124f20c, 0x700124f30c, 0x91078274, fix_frame_wait_160, "frame wait"},
    {160, 0x700124f278, 0x700124f2e0, 0x91078275, fix_frame_wait_160, "frame wait (locked)"},
    {160, 0x7001c01224, 0, 0xb9407808, fix_vfr_160, "VFR ratio"},
    {160, 0x70012718b0, 0, 0xbd409801, fix_persp_matrix, "projection matrix"},
    {160, 0x7001271870, 0, 0xbd40b000, fix_persp_aspect, "projection aspect"},
    {160, 0x7001296cfc, 0, 0xf9400388, trace_task160_setup, "task queue setup trace"},
    {160, 0x7001297080, 0, 0xf81d0ff5, trace_task160_cancel, "task queue cancellation trace"},
    {160, 0x70012962f4, 0, 0xf900967f, trace_task160_reset, "task node reset trace"},
    {160, 0x700129663c, 0, 0xf900039a, trace_task160_assign, "task node assignment trace"},
    {160, 0x7001296cc0, 0, 0xf900039f, trace_task160_evict, "task node eviction trace"},
    {160, 0x7001296cb0, 0, 0x320003e2, trace_task160_reject, "task rejection context trace"},
    {160, 0x700129714c, 0, 0xf900969f, trace_task160_remove, "task node removal trace"},
    {160, 0x700128ff20, 0, 0xf900967f, trace_task160_destroy, "task node teardown trace"},
    {160, 0x700128ff7c, 0, 0xf900967f, trace_task160_destroy, "task node teardown reset trace"},
    {160, 0x7001db55ec, 0, 0xd10643ff, trace_output160_entry, "output buffer entry trace"},
    {160, 0x7001db5a4c, 0, 0xf9400a8a, trace_output160_load, "output buffer load trace"},
    {160, 0x7001e0df64, 0, 0xb900226a, trace_output160_construct, "output buffer construction trace"},
    {160, 0x7001e0e03c, 0, 0x3941612b, trace_output160_bind, "output buffer binding trace"},
    {160, 0x7001da0d90, 0, 0xa9bb67fa, trace_cursor160_entry, "workspace entry trace"},
    {160, 0x7001da0f00, 0, 0xaa1403e1, trace_cursor160_before, "workspace cursor input trace"},
    {160, 0x7001da0f08, 0, 0xb9403308, trace_cursor160_after, "workspace cursor result trace"},
    {160, 0x7001da402c, 0, 0xf90013e8, trace_pool160_select, "workspace pool selection trace"},
    {160, 0x7001da3ef0, 0, 0xf9403288, trace_pool160_release, "workspace pool release trace"},
    {160, 0x7001da3d14, 0, 0xf81c0ff7, trace_pool160_configure, "workspace pool configuration trace"},
    {160, 0x7001da3f1c, 0, 0xd10283ff, fix_workspace160_enter, "workspace transaction guard entry"},
    {160, 0x7001da41e0, 0, 0xfd401be8, fix_workspace160_leave, "workspace transaction guard exit"},
    {160, 0x7001339db4, 0, 0xaa1503e0, trace_virtual160_create, "object create call trace"},
    {160, 0x700133becc, 0, 0xaa0003f4, trace_virtual160_start, "object start call trace"},
    {160, 0x700133beec, 0, 0xaa1403e0, trace_virtual160_drop, "object drop call trace"},
    {160, 0x700133e564, 0, 0xaa1403e0, trace_virtual160_update, "object update call trace"},
    {182, 0x7000d811fc, 0, 0xa9bd7bfd, fix_frame_wait, "frame wait"},
    {182, 0x70014092f4, 0, 0xb9407a68, fix_vfr, "VFR ratio"},
    {182, 0x7000da13f4, 0, 0xbd409800, fix_persp_matrix, "projection matrix"},
    {182, 0x7000da13d8, 0, 0xbd40b000, fix_persp_aspect, "projection aspect"},
    {182, 0x7000e7d0b4, 0, 0x1e20400a, fix_persp_fovy, "frustum fovy"},
    {182, 0x70010f7eb0, 0x70010f7ec0, 0xb4000080, fix_stale_cbz_clear, "stale actor: helper"},
    {182, 0x70010f89b0, 0x70010f89c8, 0xb40000c0, fix_stale_cbz_clear, "stale actor: helper2"},
    {182, 0x70010f8f4c, 0x70010f8ff4, 0xb4000540, fix_stale_cbz_keep, "stale actor: kind"},
    {182, 0x7000cd7160, 0x7000cd7118, 0xf942ba68, fix_stale_link, "stale actor: target"},
    {182, 0x70010f89f0, 0x70010f8a28, 0xf942ba68, fix_stale_link, "stale actor: flag"},
    {182, 0x70010f8a60, 0x70010f8a28, 0xf942ba68, fix_stale_link, "stale actor: flag2"},
    {182, 0x70010f8a7c, 0x70010f8a28, 0xf942ba68, fix_stale_link, "stale actor: flag3"},
    {182, 0x70010f8aa0, 0x70010f8a28, 0xf942ba68, fix_stale_link, "stale actor: flag4"},
    {182, 0x7000aa8160, 0x7000aa81b0, 0xf942f834, fix_stale_ai_msg, "stale actor: ai_msg"},
    {182, 0x7000c44d10, 0, 0xd100c3ff, fix_cam_stick, "camera stick input"},
    {182, 0x7000c469f4, 0, 0x9100c3ff, fix_cam_speed, "camera speed option"},
    {182, 0x7000ae1c84, 0, 0x1e208803, fix_cam_pitch, "camera pitch: chase"},
    {182, 0x7000b06e7c, 0, 0x1e208803, fix_cam_pitch, "camera pitch: shield surfing"},
    {182, 0x7000b0ea54, 0, 0x1e208803, fix_cam_pitch, "camera pitch: wakeboard"},
    {182, 0x7000add54c, 0, 0xbd400101, fix_cam_pitch_aim, "camera pitch: aiming"},
    {182, 0x7000adf55c, 0, 0xbd400101, fix_cam_pitch_item, "camera pitch: a held item"},
    {182, 0x7000c03d98, 0x7000c03da8, 0x36000080, fix_cam_reverse_x, "camera X-axis option"},
    {182, 0x7000c03db0, 0x7000c03dc0, 0x36000080, fix_cam_reverse_y, "camera Y-axis option"},
    {190, 0x7000e9487c, 0, 0xa9bd7bfd, fix_frame_wait, "frame wait"},
    {190, 0x700151d494, 0, 0xb9407a68, fix_vfr, "VFR ratio"},
    {190, 0x7000eb4a44, 0, 0xbd409800, fix_persp_matrix, "projection matrix"},
    {190, 0x7000eb2d5c, 0, 0x2d470801, fix_lookat, "view camera (co-op names)"},
    {190, 0x7000eb4a28, 0, 0xbd40b000, fix_persp_aspect, "projection aspect"},
    {190, 0x7000f90da4, 0, 0x1e20400a, fix_persp_fovy, "frustum fovy"},
    {190, 0x700120bc40, 0x700120bc50, 0xb4000080, fix_stale_cbz_clear, "stale actor: helper"},
    {190, 0x700120c740, 0x700120c758, 0xb40000c0, fix_stale_cbz_clear, "stale actor: helper2"},
    {190, 0x700120ccdc, 0x700120cd84, 0xb4000540, fix_stale_cbz_keep, "stale actor: kind"},
    {190, 0x7000dea400, 0x7000dea3b8, 0xf942ba68, fix_stale_link, "stale actor: target"},
    {190, 0x700120c780, 0x700120c7b8, 0xf942ba68, fix_stale_link, "stale actor: flag"},
    {190, 0x700120c7f0, 0x700120c7b8, 0xf942ba68, fix_stale_link, "stale actor: flag2"},
    {190, 0x700120c80c, 0x700120c7b8, 0xf942ba68, fix_stale_link, "stale actor: flag3"},
    {190, 0x700120c830, 0x700120c7b8, 0xf942ba68, fix_stale_link, "stale actor: flag4"},
    {190, 0x7000bbb670, 0x7000bbb6c0, 0xf942f834, fix_stale_ai_msg, "stale actor: ai_msg"},
    {190, 0x7000d57fe0, 0, 0xd100c3ff, fix_cam_stick, "camera stick input"},
    {190, 0x7000d59cc4, 0, 0x9100c3ff, fix_cam_speed, "camera speed option"},
    {190, 0x7000bf5334, 0, 0x1e208803, fix_cam_pitch, "camera pitch: chase"},
    {190, 0x7000c1a52c, 0, 0x1e208803, fix_cam_pitch, "camera pitch: shield surfing"},
    {190, 0x7000c22104, 0, 0x1e208803, fix_cam_pitch, "camera pitch: wakeboard"},
    {190, 0x7000bf0bfc, 0, 0xbd400101, fix_cam_pitch_aim, "camera pitch: aiming"},
    {190, 0x7000bf2c0c, 0, 0xbd400101, fix_cam_pitch_item, "camera pitch: a held item"},
    {190, 0x7000d17028, 0x7000d17038, 0x36000080, fix_cam_reverse_x, "camera X-axis option"},
    {190, 0x7000d17040, 0x7000d17050, 0x36000080, fix_cam_reverse_y, "camera Y-axis option"},
    {190, 0x7000e45efc, 0x7000e45f04, 0xf9400908, fix_eui_hit_190, "native eui direct touch"},
    {190, 0x7000d78978, 0, 0x3940d008, fix_slate_tab_190, "native slate direct tab"},
    {190, 0x7000e3a8b4, 0, 0xb97a4a68, fix_pause_open_tab_190, "native pause direct tab"},
    {190, 0x7000e4197c, 0, 0xb97a4e62, fix_pause_tab_switch_190, "native pause in-menu direct tab"},
    {190, 0x7000e3fd68, 0, 0xa8c37bfd, fix_pause_tab_snap_190, "native pause instant non-adjacent snap"},
    {190, 0x7000e45e8c, 0x7000e45ee8, 0xf9401108, fix_eui_force_slate_hit_190, "native slate/shop/talk hit"},
    {190, 0x7000e45e98, 0x7000e45ee8, 0x39441268, fix_eui_bypass_hid_190, "native bypass raw hid touch"},
    {190, 0x7000e30668, 0x0,          0xb976b008, fix_opt_decide_190, "native options decide op inject"},
    {190, 0x7000d6d9bc, 0x7000d6c240, 0x14000001, fix_catgrid_update_190, "native universal CategoryGrid 1-frame jump"},
    {190, 0x70013ec1f0, 0x70013ec234, 0x39441268, fix_base_eui_bypass_hid_190, "native base eui bypass hid (sid=17/74/76)"},
    {190, 0x70013ec21c, 0x70013ec2b0, 0xf9400905, fix_base_eui_hit_190, "native base eui direct touch (sid=17/74/76)"},
    {190, 0x7000e3f4e0, 0x7000e3f5c4, 0xf95b2679, fix_pause_null_item_190, "PauseMenu Drink/Use NULL PouchItem guard"},
    {190, 0x70013ed3ac, 0, 0xa9bd7bfd, fix_sc_draw_190, "hide MainShortCut_00 rune bar at draw"},
    {190, 0x70013ed3d0, 0, 0xb9826a88, fix_sc_draw_skip_children_190, "skip MainShortCut_00 child parts in rune mode"},
};
int native_patch_c(Cpu *c, uint32_t i) { return fixes[i].fn(c); }

__attribute__((visibility("default"))) int rt_hook_eui_hit(Cpu *c) {
    uint64_t saved_fn = c->x[8];
    uint64_t hitmgr = c->x[0];
    uint64_t real_vt = 0;
    if (hitmgr >= GUEST_LO && hitmgr + 8 < GUEST_HI) {
        uint64_t vt = *(const uint64_t *)(uintptr_t)hitmgr;
        if (vt >= GUEST_LO && vt + 0x18 < GUEST_HI) {
            real_vt = vt;
            c->x[8] = vt;
        }
    }
    int r = fix_eui_hit_190(c);
    if (!r || (real_vt && c->x[8] == real_vt)) c->x[8] = saved_fn;
    return r;
}
#define RT_HOOK_EXP(name, fn_call) \
    __attribute__((visibility("default"))) int name(Cpu *c) { return fn_call(c); }
RT_HOOK_EXP(rt_hook_slate_tab, fix_slate_tab_190)
RT_HOOK_EXP(rt_hook_pause_open_tab, fix_pause_open_tab_190)
RT_HOOK_EXP(rt_hook_pause_tab_switch, fix_pause_tab_switch_190)
RT_HOOK_EXP(rt_hook_pause_tab_snap, fix_pause_tab_snap_190)
RT_HOOK_EXP(rt_hook_eui_force_slate_hit, fix_eui_force_slate_hit_190)
RT_HOOK_EXP(rt_hook_eui_bypass_hid, fix_eui_bypass_hid_190)
RT_HOOK_EXP(rt_hook_opt_decide, fix_opt_decide_190)
RT_HOOK_EXP(rt_hook_catgrid_update, fix_catgrid_update_190)
RT_HOOK_EXP(rt_hook_base_eui_bypass_hid, fix_base_eui_bypass_hid_190)
RT_HOOK_EXP(rt_hook_base_eui_hit, fix_base_eui_hit_190)
RT_HOOK_EXP(rt_hook_pause_null_item, fix_pause_null_item_190)
RT_HOOK_EXP(rt_hook_sc_draw, fix_sc_draw_190)
RT_HOOK_EXP(rt_hook_sc_draw_skip_children, fix_sc_draw_skip_children_190)
#undef RT_HOOK_EXP

static uint64_t stub_fix(uint32_t *s, uint64_t at, uint64_t site, uint32_t id, uint32_t orig, uint64_t alt) {
    const uint32_t pop[3] = {enc_ldp(16, 17, SP, 0), enc_ldr(30, SP, 16), 0x9100C3FFu};  // (the frame back, add sp #48)
    s[0] = 0xD100C3FFu;                         // sub sp, sp, #48
    s[1] = enc_stp(16, 17, SP, 0);
    s[2] = enc_str(30, SP, 16);
    s[3] = 0xD2800011u | (id << 5);             // movz x17, #id
    s[4] = enc_ldr_lit(16, at + 16, at + 112);
    s[5] = 0xD63F0200u;                         // blr x16 (native_patch_gate: the way on at [sp + 24])
    s[6] = enc_ldr(16, SP, 24);
    s[7] = 0xB4000000u | (15 << 5) | 16;        // cbz x16, 22 (+60)
    s[8] = 0x37080000u | (5 << 5) | 16;         // tbnz w16, #1, 13 (+20)
    memcpy(&s[9], pop, 12);                     // 1: the fix's other address
    s[12] = alt ? enc_b(at + 48, alt) : 0xD4200000u;
    s[13] = 0x37000000u | (5 << 5) | 16;        // tbnz w16, #0, 18 (+20)
    memcpy(&s[14], pop, 12);                    // 2: return
    s[17] = 0xD65F03C0u;                        // ret
    memcpy(&s[18], pop, 12);                    // 3: on, without the instruction
    s[21] = enc_b(at + 84, site + 4);
    memcpy(&s[22], pop, 12);                    // 0: the instruction, then on
    s[25] = orig;
    s[26] = enc_b(at + 104, site + 4);
    s[27] = 0xD503201Fu;                        // nop (the literal 8-aligned)
    memcpy(&s[28], &(uint64_t){(uint64_t)(uintptr_t)native_patch_gate}, 8);
    return 128;
}

// A test-and-set lock taken without acquire ordering: ldxr rt,[rn]; cbnz rt,<the ldxr>; stxr ws,rk,[rn];
// cbnz ws,<the ldxr> (w or x, rk not the zero register), with no dmb ish / dmb ishld right after. Armv8 lets the loads
// after such a lock be satisfied before it is held; the Switch's Cortex-A57 never showed it, a phone's big cores may:
// two threads then take the same item of a queue the lock guards (BOTW 1.6.0 has 412 of these, 1.9.0 none - a job run
// on two threads, garbage pointers 10-60 s in; found by peanuts-native, dm/tools/patch_nso.py acquire_lock_sites,
// MIT, seedds / Swap2-Native contributors / EddizEge). The ldxr becomes an ldaxr (bit 15), the ordering Nintendo's own
// SDK locks use. The recompiled code needs nothing: its exclusive loads are acquire atomics (runtime/cpu.h).
static bool lock_without_acquire(const uint32_t *t, uint64_t i, uint64_t n) {
    uint32_t w = t[i];
    if ((w & 0xBFFFFC00u) != 0x885F7C00u || i + 4 > n) return false;  // ldxr (32 / 64-bit)
    uint32_t c1 = t[i + 1], st = t[i + 2], c2 = t[i + 3];
    uint32_t rt = w & 31, rn = w >> 5 & 31, rs = st >> 16 & 31, rk = st & 31;
    // cbnz r, back <back> instructions (32 / 64-bit)
#define CBNZ_BACK(x, r, back) (((x) & 0x7F00001Fu) == (0x35000000u | (r)) && ((x) >> 5 & 0x7FFFFu) == 0x80000u - (back))
    bool fenced = i + 4 < n && (t[i + 4] == 0xD5033BBFu || t[i + 4] == 0xD50339BFu);  // dmb ish / dmb ishld
    bool lock = CBNZ_BACK(c1, rt, 1) && CBNZ_BACK(c2, rs, 3) && (st & 0xBFE0FC00u) == 0x88007C00u &&  // stxr
                (st >> 5 & 31) == rn && rk != 31 && rs != rn && rs != rk && !fenced;
#undef CBNZ_BACK
    return lock;
}

static void prepare_module(Module *m) {
    uint32_t *text = (uint32_t *)(uintptr_t)(m->base + m->text_off);
    uint64_t nw = m->text_size / 4, nsites = 0;
    for (uint64_t i = 0; i < nw; i++) {
        uint32_t w = text[i];
        if ((w & 0xFFE0001Fu) == 0xD4000001u || (w & ~31u) == MRS_TPIDR || (w & ~31u) == MRS_TPIDRRO || (w & ~31u) == MSR_TPIDR)
            nsites++;
        else if (g_tick_mul && ((w & ~31u) == MRS_CNTPCT || (w & ~31u) == MRS_CNTVCT || (w & ~31u) == MRS_CNTFRQ))
            nsites++;
    }
    bool is_main = m->base == MAIN_BASE;
    uint64_t nfix = sizeof fixes / sizeof *fixes;
    uint64_t asize = (nsites * 80 + nfix * 128 + 0x3FFF) & ~0x3FFFull;
    if (!asize) asize = 0x4000;
    // After the module - and after code mods' modules, which sit right after main (runtime/codemods.h) - and clear of
    // the areas already placed this boot
    static struct { uint64_t lo, hi; } taken[8];
    static int ntaken;
    if (m == &g_modules[0]) ntaken = 0;
    uint64_t end = m->base + m->size;
    for (int k = 0; k < g_nmodules; k++)
        if (g_modules[k].base >= end && g_modules[k].base < end + 0x100000) end = g_modules[k].base + g_modules[k].size;
    uint64_t area = (end + 0xFFFF) & ~0xFFFFull;
    for (bool moved = true; moved;) {
        moved = false;
        for (int k = 0; k < ntaken; k++)
            if (area < taken[k].hi && area + asize > taken[k].lo) area = (taken[k].hi + 0xFFFF) & ~0xFFFFull, moved = true;
    }
    if (ntaken < 8) taken[ntaken].lo = area, taken[ntaken++].hi = area + asize;
    plat_commit(area, asize);
    uint64_t at = area;
    unsigned nsvc = 0, ntls = 0, ncnt = 0, nfrq = 0, nlock = 0;
    static int acq = -1;  // (LARECOMP_NATIVE_LOCKS=0: the locks left as they are)
    if (acq < 0) acq = getenv("LARECOMP_NATIVE_LOCKS") ? atoi(getenv("LARECOMP_NATIVE_LOCKS")) != 0 : 1;
    for (uint64_t i = 0; i < nw; i++) {
        uint32_t w = text[i];
        uint64_t site = (uint64_t)(uintptr_t)&text[i];
        uint64_t len = 0;
        if (acq && lock_without_acquire(text, i, nw)) { text[i] = w | 0x8000u; nlock++; continue; }  // ldxr -> ldaxr
        if ((w & 0xFFE0001Fu) == 0xD4000001u) len = stub_svc((uint32_t *)(uintptr_t)at, at, site, (w >> 5) & 0xFFFF), nsvc++;
        else if ((w & ~31u) == MRS_TPIDRRO) len = stub_tls((uint32_t *)(uintptr_t)at, at, site, w & 31, 288, false), ntls++;
        else if ((w & ~31u) == MRS_TPIDR) len = stub_tls((uint32_t *)(uintptr_t)at, at, site, w & 31, 280, false), ntls++;
        else if ((w & ~31u) == MSR_TPIDR) len = stub_tls((uint32_t *)(uintptr_t)at, at, site, w & 31, 280, true), ntls++;
        else if (g_tick_mul && ((w & ~31u) == MRS_CNTPCT || (w & ~31u) == MRS_CNTVCT))
            len = stub_cnt((uint32_t *)(uintptr_t)at, at, site, w & 31), ncnt++;
        else if (g_tick_mul && (w & ~31u) == MRS_CNTFRQ) len = stub_frq((uint32_t *)(uintptr_t)at, at, site, w & 31), nfrq++;
        else if ((w & ~31u) == MRS_CNTPCT) { text[i] = MRS_CNTVCT | (w & 31); ncnt++; continue; }
        if (!len) continue;
        text[i] = enc_b(site, at);
        at += len;
    }
    unsigned nfixed = 0;
    for (uint32_t f = 0; is_main && f < nfix; f++) {
        if (fixes[f].version != g_game_version) continue;
        if ((fixes[f].fn == trace_task160_setup || fixes[f].fn == trace_task160_cancel) &&
            !getenv("LARECOMP_TRACE_TASK160")) continue;
        if ((fixes[f].fn == trace_task160_reset || fixes[f].fn == trace_task160_assign ||
             fixes[f].fn == trace_task160_evict || fixes[f].fn == trace_task160_remove ||
             fixes[f].fn == trace_task160_destroy || fixes[f].fn == trace_task160_reject) && !ENV("LARECOMP_TRACE_TASK160")) continue;
        if ((fixes[f].fn == trace_output160_entry || fixes[f].fn == trace_output160_load ||
             fixes[f].fn == trace_output160_construct || fixes[f].fn == trace_output160_bind) &&
            !getenv("LARECOMP_TRACE_WRITE160")) continue;
        if ((fixes[f].fn == trace_cursor160_entry || fixes[f].fn == trace_cursor160_before ||
             fixes[f].fn == trace_cursor160_after) && !getenv("LARECOMP_TRACE_WRITE160")) continue;
        if ((fixes[f].fn == trace_pool160_select || fixes[f].fn == trace_pool160_release ||
             fixes[f].fn == trace_pool160_configure) && !getenv("LARECOMP_TRACE_WRITE160")) continue;
        if ((fixes[f].fn == fix_workspace160_enter || fixes[f].fn == fix_workspace160_leave) &&
            !ENV("LARECOMP_FIX_WORKSPACE160")) continue;
        if ((fixes[f].fn == trace_virtual160_create || fixes[f].fn == trace_virtual160_start ||
             fixes[f].fn == trace_virtual160_drop || fixes[f].fn == trace_virtual160_update) &&
            !ENV("LARECOMP_TRACE_VIRTUAL160")) continue;
        uint64_t site = MAIN_BASE + (fixes[f].addr - 0x7000000000ull);
        uint64_t alt = fixes[f].alt ? MAIN_BASE + (fixes[f].alt - 0x7000000000ull) : 0;
        uint32_t *w = (uint32_t *)(uintptr_t)site;
        if (*w != fixes[f].word && g_codemods_active) {  // (a code mod changed that instruction: its code stays)
            LOG("[native] fix '%s' at %llx left out: a code mod changed it\n", fixes[f].what, (unsigned long long)fixes[f].addr);
            continue;
        }
        if (*w != fixes[f].word) FATAL("[native] fix '%s' at %llx: %08x, not %08x\n", fixes[f].what,
                                       (unsigned long long)fixes[f].addr, *w, fixes[f].word);
        at += stub_fix((uint32_t *)(uintptr_t)at, at, site, f, *w, alt);
        *w = enc_b(site, at - 128);
        nfixed++;
    }
    uint64_t t0 = m->base + m->text_off, tsz = (m->text_size + 0xFFF) & ~0xFFFull;
    __builtin___clear_cache((char *)(uintptr_t)t0, (char *)(uintptr_t)(t0 + tsz));
    __builtin___clear_cache((char *)(uintptr_t)area, (char *)(uintptr_t)(area + asize));
    if (mprotect((void *)(uintptr_t)t0, tsz, PROT_READ | PROT_EXEC) || mprotect((void *)(uintptr_t)area, asize, PROT_READ | PROT_EXEC))
        FATAL("[native] %s: the code can't be made executable (errno %d)\n", m->name, errno);
    LOG("[native] %s: %u svc, %u TLS, %u counter reads rewritten%s, %u rate reads, %u fixes, %u locks given acquire "
        "ordering%s; stubs at %llx (%llu KB)\n", m->name, nsvc, ntls, ncnt, g_tick_mul ? " (scaled to 19.2 MHz)" : "", nfrq,
        nfixed, nlock, acq ? "" : " (LARECOMP_NATIVE_LOCKS=0)", (unsigned long long)area, (unsigned long long)(asize >> 10));
}

// The HLE slots as code: slot i = movz x17, #i; b trampoline (-> native_hle_gate)
static void prepare_hle(void) {
    uint64_t n = 4096, tramp = HLE_BASE + 16 * n, size = 16 * n + 0x4000;
    plat_commit(HLE_BASE, size);
    for (uint64_t i = 0; i < n; i++) {
        uint32_t *s = (uint32_t *)(uintptr_t)(HLE_BASE + 16 * i);
        s[0] = 0xD2800011u | ((uint32_t)i << 5);
        s[1] = enc_b(HLE_BASE + 16 * i + 4, tramp);
        s[2] = s[3] = 0xD4200000u;  // brk #0
    }
    uint32_t *t = (uint32_t *)(uintptr_t)tramp;
    t[0] = enc_ldr_lit(16, tramp, tramp + 8);
    t[1] = 0xD61F0200u;  // br x16
    memcpy(&t[2], &(uint64_t){(uint64_t)(uintptr_t)native_hle_gate}, 8);
    __builtin___clear_cache((char *)(uintptr_t)HLE_BASE, (char *)(uintptr_t)(HLE_BASE + size));
    if (mprotect((void *)(uintptr_t)HLE_BASE, size, PROT_READ | PROT_EXEC))
        FATAL("[native] the HLE slots can't be made executable (errno %d)\n", errno);
}

void native_prepare(void) {
    if (!native_on()) return;
    tick_init();
    memset(g_native_tab, 0, sizeof g_native_tab);
    for (int i = 0; i < g_nmodules; i++) prepare_module(&g_modules[i]);
    prepare_hle();
}

// The Switch's tick: the counter the rewritten reads see (rt_ticks, kernel.c)
uint64_t native_ticks(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return g_tick_mul ? (uint64_t)(((__uint128_t)v * g_tick_mul) >> 32) : v;
}
#else
#include "rt.h"
bool native_wanted(void) { return false; }
void native_begin_boot(void) {}
bool native_on(void) { return false; }
void native_prepare(void) {}
void native_call(Cpu *c, uint64_t addr) { (void)c; (void)addr; }
void native_thread_end(void) {}
uint64_t native_ticks(void) { return 0; }
void rt_vfr_frame_tick_190(Cpu *c) { (void)c; }
#define RT_HOOK_STUB(name) int name(Cpu *c) { (void)c; return 0; }
RT_HOOK_STUB(rt_hook_eui_hit)
RT_HOOK_STUB(rt_hook_slate_tab)
RT_HOOK_STUB(rt_hook_pause_open_tab)
RT_HOOK_STUB(rt_hook_pause_tab_switch)
RT_HOOK_STUB(rt_hook_pause_tab_snap)
RT_HOOK_STUB(rt_hook_eui_force_slate_hit)
RT_HOOK_STUB(rt_hook_eui_bypass_hid)
RT_HOOK_STUB(rt_hook_opt_decide)
RT_HOOK_STUB(rt_hook_catgrid_update)
RT_HOOK_STUB(rt_hook_base_eui_bypass_hid)
RT_HOOK_STUB(rt_hook_base_eui_hit)
RT_HOOK_STUB(rt_hook_pause_null_item)
RT_HOOK_STUB(rt_hook_sc_draw)
RT_HOOK_STUB(rt_hook_sc_draw_skip_children)
#undef RT_HOOK_STUB
#endif
