#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

struct TexBackend;

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Sgsr2FrameParams {
    VkCommandBuffer cb;
    struct TexBackend *color_img;
    struct TexBackend *depth_img;
    struct TexBackend *mv_img;       // R16G16_SFLOAT, pixel-space (prev_uv - curr_uv) * render_size
    struct TexBackend *reactive_img; // R8_UNORM
    uint32_t render_w;
    uint32_t render_h;
    uint32_t out_w;
    uint32_t out_h;
    float jitter_x;     // Halton sub-pixel jitter in render pixels [-0.5, +0.5]
    float jitter_y;
    float fov_x_rad;    // horizontal FOV in radians
    bool depth_reversed;
    bool reset;
} Sgsr2FrameParams;

// Dispatches Qualcomm SGSR 2 (3-pass YCoCg GPU temporal upscaler).
// Returns true on success and populates out_tex (transitioned to SHADER_READ_ONLY_OPTIMAL)
// and out_view. All input images are restored to VK_IMAGE_LAYOUT_GENERAL.
bool sgsr2_pass_dispatch(const Sgsr2FrameParams *p,
                         struct TexBackend **out_tex,
                         VkImageView *out_view);

void sgsr2_pass_on_reset(void);
void sgsr2_pass_on_resize(void);

#ifdef __cplusplus
}
#endif
