#pragma once

#include <string>

#include "imgui.h"

struct LauncherGlassHost {
    std::string status;
    bool busy;
    bool job_failed;
    std::string job;
    std::string job_hint;
    std::string job_detail;
    bool dlc_mixed;
    bool v190_unreachable;
    int old_version;
    int installed_base_version;
    bool copied_v190_ready;
    bool native_wanted;
    bool gamelib_present;
    bool has_all_files_access;
    float extract_progress;
    float build_frac;
    int searched_count;
    std::string app_version;
    std::string hotfix_msg;
    bool hotfix_restart;
    const char *k_dlc_mixed;
    const char *k_dlc_mixed_hint;
    const char *k_mod_code_off;

    const char *(*version_name)(int v);
    void (*android_call)(const char *method);
    void (*pick_desktop_folder)(void);
    void (*start_recompiled_build)(void);
    void (*exit_app)(void);
    void (*open_url)(const char *url);
    void (*open_settings)(void);
    void (*open_setup_details)(void);

    bool *open_setup_modal;
    bool *close_setup_modal;
    bool *play;
    bool *tip_test;
    bool *status_dirty;
    int *refocus;
    int refocus_setup_val;
    int refocus_settings_val;
};

int launcher_glass_segmented_toggle(const char *id, const char *t0, const char *s0, const char *t1, const char *s1,
                                    int active, bool enabled, float w);
bool launcher_glass_aspect_prompt(float s);
bool launcher_glass_menu_tip(float s);
void launcher_glass_prelaunch_mods_hotfix(const LauncherGlassHost &h);
void launcher_glass_prelaunch_v190_files(const LauncherGlassHost &h, const std::string &v190_err, bool v190_copied);
bool launcher_glass_setup_modal_draw(const LauncherGlassHost &h);
void launcher_glass_home_draw(const LauncherGlassHost &h, ImVec2 ds, float s);
void launcher_glass_progress_overlay(const LauncherGlassHost &h, ImVec2 ds, bool test_busy);
void launcher_glass_get_pill_anchor(float *out_k, float *out_y, float *out_right_x);
