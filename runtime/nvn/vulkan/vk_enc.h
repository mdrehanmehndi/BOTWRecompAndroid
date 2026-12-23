// Clean-room 2-thread Vulkan encoder: lock-free SPSC command ring + 8 MiB sideband payload arena.
// Zero Vulkan/Android dependencies so host stress tests compile the exact same .c/.h with:
//   clang -std=c11 -Wall -Wextra -Werror -O2 -pthread
//
// Runtime kill switch:
//   LARECOMP_VK_ENC_THREAD=0  -> synchronous inline dispatch (1-to-1 A/B comparison without rebuilding)
//   default (unset or != 0)   -> dedicated "vk-enc" background encoder thread
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- Ring & arena sizing ----
#define VK_ENC_RING_CAP    32768u            // power of two: 32,768 * 64 B = 2 MiB
#define VK_ENC_RING_MASK   (VK_ENC_RING_CAP - 1u)
#define VK_ENC_PAY_CAP     (8u << 20)        // 8 MiB, power of two, 8-byte aligned
#define VK_ENC_PAY_MASK    (VK_ENC_PAY_CAP - 1u)
#define VK_ENC_BATCH_PUB   32u               // batch atomic head/tail publication stride
#define VK_ENC_MAX_SUBS    16u               // matches exec.c SUBS on Android

// ---- Command target ----
enum {
    ENC_TARGET_MAIN   = 0,
    ENC_TARGET_UPLOAD = 1,
};

// ---- Command flags ----
enum {
    ENC_FLAG_PRESENT = 1u << 0,
    ENC_FLAG_SYNC    = 1u << 1,
};

// ---- Opcodes ----
typedef enum {
    ENC_OP_NOP = 0,
    ENC_OP_BEGIN_CB,
    ENC_OP_END_CB,
    ENC_OP_RESET_SLOT,
    ENC_OP_RESET_SEQS,
    ENC_OP_SUBMIT,
    ENC_OP_DRAIN,
    ENC_OP_CALLBACK,

    ENC_OP_BEGIN_RENDERING,
    ENC_OP_END_RENDERING,

    ENC_OP_BIND_PIPELINE,
    ENC_OP_SET_VERTEX_INPUT,
    ENC_OP_SET_VIEWPORT1,
    ENC_OP_SET_SCISSOR1,
    ENC_OP_SET_DEPTH_TEST,
    ENC_OP_SET_DEPTH_WRITE,
    ENC_OP_SET_DEPTH_COMPARE,
    ENC_OP_SET_STENCIL_TEST,
    ENC_OP_SET_STENCIL_OP,
    ENC_OP_SET_STENCIL_CMP_MASK,
    ENC_OP_SET_STENCIL_WRITE_MASK,
    ENC_OP_SET_STENCIL_REF,
    ENC_OP_SET_BLEND_CONSTANTS,
    ENC_OP_SET_CULL_MODE,
    ENC_OP_SET_FRONT_FACE,
    ENC_OP_SET_PRIM_TOPO,
    ENC_OP_SET_PRIM_RESTART,
    ENC_OP_SET_DEPTH_BIAS_EN,
    ENC_OP_SET_DEPTH_BIAS,

    ENC_OP_BIND_DESC_SETS,
    ENC_OP_PUSH_DESC_SET,
    ENC_OP_PUSH_CONSTANTS,
    ENC_OP_BIND_INDEX_BUF,
    ENC_OP_BIND_VERTEX_BUF1,
    ENC_OP_BIND_VERTEX_BUFS,

    ENC_OP_DRAW,
    ENC_OP_DRAW_INDEXED,
    ENC_OP_DISPATCH,

    ENC_OP_MEM_BARRIER2,
    ENC_OP_BARRIER2,
    ENC_OP_CLEAR_ATTACHMENTS,
    ENC_OP_CLEAR_COLOR_IMG,
    ENC_OP_CLEAR_DS_IMG,
    ENC_OP_COPY_BUF,
    ENC_OP_COPY_BUF_TO_IMG,
    ENC_OP_COPY_IMG_TO_BUF,
    ENC_OP_COPY_IMG,
    ENC_OP_BLIT_IMG,
    ENC_OP_RESOLVE_IMG,
    ENC_OP_RESET_QUERY_POOL,
    ENC_OP_WRITE_TIMESTAMP2,
    ENC_OP_COUNT
} VkEncOp;

// ---- Fixed 64-byte command slot ----
typedef struct {
    uint16_t op;
    uint8_t  target;     // ENC_TARGET_MAIN or ENC_TARGET_UPLOAD
    uint8_t  flags;      // ENC_FLAG_*
    uint32_t sub_idx;    // submission ring slot [0, VK_ENC_MAX_SUBS)
    uint32_t pay_off;    // byte offset inside 8 MiB sideband payload arena
    uint32_t pay_len;    // byte length of payload (0 = inline only)
    uint64_t pay_next;   // monotonic pay_tail after consuming this cmd (when pay_len > 0)
    uint64_t a[5];       // 40 bytes inline args
} VkEncCmd;

_Static_assert(sizeof(VkEncCmd) == 64, "VkEncCmd must be exactly 64 bytes");

// ---- Sideband payload headers (all Vulkan-header-free POD) ----
typedef struct {
    uint64_t layout;
    uint32_t bind_point;
    uint32_t first_set;
    uint32_t set_count;
    uint32_t dyn_count;
    // followed by uint64_t sets[set_count] (padded to 8), then uint32_t dyn[dyn_count]
} VkEncBindDescPayload;

typedef struct {
    uint64_t layout;
    uint32_t stage_flags;
    uint32_t offset;
    uint32_t size;
    uint32_t pad;
    // followed by uint8_t data[size]
} VkEncPushConstPayload;

typedef struct {
    uint32_t first_binding;
    uint32_t binding_count;
    // followed by uint64_t buffers[binding_count], then uint64_t offsets[binding_count]
} VkEncBindVBPayload;

typedef struct {
    uint64_t layout;
    uint32_t bind_point;
    uint32_t set;
    uint32_t write_count;
    uint32_t buf_count;
    uint32_t img_count;
    uint32_t view_count;
    uint32_t write_size;   // sizeof(VkWriteDescriptorSet)
    uint32_t buf_size;     // sizeof(VkDescriptorBufferInfo)
    uint32_t img_size;     // sizeof(VkDescriptorImageInfo)
    uint32_t view_size;    // sizeof(VkBufferView)
    // followed by:
    //   writes[write_count * write_size]
    //   meta[write_count] (uint32_t kind: 0=buf, 1=img, 2=view; uint32_t index; uint32_t count; uint32_t pad)
    //   bufs[buf_count * buf_size] (8-byte aligned)
    //   imgs[img_count * img_size] (8-byte aligned)
    //   views[view_count * view_size] (8-byte aligned)
} VkEncPushDescPayload;

typedef struct {
    uint32_t kind;   // 0 = bufferInfo, 1 = imageInfo, 2 = texelBufferView
    uint32_t index;
    uint32_t count;
    uint32_t pad;
} VkEncPushDescMeta;

typedef struct {
    uint32_t nbind;
    uint32_t nattr;
    uint32_t bind_size;    // sizeof(VkVertexInputBindingDescription2EXT)
    uint32_t attr_size;    // sizeof(VkVertexInputAttributeDescription2EXT)
    // followed by binds (aligned 8), attrs (aligned 8)
} VkEncVertexInputPayload;

typedef struct {
    uint32_t ri_size;      // sizeof(VkRenderingInfo)
    uint32_t att_size;     // sizeof(VkRenderingAttachmentInfo)
    uint32_t ncolor;
    uint32_t has_depth;
    uint32_t has_stencil;
    uint32_t samples;
    uint32_t ds_format;
    uint32_t inputs;
    uint32_t color_fmts[8];
    // followed by ri, color[ncolor], depth[has_depth], stencil[has_stencil] (each aligned 8)
} VkEncBeginRenderPayload;

typedef struct {
    uint32_t di_size;      // sizeof(VkDependencyInfo)
    uint32_t mb_size;      // sizeof(VkMemoryBarrier2)
    uint32_t bb_size;      // sizeof(VkBufferMemoryBarrier2)
    uint32_t ib_size;      // sizeof(VkImageMemoryBarrier2)
    uint32_t nmb;
    uint32_t nbb;
    uint32_t nib;
    uint32_t pad;
    // followed by di, mb[nmb], bb[nbb], ib[nib] (each aligned 8)
} VkEncBarrier2Payload;

typedef struct {
    uint32_t att_count;
    uint32_t rect_count;
    uint32_t att_size;     // sizeof(VkClearAttachment)
    uint32_t rect_size;    // sizeof(VkClearRect)
    // followed by atts, rects (aligned 8)
} VkEncClearAttPayload;

typedef struct {
    uint64_t image;
    uint32_t layout;
    uint32_t count;
    uint32_t val_size;     // sizeof(VkClearColorValue) or sizeof(VkClearDepthStencilValue)
    uint32_t range_size;   // sizeof(VkImageSubresourceRange)
    // followed by val, ranges (aligned 8)
} VkEncClearImgPayload;

typedef struct {
    uint64_t src;
    uint64_t dst;
    uint32_t count;
    uint32_t reg_size;
    // followed by regions[count * reg_size]
} VkEncCopyBufPayload;

typedef struct {
    uint64_t src;
    uint64_t dst;
    uint32_t src_layout;
    uint32_t dst_layout;
    uint32_t count;
    uint32_t reg_size;
    uint32_t filter;
    uint32_t pad;
    // followed by regions[count * reg_size]
} VkEncImgOpPayload;

typedef struct {
    uint64_t fn_ptr;       // void (*fn)(uint32_t target, uint32_t sub_idx, const void *data, uint32_t len)
    uint32_t data_len;
    uint32_t pad;
    // followed by uint8_t data[data_len]
} VkEncCallbackPayload;

typedef void (*VkEncCallbackFn)(uint32_t target, uint32_t sub_idx, const void *data, uint32_t len);

// ---- Backend dispatch table (real Vulkan in exec.c, mock in tools/test_vk_enc.c) ----
typedef struct VkEncOps {
    void *ctx;
    void (*on_thread_start)(void *ctx);
    void (*dispatch)(void *ctx, const VkEncCmd *cmd, const void *payload);
    // Returns 1 if the command counts as executed work for enc_ns timing (almost all except drain/nop).
} VkEncOps;

// ---- Telemetry snapshot ----
typedef struct {
    bool     threaded;
    uint64_t enc_ns;
    uint64_t cmds;
    uint32_t qmax;
    uint64_t stalls;
    uint32_t pay_max_kb;
} VkEncStats;

// ---- Lifecycle ----
bool vk_enc_env_enabled(const char *env_val);
bool vk_enc_init(const VkEncOps *ops, bool threaded);
void vk_enc_shutdown(void);
bool vk_enc_is_threaded(void);
bool vk_enc_is_enc_thread(void);

// ---- Submission sequence & slot safety ----
uint64_t vk_enc_planned_seq(void);
uint64_t vk_enc_next_seq(void);
uint64_t vk_enc_submitted_seq(void);
void     vk_enc_wait_submitted(uint64_t seq);
void     vk_enc_mark_submitted_inline(uint64_t seq);

// ---- Synchronization ----
void vk_enc_flush_batch(void);
void vk_enc_drain(void);
void vk_enc_reset_seqs(void);

// ---- Enqueue / inline dispatch ----
void vk_enc_push(const VkEncCmd *cmd);
void vk_enc_push_pay(const VkEncCmd *cmd, const void *payload, uint32_t pay_len);
// Zero-copy reserve in sideband payload arena for complex structs; commit publishes the command.
// *out_mode: 0 = caller inline_buf, 1 = sideband ring, 2 = heap malloc (freed by vk_enc_commit_reserved).
void *vk_enc_pay_reserve(uint32_t need, uint32_t *out_off, uint64_t *out_next, uint8_t *out_mode,
                         void *inline_buf, uint32_t inline_cap);
void  vk_enc_commit_reserved(VkEncCmd *cmd, void *payload_ptr, uint32_t pay_len, uint8_t mode);

// ---- Telemetry ----
void vk_enc_stats_take(VkEncStats *out);

// ---- Helper packing ----
static inline uint64_t vk_enc_pack_f32x2(float a, float b) {
    uint32_t ua = 0, ub = 0;
    __builtin_memcpy(&ua, &a, 4);
    __builtin_memcpy(&ub, &b, 4);
    return (uint64_t)ua | ((uint64_t)ub << 32);
}
static inline void vk_enc_unpack_f32x2(uint64_t v, float *a, float *b) {
    uint32_t ua = (uint32_t)(v & 0xFFFFFFFFu);
    uint32_t ub = (uint32_t)(v >> 32);
    __builtin_memcpy(a, &ua, 4);
    __builtin_memcpy(b, &ub, 4);
}
static inline uint64_t vk_enc_pack_u32x2(uint32_t a, uint32_t b) {
    return (uint64_t)a | ((uint64_t)b << 32);
}
static inline void vk_enc_unpack_u32x2(uint64_t v, uint32_t *a, uint32_t *b) {
    *a = (uint32_t)(v & 0xFFFFFFFFu);
    *b = (uint32_t)(v >> 32);
}
static inline uint64_t vk_enc_align8(uint64_t x) {
    return (x + 7ull) & ~7ull;
}

#ifdef __cplusplus
}
#endif
