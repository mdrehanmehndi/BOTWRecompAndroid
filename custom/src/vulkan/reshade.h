#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef RESHADE_UI_ONLY
#include "vulkan/vk.h"
#endif

#ifndef RESHADE_UI_ONLY
// Lifecycle & frame execution (called from exec.c / device.c)
void vk_reshade_init(void);
void vk_reshade_shutdown(void);
bool vk_reshade_active(void);
bool vk_reshade_needs_depth(void);

// Runs the active ReShade / BOTW Clarity passes on `color_in` (and optional `depth_in`) at `w x h`.
// Returns the output VkImageView (in VK_IMAGE_LAYOUT_GENERAL, format `color_in->format`) and sets `*out_tex`.
// On failure or if no passes are active, returns VK_NULL_HANDLE.
VkImageView vk_reshade_run(VkCommandBuffer cb, TexBackend *color_in, TexBackend *depth_in,
                           uint32_t w, uint32_t h, TexBackend **out_tex);
#endif

// Preset management (called from ui/menu.mm & platform/android.c)
int vk_reshade_preset_count(void);
const char *vk_reshade_preset_name(int idx);
int vk_reshade_active_preset(void);
void vk_reshade_select_preset(int idx);
void vk_reshade_select_preset_by_name(const char *filename);
void vk_reshade_save_preset(void);
void vk_reshade_reload(void);

// Technique toggles & ordering
int vk_reshade_technique_count(void);
const char *vk_reshade_technique_name(int idx);
const char *vk_reshade_technique_effect(int idx);
bool vk_reshade_technique_enabled(int idx);
void vk_reshade_technique_set_enabled(int idx, bool enabled);
void vk_reshade_technique_move(int idx, int delta);

// Uniform reflection & live editing
enum {
    RS_UI_SLIDER = 0,
    RS_UI_DRAG = 1,
    RS_UI_CHECKBOX = 2,
    RS_UI_COMBO = 3,
    RS_UI_COLOR = 4,
};

typedef struct {
    char effect[96];
    char name[96];
    char label[96];
    char tooltip[256];
    char items[512];   // '\0'-separated or '|' separated items for RS_UI_COMBO
    int ui_type;
    int components;    // 1..4
    bool is_int;
    bool is_bool;
    float fmin, fmax, fstep;
    float fval[4];
    int ival[4];
} ReShadeUniformInfo;

int vk_reshade_uniform_count(void);
bool vk_reshade_get_uniform(int idx, ReShadeUniformInfo *out);
void vk_reshade_set_uniform_float(int idx, const float *v, int count);
void vk_reshade_set_uniform_int(int idx, const int *v, int count);

// Status / diagnostics
const char *vk_reshade_last_error(void);

#ifdef __cplusplus
}
#endif
