#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SHELL_BRIDGE_MAGIC 0x42534231u
#define SHELL_BRIDGE_ABI_MAJOR 1u
#define SHELL_BRIDGE_ABI_MINOR 0u
#define BOTW_V190_BUILD_ID_HEX "cd57b23fa4bbad65803d9788c01821ee"

typedef struct {
    float x;
    float y;
    float dx;
    float dy;
    uint64_t finger_id;
    uint32_t event_type;
    bool down;
    bool move;
    bool up;
    bool canceled;
} ShellTouchInput;

typedef struct {
    float x0;
    float y0;
    float x1;
    float y1;
    float w;
    float h;
    uint64_t fs_hash;
    uint8_t kind;
} ShellEuiPaneEvent;

typedef struct {
    uint32_t magic;
    uint16_t abi_major;
    uint16_t abi_minor;
    uint32_t struct_size;
    char build_id_hex[40];
} ShellHotfixAbiStamp;

typedef struct {
    uint32_t struct_size;
    uint64_t (*present_count)(void);
    bool (*framepace_paused)(void);
    bool (*framepace_screen_active_190)(int sid);
    bool (*framepace_screen_visible_190)(int sid);
    int (*framepace_slate_tab_190)(void);
    bool (*widescreen_minimap_at)(float w, float h, float *x, float *y, float *r);
    void (*widescreen_ui_rect)(float w, float h, float *rx, float *ry, float *rw, float *rh);
    uint8_t *(*fs_romfs_read)(const char *path, size_t *size);
    uint8_t *(*fs_romfs_original)(const char *path, size_t *size);
    void (*audio_ui_sfx_trigger)(int kind, int slot);
    uint64_t (*vk_imgui_texture_rgba)(const void *rgba, int w, int h);
    uint64_t (*vk_imgui_texture_rgba_crisp)(const void *rgba, int w, int h);
} ShellEngineApi;

typedef struct {
    uint32_t struct_size;
    void (*config_hot_init)(void);
    void (*config_hot_reload)(void);
    void (*custom_hud_reset)(void);
    bool (*custom_hud_rune_fan_open)(void);
    bool (*custom_hud_take_bow_equip_req)(void);
    int (*custom_hud_wheel_want_rune)(void);
    void (*custom_hud_wheel_mark_synced)(int rune);
    void (*dt190_reset)(void);
} ShellCustomApi;

static inline bool shell_bridge_validate_abi(const ShellHotfixAbiStamp *stamp) {
    if (!stamp) return false;
    if (stamp->magic != SHELL_BRIDGE_MAGIC) return false;
    if (stamp->abi_major != SHELL_BRIDGE_ABI_MAJOR) return false;
    if (stamp->struct_size < sizeof(ShellHotfixAbiStamp)) return false;
    return true;
}

const ShellHotfixAbiStamp *botw_shell_get_abi_stamp(void);
const ShellCustomApi *botw_custom_get_api(void);
void botw_shell_bind_engine_api(const ShellEngineApi *api);
const ShellEngineApi *botw_shell_engine_api(void);

#ifdef __cplusplus
}
#endif
