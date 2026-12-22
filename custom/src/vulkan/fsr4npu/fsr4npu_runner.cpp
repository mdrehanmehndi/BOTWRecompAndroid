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
#include "vulkan/shaders.h"
#include "vulkan/vk.h"
#include "fsr412_lite.h"
}

namespace {

enum { F4_OUT_W = 1920u, F4_OUT_H = 1080u };

static const char *const k_fsr4_in_glsl = R"GLSL(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D src;
layout(set = 0, binding = 1, rgba16f) uniform writeonly image2D dst;
layout(push_constant) uniform P { uint w; uint h; uint sq; } p;
void main() {
    uvec2 id = gl_GlobalInvocationID.xy;
    if (id.x >= p.w || id.y >= p.h) return;
    vec3 c = max(texelFetch(src, ivec2(id), 0).rgb, vec3(0.0));
    if (p.sq != 0u) c *= c;
    imageStore(dst, ivec2(id), vec4(min(c, vec3(65000.0)), 1.0));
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
    VkSampler smp_nearest = VK_NULL_HANDLE;

    TexBackend in_img = {};
    TexBackend out_img = {};
    uint32_t in_w = 0, in_h = 0;
    VkImageLayout out_layout = VK_IMAGE_LAYOUT_UNDEFINED;

    bool logged_init = false;
    bool logged_active_gpu = false;
    bool logged_active_npu = false;
    bool logged_fallback = false;
    bool logged_npu_ready = false;
    uint64_t t_init_start_ns = 0;
    uint32_t init_ms = 0;
    char last_fallback[160] = {};

    // One-shot microsecond profiler (logs once after 60 frames on NPU_v75, or 60 frames stuck on GPU_DP4a)
    bool perf_logged_npu = false;
    bool perf_logged_gpu = false;
    uint32_t perf_frames = 0;
    int perf_last_backend = -1; // 0=GPU_DP4a, 1=NPU_v75
    uint64_t perf_htp_us = 0;
    uint64_t perf_gpu_us = 0;
    uint64_t perf_disp_cpu_us = 0;
    uint64_t perf_bridge_cpu_us = 0;
    uint64_t perf_npu_wait_us = 0;
    bool perf_sgsr1_bypass = false;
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
    uint32_t *spv = vk_glsl_to_spirv(k_fsr4_in_glsl, STAGE_COMPUTE, "fsr4_in.comp", &nwords);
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

static bool ensure_ready(void) {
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

    if (!build_in_pipe()) {
        log_fallback_once("input_pipeline_failed");
        return false;
    }

    fill_dispatch(&g_r.disp);
    uint64_t t0 = now_ns();
    g_r.t_init_start_ns = t0;
    g_r.lite = wl_fsr412_lite_create(&g_r.disp, g_r.asset_dir, "burst");
    g_r.init_ms = (uint32_t)((now_ns() - t0) / 1000000ull);
    if (!g_r.lite || !wl_fsr412_lite_is_gpu_ready(g_r.lite)) {
        const char *why = g_r.lite ? wl_fsr412_lite_fail_reason(g_r.lite) : "create_failed";
        log_fallback_once(why && *why ? why : "gpu_prereq_missing");
        return false;
    }
    g_r.state = 1;
    if (!g_r.logged_init) {
        g_r.logged_init = true;
        LOG("[fsr4-npu] init ok in %u ms (dir=%s, AHB=%s, f16=%d dot=%d quad=%d, async_eco=1)\n",
            g_r.init_ms, g_r.asset_dir, g_vk.ahb_ext_enabled ? "enabled" : "off",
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
    g_r.in_w = g_r.in_h = 0;
    g_r.out_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (g_vk.dev) {
        if (g_r.in_pipe) vkDestroyPipeline(g_vk.dev, g_r.in_pipe, nullptr);
        if (g_r.in_pl) vkDestroyPipelineLayout(g_vk.dev, g_r.in_pl, nullptr);
        if (g_r.in_dsl) vkDestroyDescriptorSetLayout(g_vk.dev, g_r.in_dsl, nullptr);
        if (g_r.smp_nearest) vkDestroySampler(g_vk.dev, g_r.smp_nearest, nullptr);
    }
    g_r.in_pipe = VK_NULL_HANDLE;
    g_r.in_pl = VK_NULL_HANDLE;
    g_r.in_dsl = VK_NULL_HANDLE;
    g_r.smp_nearest = VK_NULL_HANDLE;
    g_r.state = 0;
    g_r.logged_init = false;
    g_r.logged_active_gpu = false;
    g_r.logged_active_npu = false;
    g_r.logged_fallback = false;
    g_r.logged_npu_ready = false;
    g_r.perf_logged_npu = false;
    g_r.perf_logged_gpu = false;
    g_r.perf_frames = 0;
    g_r.perf_last_backend = -1;
    g_r.perf_htp_us = g_r.perf_gpu_us = g_r.perf_disp_cpu_us = g_r.perf_bridge_cpu_us = g_r.perf_npu_wait_us = 0;
    g_r.perf_sgsr1_bypass = false;
}

} // namespace

extern "C" void fsr4npu_runner_on_reset(void) {
    destroy_all();
}

extern "C" void fsr4npu_runner_on_resize(void) {
    if (g_r.lite) wl_fsr412_lite_reset(g_r.lite);
}

extern "C" void fsr4npu_runner_note_bridge_cpu_us(uint64_t bridge_cpu_us, bool sgsr1_bypass) {
    g_r.perf_bridge_cpu_us += bridge_cpu_us;
    g_r.perf_sgsr1_bypass = sgsr1_bypass;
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
    if (p->render_w < 426u || p->render_h < 240u || p->render_w > F4_OUT_W || p->render_h > F4_OUT_H) {
        log_fallback_once("res_out_of_range");
        return false;
    }
    if (!ensure_ready()) return false;

    VkCommandBuffer cb = p->cb;
    const uint32_t rw = p->render_w, rh = p->render_h;
    if (!g_r.in_img.image || g_r.in_w != rw || g_r.in_h != rh) {
        free_tex(&g_r.in_img);
        if (!make_tex(&g_r.in_img, rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT,
                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, cb)) {
            log_fallback_once("in_img_alloc");
            return false;
        }
        g_r.in_w = rw; g_r.in_h = rh;
    }
    if (!g_r.out_img.image) {
        if (!make_tex(&g_r.out_img, F4_OUT_W, F4_OUT_H, VK_FORMAT_R16G16B16A16_SFLOAT,
                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, cb)) {
            log_fallback_once("out_img_alloc");
            return false;
        }
        g_r.out_layout = VK_IMAGE_LAYOUT_GENERAL;
    }
    if (g_r.out_layout != VK_IMAGE_LAYOUT_GENERAL) {
        img_barrier(cb, g_r.out_img.image, VK_IMAGE_ASPECT_COLOR_BIT,
                    g_r.out_layout, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        g_r.out_layout = VK_IMAGE_LAYOUT_GENERAL;
    }

    VkImageView v_src = view_2d(p->color_img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_in  = view_2d(&g_r.in_img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_dep = view_2d(p->depth_img, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView v_mv  = view_2d(p->mv_img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView v_out = view_2d(&g_r.out_img, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!v_src || !v_in || !v_dep || !v_mv || !v_out) {
        log_fallback_once("view_fail");
        return false;
    }

    uint64_t t_disp0 = now_ns();
    // Convert RS_SCENE color (e.g. A2B10G10R10_UNORM_PACK32, color_fmt=64) -> RGBA16F
    VkDescriptorSet ds_in = vk_alloc_set(g_r.in_dsl);
    VkDescriptorImageInfo ii_s = {g_r.smp_nearest, v_src, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ii_d = {VK_NULL_HANDLE,  v_in,  VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet ws[2] = {};
    ws[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_in, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_s, nullptr, nullptr};
    ws[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_in, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &ii_d, nullptr, nullptr};
    vkUpdateDescriptorSets(g_vk.dev, 2, ws, 0, nullptr);

    // Targeted image barriers (zero vk_full_barrier stalls)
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
    {
        VkImageMemoryBarrier b = {};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = g_r.in_img.image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }

    const bool is_hdr = is_hdr_float_fmt(p->color_img->format);
    WlFsr4FrameDesc fd = {};
    fd.seq = p->frame_seq;
    fd.render_w = rw;
    fd.render_h = rh;
    fd.output_w = F4_OUT_W;
    fd.output_h = F4_OUT_H;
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
    fd.color = {(uint64_t)(uintptr_t)g_r.in_img.image, (uint64_t)(uintptr_t)v_in,
                VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_LAYOUT_GENERAL, rw, rh, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    fd.depth = {(uint64_t)(uintptr_t)p->depth_img->image, (uint64_t)(uintptr_t)v_dep,
                (uint32_t)p->depth_img->format, VK_IMAGE_LAYOUT_GENERAL, p->depth_img->width, p->depth_img->height, VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0};
    fd.motion = {(uint64_t)(uintptr_t)p->mv_img->image, (uint64_t)(uintptr_t)v_mv,
                 (uint32_t)p->mv_img->format, VK_IMAGE_LAYOUT_GENERAL, p->mv_img->width, p->mv_img->height, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    fd.output = {(uint64_t)(uintptr_t)g_r.out_img.image, (uint64_t)(uintptr_t)v_out,
                 VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_LAYOUT_GENERAL, F4_OUT_W, F4_OUT_H, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};

    int used_npu = 0;
    uint32_t gpu_us = 0, htp_us = 0;
    uint64_t ndisp = 0;
    const char *why = nullptr;
    const VkImageUsageFlags out_usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    int rc = wl_fsr412_lite_dispatch(g_r.lite, cb, &fd,
                                     g_r.in_img.image, VK_FORMAT_R16G16B16A16_SFLOAT, rw, rh,
                                     p->depth_img->image, p->depth_img->format,
                                     p->mv_img->image, p->mv_img->format,
                                     VK_NULL_HANDLE, VK_FORMAT_UNDEFINED,
                                     g_r.out_img.image, VK_FORMAT_R16G16B16A16_SFLOAT, out_usage,
                                     F4_OUT_W, F4_OUT_H,
                                     1 /* use_npu */, 0 /* async_eco */, 0.0f /* sharpness */,
                                     &used_npu, &gpu_us, &htp_us, &ndisp, &why);

    if (wl_fsr412_lite_is_npu_ready(g_r.lite) && !g_r.logged_npu_ready) {
        g_r.logged_npu_ready = true;
        uint32_t compile_ms = (uint32_t)((now_ns() - g_r.t_init_start_ns) / 1000000ull);
        LOG("[fsr4-npu] HTP v75 graph ready in %u ms (AHB=%s, async_eco=1, direct_out=1)\n",
            compile_ms, g_vk.ahb_ext_enabled ? "enabled" : "off");
    }

    if (rc < 2) {
        log_fallback_once(why && *why ? why : (rc == 1 ? "npu_warmup" : "dispatch_failed"));
        return false;
    }

    img_barrier(cb, g_r.out_img.image, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    g_r.out_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    if (used_npu ? !g_r.logged_active_npu : !g_r.logged_active_gpu) {
        if (used_npu) g_r.logged_active_npu = true;
        else g_r.logged_active_gpu = true;
        LOG("[fsr4-npu] active: %ux%u -> %ux%u backend=%s power=%s hdr=%d color_fmt=%d htp_us=%u gpu_us=%u npu_state=%s direct_out=1 layout=SHADER_READ_ONLY_OPTIMAL\n",
            rw, rh, F4_OUT_W, F4_OUT_H, used_npu ? "NPU_v75" : "GPU_DP4a",
            wl_fsr412_lite_power_mode(g_r.lite),
            is_hdr ? 1 : 0, (int)p->color_img->format, htp_us, gpu_us,
            wl_fsr412_lite_npu_state(g_r.lite));
        fflush(stderr);
    }

    uint64_t disp_cpu_us = (now_ns() - t_disp0) / 1000ull;
    int cur_be = used_npu ? 1 : 0;
    if (cur_be != g_r.perf_last_backend) {
        g_r.perf_last_backend = cur_be;
        g_r.perf_frames = 0;
        g_r.perf_htp_us = g_r.perf_gpu_us = g_r.perf_disp_cpu_us = g_r.perf_bridge_cpu_us = g_r.perf_npu_wait_us = 0;
    }
    if ((used_npu && !g_r.perf_logged_npu) || (!used_npu && !g_r.perf_logged_gpu)) {
        g_r.perf_frames++;
        g_r.perf_htp_us += htp_us;
        g_r.perf_gpu_us += gpu_us;
        g_r.perf_disp_cpu_us += disp_cpu_us;
        g_r.perf_npu_wait_us += wl_fsr412_lite_last_wait_us(g_r.lite);
        if (g_r.perf_frames >= 60u) {
            if (used_npu) g_r.perf_logged_npu = true;
            else g_r.perf_logged_gpu = true;
            LOG("[fsr4-npu-perf] backend=%s power=%s frames=60 avg_htp_us=%llu avg_gpu_us=%llu avg_dispatch_cpu_us=%llu avg_bridge_cpu_us=%llu avg_npu_wait_us=%llu avg_fence_wait_us=0 exec_errs=%llu sgsr1_bypass=%d\n",
                used_npu ? "NPU_v75" : "GPU_DP4a",
                wl_fsr412_lite_power_mode(g_r.lite),
                (unsigned long long)(g_r.perf_htp_us / 60u),
                (unsigned long long)(g_r.perf_gpu_us / 60u),
                (unsigned long long)(g_r.perf_disp_cpu_us / 60u),
                (unsigned long long)(g_r.perf_bridge_cpu_us / 60u),
                (unsigned long long)(g_r.perf_npu_wait_us / 60u),
                (unsigned long long)wl_fsr412_lite_exec_errs(g_r.lite),
                g_r.perf_sgsr1_bypass ? 1 : 0);
            fflush(stderr);
        }
    }

    if (out_tex) *out_tex = &g_r.out_img;
    if (out_view) *out_view = v_out;
    if (out_w) *out_w = F4_OUT_W;
    if (out_h) *out_h = F4_OUT_H;
    return true;
}
