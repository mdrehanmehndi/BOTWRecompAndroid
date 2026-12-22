// BOTWRecompAndroid bridge wrapper for AMD FSR 4.1.2 Lite INT8 (fsr4npu on Hexagon HTP v75).
// Preserves GPL-3.0-or-later alongside fsr412_lite.c / fsr4_qnn.c.
//
// Features:
//   - Populates WlVkDispatch directly from volk / g_vk (incl. AHB zero-copy when g_vk.ahb_ext_enabled)
//   - Converts active RS_SCENE color (e.g. A2B10G10R10_UNORM_PACK32, color_fmt=64) -> RGBA16F via fsr4_in.comp
//   - Sets WLFSR4_FLAG_HDR strictly for floating-point formats (0 / LDR for color_fmt=64 so exposure matches stock BOTW)
//   - Outputs full-tensor 1920x1080 RGBA16F (direct_out=1, zero blit) transitioned to SHADER_READ_ONLY_OPTIMAL
//   - Safe one-shot [fsr4-npu] logging and clean fallback=false to SGSR 2 on any init/warmup/dispatch error.

#include "fsr4npu_runner.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern "C" {
#include "rt.h"
#include "custom_settings.h"
#include "vulkan/shaders.h"
#include "vulkan/vk.h"
#include "fsr4_bridge.h"
#include "fsr4_qnn.h"
#include "fsr412_lite.h"
}

namespace {

static const char *const k_fsr4_in_glsl_fp32 = R"GLSL(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D src;
layout(set = 0, binding = 1, rgba16f) uniform writeonly image2D dst;
layout(push_constant) uniform P { uint w; uint h; uint sq; } p;
void main() {
    uvec2 id = gl_GlobalInvocationID.xy;
    if (id.x >= p.w || id.y >= p.h) return;
    mediump vec3 c = max(texelFetch(src, ivec2(id), 0).rgb, vec3(0.0));
    if (p.sq != 0u) c *= c;
    imageStore(dst, ivec2(id), vec4(min(c, vec3(65000.0)), 1.0));
}
)GLSL";

static const char *const k_fsr4_in_glsl_fp16 = R"GLSL(#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : enable
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D src;
layout(set = 0, binding = 1, rgba16f) uniform writeonly image2D dst;
layout(push_constant) uniform P { uint w; uint h; uint sq; } p;
void main() {
    uvec2 id = gl_GlobalInvocationID.xy;
    if (id.x >= p.w || id.y >= p.h) return;
    f16vec3 c = max(f16vec3(texelFetch(src, ivec2(id), 0).rgb), f16vec3(0.0hf));
    if (p.sq != 0u) c *= c;
    imageStore(dst, ivec2(id), vec4(min(vec3(c), vec3(65000.0)), 1.0));
}
)GLSL";

// 1-pass 5-tap AMD-style Contrast Adaptive Sharpening (CAS), 0 B shared memory.
// Runs on FSR 4's de-logged RGBA16F output (0013.spv with rcas_enabled=0) at active grid
// and clamps strictly to local [min5, max5] to eliminate white halo ringing.
static const char *const k_fsr4_cas_glsl_fp32 = R"GLSL(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D src;
layout(set = 0, binding = 1, rgba16f) uniform writeonly image2D dst;
layout(push_constant) uniform P { uint w; uint h; float sharpness; } p;
void main() {
    ivec2 id = ivec2(gl_GlobalInvocationID.xy);
    if (id.x >= int(p.w) || id.y >= int(p.h)) return;
    ivec2 maxPx = ivec2(int(p.w) - 1, int(p.h) - 1);
    mediump vec3 c = clamp(texelFetch(src, id, 0).rgb, vec3(0.0), vec3(65000.0));
    mediump vec3 n = clamp(texelFetch(src, clamp(id + ivec2( 0, -1), ivec2(0), maxPx), 0).rgb, vec3(0.0), vec3(65000.0));
    mediump vec3 s = clamp(texelFetch(src, clamp(id + ivec2( 0,  1), ivec2(0), maxPx), 0).rgb, vec3(0.0), vec3(65000.0));
    mediump vec3 e = clamp(texelFetch(src, clamp(id + ivec2( 1,  0), ivec2(0), maxPx), 0).rgb, vec3(0.0), vec3(65000.0));
    mediump vec3 w = clamp(texelFetch(src, clamp(id + ivec2(-1,  0), ivec2(0), maxPx), 0).rgb, vec3(0.0), vec3(65000.0));

    mediump vec3 mn = min(min(min(n, s), min(e, w)), c);
    mediump vec3 mx = max(max(max(n, s), max(e, w)), c);
    mediump float peak = -1.0 / mix(8.0, 5.0, clamp(p.sharpness, 0.0, 1.0));
    mediump vec3 d_hi = max(vec3(1.0) - mx, vec3(0.0));
    mediump vec3 amp = sqrt(clamp(min(mn, d_hi) / max(mx, vec3(1e-3)), vec3(0.0), vec3(1.0)));
    mediump vec3 wt = amp * peak;
    mediump vec3 out_c = (c + (n + s + e + w) * wt) / (vec3(1.0) + 4.0 * wt);
    out_c = clamp(out_c, mn, mx);
    imageStore(dst, id, vec4(out_c, 1.0));
}
)GLSL";

static const char *const k_fsr4_cas_glsl_fp16 = R"GLSL(#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : enable
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D src;
layout(set = 0, binding = 1, rgba16f) uniform writeonly image2D dst;
layout(push_constant) uniform P { uint w; uint h; float sharpness; } p;
void main() {
    ivec2 id = ivec2(gl_GlobalInvocationID.xy);
    if (id.x >= int(p.w) || id.y >= int(p.h)) return;
    ivec2 maxPx = ivec2(int(p.w) - 1, int(p.h) - 1);
    f16vec3 c = clamp(f16vec3(texelFetch(src, id, 0).rgb), f16vec3(0.0hf), f16vec3(65000.0hf));
    f16vec3 n = clamp(f16vec3(texelFetch(src, clamp(id + ivec2( 0, -1), ivec2(0), maxPx), 0).rgb), f16vec3(0.0hf), f16vec3(65000.0hf));
    f16vec3 s = clamp(f16vec3(texelFetch(src, clamp(id + ivec2( 0,  1), ivec2(0), maxPx), 0).rgb), f16vec3(0.0hf), f16vec3(65000.0hf));
    f16vec3 e = clamp(f16vec3(texelFetch(src, clamp(id + ivec2( 1,  0), ivec2(0), maxPx), 0).rgb), f16vec3(0.0hf), f16vec3(65000.0hf));
    f16vec3 w = clamp(f16vec3(texelFetch(src, clamp(id + ivec2(-1,  0), ivec2(0), maxPx), 0).rgb), f16vec3(0.0hf), f16vec3(65000.0hf));

    f16vec3 mn = min(min(min(n, s), min(e, w)), c);
    f16vec3 mx = max(max(max(n, s), max(e, w)), c);
    float16_t peak = float16_t(-1.0) / mix(float16_t(8.0), float16_t(5.0), clamp(float16_t(p.sharpness), float16_t(0.0), float16_t(1.0)));
    f16vec3 d_hi = max(f16vec3(1.0hf) - mx, f16vec3(0.0hf));
    f16vec3 amp = sqrt(clamp(min(mn, d_hi) / max(mx, f16vec3(1e-3hf)), f16vec3(0.0hf), f16vec3(1.0hf)));
    f16vec3 wt = amp * peak;
    f16vec3 out_c = clamp((c + (n + s + e + w) * wt) / (f16vec3(1.0hf) + float16_t(4.0) * wt), mn, mx);
    imageStore(dst, id, vec4(vec3(out_c), 1.0));
}
)GLSL";

struct RunnerState {
    int state = 0; // 0 = uninit, 1 = ready, -1 = permanently failed
    WlVkDispatch disp = {};
    WlFsr412Lite *lite = nullptr;
    char asset_dir[640] = {};

    VkDescriptorSetLayout in_dsl = VK_NULL_HANDLE;
    VkPipelineLayout in_pl = VK_NULL_HANDLE;
    VkPipeline in_pipe = VK_NULL_HANDLE;
    VkDescriptorSetLayout cas_dsl = VK_NULL_HANDLE;
    VkPipelineLayout cas_pl = VK_NULL_HANDLE;
    VkPipeline cas_pipe = VK_NULL_HANDLE;
    VkSampler smp_nearest = VK_NULL_HANDLE;

    TexBackend in_img = {};
    TexBackend out_img = {};
    TexBackend cas_img = {};
    uint32_t in_w = 0, in_h = 0;
    uint32_t out_w = 0, out_h = 0;
    bool force_1080p_fallback = false;
    Fsr4ThermalGovState tgov = {};
    char cur_pwr_mode[24] = "balanced";
    bool is_idle_released = false;
    VkImageLayout out_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout cas_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    TexBackend *last_final_tex = nullptr;
    VkImageView last_final_view = VK_NULL_HANDLE;
    bool cas_failed = false;

    bool logged_init = false;
    bool logged_active_gpu = false;
    bool logged_active_npu = false;
    bool logged_fallback = false;
    bool logged_npu_ready = false;
    uint64_t t_init_start_ns = 0;
    uint32_t init_ms = 0;
    char last_fallback[160] = {};
    bool logged_in_bypass = false;
};

static RunnerState g_r;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void log_fallback_once(const char *reason) {
    if (!reason || !*reason) reason = "unknown";
    if (!g_r.logged_fallback || strncmp(g_r.last_fallback, reason, sizeof g_r.last_fallback - 1) != 0) {
        g_r.logged_fallback = true;
        snprintf(g_r.last_fallback, sizeof g_r.last_fallback, "%s", reason);
        LOG("[fsr4-npu] fallback: %s\n", g_r.last_fallback);
    }
}

static void img_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags asp,
                        VkImageLayout old_l, VkImageLayout new_l,
                        VkPipelineStageFlags src_s, VkPipelineStageFlags dst_s,
                        VkAccessFlags src_a, VkAccessFlags dst_a) {
    if (old_l == new_l) return;
    VkImageMemoryBarrier b = {};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = src_a;
    b.dstAccessMask = dst_a;
    b.oldLayout = old_l;
    b.newLayout = new_l;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {asp, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, src_s, dst_s, 0, 0, nullptr, 0, nullptr, 1, &b);
}

static void free_tex(TexBackend *d) {
    if (d->image) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
    }
    memset(d, 0, sizeof *d);
}

static bool make_tex(TexBackend *d, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkCommandBuffer cb) {
    memset(d, 0, sizeof *d);
    VkImageCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    VmaAllocationCreateInfo ai = {};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, nullptr) != VK_SUCCESS) {
        memset(d, 0, sizeof *d);
        return false;
    }
    d->format = fmt; d->width = w; d->height = h; d->depth = 1;
    d->layers = 1; d->levels = 1; d->samples = 1;
    d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(cb, d->image, d->aspect);
    return true;
}

static VkImageView view_2d(TexBackend *b, VkImageAspectFlags asp) {
    static const VkComponentMapping id = {};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, asp);
}

static bool is_hdr_float_fmt(VkFormat f) {
    return f == VK_FORMAT_R16G16B16A16_SFLOAT ||
           f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
           f == VK_FORMAT_R32G32B32A32_SFLOAT;
}

// 0000.spv and 0009.spv both bind color at binding 3 as SAMPLED_IMAGE (sampler2D).
// For UNORM formats, all channels are guaranteed finite in [0.0, 1.0], so fsr4_in.comp
// (max(c,0), min(c,65000)) is a pure identity copy and can be safely bypassed.
static bool can_bypass_in_comp(VkFormat f) {
    return f == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
           f == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ||
           f == VK_FORMAT_R8G8B8A8_UNORM ||
           f == VK_FORMAT_B8G8R8A8_UNORM;
}

static void fill_dispatch(WlVkDispatch *d) {
    memset(d, 0, sizeof *d);
    d->instance = g_vk.inst;
    d->phys_dev = g_vk.phys;
    d->device = g_vk.dev;
    d->graphics_qf = g_vk.qfam;

#define F4I(n) d->n = (PFN_vk##n)vkGetInstanceProcAddr(g_vk.inst, "vk" #n)
#define F4D(n) d->n = (PFN_vk##n)vkGetDeviceProcAddr(g_vk.dev, "vk" #n)
    F4I(GetPhysicalDeviceProperties);
    F4I(GetPhysicalDeviceProperties2);
    F4I(GetPhysicalDeviceMemoryProperties);
    F4I(GetPhysicalDeviceFormatProperties);
    F4I(GetPhysicalDeviceQueueFamilyProperties);
    d->GetDeviceProcAddr = vkGetDeviceProcAddr;

    F4D(CreateBuffer); F4D(DestroyBuffer); F4D(GetBufferMemoryRequirements); F4D(BindBufferMemory);
    F4D(GetBufferDeviceAddress); F4D(AllocateMemory); F4D(FreeMemory); F4D(MapMemory); F4D(UnmapMemory);
    F4D(CreateImage); F4D(DestroyImage); F4D(GetImageMemoryRequirements); F4D(BindImageMemory);
    F4D(CreateImageView); F4D(DestroyImageView); F4D(CreateSampler); F4D(DestroySampler);
    F4D(CreateShaderModule); F4D(DestroyShaderModule);
    F4D(CreateDescriptorSetLayout); F4D(DestroyDescriptorSetLayout);
    F4D(CreateDescriptorPool); F4D(DestroyDescriptorPool);
    F4D(AllocateDescriptorSets); F4D(UpdateDescriptorSets); F4D(CmdBindDescriptorSets);
    F4D(CreatePipelineLayout); F4D(DestroyPipelineLayout);
    F4D(CreateComputePipelines); F4D(DestroyPipeline);
    F4D(CmdBindPipeline); F4D(CmdPushConstants); F4D(CmdDispatch);
    F4D(CmdPipelineBarrier); F4D(CmdPipelineBarrier2);
    F4D(CmdClearColorImage); F4D(CmdFillBuffer); F4D(CmdCopyBuffer);
    F4D(CmdCopyImageToBuffer); F4D(CmdCopyBufferToImage);
    F4D(CmdBlitImage); F4D(CmdCopyImage);
    F4D(DeviceWaitIdle);
    F4D(CreateEvent); F4D(DestroyEvent); F4D(SetEvent); F4D(ResetEvent); F4D(GetEventStatus);
    F4D(CmdSetEvent); F4D(CmdResetEvent); F4D(CmdWaitEvents);
    F4D(CreateQueryPool); F4D(DestroyQueryPool); F4D(CmdResetQueryPool);
    F4D(CmdWriteTimestamp); F4D(GetQueryPoolResults);
#ifdef __ANDROID__
    if (g_vk.ahb_ext_enabled) {
        F4D(GetAndroidHardwareBufferPropertiesANDROID);
    }
#endif
#undef F4I
#undef F4D

    VkPhysicalDeviceVulkan13Features f13 = {};
    f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceVulkan12Features f12 = {};
    f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    f12.pNext = &f13;
    VkPhysicalDeviceVulkan11Features f11 = {};
    f11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    f11.pNext = &f12;
    VkPhysicalDeviceFeatures2 f2 = {};
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = &f11;
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &f2);

    VkPhysicalDeviceVulkan13Properties p13 = {};
    p13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
    VkPhysicalDeviceVulkan11Properties p11 = {};
    p11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES;
    p11.pNext = &p13;
    VkPhysicalDeviceProperties2 pp = {};
    pp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    pp.pNext = &p11;
    vkGetPhysicalDeviceProperties2(g_vk.phys, &pp);

    bool has_quad = (p11.subgroupSupportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT) &&
                    (p11.subgroupSupportedStages & VK_SHADER_STAGE_COMPUTE_BIT);
    d->has_ext_ahb = g_vk.ahb_ext_enabled ? 1 : 0;
    d->has_qf_foreign = g_vk.ahb_ext_enabled ? 1 : 0;
    d->has_bda = f12.bufferDeviceAddress ? 1 : 0;
    d->has_f16 = f12.shaderFloat16 ? 1 : 0;
    d->has_i8 = f12.shaderInt8 ? 1 : 0;
    d->has_int_dot = f13.shaderIntegerDotProduct ? 1 : 0;
    d->has_sync2 = f13.synchronization2 ? 1 : 0;
    d->has_8bit_storage = f12.storageBuffer8BitAccess ? 1 : 0;
    d->has_16bit_storage = f11.storageBuffer16BitAccess ? 1 : 0;
    d->has_compute_derivs = has_quad ? 1 : 0;
    d->has_timestamps = g_vk.props.limits.timestampComputeAndGraphics ? 1 : 0;
    d->timestamp_period = g_vk.props.limits.timestampPeriod;
    d->subgroup_req_stages = p13.requiredSubgroupSizeStages;
    d->subgroup_min = p13.minSubgroupSize;
    d->subgroup_max = p13.maxSubgroupSize;
}

static bool build_in_pipe(void) {
    if (g_r.in_pipe) return true;
    VkSamplerCreateInfo sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(g_vk.dev, &sci, nullptr, &g_r.smp_nearest) != VK_SUCCESS) return false;

    size_t nwords = 0;
    const char *glsl = g_r.disp.has_f16 ? k_fsr4_in_glsl_fp16 : k_fsr4_in_glsl_fp32;
    uint32_t *spv = vk_glsl_to_spirv(glsl, STAGE_COMPUTE, g_r.disp.has_f16 ? "fsr4_in_f16.comp" : "fsr4_in.comp", &nwords);
    if (!spv && g_r.disp.has_f16) {
        spv = vk_glsl_to_spirv(k_fsr4_in_glsl_fp32, STAGE_COMPUTE, "fsr4_in.comp", &nwords);
    }
    if (!spv || !nwords) { free(spv); return false; }
    VkShaderModule mod = vk_module(spv, nwords);
    free(spv);
    if (!mod) return false;

    static const VkDescriptorSetLayoutBinding binds[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dci = {};
    dci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dci.bindingCount = 2;
    dci.pBindings = binds;
    if (vkCreateDescriptorSetLayout(g_vk.dev, &dci, nullptr, &g_r.in_dsl) != VK_SUCCESS) {
        vkDestroyShaderModule(g_vk.dev, mod, nullptr);
        return false;
    }
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 12};
    VkPipelineLayoutCreateInfo pci = {};
    pci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pci.setLayoutCount = 1;
    pci.pSetLayouts = &g_r.in_dsl;
    pci.pushConstantRangeCount = 1;
    pci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(g_vk.dev, &pci, nullptr, &g_r.in_pl) != VK_SUCCESS) {
        vkDestroyShaderModule(g_vk.dev, mod, nullptr);
        return false;
    }
    VkComputePipelineCreateInfo cci = {};
    cci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cci.stage.module = mod;
    cci.stage.pName = "main";
    cci.layout = g_r.in_pl;
    VkResult r = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &cci, nullptr, &g_r.in_pipe);
    vkDestroyShaderModule(g_vk.dev, mod, nullptr);
    return r == VK_SUCCESS && g_r.in_pipe != VK_NULL_HANDLE;
}

static bool build_cas_pipe(void) {
    if (g_r.cas_pipe) return true;
    if (g_r.cas_failed || !g_r.smp_nearest) return false;
    size_t nwords = 0;
    const char *glsl = g_r.disp.has_f16 ? k_fsr4_cas_glsl_fp16 : k_fsr4_cas_glsl_fp32;
    uint32_t *spv = vk_glsl_to_spirv(glsl, STAGE_COMPUTE, g_r.disp.has_f16 ? "fsr4_cas_f16.comp" : "fsr4_cas.comp", &nwords);
    if (!spv && g_r.disp.has_f16) {
        spv = vk_glsl_to_spirv(k_fsr4_cas_glsl_fp32, STAGE_COMPUTE, "fsr4_cas.comp", &nwords);
    }
    if (!spv || !nwords) { free(spv); g_r.cas_failed = true; return false; }
    VkShaderModule mod = vk_module(spv, nwords);
    free(spv);
    if (!mod) { g_r.cas_failed = true; return false; }

    static const VkDescriptorSetLayoutBinding binds[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dci = {};
    dci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dci.bindingCount = 2;
    dci.pBindings = binds;
    if (vkCreateDescriptorSetLayout(g_vk.dev, &dci, nullptr, &g_r.cas_dsl) != VK_SUCCESS) {
        vkDestroyShaderModule(g_vk.dev, mod, nullptr);
        g_r.cas_failed = true;
        return false;
    }
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 12};
    VkPipelineLayoutCreateInfo pci = {};
    pci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pci.setLayoutCount = 1;
    pci.pSetLayouts = &g_r.cas_dsl;
    pci.pushConstantRangeCount = 1;
    pci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(g_vk.dev, &pci, nullptr, &g_r.cas_pl) != VK_SUCCESS) {
        vkDestroyShaderModule(g_vk.dev, mod, nullptr);
        g_r.cas_failed = true;
        return false;
    }
    VkComputePipelineCreateInfo cci = {};
    cci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cci.stage.module = mod;
    cci.stage.pName = "main";
    cci.layout = g_r.cas_pl;
    VkResult r = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &cci, nullptr, &g_r.cas_pipe);
    vkDestroyShaderModule(g_vk.dev, mod, nullptr);
    if (r != VK_SUCCESS || g_r.cas_pipe == VK_NULL_HANDLE) {
        g_r.cas_failed = true;
        return false;
    }
    return true;
}

static bool ensure_ready(uint32_t req_w, uint32_t req_h) {
    if (g_r.state != 0) return g_r.state > 0;
    g_r.state = -1;

    const char *env_dir = getenv("FSR4_ASSET_DIR");
    if (env_dir && *env_dir) {
        snprintf(g_r.asset_dir, sizeof g_r.asset_dir, "%s", env_dir);
    } else {
        snprintf(g_r.asset_dir, sizeof g_r.asset_dir, "/data/user/0/com.botwrecomp.android/files/fsr4");
    }
    char wpath[700];
    snprintf(wpath, sizeof wpath, "%s/fsr412_lite/weights.bin", g_r.asset_dir);
    if (access(wpath, R_OK) != 0) {
        log_fallback_once("assets_missing");
        return false;
    }

    fill_dispatch(&g_r.disp);
    if (!build_in_pipe()) {
        log_fallback_once("input_pipeline_failed");
        return false;
    }

    const CustomSettings *cs = custom_settings_get();
    g_r.tgov = {};
    int temp_c = (cs->fsr4_npu_power == FSR4_NPU_PWR_AUTO) ? fsr4_read_soc_temp_c() : -1;
    g_r.tgov.last_sample_ns = now_ns();
    const char *init_pwr = fsr4_npu_thermal_step(&g_r.tgov, cs->fsr4_npu_power, temp_c);
    snprintf(g_r.cur_pwr_mode, sizeof g_r.cur_pwr_mode, "%s", init_pwr);
    g_r.is_idle_released = false;

    uint64_t t0 = now_ns();
    g_r.t_init_start_ns = t0;
    g_r.out_w = req_w;
    g_r.out_h = req_h;
    g_r.lite = wl_fsr412_lite_create_grid(&g_r.disp, g_r.asset_dir, init_pwr, req_w, req_h);
    g_r.init_ms = (uint32_t)((now_ns() - t0) / 1000000ull);
    if (!g_r.lite || !wl_fsr412_lite_is_gpu_ready(g_r.lite)) {
        const char *why = g_r.lite ? wl_fsr412_lite_fail_reason(g_r.lite) : "create_failed";
        log_fallback_once(why && *why ? why : "gpu_prereq_missing");
        return false;
    }
    g_r.state = 1;
    if (!g_r.logged_init) {
        g_r.logged_init = true;
        LOG("[fsr4-npu] init ok in %u ms (grid=%ux%u, pwr=%s, dir=%s, AHB=%s, f16=%d dot=%d quad=%d, async_eco=1)\n",
            g_r.init_ms, req_w, req_h, init_pwr, g_r.asset_dir, g_vk.ahb_ext_enabled ? "enabled" : "off",
            g_r.disp.has_f16, g_r.disp.has_int_dot, g_r.disp.has_compute_derivs);
    }
    return true;
}

static void destroy_all(void) {
    if (g_r.lite) {
        wl_fsr412_lite_destroy(g_r.lite);
        g_r.lite = nullptr;
    }
    free_tex(&g_r.in_img);
    free_tex(&g_r.out_img);
    free_tex(&g_r.cas_img);
    g_r.in_w = g_r.in_h = 0;
    g_r.out_w = g_r.out_h = 0;
    g_r.out_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    g_r.cas_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    g_r.last_final_tex = nullptr;
    g_r.last_final_view = VK_NULL_HANDLE;
    if (g_vk.dev) {
        if (g_r.cas_pipe) vkDestroyPipeline(g_vk.dev, g_r.cas_pipe, nullptr);
        if (g_r.cas_pl) vkDestroyPipelineLayout(g_vk.dev, g_r.cas_pl, nullptr);
        if (g_r.cas_dsl) vkDestroyDescriptorSetLayout(g_vk.dev, g_r.cas_dsl, nullptr);
        if (g_r.in_pipe) vkDestroyPipeline(g_vk.dev, g_r.in_pipe, nullptr);
        if (g_r.in_pl) vkDestroyPipelineLayout(g_vk.dev, g_r.in_pl, nullptr);
        if (g_r.in_dsl) vkDestroyDescriptorSetLayout(g_vk.dev, g_r.in_dsl, nullptr);
        if (g_r.smp_nearest) vkDestroySampler(g_vk.dev, g_r.smp_nearest, nullptr);
    }
    g_r.cas_pipe = VK_NULL_HANDLE;
    g_r.cas_pl = VK_NULL_HANDLE;
    g_r.cas_dsl = VK_NULL_HANDLE;
    g_r.in_pipe = VK_NULL_HANDLE;
    g_r.in_pl = VK_NULL_HANDLE;
    g_r.in_dsl = VK_NULL_HANDLE;
    g_r.smp_nearest = VK_NULL_HANDLE;
    g_r.state = 0;
    g_r.cas_failed = false;
    g_r.logged_init = false;
    g_r.logged_active_gpu = false;
    g_r.logged_active_npu = false;
    g_r.logged_fallback = false;
    g_r.logged_npu_ready = false;
    g_r.logged_in_bypass = false;
}

} // namespace

extern "C" void fsr4npu_runner_on_reset(void) {
    g_r.force_1080p_fallback = false;
    destroy_all();
}

extern "C" void fsr4npu_runner_on_resize(void) {
    if (g_r.lite) wl_fsr412_lite_reset(g_r.lite);
}

extern "C" void fsr4npu_runner_set_idle(bool idle) {
    if (idle && g_r.lite && !g_r.is_idle_released) {
        g_r.is_idle_released = true;
        wl_fsr4_qnn_release_power_vote();
    }
}

extern "C" bool fsr4npu_runner_dispatch(const Fsr4NpuFrameParams *p,
                                        TexBackend **out_tex,
                                        VkImageView *out_view,
                                        uint32_t *out_w,
                                        uint32_t *out_h) {
    if (!p || !p->cb || !p->color_img || !p->color_img->image ||
        !p->depth_img || !p->depth_img->image ||
        !p->mv_img || !p->mv_img->image) {
        return false;
    }

    const CustomSettings *cs = custom_settings_get();
    uint32_t req_w = 1600u, req_h = 1120u;
    fsr4_npu_grid_dims(g_r.force_1080p_fallback ? FSR4_GRID_169_CLASSIC : cs->fsr4_output_grid, &req_w, &req_h);
    if (p->render_w > req_w || p->render_h > req_h) {
        if (p->render_w <= 1920u && p->render_h <= 1080u) {
            req_w = 1920u; req_h = 1080u;
        } else if (p->render_w <= 1984u && p->render_h <= 1408u) {
            req_w = 1984u; req_h = 1408u;
        }
    }
    if (p->render_w < 426u || p->render_h < 240u || p->render_w > req_w || p->render_h > req_h) {
        log_fallback_once("res_out_of_range");
        return false;
    }

    if (g_r.lite && wl_fsr412_lite_needs_1080p_fallback(g_r.lite)) {
        g_r.force_1080p_fallback = true;
        req_w = 1920u; req_h = 1080u;
    }
    if (g_r.state != 0 && (g_r.out_w != req_w || g_r.out_h != req_h)) {
        if (g_vk.dev) vkDeviceWaitIdle(g_vk.dev);
        destroy_all();
    }
    if (!ensure_ready(req_w, req_h)) return false;

    const uint32_t ow = g_r.out_w, oh = g_r.out_h;
    uint64_t t_disp0 = now_ns();
    if (cs->fsr4_npu_power == FSR4_NPU_PWR_AUTO) {
        if (g_r.tgov.last_sample_ns == 0ull || (t_disp0 - g_r.tgov.last_sample_ns) >= 1000000000ull) {
            g_r.tgov.last_sample_ns = t_disp0;
            int temp_c = fsr4_read_soc_temp_c();
            bool was_thr = g_r.tgov.throttled;
            const char *next_pwr = fsr4_npu_thermal_step(&g_r.tgov, cs->fsr4_npu_power, temp_c);
            if (g_r.tgov.throttled != was_thr) {
                LOG("[fsr4-npu] thermal guard: temp=%dC -> %s\n", temp_c, next_pwr);
            }
        }
    }
    const char *want_pwr = fsr4_npu_thermal_step(&g_r.tgov, cs->fsr4_npu_power, -1);
    if (strcmp(want_pwr, g_r.cur_pwr_mode) != 0 || g_r.is_idle_released) {
        snprintf(g_r.cur_pwr_mode, sizeof g_r.cur_pwr_mode, "%s", want_pwr);
        g_r.is_idle_released = false;
        wl_fsr412_lite_set_power_mode(g_r.lite, want_pwr);
    }

    VkCommandBuffer cb = p->cb;
    const uint32_t rw = p->render_w, rh = p->render_h;
    const bool bypass_in = can_bypass_in_comp(p->color_img->format);
    if (!bypass_in && (!g_r.in_img.image || g_r.in_w != rw || g_r.in_h != rh)) {
        free_tex(&g_r.in_img);
        if (!make_tex(&g_r.in_img, rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT,
                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, cb)) {
            log_fallback_once("in_img_alloc");
            return false;
        }
        g_r.in_w = rw; g_r.in_h = rh;
    }
    if (!g_r.out_img.image || g_r.out_img.width != ow || g_r.out_img.height != oh) {
        free_tex(&g_r.out_img);
        if (!make_tex(&g_r.out_img, ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT,
                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, cb)) {
            log_fallback_once("out_img_alloc");
            return false;
        }
        g_r.out_layout = VK_IMAGE_LAYOUT_GENERAL;
    }
    const bool will_reuse_out = g_r.last_final_tex && g_r.last_final_view &&
                                wl_fsr412_lite_is_npu_ready(g_r.lite) &&
                                !wl_fsr412_lite_has_ready_slot(g_r.lite);
    if (!will_reuse_out && g_r.out_layout != VK_IMAGE_LAYOUT_GENERAL) {
        img_barrier(cb, g_r.out_img.image, VK_IMAGE_ASPECT_COLOR_BIT,
                    g_r.out_layout, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        g_r.out_layout = VK_IMAGE_LAYOUT_GENERAL;
    }

    VkImageView v_src = view_2d(p->color_img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_in  = bypass_in ? v_src : view_2d(&g_r.in_img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_dep = view_2d(p->depth_img, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView v_mv  = view_2d(p->mv_img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_out = view_2d(&g_r.out_img, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!v_src || !v_in || !v_dep || !v_mv || !v_out) {
        log_fallback_once("view_fail");
        return false;
    }

    TexBackend *col_tex = bypass_in ? p->color_img : &g_r.in_img;
    VkFormat col_fmt = col_tex->format;
    if (!bypass_in) {
        // Convert float HDR RS_SCENE color -> clamped RGBA16F (protects against NaN/neg/inf)
        if (p->prof_qp) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, p->prof_qp, p->prof_q_in_s);
        VkDescriptorSet ds_in = vk_alloc_set(g_r.in_dsl);
        VkDescriptorImageInfo ii_s = {g_r.smp_nearest, v_src, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo ii_d = {VK_NULL_HANDLE,  v_in,  VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet ws[2] = {};
        ws[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_in, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_s, nullptr, nullptr};
        ws[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_in, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &ii_d, nullptr, nullptr};
        vkUpdateDescriptorSets(g_vk.dev, 2, ws, 0, nullptr);

        // Targeted image barriers (wl_fsr412_lite_dispatch handles post-in_comp COMPUTE->COMPUTE barrier on in_img)
        {
            VkImageMemoryBarrier bs[2] = {};
            bs[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            bs[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            bs[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            bs[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            bs[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            bs[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bs[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bs[0].image = p->color_img->image;
            bs[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            bs[1] = bs[0];
            bs[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            bs[1].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            bs[1].image = g_r.in_img.image;
            vkCmdPipelineBarrier(cb,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2, bs);
        }
        uint32_t pc[3] = {rw, rh, 0u};
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_r.in_pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_r.in_pl, 0, 1, &ds_in, 0, nullptr);
        vkCmdPushConstants(cb, g_r.in_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
        vkCmdDispatch(cb, (rw + 7u) / 8u, (rh + 7u) / 8u, 1u);
        if (p->prof_qp) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, p->prof_qp, p->prof_q_in_e);
    } else if (!g_r.logged_in_bypass) {
        g_r.logged_in_bypass = true;
        LOG("[fsr4-npu] bypassed fsr4_in.comp for UNORM color_fmt=%d (0000/0009 read sampler2D directly)\n", (int)col_fmt);
    }

    const bool is_hdr = is_hdr_float_fmt(p->color_img->format);
    WlFsr4FrameDesc fd = {};
    fd.seq = p->frame_seq;
    fd.render_w = rw;
    fd.render_h = rh;
    fd.output_w = ow;
    fd.output_h = oh;
    fd.jitter_x = p->jitter_x;
    fd.jitter_y = p->jitter_y;
    fd.mv_scale_x = 1.0f;
    fd.mv_scale_y = 1.0f;
    fd.pre_exposure = 1.0f;
    fd.camera_near = p->near_z > 0.01f ? p->near_z : 0.1f;
    fd.camera_far = p->far_z > 1.0f ? p->far_z : 1000.0f;
    fd.camera_fov_y = (isfinite(p->fov_y_rad) && p->fov_y_rad > 0.1f) ? p->fov_y_rad : 0.87f;
    fd.flags = (p->reset ? WLFSR4_FLAG_RESET : 0u)
             | (is_hdr ? WLFSR4_FLAG_HDR : 0u)
             | (p->depth_reversed ? WLFSR4_FLAG_DEPTH_INVERTED : 0u);
    fd.color = {(uint64_t)(uintptr_t)col_tex->image, (uint64_t)(uintptr_t)v_in,
                (uint32_t)col_fmt, VK_IMAGE_LAYOUT_GENERAL, rw, rh, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    fd.depth = {(uint64_t)(uintptr_t)p->depth_img->image, (uint64_t)(uintptr_t)v_dep,
                (uint32_t)p->depth_img->format, VK_IMAGE_LAYOUT_GENERAL, p->depth_img->width, p->depth_img->height, VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0};
    fd.motion = {(uint64_t)(uintptr_t)p->mv_img->image, (uint64_t)(uintptr_t)v_mv,
                 (uint32_t)p->mv_img->format, VK_IMAGE_LAYOUT_GENERAL, p->mv_img->width, p->mv_img->height, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    fd.output = {(uint64_t)(uintptr_t)g_r.out_img.image, (uint64_t)(uintptr_t)v_out,
                 VK_FORMAT_R16G16B16A16_SFLOAT, (uint32_t)g_r.out_layout, ow, oh, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};

    if (p->prof_qp) {
        wl_fsr412_lite_set_prof_query(g_r.lite, p->prof_qp,
                                      p->prof_q_pre_s, p->prof_q_pre_e,
                                      p->prof_q_post_s, p->prof_q_post_e);
    }

    int used_npu = 0;
    uint32_t gpu_us = 0, htp_us = 0;
    uint64_t ndisp = 0;
    const char *why = nullptr;
    const VkImageUsageFlags out_usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    int rc = wl_fsr412_lite_dispatch(g_r.lite, cb, &fd,
                                     col_tex->image, col_fmt, rw, rh,
                                     p->depth_img->image, p->depth_img->format,
                                     p->mv_img->image, p->mv_img->format,
                                     VK_NULL_HANDLE, VK_FORMAT_UNDEFINED,
                                     g_r.out_img.image, VK_FORMAT_R16G16B16A16_SFLOAT, out_usage,
                                     ow, oh,
                                     1 /* use_npu */, 0 /* async_eco */, 0.0f /* sharpness */,
                                     &used_npu, &gpu_us, &htp_us, &ndisp, &why);

    if (wl_fsr412_lite_is_npu_ready(g_r.lite) && !g_r.logged_npu_ready) {
        g_r.logged_npu_ready = true;
        uint32_t compile_ms = (uint32_t)((now_ns() - g_r.t_init_start_ns) / 1000000ull);
        LOG("[fsr4-npu] HTP v75 %ux%u graph ready in %u ms (AHB=%s, in_bypass=%d, direct_out=1)\n",
            ow, oh, compile_ms, g_vk.ahb_ext_enabled ? "enabled" : "off", bypass_in ? 1 : 0);
    }

    if (rc < 2) {
        log_fallback_once(why && *why ? why : (rc == 1 ? "npu_warmup" : "dispatch_failed"));
        return false;
    }

    TexBackend *final_tex = &g_r.out_img;
    VkImageView final_view = v_out;
    const float sharp = (isfinite(p->sharpness) && p->sharpness > 0.0f)
                        ? (p->sharpness > 1.0f ? 1.0f : p->sharpness)
                        : 0.0f;
    bool cas_ran = false;
    const bool reused_out = (wl_fsr412_lite_last_reused(g_r.lite) != 0) &&
                            g_r.last_final_tex && g_r.last_final_view;
    if (reused_out) {
        final_tex = g_r.last_final_tex;
        final_view = g_r.last_final_view;
        if (final_tex == &g_r.out_img && g_r.out_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            img_barrier(cb, g_r.out_img.image, VK_IMAGE_ASPECT_COLOR_BIT,
                        g_r.out_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            g_r.out_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
    } else if (sharp > 0.0f && build_cas_pipe()) {
        if (!g_r.cas_img.image || g_r.cas_img.width != ow || g_r.cas_img.height != oh) {
            free_tex(&g_r.cas_img);
            if (make_tex(&g_r.cas_img, ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT,
                         VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, cb)) {
                g_r.cas_layout = VK_IMAGE_LAYOUT_GENERAL;
            }
        }
        VkImageView v_cas = g_r.cas_img.image ? view_2d(&g_r.cas_img, VK_IMAGE_ASPECT_COLOR_BIT) : VK_NULL_HANDLE;
        if (g_r.cas_img.image && v_cas) {
            if (p->prof_qp) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, p->prof_qp, p->prof_q_cas_s);
            VkImageMemoryBarrier bs[2] = {};
            bs[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            bs[0].srcAccessMask = (g_r.out_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                                      ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_SHADER_WRITE_BIT;
            bs[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            bs[0].oldLayout = g_r.out_layout;
            bs[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            bs[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bs[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bs[0].image = g_r.out_img.image;
            bs[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            bs[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            bs[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            bs[1].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            bs[1].oldLayout = g_r.cas_layout;
            bs[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            bs[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bs[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bs[1].image = g_r.cas_img.image;
            bs[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkPipelineStageFlags cas_src_s = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                ((g_r.cas_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
                  g_r.out_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                     ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : 0u);
            vkCmdPipelineBarrier(cb, cas_src_s, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, bs);

            VkDescriptorSet ds_cas = vk_alloc_set(g_r.cas_dsl);
            VkDescriptorImageInfo ii_s = {g_r.smp_nearest, v_out, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo ii_d = {VK_NULL_HANDLE,  v_cas, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet ws[2] = {};
            ws[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_cas, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_s, nullptr, nullptr};
            ws[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_cas, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &ii_d, nullptr, nullptr};
            vkUpdateDescriptorSets(g_vk.dev, 2, ws, 0, nullptr);

            struct { uint32_t w; uint32_t h; float sharpness; } pc = {ow, oh, sharp};
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_r.cas_pipe);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_r.cas_pl, 0, 1, &ds_cas, 0, nullptr);
            vkCmdPushConstants(cb, g_r.cas_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
            vkCmdDispatch(cb, (ow + 7u) / 8u, (oh + 7u) / 8u, 1u);

            img_barrier(cb, g_r.cas_img.image, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            if (p->prof_qp) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, p->prof_qp, p->prof_q_cas_e);
            g_r.cas_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            g_r.out_layout = VK_IMAGE_LAYOUT_GENERAL;
            final_tex = &g_r.cas_img;
            final_view = v_cas;
            cas_ran = true;
        }
    }
    if (!cas_ran && !reused_out && g_r.out_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        img_barrier(cb, g_r.out_img.image, VK_IMAGE_ASPECT_COLOR_BIT,
                    g_r.out_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        g_r.out_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    g_r.last_final_tex = final_tex;
    g_r.last_final_view = final_view;

    if (used_npu ? !g_r.logged_active_npu : !g_r.logged_active_gpu) {
        if (used_npu) g_r.logged_active_npu = true;
        else g_r.logged_active_gpu = true;
        LOG("[fsr4-npu] active: %ux%u -> %ux%u backend=%s power=%s hdr=%d color_fmt=%d in_bypass=%d htp_us=%u gpu_us=%u npu_state=%s direct_out=1 cas=%.2f f16=%d layout=SHADER_READ_ONLY_OPTIMAL\n",
            rw, rh, ow, oh, used_npu ? "NPU_v75" : "GPU_DP4a",
            wl_fsr412_lite_power_mode(g_r.lite),
            is_hdr ? 1 : 0, (int)p->color_img->format, bypass_in ? 1 : 0, htp_us, gpu_us,
            wl_fsr412_lite_npu_state(g_r.lite), cas_ran ? sharp : 0.0f, g_r.disp.has_f16);
        fflush(stderr);
    }

    uint32_t disp_cpu_us = (uint32_t)((now_ns() - t_disp0) / 1000ull);
    if (p->out_in_bypassed) *p->out_in_bypassed = bypass_in;
    if (p->out_used_npu) *p->out_used_npu = (used_npu != 0);
    if (p->out_cas_ran) *p->out_cas_ran = cas_ran;
    if (p->out_htp_us) *p->out_htp_us = htp_us;
    if (p->out_wait_us) *p->out_wait_us = wl_fsr412_lite_last_wait_us(g_r.lite);
    if (p->out_disp_cpu_us) *p->out_disp_cpu_us = disp_cpu_us;
    if (p->out_gear) *p->out_gear = wl_fsr412_lite_htp_gear(g_r.lite);
    if (p->out_power_mode) *p->out_power_mode = wl_fsr412_lite_power_mode(g_r.lite);

    if (out_tex) *out_tex = final_tex;
    if (out_view) *out_view = final_view;
    if (out_w) *out_w = ow;
    if (out_h) *out_h = oh;
    return true;
}
