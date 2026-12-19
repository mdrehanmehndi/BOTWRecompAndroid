#include "shell_bridge.h"

#include <string.h>
#ifdef __ANDROID__
#include <jni.h>
#endif

extern void config_hot_init(void);
extern void config_hot_reload(void);
extern void custom_hud_reset(void);
extern bool custom_hud_rune_fan_open(void);
extern bool custom_hud_take_bow_equip_req(void);
extern int custom_hud_wheel_want_rune(void);
extern void custom_hud_wheel_mark_synced(int rune);
extern void dt190_reset(void);

static const ShellHotfixAbiStamp g_shell_abi_stamp = {
    .magic = SHELL_BRIDGE_MAGIC,
    .abi_major = SHELL_BRIDGE_ABI_MAJOR,
    .abi_minor = SHELL_BRIDGE_ABI_MINOR,
    .struct_size = (uint32_t)sizeof(ShellHotfixAbiStamp),
    .build_id_hex = BOTW_V190_BUILD_ID_HEX,
};

static const ShellCustomApi g_shell_custom_api = {
    .struct_size = (uint32_t)sizeof(ShellCustomApi),
    .config_hot_init = config_hot_init,
    .config_hot_reload = config_hot_reload,
    .custom_hud_reset = custom_hud_reset,
    .custom_hud_rune_fan_open = custom_hud_rune_fan_open,
    .custom_hud_take_bow_equip_req = custom_hud_take_bow_equip_req,
    .custom_hud_wheel_want_rune = custom_hud_wheel_want_rune,
    .custom_hud_wheel_mark_synced = custom_hud_wheel_mark_synced,
    .dt190_reset = dt190_reset,
};

static ShellEngineApi g_engine_api;
static bool g_engine_api_bound;

__attribute__((visibility("default"))) const ShellHotfixAbiStamp *botw_shell_get_abi_stamp(void) {
    return &g_shell_abi_stamp;
}

__attribute__((visibility("default"))) const ShellCustomApi *botw_custom_get_api(void) {
    return &g_shell_custom_api;
}

void botw_shell_bind_engine_api(const ShellEngineApi *api) {
    if (!api || api->struct_size < sizeof(ShellEngineApi)) return;
    memcpy(&g_engine_api, api, sizeof(g_engine_api));
    g_engine_api_bound = true;
}

const ShellEngineApi *botw_shell_engine_api(void) {
    return g_engine_api_bound ? &g_engine_api : NULL;
}

#ifdef __ANDROID__
__attribute__((visibility("default"))) JNIEXPORT jboolean JNICALL
Java_com_botwrecompandroid_BOTWRecompAndroidActivity_nativeVerifyHotfixAbi(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    return shell_bridge_validate_abi(botw_shell_get_abi_stamp()) ? JNI_TRUE : JNI_FALSE;
}
#endif
