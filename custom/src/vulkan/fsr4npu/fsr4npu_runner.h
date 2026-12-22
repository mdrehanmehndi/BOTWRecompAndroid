#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

struct TexBackend;

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Fsr4NpuFrameParams {
    VkCommandBuffer cb;
    struct TexBackend *color_img;
    struct TexBackend *depth_img;
    struct TexBackend *mv_img;   // R16G16_SFLOAT, render-space pixel MVs (prev_uv - curr_uv) * render_size
    uint32_t render_w;
    uint32_t render_h;
    float jitter_x;
    float jitter_y;
    float near_z;
    float far_z;
    float fov_y_rad;
    bool depth_reversed;
    bool reset;
    uint64_t frame_seq;
} Fsr4NpuFrameParams;

// Dispatches AMD FSR 4.1.2 Lite INT8 (Hexagon HTP v75 NPU via QNN, zero-copy AHB when available).
// Returns true ONLY when a valid 1920x1080 RGBA16F output image is written and transitioned to
// VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL. Returns false on warmup/error/unsupported so caller
// safely falls back to SGSR 2 (GPU) with zero crash or black screen.
bool fsr4npu_runner_dispatch(const Fsr4NpuFrameParams *p,
                             struct TexBackend **out_tex,
                             VkImageView *out_view,
                             uint32_t *out_w,
                             uint32_t *out_h);

void fsr4npu_runner_on_reset(void);
void fsr4npu_runner_on_resize(void);
void fsr4npu_runner_note_bridge_cpu_us(uint64_t bridge_cpu_us, bool sgsr1_bypass);

#ifdef __cplusplus
}
#endif
