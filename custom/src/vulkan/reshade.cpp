#include "reshade.h"
#include "reshade_builtin.hpp"

extern "C" {
#include "custom_settings.h"
#include "hle.h"
#include "rt.h"
}

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_TGA
#define STBI_ONLY_BMP
#include "../../third_party/reshadefx/stb_image.h"

#include "effect_codegen.hpp"
#include "effect_parser.hpp"
#include "effect_preprocessor.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr const char *kDirRoot = "reshade";
constexpr const char *kDirShaders = "reshade/Shaders";
constexpr const char *kDirTextures = "reshade/Textures";
constexpr const char *kDirPresets = "reshade/Presets";
constexpr const char *kDirCache = "reshade/Cache";

constexpr int kMaxDrsSlots = 4;
constexpr uint32_t kMaxSamplerBindings = 16;
constexpr uint32_t kCacheMagic = 0x52534658;  // "RSFX"
constexpr uint32_t kCacheVersion = 3;         // v3: flip_vert_y = true for Vulkan NDC

std::mutex g_mtx;
bool g_initialized = false;
std::string g_last_error;
uint64_t g_frame_seq = 0;
uint64_t g_start_ns = 0;
uint64_t g_last_frame_ns = 0;
float g_pingpong[2] = {0.0f, 1.0f};

static uint64_t now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t fnv1a_64(const void *data, size_t len, uint64_t seed = 14695981039346656037ull) {
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint64_t h = seed;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static std::string trim(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
    return s.substr(a, b - a);
}

static std::string lower_ascii(std::string s) {
    for (char &c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

static bool write_file_if_missing(const fs::path &p, const char *content) {
    std::error_code ec;
    if (fs::exists(p, ec)) return true;
    std::ofstream out(p, std::ios::binary);
    if (!out) return false;
    out.write(content, (std::streamsize)std::strlen(content));
    return (bool)out;
}

static bool read_file_bytes(const fs::path &p, std::string &out) {
    std::ifstream in(p, std::ios::binary | std::ios::ate);
    if (!in) return false;
    std::streamsize sz = in.tellg();
    if (sz < 0) return false;
    out.resize((size_t)sz);
    in.seekg(0, std::ios::beg);
    return (bool)in.read(&out[0], sz);
}

static void collect_dirs_recursive(const char *root_dir, std::vector<fs::path> &dirs) {
    dirs.clear();
    std::error_code ec;
    fs::path root(root_dir);
    if (!fs::exists(root, ec)) return;
    dirs.push_back(root);
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
         it != end && !ec; it.increment(ec)) {
        if (it->is_directory(ec)) dirs.push_back(it->path());
    }
}

static fs::path resolve_asset_path(const char *root_dir, const std::string &name, const std::vector<fs::path> &dirs) {
    std::error_code ec;
    std::string norm = name;
    std::replace(norm.begin(), norm.end(), '\\', '/');
    fs::path direct = fs::path(root_dir) / norm;
    if (fs::is_regular_file(direct, ec)) return direct;
    std::string want_low = lower_ascii(fs::path(norm).filename().string());
    for (const auto &d : dirs) {
        fs::path cand = d / norm;
        if (fs::is_regular_file(cand, ec)) return cand;
        for (fs::directory_iterator it(d, fs::directory_options::skip_permission_denied, ec), end;
             it != end && !ec; it.increment(ec)) {
            if (it->is_regular_file(ec) && lower_ascii(it->path().filename().string()) == want_low) {
                return it->path();
            }
        }
    }
    return {};
}

// ------------------------------------------------------------------ Format & DDS helpers
static VkFormat to_vk_format(reshadefx::texture_format f, bool srgb = false) {
    switch (f) {
    case reshadefx::texture_format::r8: return VK_FORMAT_R8_UNORM;
    case reshadefx::texture_format::r16f: return VK_FORMAT_R16_SFLOAT;
    case reshadefx::texture_format::r16: return VK_FORMAT_R16_UNORM;
    case reshadefx::texture_format::r32f: return VK_FORMAT_R32_SFLOAT;
    case reshadefx::texture_format::r32u: return VK_FORMAT_R32_UINT;
    case reshadefx::texture_format::r32i: return VK_FORMAT_R32_SINT;
    case reshadefx::texture_format::rg8: return VK_FORMAT_R8G8_UNORM;
    case reshadefx::texture_format::rg16f: return VK_FORMAT_R16G16_SFLOAT;
    case reshadefx::texture_format::rg16: return VK_FORMAT_R16G16_UNORM;
    case reshadefx::texture_format::rg32f: return VK_FORMAT_R32G32_SFLOAT;
    case reshadefx::texture_format::rgba8: return srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    case reshadefx::texture_format::rgba16f: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case reshadefx::texture_format::rgba16: return VK_FORMAT_R16G16B16A16_UNORM;
    case reshadefx::texture_format::rgba32f: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case reshadefx::texture_format::rgb10a2: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case reshadefx::texture_format::rg11b10f: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    default: return VK_FORMAT_R8G8B8A8_UNORM;
    }
}

static uint32_t vk_format_bpp(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UNORM: return 1;
    case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R8G8_UNORM: return 2;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R32G32_SFLOAT: return 8;
    default: return 4;
    }
}

static bool load_dds_rgba(const std::string &bytes, uint32_t &out_w, uint32_t &out_h,
                          VkFormat &out_fmt, std::vector<uint8_t> &out_pixels) {
    if (bytes.size() < 128 || std::memcmp(bytes.data(), "DDS ", 4) != 0) return false;
    auto u32 = [&](size_t off) {
        uint32_t v = 0;
        std::memcpy(&v, bytes.data() + off, 4);
        return v;
    };
    out_h = u32(12);
    out_w = u32(16);
    uint32_t pf_flags = u32(80);
    uint32_t fourcc = u32(84);
    uint32_t rgb_bits = u32(88);
    size_t data_off = 128;
    out_fmt = VK_FORMAT_R8G8B8A8_UNORM;

    if ((pf_flags & 0x4) && fourcc == 0x30315844) {  // "DX10"
        if (bytes.size() < 148) return false;
        uint32_t dxgi = u32(128);
        data_off = 148;
        if (dxgi == 28 || dxgi == 29) out_fmt = VK_FORMAT_R8G8B8A8_UNORM;
        else if (dxgi == 87 || dxgi == 91) out_fmt = VK_FORMAT_B8G8R8A8_UNORM;
        else if (dxgi == 10) out_fmt = VK_FORMAT_R16G16B16A16_SFLOAT;
        else if (dxgi == 2) out_fmt = VK_FORMAT_R32G32B32A32_SFLOAT;
        else return false;
    } else if ((pf_flags & 0x40) && rgb_bits == 32) {
        uint32_t rmask = u32(92);
        out_fmt = (rmask == 0x00FF0000u) ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    } else {
        return false;
    }

    size_t need = (size_t)out_w * out_h * vk_format_bpp(out_fmt);
    if (bytes.size() < data_off + need) return false;
    out_pixels.assign(bytes.data() + data_off, bytes.data() + data_off + need);
    return true;
}

// ------------------------------------------------------------------ Cached SPIR-V + reflection
struct TextureDef {
    std::string name;
    std::string unique_name;
    std::string semantic;
    std::string source_file;
    uint32_t width = 1;
    uint32_t height = 1;
    uint16_t levels = 1;
    reshadefx::texture_format format = reshadefx::texture_format::rgba8;
    bool render_target = false;
    TexBackend gpu_tex = {};
    bool uploaded = false;
};

struct CompiledPass {
    std::string name;
    std::string vs_entry;
    std::string ps_entry;
    std::vector<uint32_t> vs_spirv;
    std::vector<uint32_t> ps_spirv;
    std::vector<reshadefx::texture_binding> tex_bindings;
    std::string render_target_names[8];
    bool generate_mipmaps = true;
    bool clear_render_targets = false;
    bool srgb_write_enable = false;
    bool blend_enable[8] = {};
    reshadefx::blend_factor src_color[8] = {};
    reshadefx::blend_factor dst_color[8] = {};
    reshadefx::blend_op color_op[8] = {};
    reshadefx::blend_factor src_alpha[8] = {};
    reshadefx::blend_factor dst_alpha[8] = {};
    reshadefx::blend_op alpha_op[8] = {};
    uint8_t write_mask[8] = {0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF};
    uint32_t viewport_width = 0;
    uint32_t viewport_height = 0;
};

struct CompiledTechnique {
    std::string name;
    std::vector<CompiledPass> passes;
};

struct UniformItem {
    std::string name;
    std::string label;
    std::string tooltip;
    std::string items;
    std::string source;
    uint32_t offset = 0;
    uint32_t size = 0;
    int ui_type = RS_UI_SLIDER;
    int components = 1;
    bool is_int = false;
    bool is_bool = false;
    float fmin = 0.0f, fmax = 1.0f, fstep = 0.01f;
    float fval[4] = {};
    int ival[4] = {};
};

struct SamplerRef {
    std::string name;
    std::string texture_name;
    std::string semantic;
    reshadefx::filter_mode filter = reshadefx::filter_mode::min_mag_mip_linear;
    reshadefx::texture_address_mode addr_u = reshadefx::texture_address_mode::clamp;
    reshadefx::texture_address_mode addr_v = reshadefx::texture_address_mode::clamp;
    bool srgb = false;
};

struct CompiledEffect {
    std::string filename;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t ubo_size = 0;
    std::vector<uint8_t> ubo_data;
    std::vector<UniformItem> uniforms;
    std::vector<TextureDef> textures;
    std::vector<SamplerRef> samplers;
    std::vector<CompiledTechnique> techniques;
    bool uses_depth = false;
    bool valid = false;
    bool failed = false;

    ~CompiledEffect() {
        for (auto &t : textures) {
            if (t.gpu_tex.image) {
                vk_views_forget(&t.gpu_tex);
                vk_defer_image(t.gpu_tex.image, t.gpu_tex.mem);
                t.gpu_tex = {};
            }
        }
    }
};

// ------------------------------------------------------------------ Vulkan pipeline & DRS LRU cache
struct DrsSlot {
    uint32_t w = 0;
    uint32_t h = 0;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint64_t last_used = 0;
    TexBackend ping[2] = {};
    bool valid = false;
};

struct PipeKey {
    const CompiledEffect *fx;
    size_t tech_idx;
    size_t pass_idx;
    uint32_t n_rt;
    VkFormat fmts[8];
    bool operator==(const PipeKey &o) const {
        if (fx != o.fx || tech_idx != o.tech_idx || pass_idx != o.pass_idx || n_rt != o.n_rt) return false;
        for (uint32_t i = 0; i < n_rt; i++) if (fmts[i] != o.fmts[i]) return false;
        return true;
    }
};

struct PipeKeyHash {
    size_t operator()(const PipeKey &k) const {
        uint64_t h = (uint64_t)(uintptr_t)k.fx ^ ((uint64_t)k.tech_idx << 16) ^ ((uint64_t)k.pass_idx << 8) ^ k.n_rt;
        for (uint32_t i = 0; i < k.n_rt; i++) h = h * 1315423911ull + (uint64_t)k.fmts[i];
        return (size_t)h;
    }
};

struct VkReshadeState {
    VkDescriptorSetLayout ubo_set_layout = VK_NULL_HANDLE;
    VkDescriptorSetLayout tex_set_layout = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
    DrsSlot drs[kMaxDrsSlots] = {};
    std::unordered_map<PipeKey, VkPipeline, PipeKeyHash> pipes;
    std::unordered_map<uint32_t, VkSampler> samplers;
    std::vector<VkShaderModule> modules;
} g_vk_rs;

// ------------------------------------------------------------------ Preset state
struct TechEntry {
    std::string tech_name;
    std::string effect_file;
    bool enabled = true;
};

struct PresetState {
    std::vector<std::string> preset_files;
    int active_preset_idx = -1;
    std::vector<TechEntry> techniques;
    std::unordered_map<std::string, std::string> preproc_defs;
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> ini_values;
    std::unordered_map<std::string, std::string> tech_index;  // lower(technique name) -> relative .fx path
    std::unordered_map<std::string, std::unique_ptr<CompiledEffect>> compiled;
} g_preset;

static void build_technique_index() {
    g_preset.tech_index.clear();
    std::error_code ec;
    fs::path root(kDirShaders);
    if (!fs::exists(root, ec)) return;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
         it != end && !ec; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        if (lower_ascii(it->path().extension().string()) != ".fx") continue;
        std::string content;
        if (!read_file_bytes(it->path(), content)) continue;
        std::error_code rec;
        fs::path rel = fs::relative(it->path(), root, rec);
        std::string rel_str = rec ? it->path().filename().string() : rel.generic_string();
        std::replace(rel_str.begin(), rel_str.end(), '\\', '/');

        bool in_block = false;
        size_t i = 0, n = content.size();
        while (i < n) {
            if (in_block) {
                if (i + 1 < n && content[i] == '*' && content[i + 1] == '/') { in_block = false; i += 2; }
                else i++;
                continue;
            }
            if (i + 1 < n && content[i] == '/' && content[i + 1] == '*') { in_block = true; i += 2; continue; }
            if (i + 1 < n && content[i] == '/' && content[i + 1] == '/') {
                while (i < n && content[i] != '\n') i++;
                continue;
            }
            if (i + 10 <= n && std::memcmp(content.data() + i, "technique", 9) == 0 &&
                (i == 0 || (!std::isalnum((unsigned char)content[i - 1]) && content[i - 1] != '_')) &&
                (content[i + 9] == ' ' || content[i + 9] == '\t' || content[i + 9] == '\r' || content[i + 9] == '\n')) {
                size_t j = i + 9;
                while (j < n && (content[j] == ' ' || content[j] == '\t' || content[j] == '\r' || content[j] == '\n')) j++;
                size_t k = j;
                while (k < n && (std::isalnum((unsigned char)content[k]) || content[k] == '_')) k++;
                if (k > j) {
                    std::string tname = lower_ascii(content.substr(j, k - j));
                    if (g_preset.tech_index.find(tname) == g_preset.tech_index.end()) {
                        g_preset.tech_index[tname] = rel_str;
                    }
                }
                i = k;
                continue;
            }
            i++;
        }
    }
    LOG("[reshade] indexed %zu technique(s) across %s\n", g_preset.tech_index.size(), kDirShaders);
}

static const std::unordered_map<std::string, std::string> *find_ini_section(const std::string &fx_file,
                                                                            const std::string &tech_name) {
    std::string low_full = lower_ascii(fx_file);
    std::string low_base = lower_ascii(fs::path(fx_file).filename().string());
    std::string low_tech = lower_ascii(tech_name);
    for (const auto &kv : g_preset.ini_values) {
        std::string sec = lower_ascii(kv.first);
        std::replace(sec.begin(), sec.end(), '\\', '/');
        std::string sec_base = lower_ascii(fs::path(sec).filename().string());
        if (sec == low_full || sec_base == low_base || (!low_tech.empty() && sec == low_tech)) return &kv.second;
    }
    return nullptr;
}

static void destroy_vk_cache() {
    for (auto &kv : g_vk_rs.pipes) {
        if (kv.second) vkDestroyPipeline(g_vk.dev, kv.second, nullptr);
    }
    g_vk_rs.pipes.clear();
    for (VkShaderModule m : g_vk_rs.modules) {
        if (m) vkDestroyShaderModule(g_vk.dev, m, nullptr);
    }
    g_vk_rs.modules.clear();
}

static void destroy_drs_slot(DrsSlot &s) {
    for (int i = 0; i < 2; i++) {
        if (s.ping[i].image) {
            vk_views_forget(&s.ping[i]);
            vk_defer_image(s.ping[i].image, s.ping[i].mem);
            s.ping[i] = {};
        }
    }
    s.valid = false;
}

static DrsSlot *acquire_drs_slot(VkCommandBuffer cb, uint32_t w, uint32_t h, VkFormat fmt) {
    for (int i = 0; i < kMaxDrsSlots; i++) {
        if (g_vk_rs.drs[i].valid && g_vk_rs.drs[i].w == w && g_vk_rs.drs[i].h == h && g_vk_rs.drs[i].fmt == fmt) {
            g_vk_rs.drs[i].last_used = g_frame_seq;
            return &g_vk_rs.drs[i];
        }
    }
    int victim = 0;
    for (int i = 1; i < kMaxDrsSlots; i++) {
        if (!g_vk_rs.drs[i].valid) { victim = i; break; }
        if (g_vk_rs.drs[i].last_used < g_vk_rs.drs[victim].last_used) victim = i;
    }
    DrsSlot &s = g_vk_rs.drs[victim];
    destroy_drs_slot(s);
    s.w = w;
    s.h = h;
    s.fmt = fmt;
    s.last_used = g_frame_seq;
    for (int i = 0; i < 2; i++) {
        TexBackend *d = &s.ping[i];
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = fmt;
        ci.extent = {w, h, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo ai = {};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, nullptr) != VK_SUCCESS) {
            destroy_drs_slot(s);
            return nullptr;
        }
        d->format = fmt;
        d->width = w;
        d->height = h;
        d->depth = 1;
        d->layers = 1;
        d->levels = 1;
        d->samples = 1;
        d->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(cb, d->image, d->aspect);
    }
    s.valid = true;
    return &s;
}

static VkSamplerAddressMode to_vk_addr(reshadefx::texture_address_mode m) {
    switch (m) {
    case reshadefx::texture_address_mode::wrap: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case reshadefx::texture_address_mode::mirror: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case reshadefx::texture_address_mode::border: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

static VkSampler get_custom_sampler(const SamplerRef &sr) {
    uint32_t key = (uint32_t)sr.filter | ((uint32_t)sr.addr_u << 8) | ((uint32_t)sr.addr_v << 16);
    auto it = g_vk_rs.samplers.find(key);
    if (it != g_vk_rs.samplers.end()) return it->second;

    bool mag_lin = ((int)sr.filter & 0x04) != 0;
    bool min_lin = ((int)sr.filter & 0x10) != 0;
    bool mip_lin = ((int)sr.filter & 0x01) != 0;
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.magFilter = mag_lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.minFilter = min_lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.mipmapMode = mip_lin ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = to_vk_addr(sr.addr_u);
    ci.addressModeV = to_vk_addr(sr.addr_v);
    ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    ci.maxLod = VK_LOD_CLAMP_NONE;
    VkSampler s = VK_NULL_HANDLE;
    if (vkCreateSampler(g_vk.dev, &ci, nullptr, &s) != VK_SUCCESS) return vk_default_sampler(true);
    g_vk_rs.samplers[key] = s;
    return s;
}

static void generate_mipmaps(VkCommandBuffer cb, TexBackend *t) {
    if (!t || !t->image || t->levels <= 1) return;
    int32_t mw = (int32_t)t->width, mh = (int32_t)t->height;
    for (uint32_t lv = 1; lv < t->levels; lv++) {
        int32_t nw = std::max(1, mw >> 1), nh = std::max(1, mh >> 1);
        vk_full_barrier(cb);
        VkImageBlit bl = {};
        bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv - 1, 0, 1};
        bl.srcOffsets[1] = {mw, mh, 1};
        bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, 1};
        bl.dstOffsets[1] = {nw, nh, 1};
        vkCmdBlitImage(cb, t->image, VK_IMAGE_LAYOUT_GENERAL, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        mw = nw;
        mh = nh;
    }
}

static bool ensure_texture_allocated(VkCommandBuffer cb, TextureDef &td, uint32_t scene_w, uint32_t scene_h,
                                     const std::vector<fs::path> &tex_dirs) {
    if (td.gpu_tex.image) return true;

    std::vector<uint8_t> pixels;
    VkFormat fmt = to_vk_format(td.format, false);
    uint32_t tw = td.width ? td.width : scene_w;
    uint32_t th = td.height ? td.height : scene_h;

    if (!td.source_file.empty()) {
        fs::path p = resolve_asset_path(kDirTextures, td.source_file, tex_dirs);
        if (!p.empty()) {
            std::string ext = lower_ascii(p.extension().string());
            if (ext == ".dds") {
                std::string bytes;
                if (read_file_bytes(p, bytes)) {
                    uint32_t dw = 0, dh = 0;
                    VkFormat df = fmt;
                    if (load_dds_rgba(bytes, dw, dh, df, pixels)) {
                        tw = dw;
                        th = dh;
                        fmt = df;
                    }
                }
            } else {
                int iw = 0, ih = 0, ic = 0;
                stbi_uc *img = stbi_load(p.string().c_str(), &iw, &ih, &ic, 4);
                if (img) {
                    tw = (uint32_t)iw;
                    th = (uint32_t)ih;
                    fmt = VK_FORMAT_R8G8B8A8_UNORM;
                    pixels.assign(img, img + (size_t)tw * th * 4);
                    stbi_image_free(img);
                }
            }
        }
        if (pixels.empty()) {
            LOG("[reshade] warning: texture '%s' not found in %s, using 1x1 fallback\n", td.source_file.c_str(), kDirTextures);
            tw = 1;
            th = 1;
            fmt = VK_FORMAT_R8G8B8A8_UNORM;
            pixels = {0, 0, 0, 255};
        }
    }

    uint16_t levels = td.levels ? td.levels : 1;
    uint32_t max_dim = std::max(tw, th);
    uint16_t max_levels = (uint16_t)(std::floor(std::log2((double)max_dim)) + 1);
    if (levels > max_levels) levels = max_levels;

    TexBackend *d = &td.gpu_tex;
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.extent = {tw, th, 1};
    ci.mipLevels = levels;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (td.render_target || td.source_file.empty()) {
        ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkFormatProperties fp = {};
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, fmt, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
            VkFormat fb = (fmt == VK_FORMAT_R16_SFLOAT || fmt == VK_FORMAT_R16G16_SFLOAT ||
                           fmt == VK_FORMAT_R16G16B16A16_SFLOAT || fmt == VK_FORMAT_R32_SFLOAT ||
                           fmt == VK_FORMAT_R32G32_SFLOAT || fmt == VK_FORMAT_R32G32B32A32_SFLOAT ||
                           fmt == VK_FORMAT_B10G11R11_UFLOAT_PACK32)
                              ? VK_FORMAT_R16G16B16A16_SFLOAT
                              : VK_FORMAT_R8G8B8A8_UNORM;
            LOG("[reshade] warning: RT '%s' fmt %d lacks COLOR_ATTACHMENT_BIT, falling back to %d\n",
                td.unique_name.c_str(), (int)fmt, (int)fb);
            fmt = fb;
        }
    }
    ci.format = fmt;

    VmaAllocationCreateInfo ai = {};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, nullptr) != VK_SUCCESS) {
        LOG("[reshade] warning: vmaCreateImage failed for '%s' (%ux%u fmt=%d)\n",
            td.unique_name.c_str(), tw, th, (int)fmt);
        return false;
    }
    d->format = fmt;
    d->width = tw;
    d->height = th;
    d->depth = 1;
    d->layers = 1;
    d->levels = levels;
    d->samples = 1;
    d->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    d->base_type = VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(cb, d->image, d->aspect);

    if (!pixels.empty()) {
        VkSpan sp = vk_transient_copy(pixels.data(), pixels.size(), 16);
        VkBufferImageCopy cp = {};
        cp.bufferOffset = sp.off;
        cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        cp.imageExtent = {tw, th, 1};
        vkCmdCopyBufferToImage(cb, sp.buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        if (levels > 1) generate_mipmaps(cb, d);
        vk_full_barrier(cb);
    }
    td.uploaded = true;
    return true;
}

static bool ensure_pipeline_layout() {
    if (g_vk_rs.pipe_layout) return true;
    VkDescriptorSetLayoutBinding ubo_b = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
                                         VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo ubo_li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    ubo_li.bindingCount = 1;
    ubo_li.pBindings = &ubo_b;
    if (vkCreateDescriptorSetLayout(g_vk.dev, &ubo_li, nullptr, &g_vk_rs.ubo_set_layout) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding tex_b[kMaxSamplerBindings];
    for (uint32_t i = 0; i < kMaxSamplerBindings; i++) {
        tex_b[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                    VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo tex_li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    tex_li.bindingCount = kMaxSamplerBindings;
    tex_li.pBindings = tex_b;
    if (vkCreateDescriptorSetLayout(g_vk.dev, &tex_li, nullptr, &g_vk_rs.tex_set_layout) != VK_SUCCESS) return false;

    VkDescriptorSetLayout sets[2] = {g_vk_rs.ubo_set_layout, g_vk_rs.tex_set_layout};
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 2;
    pl.pSetLayouts = sets;
    return vkCreatePipelineLayout(g_vk.dev, &pl, nullptr, &g_vk_rs.pipe_layout) == VK_SUCCESS;
}

static VkBlendFactor to_vk_blend_factor(reshadefx::blend_factor f) {
    switch (f) {
    case reshadefx::blend_factor::zero: return VK_BLEND_FACTOR_ZERO;
    case reshadefx::blend_factor::one: return VK_BLEND_FACTOR_ONE;
    case reshadefx::blend_factor::source_color: return VK_BLEND_FACTOR_SRC_COLOR;
    case reshadefx::blend_factor::one_minus_source_color: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case reshadefx::blend_factor::dest_color: return VK_BLEND_FACTOR_DST_COLOR;
    case reshadefx::blend_factor::one_minus_dest_color: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case reshadefx::blend_factor::source_alpha: return VK_BLEND_FACTOR_SRC_ALPHA;
    case reshadefx::blend_factor::one_minus_source_alpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case reshadefx::blend_factor::dest_alpha: return VK_BLEND_FACTOR_DST_ALPHA;
    case reshadefx::blend_factor::one_minus_dest_alpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    }
    return VK_BLEND_FACTOR_ONE;
}

static VkBlendOp to_vk_blend_op(reshadefx::blend_op op) {
    switch (op) {
    case reshadefx::blend_op::add: return VK_BLEND_OP_ADD;
    case reshadefx::blend_op::subtract: return VK_BLEND_OP_SUBTRACT;
    case reshadefx::blend_op::reverse_subtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case reshadefx::blend_op::min: return VK_BLEND_OP_MIN;
    case reshadefx::blend_op::max: return VK_BLEND_OP_MAX;
    }
    return VK_BLEND_OP_ADD;
}

static VkPipeline get_or_create_pipeline(const CompiledEffect *fx, size_t tech_idx, size_t pass_idx,
                                         uint32_t n_rt, const VkFormat *fmts) {
    PipeKey key{fx, tech_idx, pass_idx, n_rt, {}};
    for (uint32_t i = 0; i < n_rt; i++) key.fmts[i] = fmts[i];
    auto it = g_vk_rs.pipes.find(key);
    if (it != g_vk_rs.pipes.end()) return it->second;
    if (!ensure_pipeline_layout()) return VK_NULL_HANDLE;

    const CompiledPass &pass = fx->techniques[tech_idx].passes[pass_idx];
    if (pass.vs_spirv.empty() || pass.ps_spirv.empty()) return VK_NULL_HANDLE;

    VkShaderModuleCreateInfo vci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    vci.codeSize = pass.vs_spirv.size() * sizeof(uint32_t);
    vci.pCode = pass.vs_spirv.data();
    VkShaderModule vs_mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(g_vk.dev, &vci, nullptr, &vs_mod) != VK_SUCCESS) return VK_NULL_HANDLE;

    VkShaderModuleCreateInfo fci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    fci.codeSize = pass.ps_spirv.size() * sizeof(uint32_t);
    fci.pCode = pass.ps_spirv.data();
    VkShaderModule ps_mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(g_vk.dev, &fci, nullptr, &ps_mod) != VK_SUCCESS) {
        vkDestroyShaderModule(g_vk.dev, vs_mod, nullptr);
        return VK_NULL_HANDLE;
    }
    g_vk_rs.modules.push_back(vs_mod);
    g_vk_rs.modules.push_back(ps_mod);

    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs_mod;
    stages[0].pName = pass.vs_entry.c_str();
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = ps_mod;
    stages[1].pName = pass.ps_entry.c_str();

    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vs = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vs.viewportCount = 1;
    vs.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState cba[8] = {};
    for (uint32_t i = 0; i < n_rt; i++) {
        cba[i].blendEnable = pass.blend_enable[i] ? VK_TRUE : VK_FALSE;
        cba[i].srcColorBlendFactor = to_vk_blend_factor(pass.src_color[i]);
        cba[i].dstColorBlendFactor = to_vk_blend_factor(pass.dst_color[i]);
        cba[i].colorBlendOp = to_vk_blend_op(pass.color_op[i]);
        cba[i].srcAlphaBlendFactor = to_vk_blend_factor(pass.src_alpha[i]);
        cba[i].dstAlphaBlendFactor = to_vk_blend_factor(pass.dst_alpha[i]);
        cba[i].alphaBlendOp = to_vk_blend_op(pass.alpha_op[i]);
        cba[i].colorWriteMask = pass.write_mask[i] & 0xF;
    }

    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = n_rt;
    cb.pAttachments = cba;

    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dyn;

    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = n_rt;
    ri.pColorAttachmentFormats = fmts;

    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};

    VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pi.pNext = &ri;
    pi.stageCount = 2;
    pi.pStages = stages;
    pi.pVertexInputState = &vi;
    pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vs;
    pi.pRasterizationState = &rs;
    pi.pMultisampleState = &ms;
    pi.pDepthStencilState = &ds;
    pi.pColorBlendState = &cb;
    pi.pDynamicState = &dy;
    pi.layout = g_vk_rs.pipe_layout;

    if (!g_vk.dyn_render) {
        VkRenderPass crp = vk_rp_compat(n_rt, fmts, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
        if (!crp) return VK_NULL_HANDLE;
        pi.pNext = nullptr;
        pi.renderPass = crp;
    }

    VkPipeline pipe = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, nullptr, &pipe) != VK_SUCCESS) {
        LOG("[reshade] pipeline creation failed for %s\n", fx->filename.c_str());
        return VK_NULL_HANDLE;
    }
    g_vk_rs.pipes[key] = pipe;
    return pipe;
}

// ------------------------------------------------------------------ Uniform helpers
static void apply_uniform_default(const reshadefx::uniform &u, UniformItem &item, std::vector<uint8_t> &ubo) {
    item.name = u.name;
    item.offset = u.offset;
    item.size = u.size;
    item.components = std::max(1, std::min(4, (int)u.type.rows));
    item.is_bool = (u.type.base == reshadefx::type::t_bool);
    item.is_int = (u.type.base == reshadefx::type::t_int || u.type.base == reshadefx::type::t_uint);
    item.label = u.name;

    for (const auto &ann : u.annotations) {
        if (ann.name == "ui_label" && !ann.value.string_data.empty()) item.label = ann.value.string_data;
        else if (ann.name == "ui_tooltip" && !ann.value.string_data.empty()) item.tooltip = ann.value.string_data;
        else if (ann.name == "ui_items" && !ann.value.string_data.empty()) item.items = ann.value.string_data;
        else if (ann.name == "source" && !ann.value.string_data.empty()) item.source = ann.value.string_data;
        else if (ann.name == "ui_type") {
            if (ann.value.string_data == "drag") item.ui_type = RS_UI_DRAG;
            else if (ann.value.string_data == "combo") item.ui_type = RS_UI_COMBO;
            else if (ann.value.string_data == "color") item.ui_type = RS_UI_COLOR;
            else item.ui_type = RS_UI_SLIDER;
        }
        else if (ann.name == "ui_min") item.fmin = ann.value.as_float[0];
        else if (ann.name == "ui_max") item.fmax = ann.value.as_float[0];
        else if (ann.name == "ui_step") item.fstep = ann.value.as_float[0];
    }
    if (item.is_bool) item.ui_type = RS_UI_CHECKBOX;

    if (u.has_initializer_value) {
        for (int i = 0; i < item.components; i++) {
            if (item.is_int || item.is_bool) {
                item.ival[i] = u.initializer_value.as_int[i];
                item.fval[i] = (float)item.ival[i];
            } else {
                item.fval[i] = u.initializer_value.as_float[i];
                item.ival[i] = (int)item.fval[i];
            }
        }
    }
    if (item.offset + item.size <= ubo.size()) {
        size_t copy_bytes = std::min((size_t)item.size, (size_t)item.components * 4);
        if (item.is_int || item.is_bool) std::memcpy(ubo.data() + item.offset, item.ival, copy_bytes);
        else std::memcpy(ubo.data() + item.offset, item.fval, copy_bytes);
    }
}

static void apply_ini_override(UniformItem &item, const std::string &val, std::vector<uint8_t> &ubo) {
    std::stringstream ss(val);
    std::string tok;
    int idx = 0;
    while (std::getline(ss, tok, ',') && idx < item.components) {
        tok = trim(tok);
        if (item.is_bool) {
            int b = (tok == "true" || tok == "1") ? 1 : 0;
            item.ival[idx] = b;
            item.fval[idx] = (float)b;
        } else if (item.is_int) {
            item.ival[idx] = std::atoi(tok.c_str());
            item.fval[idx] = (float)item.ival[idx];
        } else {
            item.fval[idx] = (float)std::atof(tok.c_str());
            item.ival[idx] = (int)item.fval[idx];
        }
        idx++;
    }
    if (item.offset + item.size <= ubo.size()) {
        size_t copy_bytes = std::min((size_t)item.size, (size_t)item.components * 4);
        if (item.is_int || item.is_bool) std::memcpy(ubo.data() + item.offset, item.ival, copy_bytes);
        else std::memcpy(ubo.data() + item.offset, item.fval, copy_bytes);
    }
}

// ------------------------------------------------------------------ Compilation + Disk Cache
static bool write_spirv_cache(const fs::path &path, const CompiledEffect &fx) {
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    auto w32 = [&](uint32_t v) { out.write((const char *)&v, 4); };
    auto wstr = [&](const std::string &s) {
        w32((uint32_t)s.size());
        if (!s.empty()) out.write(s.data(), (std::streamsize)s.size());
    };
    w32(kCacheMagic);
    w32(kCacheVersion);
    w32(fx.ubo_size);
    w32((uint32_t)fx.textures.size());
    for (const auto &td : fx.textures) {
        wstr(td.name);
        wstr(td.unique_name);
        wstr(td.semantic);
        wstr(td.source_file);
        w32(td.width);
        w32(td.height);
        w32(td.levels);
        w32((uint32_t)td.format | (td.render_target ? 0x100u : 0u));
    }
    w32((uint32_t)fx.samplers.size());
    for (const auto &s : fx.samplers) {
        wstr(s.name);
        wstr(s.texture_name);
        wstr(s.semantic);
        uint32_t flags = (uint32_t)s.filter | ((uint32_t)s.addr_u << 8) | ((uint32_t)s.addr_v << 16) | (s.srgb ? 0x1000000u : 0u);
        w32(flags);
    }
    w32((uint32_t)fx.techniques.size());
    for (const auto &t : fx.techniques) {
        wstr(t.name);
        w32((uint32_t)t.passes.size());
        for (const auto &p : t.passes) {
            wstr(p.name);
            wstr(p.vs_entry);
            wstr(p.ps_entry);
            w32((uint32_t)p.vs_spirv.size());
            if (!p.vs_spirv.empty()) out.write((const char *)p.vs_spirv.data(), (std::streamsize)(p.vs_spirv.size() * 4));
            w32((uint32_t)p.ps_spirv.size());
            if (!p.ps_spirv.empty()) out.write((const char *)p.ps_spirv.data(), (std::streamsize)(p.ps_spirv.size() * 4));
            w32((uint32_t)p.tex_bindings.size());
            for (const auto &tb : p.tex_bindings) {
                w32((uint32_t)tb.index);
                w32(tb.entry_point_binding);
                w32(tb.srgb ? 1u : 0u);
            }
            for (int i = 0; i < 8; i++) wstr(p.render_target_names[i]);
            w32((p.clear_render_targets ? 1u : 0u) | (p.srgb_write_enable ? 2u : 0u) | (p.generate_mipmaps ? 4u : 0u));
            w32(p.viewport_width);
            w32(p.viewport_height);
            for (int i = 0; i < 8; i++) {
                w32(p.blend_enable[i] ? 1u : 0u);
                w32((uint32_t)p.src_color[i] | ((uint32_t)p.dst_color[i] << 8) | ((uint32_t)p.color_op[i] << 16));
                w32((uint32_t)p.src_alpha[i] | ((uint32_t)p.dst_alpha[i] << 8) | ((uint32_t)p.alpha_op[i] << 16));
                w32(p.write_mask[i]);
            }
        }
    }
    return (bool)out;
}

static bool read_spirv_cache(const fs::path &path, CompiledEffect &fx) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    auto r32 = [&](uint32_t &v) { return (bool)in.read((char *)&v, 4); };
    auto rstr = [&](std::string &s) {
        uint32_t len = 0;
        if (!r32(len) || len > (1u << 20)) return false;
        s.resize(len);
        return len == 0 || (bool)in.read(&s[0], len);
    };
    uint32_t magic = 0, ver = 0;
    if (!r32(magic) || magic != kCacheMagic || !r32(ver) || ver != kCacheVersion) return false;
    if (!r32(fx.ubo_size)) return false;

    uint32_t ntex = 0;
    if (!r32(ntex) || ntex > 256) return false;
    fx.textures.resize(ntex);
    for (uint32_t i = 0; i < ntex; i++) {
        uint32_t lv = 0, tf = 0;
        if (!rstr(fx.textures[i].name) || !rstr(fx.textures[i].unique_name) ||
            !rstr(fx.textures[i].semantic) || !rstr(fx.textures[i].source_file) ||
            !r32(fx.textures[i].width) || !r32(fx.textures[i].height) || !r32(lv) || !r32(tf))
            return false;
        fx.textures[i].levels = (uint16_t)lv;
        fx.textures[i].format = (reshadefx::texture_format)(tf & 0xFF);
        fx.textures[i].render_target = (tf & 0x100u) != 0;
    }

    uint32_t nsamp = 0;
    if (!r32(nsamp) || nsamp > 256) return false;
    fx.samplers.resize(nsamp);
    for (uint32_t i = 0; i < nsamp; i++) {
        uint32_t flags = 0;
        if (!rstr(fx.samplers[i].name) || !rstr(fx.samplers[i].texture_name) || !rstr(fx.samplers[i].semantic) || !r32(flags))
            return false;
        fx.samplers[i].filter = (reshadefx::filter_mode)(flags & 0xFF);
        fx.samplers[i].addr_u = (reshadefx::texture_address_mode)((flags >> 8) & 0xFF);
        fx.samplers[i].addr_v = (reshadefx::texture_address_mode)((flags >> 16) & 0xFF);
        fx.samplers[i].srgb = (flags & 0x1000000u) != 0;
        if (fx.samplers[i].semantic == "DEPTH") fx.uses_depth = true;
    }

    uint32_t ntech = 0;
    if (!r32(ntech) || ntech > 128) return false;
    fx.techniques.resize(ntech);
    for (uint32_t t = 0; t < ntech; t++) {
        uint32_t npass = 0;
        if (!rstr(fx.techniques[t].name) || !r32(npass) || npass > 128) return false;
        fx.techniques[t].passes.resize(npass);
        for (uint32_t p = 0; p < npass; p++) {
            auto &cp = fx.techniques[t].passes[p];
            uint32_t vlen = 0, plen = 0, ntb = 0, pflags = 0;
            if (!rstr(cp.name) || !rstr(cp.vs_entry) || !rstr(cp.ps_entry) || !r32(vlen) || vlen > (1u << 22)) return false;
            cp.vs_spirv.resize(vlen);
            if (vlen && !in.read((char *)cp.vs_spirv.data(), (std::streamsize)(vlen * 4))) return false;
            if (!r32(plen) || plen > (1u << 22)) return false;
            cp.ps_spirv.resize(plen);
            if (plen && !in.read((char *)cp.ps_spirv.data(), (std::streamsize)(plen * 4))) return false;
            if (!r32(ntb) || ntb > 256) return false;
            cp.tex_bindings.resize(ntb);
            for (uint32_t k = 0; k < ntb; k++) {
                uint32_t idx = 0, epb = 0, srgb = 0;
                if (!r32(idx) || !r32(epb) || !r32(srgb)) return false;
                cp.tex_bindings[k].index = idx;
                cp.tex_bindings[k].entry_point_binding = epb;
                cp.tex_bindings[k].srgb = srgb != 0;
            }
            for (int i = 0; i < 8; i++) if (!rstr(cp.render_target_names[i])) return false;
            if (!r32(pflags) || !r32(cp.viewport_width) || !r32(cp.viewport_height)) return false;
            cp.clear_render_targets = (pflags & 1u) != 0;
            cp.srgb_write_enable = (pflags & 2u) != 0;
            cp.generate_mipmaps = (pflags & 4u) != 0;
            for (int i = 0; i < 8; i++) {
                uint32_t be = 0, cb = 0, ab = 0, wm = 0;
                if (!r32(be) || !r32(cb) || !r32(ab) || !r32(wm)) return false;
                cp.blend_enable[i] = be != 0;
                cp.src_color[i] = (reshadefx::blend_factor)(cb & 0xFF);
                cp.dst_color[i] = (reshadefx::blend_factor)((cb >> 8) & 0xFF);
                cp.color_op[i] = (reshadefx::blend_op)((cb >> 16) & 0xFF);
                cp.src_alpha[i] = (reshadefx::blend_factor)(ab & 0xFF);
                cp.dst_alpha[i] = (reshadefx::blend_factor)((ab >> 8) & 0xFF);
                cp.alpha_op[i] = (reshadefx::blend_op)((ab >> 16) & 0xFF);
                cp.write_mask[i] = (uint8_t)(wm & 0xF);
            }
        }
    }
    return true;
}

static CompiledEffect *get_or_compile_effect(const std::string &fx_file, uint32_t w, uint32_t h) {
    char key_buf[256];
    std::snprintf(key_buf, sizeof key_buf, "%s:%ux%u", fx_file.c_str(), w, h);
    auto it = g_preset.compiled.find(key_buf);
    if (it != g_preset.compiled.end()) {
        return it->second->valid ? it->second.get() : nullptr;
    }

    auto fx = std::make_unique<CompiledEffect>();
    fx->filename = fx_file;
    fx->width = w;
    fx->height = h;

    std::vector<fs::path> inc_dirs;
    collect_dirs_recursive(kDirShaders, inc_dirs);
    fs::path fx_path = resolve_asset_path(kDirShaders, fx_file, inc_dirs);
    std::string source;
    if (fx_path.empty() || !read_file_bytes(fx_path, source)) {
        fx->failed = true;
        g_last_error = "Missing shader file: " + fx_file + " (import the shader .zip pack too)";
        LOG("[reshade] %s\n", g_last_error.c_str());
        g_preset.compiled[key_buf] = std::move(fx);
        return nullptr;
    }

    std::vector<std::pair<std::string, std::string>> macros;
    macros.emplace_back("__RENDERER__", "0x20000");
    macros.emplace_back("__RESHADE__", "50900");
    macros.emplace_back("BUFFER_WIDTH", std::to_string(w));
    macros.emplace_back("BUFFER_HEIGHT", std::to_string(h));
    macros.emplace_back("BUFFER_RCP_WIDTH", "(1.0 / " + std::to_string(w) + ".0)");
    macros.emplace_back("BUFFER_RCP_HEIGHT", "(1.0 / " + std::to_string(h) + ".0)");
    const CustomSettings *cs = custom_settings_get();
    macros.emplace_back("RESHADE_DEPTH_INPUT_IS_REVERSED", cs->gfx_depth_reversed ? "1" : "0");
    macros.emplace_back("RESHADE_DEPTH_INPUT_IS_LOGARITHMIC", "0");
    macros.emplace_back("RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN", cs->gfx_depth_upside_down ? "1" : "0");
    macros.emplace_back("RESHADE_DEPTH_LINEARIZATION_FAR_PLANE", std::to_string((int)cs->gfx_depth_far) + ".0");
    for (const auto &kv : g_preset.preproc_defs) macros.push_back(kv);

    uint64_t fx_hash = fnv1a_64(source.data(), source.size());
    uint64_t mac_hash = 14695981039346656037ull;
    for (const auto &m : macros) {
        mac_hash = fnv1a_64(m.first.data(), m.first.size(), mac_hash);
        mac_hash = fnv1a_64(m.second.data(), m.second.size(), mac_hash);
    }

    char cache_name[128];
    std::snprintf(cache_name, sizeof cache_name, "%016llx_%016llx_%ux%u.spvc",
                  (unsigned long long)fx_hash, (unsigned long long)mac_hash, w, h);
    fs::path cache_path = fs::path(kDirCache) / cache_name;

    reshadefx::preprocessor pp;
    for (const auto &d : inc_dirs) pp.add_include_path(d);
    for (const auto &m : macros) pp.add_macro_definition(m.first, m.second);
    if (!pp.append_file(fx_path)) {
        fx->failed = true;
        g_last_error = fx_file + ": " + pp.errors();
        LOG("[reshade] preprocess error in %s:\n%s\n", fx_file.c_str(), pp.errors().c_str());
        g_preset.compiled[key_buf] = std::move(fx);
        return nullptr;
    }

    // flip_vert_y = true: ReShade PostProcessVS uses DirectX NDC (+1 top, -1 bottom); Vulkan needs -1 top so
    // RS_SCENE and DepthTex stay right-side up regardless of pass count (0, 1, odd, or even).
    std::unique_ptr<reshadefx::codegen> codegen(reshadefx::create_codegen_spirv(true, false, false, false, true));
    reshadefx::parser parser;
    if (!parser.parse(std::move(pp.output()), codegen.get())) {
        fx->failed = true;
        g_last_error = fx_file + ": " + parser.errors();
        LOG("[reshade] compile error in %s:\n%s\n", fx_file.c_str(), parser.errors().c_str());
        g_preset.compiled[key_buf] = std::move(fx);
        return nullptr;
    }

    const reshadefx::effect_module &mod = codegen->module();
    fx->ubo_size = mod.total_uniform_size;
    fx->ubo_data.assign(fx->ubo_size, 0);

    auto ini_sec = find_ini_section(fx_file, "");
    int logged_u = 0;
    for (const auto &u : mod.uniforms) {
        UniformItem item;
        apply_uniform_default(u, item, fx->ubo_data);
        if (ini_sec) {
            std::string val_str;
            bool matched = false;
            auto vit = ini_sec->find(item.name);
            if (vit != ini_sec->end()) { val_str = vit->second; matched = true; }
            else {
                std::string low_u = lower_ascii(item.name);
                for (const auto &kv : *ini_sec) {
                    if (lower_ascii(kv.first) == low_u) { val_str = kv.second; matched = true; break; }
                }
            }
            if (matched) {
                apply_ini_override(item, val_str, fx->ubo_data);
                if (logged_u < 3) {
                    LOG("[reshade] active uniform %s: %s=%s\n", fx_file.c_str(), item.name.c_str(), val_str.c_str());
                    logged_u++;
                }
            }
        }
        fx->uniforms.push_back(std::move(item));
    }

    bool from_cache = read_spirv_cache(cache_path, *fx);
    if (!from_cache) {
        std::unordered_map<std::string, std::string> tex_sem;
        for (const auto &t : mod.textures) {
            tex_sem[t.unique_name] = t.semantic;
            if (t.semantic == "COLOR" || t.semantic == "DEPTH") continue;
            TextureDef td;
            td.name = t.name;
            td.unique_name = t.unique_name;
            td.semantic = t.semantic;
            td.width = t.width;
            td.height = t.height;
            td.levels = t.levels;
            td.format = t.format;
            td.render_target = t.render_target;
            for (const auto &ann : t.annotations) {
                if (ann.name == "source" && !ann.value.string_data.empty()) td.source_file = ann.value.string_data;
            }
            fx->textures.push_back(std::move(td));
        }

        fx->samplers.reserve(mod.samplers.size());
        for (const auto &s : mod.samplers) {
            SamplerRef sr;
            sr.name = s.name;
            sr.texture_name = s.texture_name;
            auto sit = tex_sem.find(s.texture_name);
            if (sit != tex_sem.end()) sr.semantic = sit->second;
            if (sr.semantic == "DEPTH") fx->uses_depth = true;
            sr.filter = s.filter;
            sr.addr_u = s.address_u;
            sr.addr_v = s.address_v;
            sr.srgb = s.srgb;
            fx->samplers.push_back(std::move(sr));
        }

        for (const auto &tech : mod.techniques) {
            CompiledTechnique ct;
            ct.name = tech.name;
            for (const auto &p : tech.passes) {
                if (p.vs_entry_point.empty() || p.ps_entry_point.empty()) continue;
                CompiledPass cp;
                cp.name = p.name;
                cp.vs_entry = p.vs_entry_point;
                cp.ps_entry = p.ps_entry_point;
                cp.tex_bindings = p.texture_bindings;
                cp.generate_mipmaps = p.generate_mipmaps;
                cp.clear_render_targets = p.clear_render_targets;
                cp.srgb_write_enable = p.srgb_write_enable;
                cp.viewport_width = p.viewport_width;
                cp.viewport_height = p.viewport_height;
                for (int i = 0; i < 8; i++) {
                    cp.render_target_names[i] = p.render_target_names[i];
                    cp.blend_enable[i] = p.blend_enable[i];
                    cp.src_color[i] = p.source_color_blend_factor[i];
                    cp.dst_color[i] = p.dest_color_blend_factor[i];
                    cp.color_op[i] = p.color_blend_op[i];
                    cp.src_alpha[i] = p.source_alpha_blend_factor[i];
                    cp.dst_alpha[i] = p.dest_alpha_blend_factor[i];
                    cp.alpha_op[i] = p.alpha_blend_op[i];
                    cp.write_mask[i] = p.render_target_write_mask[i];
                }
                std::string vs_bin, ps_bin, asm_str, err_str;
                if (!codegen->assemble_code_for_entry_point(p.vs_entry_point, vs_bin, asm_str, err_str) ||
                    !codegen->assemble_code_for_entry_point(p.ps_entry_point, ps_bin, asm_str, err_str)) {
                    LOG("[reshade] SPIR-V assembly error in %s (%s): %s\n", fx_file.c_str(), tech.name.c_str(), err_str.c_str());
                    continue;
                }
                cp.vs_spirv.resize(vs_bin.size() / 4);
                std::memcpy(cp.vs_spirv.data(), vs_bin.data(), cp.vs_spirv.size() * 4);
                cp.ps_spirv.resize(ps_bin.size() / 4);
                std::memcpy(cp.ps_spirv.data(), ps_bin.data(), cp.ps_spirv.size() * 4);
                ct.passes.push_back(std::move(cp));
            }
            if (!ct.passes.empty()) fx->techniques.push_back(std::move(ct));
        }
        write_spirv_cache(cache_path, *fx);
    }

    fx->valid = !fx->techniques.empty();
    LOG("[reshade] %s '%s' (%ux%u): %zu technique(s), %zu uniform(s), %zu texture(s)%s\n",
        from_cache ? "cached" : "compiled", fx_file.c_str(), w, h,
        fx->techniques.size(), fx->uniforms.size(), fx->textures.size(),
        fx->valid ? "" : " [no valid techniques]");
    CompiledEffect *ret = fx->valid ? fx.get() : nullptr;
    g_preset.compiled[key_buf] = std::move(fx);
    return ret;
}

// ------------------------------------------------------------------ Preset INI loading & saving
static void scan_presets() {
    g_preset.preset_files.clear();
    std::error_code ec;
    for (fs::directory_iterator it(kDirPresets, fs::directory_options::skip_permission_denied, ec), end;
         it != end && !ec; it.increment(ec)) {
        if (it->is_regular_file(ec) && lower_ascii(it->path().extension().string()) == ".ini") {
            g_preset.preset_files.push_back(it->path().filename().string());
        }
    }
    std::sort(g_preset.preset_files.begin(), g_preset.preset_files.end());

    CustomSettings *cs = custom_settings_get_mut();
    g_preset.active_preset_idx = -1;
    for (int i = 0; i < (int)g_preset.preset_files.size(); i++) {
        if (g_preset.preset_files[i] == cs->gfx_mods_preset) {
            g_preset.active_preset_idx = i;
            break;
        }
    }
    if (g_preset.active_preset_idx < 0 && !g_preset.preset_files.empty()) {
        g_preset.active_preset_idx = 0;
        std::snprintf(cs->gfx_mods_preset, sizeof cs->gfx_mods_preset, "%s",
                      g_preset.preset_files[0].c_str());
    }
}

static void load_active_preset() {
    g_last_error.clear();
    g_preset.techniques.clear();
    g_preset.preproc_defs.clear();
    g_preset.ini_values.clear();
    g_preset.compiled.clear();
    destroy_vk_cache();

    if (g_preset.active_preset_idx < 0 || g_preset.active_preset_idx >= (int)g_preset.preset_files.size()) return;
    fs::path p = fs::path(kDirPresets) / g_preset.preset_files[g_preset.active_preset_idx];
    std::string text;
    if (!read_file_bytes(p, text)) return;

    std::vector<std::string> enabled_list;
    std::vector<std::string> sorting_list;
    std::string section;

    std::istringstream ss(text);
    std::string line;
    while (std::getline(ss, line)) {
        line = trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = trim(line.substr(1, line.size() - 2));
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(line.substr(0, eq));
        std::string val = trim(line.substr(eq + 1));

        if (section.empty()) {
            if (key == "Techniques") {
                std::istringstream ts(val);
                std::string tok;
                while (std::getline(ts, tok, ',')) {
                    tok = trim(tok);
                    if (!tok.empty()) enabled_list.push_back(tok);
                }
            } else if (key == "TechniqueSorting") {
                std::istringstream ts(val);
                std::string tok;
                while (std::getline(ts, tok, ',')) {
                    tok = trim(tok);
                    if (!tok.empty()) sorting_list.push_back(tok);
                }
            } else if (key == "PreprocessorDefinitions") {
                std::istringstream ps(val);
                std::string tok;
                while (std::getline(ps, tok, ',')) {
                    size_t peq = tok.find('=');
                    if (peq != std::string::npos) {
                        g_preset.preproc_defs[trim(tok.substr(0, peq))] = trim(tok.substr(peq + 1));
                    }
                }
            }
        } else if (section == "PreprocessorDefinitions") {
            g_preset.preproc_defs[key] = val;
        } else {
            g_preset.ini_values[section][key] = val;
        }
    }

    if (g_preset.tech_index.empty()) build_technique_index();

    auto parse_tech = [&](const std::string &spec) -> TechEntry {
        TechEntry e;
        size_t at = spec.find('@');
        if (at != std::string::npos) {
            e.tech_name = trim(spec.substr(0, at));
            e.effect_file = trim(spec.substr(at + 1));
            std::replace(e.effect_file.begin(), e.effect_file.end(), '\\', '/');
        } else {
            e.tech_name = spec;
            auto it = g_preset.tech_index.find(lower_ascii(spec));
            e.effect_file = (it != g_preset.tech_index.end()) ? it->second : (spec + ".fx");
        }
        return e;
    };

    if (sorting_list.empty()) sorting_list = enabled_list;
    for (const auto &spec : sorting_list) {
        TechEntry e = parse_tech(spec);
        e.enabled = std::find(enabled_list.begin(), enabled_list.end(), spec) != enabled_list.end();
        g_preset.techniques.push_back(std::move(e));
    }
    for (const auto &spec : enabled_list) {
        TechEntry e = parse_tech(spec);
        bool found = false;
        for (const auto &existing : g_preset.techniques) {
            if (existing.tech_name == e.tech_name && existing.effect_file == e.effect_file) { found = true; break; }
        }
        if (!found) {
            e.enabled = true;
            g_preset.techniques.push_back(std::move(e));
        }
    }
    int n_en = 0;
    for (const auto &t : g_preset.techniques) if (t.enabled) n_en++;
    LOG("[reshade] preset '%s': %zu techniques (%d enabled), %zu INI sections\n",
        p.filename().string().c_str(), g_preset.techniques.size(), n_en, g_preset.ini_values.size());
}

static void save_active_preset_locked() {
    if (g_preset.active_preset_idx < 0 || g_preset.active_preset_idx >= (int)g_preset.preset_files.size()) return;
    fs::path p = fs::path(kDirPresets) / g_preset.preset_files[g_preset.active_preset_idx];
    std::ofstream out(p, std::ios::binary);
    if (!out) return;

    out << "Techniques=";
    bool first = true;
    for (const auto &t : g_preset.techniques) {
        if (!t.enabled) continue;
        if (!first) out << ",";
        out << t.tech_name << "@" << t.effect_file;
        first = false;
    }
    out << "\nTechniqueSorting=";
    first = true;
    for (const auto &t : g_preset.techniques) {
        if (!first) out << ",";
        out << t.tech_name << "@" << t.effect_file;
        first = false;
    }
    out << "\n\n";

    if (!g_preset.preproc_defs.empty()) {
        out << "[PreprocessorDefinitions]\n";
        for (const auto &kv : g_preset.preproc_defs) {
            out << kv.first << "=" << kv.second << "\n";
        }
        out << "\n";
    }

    for (const auto &sec : g_preset.ini_values) {
        out << "[" << sec.first << "]\n";
        for (const auto &kv : sec.second) {
            out << kv.first << "=" << kv.second << "\n";
        }
        out << "\n";
    }
}

static void update_runtime_uniforms(CompiledEffect *fx) {
    uint64_t t = now_ns();
    float timer_ms = (float)((t - g_start_ns) / 1000000.0);
    float dt_ms = g_last_frame_ns ? (float)((t - g_last_frame_ns) / 1000000.0) : 16.667f;
    for (auto &u : fx->uniforms) {
        if (u.source.empty()) continue;
        if (u.source == "timer") u.fval[0] = timer_ms;
        else if (u.source == "frametime") u.fval[0] = dt_ms;
        else if (u.source == "framecount") {
            u.ival[0] = (int)g_frame_seq;
            u.fval[0] = (float)g_frame_seq;
        } else if (u.source == "pingpong") {
            u.fval[0] = g_pingpong[0];
            u.fval[1] = g_pingpong[1];
        } else if (u.source == "random") {
            u.fval[0] = (float)(std::rand() % 32768) / 32767.0f;
        }
        if (u.offset + u.size <= fx->ubo_data.size()) {
            size_t copy_bytes = std::min((size_t)u.size, (size_t)u.components * 4);
            if (u.is_int || u.is_bool) std::memcpy(fx->ubo_data.data() + u.offset, u.ival, copy_bytes);
            else std::memcpy(fx->ubo_data.data() + u.offset, u.fval, copy_bytes);
        }
    }
}

static CompiledEffect *find_first_compiled_for_effect(const std::string &fx_file) {
    for (const auto &kv : g_preset.compiled) {
        if (kv.second && kv.second->valid && kv.second->filename == fx_file) return kv.second.get();
    }
    return nullptr;
}

static TextureDef *find_texture_def(CompiledEffect *fx, const std::string &name) {
    for (auto &td : fx->textures) {
        if (td.unique_name == name || td.name == name) return &td;
    }
    return nullptr;
}

}  // namespace

// ------------------------------------------------------------------ Public C API
extern "C" {

void vk_reshade_init(void) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_initialized) return;
    g_initialized = true;
    g_start_ns = now_ns();

    std::error_code ec;
    fs::create_directories(kDirRoot, ec);
    fs::create_directories(kDirShaders, ec);
    fs::create_directories(kDirTextures, ec);
    fs::create_directories(kDirPresets, ec);
    fs::create_directories(kDirCache, ec);

    write_file_if_missing(fs::path(kDirShaders) / "ReShadeUI.fxh", reshade_builtin::kReShadeUI_fxh);
    {
        fs::path rs_p = fs::path(kDirShaders) / "ReShade.fxh";
        std::string cur_rs;
        if (!read_file_bytes(rs_p, cur_rs) || cur_rs.find("BOTW_RESHADE_V3") == std::string::npos) {
            std::ofstream ofs(rs_p, std::ios::binary | std::ios::trunc);
            if (ofs) {
                ofs << reshade_builtin::kReShade_fxh;
                LOG("[reshade] updated built-in ReShade.fxh (BOTW_RESHADE_V3)\n");
            }
        }
    }
    write_file_if_missing(fs::path(kDirShaders) / "BOTW_Clarity.fx", reshade_builtin::kBOTW_Clarity_fx);
    write_file_if_missing(fs::path(kDirShaders) / "BOTW_DepthDebug.fx", reshade_builtin::kBOTW_DepthDebug_fx);
    {
        fs::path ssr_p = fs::path(kDirShaders) / "qUINT_ssr.fx";
        std::string cur_ssr;
        bool need_ssr = !read_file_bytes(ssr_p, cur_ssr) || cur_ssr.find("BOTW_SSR_V3") == std::string::npos;
        if (need_ssr) {
            std::ofstream ofs(ssr_p, std::ios::binary | std::ios::trunc);
            if (ofs) {
                ofs << reshade_builtin::kQUINT_ssr_fx;
                LOG("[reshade] updated built-in qUINT_ssr.fx (BOTW_SSR_V3)\n");
            }
        }
    }
    for (const auto &bp : reshade_builtin::kBuiltinPresets) {
        write_file_if_missing(fs::path(kDirPresets) / bp.filename, bp.contents);
    }

    scan_presets();
    load_active_preset();
    LOG("[reshade] initialized (%zu presets, active: %s)\n",
        g_preset.preset_files.size(),
        g_preset.active_preset_idx >= 0 ? g_preset.preset_files[g_preset.active_preset_idx].c_str() : "none");
}

void vk_reshade_shutdown(void) {
    std::lock_guard<std::mutex> lk(g_mtx);
    for (int i = 0; i < kMaxDrsSlots; i++) destroy_drs_slot(g_vk_rs.drs[i]);
    destroy_vk_cache();
    for (auto &kv : g_vk_rs.samplers) {
        if (kv.second) vkDestroySampler(g_vk.dev, kv.second, nullptr);
    }
    g_vk_rs.samplers.clear();
    if (g_vk_rs.pipe_layout) { vkDestroyPipelineLayout(g_vk.dev, g_vk_rs.pipe_layout, nullptr); g_vk_rs.pipe_layout = VK_NULL_HANDLE; }
    if (g_vk_rs.ubo_set_layout) { vkDestroyDescriptorSetLayout(g_vk.dev, g_vk_rs.ubo_set_layout, nullptr); g_vk_rs.ubo_set_layout = VK_NULL_HANDLE; }
    if (g_vk_rs.tex_set_layout) { vkDestroyDescriptorSetLayout(g_vk.dev, g_vk_rs.tex_set_layout, nullptr); g_vk_rs.tex_set_layout = VK_NULL_HANDLE; }
    g_preset.compiled.clear();
    g_initialized = false;
}

static void apply_ssr_stack_uniforms(CompiledEffect *fx, float intensity) {
    if (!fx) return;
    for (auto &u : fx->uniforms) {
        if (u.name == "SSR_INTENSITY") {
            u.fval[0] = intensity < 0.0f ? 0.0f : (intensity > 2.0f ? 2.0f : intensity);
            if (u.offset + u.size <= fx->ubo_data.size()) {
                std::memcpy(fx->ubo_data.data() + u.offset, u.fval, sizeof(float));
            }
        }
    }
}

static void apply_clarity_stack_uniforms(CompiledEffect *fx, int profile) {
    struct ClarityProfileVals {
        float contrast, gamma, exposure, vibrance, saturation, dehaze, warmth, shoulder;
        float shadow[3], highlight[3];
    };
    static const ClarityProfileVals kProfiles[5] = {
        {1.10f, 1.02f, 0.02f, 0.18f, 1.05f, 0.16f, 0.02f, 0.16f, {0.492f, 0.500f, 0.512f}, {0.512f, 0.506f, 0.488f}},
        {1.06f, 0.98f, 0.00f, 0.10f, 0.95f, 0.12f, 0.05f, 0.30f, {0.495f, 0.498f, 0.508f}, {0.520f, 0.508f, 0.482f}},
        {1.16f, 1.00f, 0.01f, 0.22f, 1.08f, 0.20f, 0.00f, 0.14f, {0.496f, 0.500f, 0.506f}, {0.506f, 0.504f, 0.496f}},
        {1.04f, 1.00f, 0.00f, 0.08f, 1.02f, 0.12f, 0.00f, 0.08f, {0.500f, 0.500f, 0.500f}, {0.500f, 0.500f, 0.500f}},
        {1.07f, 1.04f, 0.04f, 0.26f, 1.08f, 0.10f, 0.03f, 0.12f, {0.500f, 0.504f, 0.510f}, {0.515f, 0.510f, 0.492f}},
    };
    if (!fx || profile < 1 || profile > 5) return;
    const ClarityProfileVals &p = kProfiles[profile - 1];
    for (auto &u : fx->uniforms) {
        if (u.name == "ClarityContrast") u.fval[0] = p.contrast;
        else if (u.name == "ClarityGamma") u.fval[0] = p.gamma;
        else if (u.name == "ClarityExposure") u.fval[0] = p.exposure;
        else if (u.name == "ClarityVibrance") u.fval[0] = p.vibrance;
        else if (u.name == "ClaritySaturation") u.fval[0] = p.saturation;
        else if (u.name == "ClarityDehaze") u.fval[0] = p.dehaze;
        else if (u.name == "ClarityWarmth") u.fval[0] = p.warmth;
        else if (u.name == "ClarityFilmicShoulder") u.fval[0] = p.shoulder;
        else if (u.name == "ClarityShadowTint") { u.fval[0] = p.shadow[0]; u.fval[1] = p.shadow[1]; u.fval[2] = p.shadow[2]; }
        else if (u.name == "ClarityHighlightTint") { u.fval[0] = p.highlight[0]; u.fval[1] = p.highlight[1]; u.fval[2] = p.highlight[2]; }
        else continue;
        if (u.offset + u.size <= fx->ubo_data.size()) {
            size_t copy_bytes = std::min((size_t)u.size, (size_t)u.components * 4);
            std::memcpy(fx->ubo_data.data() + u.offset, u.fval, copy_bytes);
        }
    }
}

bool vk_reshade_active(void) {
    const CustomSettings *cs = custom_settings_get();
    if (!cs->gfx_mods_enabled || cs->gfx_mods_bypass) return false;
    if (cs->gfx_depth_debug || cs->gfx_clarity_stack > 0 || cs->gfx_ssr_stack) return true;
    std::lock_guard<std::mutex> lk(g_mtx);
    if (!g_initialized) return false;
    for (const auto &t : g_preset.techniques) {
        if (t.enabled) return true;
    }
    return false;
}

bool vk_reshade_needs_depth(void) {
    const CustomSettings *cs = custom_settings_get();
    if (!cs->gfx_mods_enabled || cs->gfx_mods_bypass) return false;
    if (cs->gfx_depth_debug || cs->gfx_ssr_stack) return true;
    std::lock_guard<std::mutex> lk(g_mtx);
    for (const auto &t : g_preset.techniques) {
        if (!t.enabled) continue;
        CompiledEffect *fx = find_first_compiled_for_effect(t.effect_file);
        if (fx && fx->uses_depth) return true;
    }
    return false;
}

VkImageView vk_reshade_run(VkCommandBuffer cb, TexBackend *color_in, TexBackend *depth_in,
                           uint32_t w, uint32_t h, TexBackend **out_tex) {
    if (out_tex) *out_tex = nullptr;
    const CustomSettings *cs = custom_settings_get();
    if (!cs->gfx_mods_enabled || cs->gfx_mods_bypass || !color_in || !color_in->image || !w || !h)
        return VK_NULL_HANDLE;

    std::lock_guard<std::mutex> lk(g_mtx);
    if (!g_initialized) return VK_NULL_HANDLE;

    g_frame_seq++;
    uint64_t t_now = now_ns();
    float dt_s = g_last_frame_ns ? (float)((t_now - g_last_frame_ns) / 1e9) : (1.0f / 60.0f);
    g_pingpong[0] += g_pingpong[1] * dt_s;
    if (g_pingpong[0] >= 1.0f) { g_pingpong[0] = 1.0f; g_pingpong[1] = -1.0f; }
    else if (g_pingpong[0] <= 0.0f) { g_pingpong[0] = 0.0f; g_pingpong[1] = 1.0f; }

    DrsSlot *slot = acquire_drs_slot(cb, w, h, color_in->format);
    if (!slot) return VK_NULL_HANDLE;

    static const VkComponentMapping id_sw = {};
    VkImageView color_in_view = vk_image_view(color_in, VK_IMAGE_VIEW_TYPE_2D, color_in->format,
                                              0, 1, 0, 1, id_sw, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView depth_in_view = (depth_in && depth_in->image)
        ? vk_image_view(depth_in, VK_IMAGE_VIEW_TYPE_2D, depth_in->format, 0, 1, 0, 1, id_sw, VK_IMAGE_ASPECT_DEPTH_BIT)
        : color_in_view;
    {
        static bool logged_depth = false;
        if (!logged_depth) {
            logged_depth = true;
            LOG("[reshade] DepthTex: valid=%d %ux%u vkFmt=%d reversed=%d upside_down=%d far=%.1f color=%ux%u ssr=%d clarity=%d\n",
                (depth_in && depth_in->image) ? 1 : 0,
                depth_in ? depth_in->width : 0u, depth_in ? depth_in->height : 0u,
                depth_in ? (int)depth_in->format : 0,
                cs->gfx_depth_reversed ? 1 : 0, cs->gfx_depth_upside_down ? 1 : 0,
                cs->gfx_depth_far, w, h, cs->gfx_ssr_stack ? 1 : 0, cs->gfx_clarity_stack);
        }
    }

    VkImageView ping_views[2] = {
        vk_image_view(&slot->ping[0], VK_IMAGE_VIEW_TYPE_2D, slot->fmt, 0, 1, 0, 1, id_sw, VK_IMAGE_ASPECT_COLOR_BIT),
        vk_image_view(&slot->ping[1], VK_IMAGE_VIEW_TYPE_2D, slot->fmt, 0, 1, 0, 1, id_sw, VK_IMAGE_ASPECT_COLOR_BIT),
    };

    std::vector<fs::path> tex_dirs;
    collect_dirs_recursive(kDirTextures, tex_dirs);

    VkImageView cur_src_view = color_in_view;
    TexBackend *cur_dst_tex = nullptr;
    int ping_idx = 0;
    bool ran_any = false;
    int active_passes = 0;

    std::vector<TechEntry> run_list;
    if (cs->gfx_depth_debug) {
        run_list.push_back({"BOTW_DepthDebug", "BOTW_DepthDebug.fx", true});
    } else {
        run_list = g_preset.techniques;
        if (cs->gfx_ssr_stack) {
            bool has_ssr = false;
            for (const auto &t : run_list) {
                if (t.enabled && t.effect_file == "qUINT_ssr.fx") { has_ssr = true; break; }
            }
            if (!has_ssr) {
                CompiledEffect *ssr_fx = get_or_compile_effect("qUINT_ssr.fx", w, h);
                std::string tname = (ssr_fx && ssr_fx->valid && !ssr_fx->techniques.empty())
                                        ? ssr_fx->techniques[0].name
                                        : "SSR";
                run_list.push_back({tname, "qUINT_ssr.fx", true});
            }
        }
        if (cs->gfx_clarity_stack > 0 && cs->gfx_clarity_stack <= 5) {
            bool has_clarity = false;
            for (const auto &t : run_list) {
                if (t.enabled && t.effect_file == "BOTW_Clarity.fx") { has_clarity = true; break; }
            }
            if (!has_clarity) run_list.push_back({"BOTW_Clarity", "BOTW_Clarity.fx", true});
        }
    }

    static int s_log_p = -1, s_log_stack = -1, s_log_ssr = -1, s_log_preset = -2, s_log_dbg = -1;
    bool log_techs = (cs->gfx_clarity_stack != s_log_stack ||
                      (int)cs->gfx_ssr_stack != s_log_ssr ||
                      g_preset.active_preset_idx != s_log_preset ||
                      (int)cs->gfx_depth_debug != s_log_dbg);

    for (const auto &entry : run_list) {
        if (!entry.enabled) continue;
        CompiledEffect *fx = get_or_compile_effect(entry.effect_file, w, h);
        if (!fx || !fx->valid) {
            if (log_techs) LOG("[reshade] warning: skip invalid effect %s\n", entry.effect_file.c_str());
            continue;
        }

        for (auto &td : fx->textures) ensure_texture_allocated(cb, td, w, h, tex_dirs);

        size_t tech_idx = (size_t)-1;
        for (size_t i = 0; i < fx->techniques.size(); i++) {
            if (fx->techniques[i].name == entry.tech_name) { tech_idx = i; break; }
        }
        if (tech_idx == (size_t)-1) {
            if (log_techs) LOG("[reshade] warning: technique '%s' not found in %s\n", entry.tech_name.c_str(), entry.effect_file.c_str());
            continue;
        }

        if (entry.effect_file == "BOTW_Clarity.fx" && cs->gfx_clarity_stack > 0) {
            apply_clarity_stack_uniforms(fx, cs->gfx_clarity_stack);
        }
        if (entry.effect_file == "qUINT_ssr.fx" && cs->gfx_ssr_stack) {
            apply_ssr_stack_uniforms(fx, cs->gfx_ssr_intensity);
        }
        update_runtime_uniforms(fx);
        VkSpan ubo_span = fx->ubo_size ? vk_transient_copy(fx->ubo_data.data(), fx->ubo_size, 256) : VkSpan{};

        int tech_rt_passes = 0, tech_bb_passes = 0;
        const CompiledTechnique &tech = fx->techniques[tech_idx];
        for (size_t pass_idx = 0; pass_idx < tech.passes.size(); pass_idx++) {
            const CompiledPass &pass = tech.passes[pass_idx];

            uint32_t n_rt = 0;
            TexBackend *rt_tex[8] = {};
            VkImageView rt_views[8] = {};
            VkFormat rt_fmts[8] = {};
            bool writes_backbuffer = pass.render_target_names[0].empty();

            if (writes_backbuffer) {
                n_rt = 1;
                rt_tex[0] = &slot->ping[ping_idx];
                rt_views[0] = ping_views[ping_idx];
                rt_fmts[0] = slot->fmt;
            } else {
                for (int r = 0; r < 8; r++) {
                    if (pass.render_target_names[r].empty()) break;
                    TextureDef *td = find_texture_def(fx, pass.render_target_names[r]);
                    if (!td || !td->gpu_tex.image) break;
                    rt_tex[n_rt] = &td->gpu_tex;
                    rt_fmts[n_rt] = td->gpu_tex.format;
                    rt_views[n_rt] = vk_image_view(&td->gpu_tex, VK_IMAGE_VIEW_TYPE_2D, td->gpu_tex.format,
                                                   0, 1, 0, 1, id_sw, VK_IMAGE_ASPECT_COLOR_BIT);
                    n_rt++;
                }
            }
            if (!n_rt) {
                if (log_techs) LOG("[reshade] warning: %s pass %zu skipped (n_rt=0)\n", entry.tech_name.c_str(), pass_idx);
                continue;
            }

            VkPipeline pipe = get_or_create_pipeline(fx, tech_idx, pass_idx, n_rt, rt_fmts);
            if (!pipe) {
                if (log_techs) LOG("[reshade] warning: %s pass %zu skipped (null pipeline)\n", entry.tech_name.c_str(), pass_idx);
                continue;
            }

            uint32_t pw = pass.viewport_width ? pass.viewport_width : rt_tex[0]->width;
            uint32_t ph = pass.viewport_height ? pass.viewport_height : rt_tex[0]->height;

            vk_full_barrier(cb);

            bool need_blend_load = false;
            for (uint32_t r = 0; r < n_rt; r++) need_blend_load |= (pass.blend_enable[r] && !pass.clear_render_targets);
            if (writes_backbuffer && need_blend_load) {
                TexBackend *src_tex = cur_dst_tex ? cur_dst_tex : color_in;
                if (src_tex && src_tex->image && rt_tex[0] && rt_tex[0]->image &&
                    src_tex->width == rt_tex[0]->width && src_tex->height == rt_tex[0]->height) {
                    VkImageCopy ic = {};
                    ic.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    ic.extent = {pw, ph, 1};
                    vkCmdCopyImage(cb, src_tex->image, VK_IMAGE_LAYOUT_GENERAL, rt_tex[0]->image,
                                   VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
                    vk_full_barrier(cb);
                }
            }

            VkRenderingAttachmentInfo ca[8] = {};
            for (uint32_t r = 0; r < n_rt; r++) {
                ca[r].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                ca[r].imageView = rt_views[r];
                ca[r].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                ca[r].loadOp = pass.clear_render_targets ? VK_ATTACHMENT_LOAD_OP_CLEAR
                             : pass.blend_enable[r] ? VK_ATTACHMENT_LOAD_OP_LOAD
                             : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                ca[r].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            }

            VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {pw, ph}};
            ri.layerCount = 1;
            ri.colorAttachmentCount = n_rt;
            ri.pColorAttachments = ca;

            if (!vk_begin_rendering(cb, &ri, rt_fmts, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT)) {
                if (log_techs) LOG("[reshade] warning: %s pass %zu skipped (vk_begin_rendering failed)\n", entry.tech_name.c_str(), pass_idx);
                continue;
            }

            VkDescriptorSet sets[2] = {
                vk_alloc_set(g_vk_rs.ubo_set_layout),
                vk_alloc_set(g_vk_rs.tex_set_layout),
            };

            VkDescriptorBufferInfo bi = {ubo_span.buf, ubo_span.off, fx->ubo_size ? fx->ubo_size : 16};
            if (!ubo_span.buf) {
                static const uint32_t zero_ubo[4] = {};
                VkSpan z = vk_transient_copy(zero_ubo, sizeof zero_ubo, 256);
                bi = {z.buf, z.off, sizeof zero_ubo};
            }
            VkWriteDescriptorSet uw = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            uw.dstSet = sets[0];
            uw.dstBinding = 0;
            uw.descriptorCount = 1;
            uw.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            uw.pBufferInfo = &bi;
            vkUpdateDescriptorSets(g_vk.dev, 1, &uw, 0, nullptr);

            VkDescriptorImageInfo ii[kMaxSamplerBindings];
            VkWriteDescriptorSet tw[kMaxSamplerBindings];
            for (uint32_t b = 0; b < kMaxSamplerBindings; b++) {
                ii[b] = {vk_default_sampler(true), cur_src_view, VK_IMAGE_LAYOUT_GENERAL};
                tw[b] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                tw[b].dstSet = sets[1];
                tw[b].dstBinding = b;
                tw[b].descriptorCount = 1;
                tw[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                tw[b].pImageInfo = &ii[b];
            }
            for (const auto &tb : pass.tex_bindings) {
                if (tb.entry_point_binding >= kMaxSamplerBindings || tb.index >= fx->samplers.size()) continue;
                const SamplerRef &sr = fx->samplers[tb.index];
                VkImageView v = cur_src_view;
                if (sr.semantic == "DEPTH") {
                    v = depth_in_view;
                } else if (sr.semantic != "COLOR" && !sr.texture_name.empty()) {
                    TextureDef *td = find_texture_def(fx, sr.texture_name);
                    if (td && td->gpu_tex.image) {
                        v = vk_image_view(&td->gpu_tex, VK_IMAGE_VIEW_TYPE_2D, td->gpu_tex.format,
                                          0, td->gpu_tex.levels, 0, 1, id_sw, VK_IMAGE_ASPECT_COLOR_BIT);
                    }
                }
                ii[tb.entry_point_binding] = {get_custom_sampler(sr), v, VK_IMAGE_LAYOUT_GENERAL};
            }
            vkUpdateDescriptorSets(g_vk.dev, kMaxSamplerBindings, tw, 0, nullptr);

            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_vk_rs.pipe_layout, 0, 2, sets, 0, nullptr);

            VkViewport vp = {0.0f, 0.0f, (float)pw, (float)ph, 0.0f, 1.0f};
            VkRect2D sc = {{0, 0}, {pw, ph}};
            vkCmdSetViewport(cb, 0, 1, &vp);
            vkCmdSetScissor(cb, 0, 1, &sc);
            vkCmdDraw(cb, 3, 1, 0, 0);
            vk_end_rendering(cb);

            if (writes_backbuffer) {
                cur_src_view = rt_views[0];
                cur_dst_tex = rt_tex[0];
                ping_idx ^= 1;
                ran_any = true;
                active_passes++;
                tech_bb_passes++;
            } else {
                tech_rt_passes++;
                if (pass.generate_mipmaps) {
                    for (uint32_t r = 0; r < n_rt; r++) {
                        if (rt_tex[r]->levels > 1) generate_mipmaps(cb, rt_tex[r]);
                    }
                }
            }
        }
        if (log_techs) {
            LOG("[reshade] %s@%s: %d RT + %d BB pass(es)\n",
                entry.tech_name.c_str(), entry.effect_file.c_str(), tech_rt_passes, tech_bb_passes);
        }
    }

    g_last_frame_ns = t_now;
    if (log_techs) {
        s_log_stack = cs->gfx_clarity_stack; s_log_ssr = (int)cs->gfx_ssr_stack;
        s_log_preset = g_preset.active_preset_idx; s_log_dbg = (int)cs->gfx_depth_debug;
    }
    if (!ran_any || !cur_dst_tex) return VK_NULL_HANDLE;
    if (log_techs || active_passes != s_log_p) {
        LOG("[reshade] active output: %dx%u, %d BB pass(es), clarity_stack=%d, ssr=%d, view=%p\n",
            (int)w, h, active_passes, cs->gfx_clarity_stack, cs->gfx_ssr_stack ? 1 : 0, (void *)cur_src_view);
        s_log_p = active_passes;
    }
    vk_full_barrier(cb);
    if (out_tex) *out_tex = cur_dst_tex;
    return cur_src_view;
}

int vk_reshade_preset_count(void) {
    std::lock_guard<std::mutex> lk(g_mtx);
    return (int)g_preset.preset_files.size();
}

const char *vk_reshade_preset_name(int idx) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (idx < 0 || idx >= (int)g_preset.preset_files.size()) return "";
    return g_preset.preset_files[idx].c_str();
}

int vk_reshade_active_preset(void) {
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_preset.active_preset_idx;
}

void vk_reshade_select_preset(int idx) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (idx < 0 || idx >= (int)g_preset.preset_files.size() || idx == g_preset.active_preset_idx) return;
    g_preset.active_preset_idx = idx;
    CustomSettings *cs = custom_settings_get_mut();
    std::snprintf(cs->gfx_mods_preset, sizeof cs->gfx_mods_preset, "%s",
                  g_preset.preset_files[idx].c_str());
    load_active_preset();
    custom_settings_save();
}

void vk_reshade_select_preset_by_name(const char *filename) {
    if (!filename || !*filename) return;
    std::lock_guard<std::mutex> lk(g_mtx);
    for (int i = 0; i < (int)g_preset.preset_files.size(); i++) {
        if (g_preset.preset_files[i] == filename) {
            g_preset.active_preset_idx = i;
            CustomSettings *cs = custom_settings_get_mut();
            std::snprintf(cs->gfx_mods_preset, sizeof cs->gfx_mods_preset, "%s", filename);
            load_active_preset();
            custom_settings_save();
            return;
        }
    }
}

void vk_reshade_save_preset(void) {
    std::lock_guard<std::mutex> lk(g_mtx);
    save_active_preset_locked();
}

void vk_reshade_reload(void) {
    extern void config_hot_sync_hub(void);
    config_hot_sync_hub();
    std::lock_guard<std::mutex> lk(g_mtx);
    build_technique_index();
    scan_presets();
    load_active_preset();
}

int vk_reshade_technique_count(void) {
    std::lock_guard<std::mutex> lk(g_mtx);
    return (int)g_preset.techniques.size();
}

const char *vk_reshade_technique_name(int idx) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (idx < 0 || idx >= (int)g_preset.techniques.size()) return "";
    return g_preset.techniques[idx].tech_name.c_str();
}

const char *vk_reshade_technique_effect(int idx) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (idx < 0 || idx >= (int)g_preset.techniques.size()) return "";
    return g_preset.techniques[idx].effect_file.c_str();
}

bool vk_reshade_technique_enabled(int idx) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (idx < 0 || idx >= (int)g_preset.techniques.size()) return false;
    return g_preset.techniques[idx].enabled;
}

void vk_reshade_technique_set_enabled(int idx, bool enabled) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (idx < 0 || idx >= (int)g_preset.techniques.size()) return;
    g_preset.techniques[idx].enabled = enabled;
}

void vk_reshade_technique_move(int idx, int delta) {
    std::lock_guard<std::mutex> lk(g_mtx);
    int dst = idx + delta;
    if (idx < 0 || idx >= (int)g_preset.techniques.size() || dst < 0 || dst >= (int)g_preset.techniques.size()) return;
    std::swap(g_preset.techniques[idx], g_preset.techniques[dst]);
}

int vk_reshade_uniform_count(void) {
    std::lock_guard<std::mutex> lk(g_mtx);
    int total = 0;
    std::vector<std::string> seen_fx;
    for (const auto &t : g_preset.techniques) {
        if (!t.enabled) continue;
        if (std::find(seen_fx.begin(), seen_fx.end(), t.effect_file) != seen_fx.end()) continue;
        seen_fx.push_back(t.effect_file);
        CompiledEffect *fx = find_first_compiled_for_effect(t.effect_file);
        if (!fx) continue;
        for (const auto &u : fx->uniforms) {
            if (u.source.empty()) total++;
        }
    }
    return total;
}

bool vk_reshade_get_uniform(int idx, ReShadeUniformInfo *out) {
    if (!out) return false;
    std::lock_guard<std::mutex> lk(g_mtx);
    int cur = 0;
    std::vector<std::string> seen_fx;
    for (const auto &t : g_preset.techniques) {
        if (!t.enabled) continue;
        if (std::find(seen_fx.begin(), seen_fx.end(), t.effect_file) != seen_fx.end()) continue;
        seen_fx.push_back(t.effect_file);
        CompiledEffect *fx = find_first_compiled_for_effect(t.effect_file);
        if (!fx) continue;
        for (const auto &u : fx->uniforms) {
            if (!u.source.empty()) continue;
            if (cur == idx) {
                std::memset(out, 0, sizeof *out);
                std::snprintf(out->effect, sizeof out->effect, "%s", fx->filename.c_str());
                std::snprintf(out->name, sizeof out->name, "%s", u.name.c_str());
                std::snprintf(out->label, sizeof out->label, "%s", u.label.c_str());
                std::snprintf(out->tooltip, sizeof out->tooltip, "%s", u.tooltip.c_str());
                std::snprintf(out->items, sizeof out->items, "%s", u.items.c_str());
                out->ui_type = u.ui_type;
                out->components = u.components;
                out->is_int = u.is_int;
                out->is_bool = u.is_bool;
                out->fmin = u.fmin;
                out->fmax = u.fmax;
                out->fstep = u.fstep > 0.0f ? u.fstep : 0.01f;
                for (int c = 0; c < 4; c++) { out->fval[c] = u.fval[c]; out->ival[c] = u.ival[c]; }
                return true;
            }
            cur++;
        }
    }
    return false;
}

static void sync_uniform_to_all_resolutions(const std::string &fx_file, const std::string &u_name,
                                            const float *fv, const int *iv, int count, bool is_int_or_bool) {
    std::ostringstream oss;
    for (int c = 0; c < count; c++) {
        if (c) oss << ",";
        if (is_int_or_bool) oss << iv[c];
        else oss << fv[c];
    }
    g_preset.ini_values[fx_file][u_name] = oss.str();

    for (auto &kv : g_preset.compiled) {
        if (!kv.second || kv.second->filename != fx_file) continue;
        CompiledEffect *fx = kv.second.get();
        for (auto &u : fx->uniforms) {
            if (u.name != u_name) continue;
            for (int c = 0; c < std::min(count, u.components); c++) {
                if (is_int_or_bool) {
                    u.ival[c] = iv[c];
                    u.fval[c] = (float)iv[c];
                } else {
                    u.fval[c] = fv[c];
                    u.ival[c] = (int)fv[c];
                }
            }
            if (u.offset + u.size <= fx->ubo_data.size()) {
                size_t copy_bytes = std::min((size_t)u.size, (size_t)u.components * 4);
                if (u.is_int || u.is_bool) std::memcpy(fx->ubo_data.data() + u.offset, u.ival, copy_bytes);
                else std::memcpy(fx->ubo_data.data() + u.offset, u.fval, copy_bytes);
            }
        }
    }
}

void vk_reshade_set_uniform_float(int idx, const float *v, int count) {
    ReShadeUniformInfo info;
    if (!vk_reshade_get_uniform(idx, &info)) return;
    std::lock_guard<std::mutex> lk(g_mtx);
    int iv[4] = {(int)v[0], (int)v[1], (int)v[2], (int)v[3]};
    sync_uniform_to_all_resolutions(info.effect, info.name, v, iv, count, false);
}

void vk_reshade_set_uniform_int(int idx, const int *v, int count) {
    ReShadeUniformInfo info;
    if (!vk_reshade_get_uniform(idx, &info)) return;
    std::lock_guard<std::mutex> lk(g_mtx);
    float fv[4] = {(float)v[0], (float)v[1], (float)v[2], (float)v[3]};
    sync_uniform_to_all_resolutions(info.effect, info.name, fv, v, count, true);
}

const char *vk_reshade_last_error(void) {
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_last_error.c_str();
}

}  // extern "C"

RT_ON_RESET(reshade_transient_reset) {
    std::lock_guard<std::mutex> lk(g_mtx);
    g_frame_seq = 0;
    g_last_frame_ns = 0;
    g_pingpong[0] = 0.0f;
    g_pingpong[1] = 1.0f;
}
