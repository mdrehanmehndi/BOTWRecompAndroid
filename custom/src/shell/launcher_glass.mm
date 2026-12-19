#include "launcher_glass.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "custom_settings.h"
#include "config_hot.h"
#include "ui/i18n.h"
#include "ui/option_rows.h"
#include "ui/ui_theme.h"

extern "C" {
#include "codemods.h"
#include "input_bind.h"
#include "mods.h"
#include "settings.h"
}

int launcher_glass_segmented_toggle(const char *id, const char *t0, const char *s0, const char *t1, const char *s1,
                                    int active, bool enabled, float w) {
    using namespace ui;
    float h = 54 * k, gap = 6 * k, pad = 4 * k;
    ImVec2 ta = ImGui::GetCursorScreenPos(), tb(ta.x + w, ta.y + h);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    dl->AddRectFilled(ta, tb, UI_RGBA(0x08, 0x10, 0x12, 0x88), 14 * k, ImDrawFlags_RoundCornersAll);
    dl->AddRect(ta, tb, UI_RGBA(0xFF, 0xFF, 0xFF, 0x2A), 14 * k, ImDrawFlags_RoundCornersAll, fmaxf(1.0f, 0.55f * k));

    float seg_w = (w - 2 * pad - gap) * 0.5f, seg_h = h - 2 * pad;
    const char *titles[2] = {tr(t0), tr(t1)};
    const char *subs[2] = {tr(s0), tr(s1)};
    int picked = -1;
    ImGui::PushID(id);
    for (int i = 0; i < 2; i++) {
        ImVec2 sa(ta.x + pad + i * (seg_w + gap), ta.y + pad);
        ImVec2 sb(sa.x + seg_w, sa.y + seg_h);
        ImGui::SetCursorScreenPos(sa);
        ImGui::PushID(i);
        ImGui::BeginDisabled(!enabled);
        ImGui::PushStyleColor(ImGuiCol_NavCursor, 0);
        bool hit = ImGui::InvisibleButton("##seg", ImVec2(seg_w, seg_h), ImGuiButtonFlags_EnableNav);
        ImGui::PopStyleColor();
        bool foc = nav_focused(), held = ImGui::IsItemActive() && enabled;
        bool hov = ImGui::IsItemHovered() && ImGui::GetIO().MouseSource == ImGuiMouseSource_Mouse && enabled;
        ImGuiID bid = ImGui::GetItemID();
        ImGui::EndDisabled();
        ImGui::PopID();

        bool sel = (active == i);
        float al = enabled ? 1.0f : 0.45f;
        if (sel) {
            glass_rect(dl, sa, sb, 10 * k, GLASS_GOLD, ImVec2(0, 0), ds, kDefaultBgFocusX, false);
        } else if (hov) {
            dl->AddRectFilled(sa, sb, UI_RGBA(0xFF, 0xFF, 0xFF, 0x16), 10 * k, ImDrawFlags_RoundCornersAll);
        }
        press_ripple_update(bid, held, hit, opt_touch_scroll_active(), ImGui::GetIO().MousePos);
        press_ripple_draw(dl, bid, sa, sb, 10 * k, sel);
        if (foc) focus_ring(dl, sa, sb, 10 * k);

        float th1 = size(F_BUTTON), th2 = 0;
        {
            SizeOverride so(11.5f);
            th2 = size(F_SESSION);
        }
        float block_h = th1 + 2 * k + th2;
        float ty = sa.y + (seg_h - block_h) * 0.5f;
        ImU32 c_title = sel ? UI_RGBA(0xFF, 0xFD, 0xF4, 0xFF) : col::text_primary;
        ImU32 c_sub = sel ? UI_RGBA(0xF5, 0xEE, 0xD8, 0xE8) : col::text_secondary;
        float tw1 = fminf(seg_w - 14 * k, text_size(F_BUTTON, titles[i]).x);
        text(dl, F_BUTTON, ImVec2(sa.x + (seg_w - tw1) * 0.5f, ty), alpha(c_title, al), titles[i], seg_w - 12 * k);
        {
            SizeOverride so(11.5f);
            float tw2 = fminf(seg_w - 14 * k, text_size(F_SESSION, subs[i]).x);
            text(dl, F_SESSION, ImVec2(sa.x + (seg_w - tw2) * 0.5f, ty + th1 + 2 * k), alpha(c_sub, al), subs[i],
                 seg_w - 12 * k);
        }
        if (hit && enabled) picked = i;
    }
    ImGui::PopID();
    ImGui::SetCursorScreenPos(ImVec2(ta.x, tb.y));
    ImGui::Dummy(ImVec2(w, 0));
    return picked;
}

bool launcher_glass_aspect_prompt(float s) {
    bool done = false;
    if (ui::modal_begin("##aspect")) {
        ui::modal_title(tr("How would you like to play?"));
        ui::modal_body(tr("You can change this any time in Settings."));
        ImGui::Dummy(ImVec2(0, 6 * s));
        float row_w = ImGui::GetContentRegionAvail().x;
        float gap = 12 * ui::k;
        float bw = (row_w - gap) * 0.5f;
        int pick = -1;
        ImGui::SetItemDefaultFocus();
        if (ui::button(tr("Authentic 16:9"), ui::B_SECONDARY, ui::I_NONE, false, false, bw)) pick = CUST_ASPECT_ORIGINAL;
        ImGui::SameLine(0, gap);
        if (ui::button(tr("Unlocked (fill the screen)"), ui::B_PRIMARY, ui::I_NONE, false, false, bw)) pick = CUST_ASPECT_UNLOCKED;
        ImGui::Dummy(ImVec2(0, 10 * s));
        ui::text(ImGui::GetWindowDrawList(), ui::F_HELP, ImGui::GetCursorScreenPos(), ui::col::text_secondary,
                 tr("Or pick a fixed aspect ratio:"));
        ImGui::Dummy(ImVec2(0, 22 * ui::k));
        static const struct { const char *lbl; int mode; } kPresets[8] = {
            {"4:3", CUST_ASPECT_4_3}, {"7:5", CUST_ASPECT_7_5}, {"3:2", CUST_ASPECT_3_2}, {"16:10", CUST_ASPECT_16_10},
            {"18:9", CUST_ASPECT_18_9}, {"19.5:9", CUST_ASPECT_195_9}, {"20:9", CUST_ASPECT_20_9}, {"21:9", CUST_ASPECT_21_9}
        };
        float sg = 8 * ui::k, sw = (row_w - 3 * sg) * 0.25f;
        for (int i = 0; i < 8; i++) {
            if (i % 4 != 0) ImGui::SameLine(0, sg);
            if (ui::button(kPresets[i].lbl, ui::B_SECONDARY, ui::I_NONE, false, false, sw)) pick = kPresets[i].mode;
        }
        if (pick >= 0) {
            custom_settings_set_aspect_preset(pick);
            g_settings.aspect_asked = true;
            settings_save();
            ImGui::CloseCurrentPopup();
            done = true;
        }
        ui::modal_end();
    }
    return done;
}

bool launcher_glass_menu_tip(float s) {
    (void)s;
    bool go = false;
    if (ui::modal_begin("##menutip")) {
        static const char *const home[] = {"Home button", "Xbox button", "PlayStation button"};
        static const char *const pad[] = {"Minus + Plus", "View + Menu", "Create + Options"};
        int fam = bind_label_family() % 3;
        char body[600];
#ifdef __ANDROID__
        snprintf(body, sizeof body,
                 tr("Open it in game with the menu button on the screen or the back button, or on a controller with the "
                    "%s (or %s together)."), tr(home[fam]), tr(pad[fam]));
#else
        snprintf(body, sizeof body,
                 tr("Open it in game with F1 or Esc, or on a controller with the %s (or %s together)."),
                 tr(home[fam]), tr(pad[fam]));
#endif
        ui::modal_title(tr("BOTWRecompAndroid has its own menu for settings and controls."));
        ui::modal_body(body);
        ui::actions_begin();
        ui::actions_next("OK", ui::B_PRIMARY);
        ImGui::SetItemDefaultFocus();
        if (ui::button("OK", ui::B_PRIMARY) || ImGui::IsKeyPressed(ImGuiKey_Enter) ||
            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown)) {
            g_settings.menu_tip_seen = true;
            settings_save();
            ImGui::CloseCurrentPopup();
            go = true;
        }
        ui::actions_end();
        ui::modal_end();
    }
    return go;
}

void launcher_glass_prelaunch_mods_hotfix(const LauncherGlassHost &h) {
    opt_section("Mods & Hotfix Overrides");
    {
        CustomSettings *cs = custom_settings_get_mut();
        if (opt_toggle("Enable mods/romfs overrides", &cs->mods_romfs_enabled, true,
                       "Applies non-destructive romfs overrides from Download/BOTWRecompHotfix/mods/romfs/.")) {
            custom_settings_save();
            mods_scan();
        }
        if (opt_button("Clear synced mods",
                       "Deletes synced mods/romfs and any stale mod folders inside app storage.", "Clear")) {
            mods_clear_synced();
            mods_scan();
        }
    }
#ifdef __ANDROID__
    opt_section("Runtime Hotfix (libmain.so)");
    {
        const char *hst = getenv("LARECOMP_HOTFIX_STATUS");
        const char *hbg = getenv("LARECOMP_HOTFIX_BADGE");
        const char *hpath = getenv("LARECOMP_HOTFIX_SO_PATH");
        const char *badge = (hbg && *hbg) ? hbg : "[BUNDLED]";
        std::string active_desc = std::string(hst && *hst ? hst : "Bundled APK libmain.so [BUNDLED]");
        if (hpath && *hpath) active_desc += std::string(" (") + hpath + ")";
        opt_info("Runtime badge", badge,
                 "Shows [HOTFIX <sha256>] only when dladdr(&SDL_main) proves execution from /files/hotfix/libmain.so.");
        opt_info("Active runtime", active_desc.c_str(),
                 "Drops /storage/emulated/0/Download/BOTWRecompHotfix/libmain.so into app-private storage on boot "
                 "with auto-rollback on crash. No APK reinstall needed for runtime updates.");
        if (opt_button("Grant Hotfix Folder Access", "Opens All Files Access permission and initializes /storage/emulated/0/Download/BOTWRecompHotfix/.", "Grant"))
            h.android_call("requestHotfixFolderAccess");
        if (opt_button("Import hotfix libmain.so", "SAF picker fallback to import a standalone arm64-v8a libmain.so.", "Import"))
            h.android_call("pickHotfixSo");
        if (opt_button("Reset to bundled libmain.so", "Removes any staged/imported hotfix and restores the APK's bundled runtime.", "Reset"))
            h.android_call("resetHotfixSo");
        opt_group_end();
        if (!h.hotfix_msg.empty()) {
            ui::notice(h.hotfix_msg.c_str());
            if (h.hotfix_restart) {
                ui::actions_begin();
                ui::actions_next("Restart now", ui::B_PRIMARY);
                if (ui::button("Restart now", ui::B_PRIMARY)) h.android_call("restartApp");
                ui::actions_end();
            }
        }
    }
#else
    (void)h;
#endif
}

void launcher_glass_prelaunch_v190_files(const LauncherGlassHost &h, const std::string &v190_err, bool v190_copied) {
    opt_section("Game files (BotW v1.9.0)");
    {
        std::string st = v190_err.empty() ? "Game Version 1.9.0 Verified" : v190_err;
        std::string st_desc = "BotW v1.9.0 is mandatory to start the game. Both full merged v1.9.0 dumps and Base + extracted "
                              "v1.9.0 update folders are supported (exefs + romfs or romfs.bin).";
        if (h.installed_base_version > 0 && !v190_err.empty())
            st_desc += std::string("\n\nDetected Base: v") + h.version_name(h.installed_base_version) + " (saves preserved).";
        opt_info("Status", st.c_str(), st_desc.c_str());
        if (h.busy) opt_disable_next();
        if (opt_button("Game Setup",
                       "Open the unified setup modal to choose Native Mode vs Recompiled, Use in place vs Copy, and select BotW v1.9.0 files.",
                       "Open") && h.open_setup_modal)
            *h.open_setup_modal = true;
        {
            static const char *const code_modes[] = {"Native Mode (Fast / No Build)", "Recompiled (Build Once)"};
            int cm = g_settings.native_code ? 0 : 1;
            if (h.busy) opt_disable_next();
            opt_choice("Game code mode", &cm, code_modes, 2, 1,
                       "Native Mode (Fast / No Build): runs the game's ARM64 code directly on the CPU and skips on-device C recompilation.\n"
                       "Recompiled (Build Once): statically recompiles game code into native C once on-device.");
            if ((cm == 0) != g_settings.native_code) {
                g_settings.native_code = (cm == 0);
                settings_save();
            }
        }
#ifdef __ANDROID__
        {
            static const char *const ways[] = {"Use them in place", "Copy them"};
            int w = g_settings.files_in_place ? 0 : 1;
            if (h.busy) opt_disable_next();
            opt_choice("File handling", &w, ways, 2, 1,
                       "Use them in place: reads extracted romfs directly from your folder (no extra ~16 GB copy; supports dual-layer Base + v1.9.0 update).\n"
                       "Copy them: copies/merges game data into app storage.");
            if ((w == 0) != g_settings.files_in_place) {
                g_settings.files_in_place = (w == 0);
                settings_save();
            }
        }
        if (h.busy) opt_disable_next();
        if (opt_button("Select BotW v1.9.0 Folder",
                       "Select a complete merged v1.9.0 dump (exefs + romfs or romfs.bin), or an older Base folder.", "Select"))
            h.android_call(g_settings.files_in_place ? "pickGameFolderInPlace" : "pickGameFolder");
        if (h.busy) opt_disable_next();
        if (opt_button("Add v1.9.0 Update Folder",
                       "Apply an extracted v1.9.0 update folder (exefs + romfs) on top of your installed Base game.", "Add"))
            h.android_call(g_settings.files_in_place ? "pickGameUpdateFolderInPlace" : "pickGameUpdateFolder");
        if ((h.v190_unreachable || g_settings.files_in_place) && !h.has_all_files_access) {
            if (opt_button("Grant All Files Access",
                           "In-place game folders need All Files Access permission on Android.", "Grant"))
                h.android_call("requestAllFilesAccess");
        }
#endif
        if (!h.busy && v190_copied && !h.native_wanted && !h.gamelib_present) {
            if (opt_button("Build Recompiled Game Code",
                           "Your v1.9.0 data is ready. Compile botwgame.so now, or switch Game code mode to Native Mode above.",
                           "Build") && h.start_recompiled_build) {
                h.start_recompiled_build();
            }
        }
        if (opt_button("Setup & verification details", NULL, "Open") && h.open_setup_details)
            h.open_setup_details();
    }
}

bool launcher_glass_setup_modal_draw(const LauncherGlassHost &h) {
    using namespace ui;
    if (h.status_dirty) *h.status_dirty = false;
    if (!modal_begin("##game_setup", 548.0f)) return false;

    if (h.close_setup_modal && *h.close_setup_modal) {
        *h.close_setup_modal = false;
        ImGui::CloseCurrentPopup();
        modal_end();
        return false;
    }

    static bool show_split_setup = false;
    if (ImGui::IsWindowAppearing()) {
        show_split_setup = (h.installed_base_version > 0) || (h.status.find("Update-only") != std::string::npos);
    }

    bool ready = h.status.empty();
    float w = ImGui::GetContentRegionAvail().x;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 ds = ImGui::GetIO().DisplaySize;

    // Header row: status pill + close button
    {
        const char *pill_t = ready ? tr("Game Version 1.9.0 Verified") : tr("BotW v1.9.0 Required");
        SizeOverride so(12.0f);
        float tw = text_size(F_BUTTON, pill_t).x;
        float ph = 26 * k, pw = fminf(w - 42 * k, tw + 34 * k);
        ImVec2 pa = ImGui::GetCursorScreenPos(), pb(pa.x + pw, pa.y + ph);
        glass_rect(dl, pa, pb, ph * 0.5f, ready ? GLASS_MIST : GLASS_AMBER, ImVec2(0, 0), ds, kDefaultBgFocusX, false);
        dl->AddCircleFilled(ImVec2(pa.x + 12 * k, (pa.y + pb.y) * 0.5f), 3.6f * k,
                            ready ? col::status_online : col::status_connecting, 12);
        text(dl, F_BUTTON, ImVec2(pa.x + 22 * k, (pa.y + pb.y - size(F_BUTTON)) * 0.5f),
             ready ? col::text_primary : col::gold, pill_t, pw - 28 * k);

        float cs = 30 * k;
        ImVec2 ca(pa.x + w - cs, pa.y - 2 * k), cb(ca.x + cs, ca.y + cs);
        ImGui::SetCursorScreenPos(ca);
        ImGui::PushStyleColor(ImGuiCol_NavCursor, 0);
        bool xhit = ImGui::InvisibleButton("##close_setup_x", ImVec2(cs, cs), ImGuiButtonFlags_EnableNav);
        ImGui::PopStyleColor();
        bool xhov = ImGui::IsItemHovered() && ImGui::GetIO().MouseSource == ImGuiMouseSource_Mouse;
        glass_rect(dl, ca, cb, cs * 0.5f, GLASS_MIST, ImVec2(0, 0), ds, kDefaultBgFocusX, false);
        if (xhov) dl->AddRectFilled(ca, cb, UI_RGBA(0xFF, 0xFF, 0xFF, 0x20), cs * 0.5f, ImDrawFlags_RoundCornersAll);
        icon(dl, I_CLOSE, ImVec2((ca.x + cb.x) * 0.5f, (ca.y + cb.y) * 0.5f), 15, col::text_primary);
        if (xhit && !h.busy) ImGui::CloseCurrentPopup();
        ImGui::SetCursorScreenPos(ImVec2(pa.x, pb.y + 10 * k));
    }

    modal_title("Game Setup");

    {
        SizeOverride so(12.0f);
        ImVec2 lp = ImGui::GetCursorScreenPos();
        text(dl, F_SECTION, lp, col::text_secondary, tr("GAME CODE MODE"), w);
        ImGui::Dummy(ImVec2(w, size(F_SECTION) + 6 * k));
    }
    int code_idx = g_settings.native_code ? 0 : 1;
    int code_pick = launcher_glass_segmented_toggle("##code_mode", "Native Mode", "Fast / No Build", "Recompiled",
                                                    "Build Once", code_idx, !h.busy, w);
    if (code_pick >= 0 && ((code_pick == 0) != g_settings.native_code)) {
        g_settings.native_code = (code_pick == 0);
        settings_save();
        if (h.status_dirty) *h.status_dirty = true;
    }
    ImGui::Dummy(ImVec2(w, 12 * k));

#ifdef __ANDROID__
    {
        SizeOverride so(12.0f);
        ImVec2 lp = ImGui::GetCursorScreenPos();
        text(dl, F_SECTION, lp, col::text_secondary, tr("FILE HANDLING"), w);
        ImGui::Dummy(ImVec2(w, size(F_SECTION) + 6 * k));
    }
    int file_idx = g_settings.files_in_place ? 0 : 1;
    int file_pick = launcher_glass_segmented_toggle("##file_mode", "Use in place", "No extra ~16 GB copy",
                                                    "Copy to app", "App storage", file_idx, !h.busy, w);
    if (file_pick >= 0 && ((file_pick == 0) != g_settings.files_in_place)) {
        g_settings.files_in_place = (file_pick == 0);
        settings_save();
    }
    ImGui::Dummy(ImVec2(w, 10 * k));

    if (g_settings.files_in_place && !h.has_all_files_access) {
        notice(tr("Use in place requires All Files Access permission on Android."), false);
        if (button("Grant All Files Access", B_SECONDARY, I_WARNING, false, h.busy, w))
            h.android_call("requestAllFilesAccess");
        ImGui::Dummy(ImVec2(w, 10 * k));
    }
#endif

    std::string diag;
    if (h.job_failed && !h.job.empty()) {
        diag = tr(h.job.c_str());
        if (!h.job_hint.empty() && diag != tr(h.job_hint.c_str())) diag += std::string(" ") + tr(h.job_hint.c_str());
        if (!h.job_detail.empty()) diag += "\n(" + h.job_detail + ")";
    } else if (!h.status.empty()) {
        diag = tr(h.status.c_str());
    }
    if (!diag.empty()) {
        notice(diag.c_str(), h.job_failed);
    }

    if (button("Select BotW v1.9.0 Folder", B_PRIMARY, I_COPY, false, h.busy, w)) {
#ifdef __ANDROID__
        h.android_call(g_settings.files_in_place ? "pickGameFolderInPlace" : "pickGameFolder");
#else
        if (h.pick_desktop_folder) h.pick_desktop_folder();
#endif
    }

    if (!h.busy && h.copied_v190_ready && !h.native_wanted && !h.gamelib_present) {
        ImGui::Dummy(ImVec2(w, 8 * k));
        if (button("Build Recompiled Game Code", B_SECONDARY, I_PLUS, false, false, w)) {
            if (h.start_recompiled_build) h.start_recompiled_build();
            ImGui::CloseCurrentPopup();
        }
    }

#ifdef __ANDROID__
    ImGui::Dummy(ImVec2(w, 10 * k));
    {
        float lh = 34 * k;
        ImVec2 la = ImGui::GetCursorScreenPos(), lb(la.x + w, la.y + lh);
        ImGui::PushStyleColor(ImGuiCol_NavCursor, 0);
        bool hit = ImGui::InvisibleButton("##toggle_split", ImVec2(w, lh), ImGuiButtonFlags_EnableNav);
        ImGui::PopStyleColor();
        bool hov = ImGui::IsItemHovered() && ImGui::GetIO().MouseSource == ImGuiMouseSource_Mouse;
        if (hit) show_split_setup = !show_split_setup;
        dl->AddRectFilled(la, lb, hov ? UI_RGBA(0xFF, 0xFF, 0xFF, 0x1A) : UI_RGBA(0xFF, 0xFF, 0xFF, 0x0B), 10 * k,
                          ImDrawFlags_RoundCornersAll);
        dl->AddRect(la, lb, UI_RGBA(0xFF, 0xFF, 0xFF, 0x24), 10 * k, ImDrawFlags_RoundCornersAll, fmaxf(1.0f, 0.5f * k));
        const char *q = tr("Have separate Base + v1.9.0 Update folders?");
        SizeOverride so(12.5f);
        ImVec2 ts = text_size(F_BUTTON, q);
        text(dl, F_BUTTON, ImVec2(la.x + (w - ts.x) * 0.5f, la.y + (lh - ts.y) * 0.5f), col::text_secondary, q);
    }

    if (show_split_setup) {
        ImGui::Dummy(ImVec2(w, 8 * k));
        char split_msg[220];
        if (h.installed_base_version > 0)
            snprintf(split_msg, sizeof split_msg,
                     tr("Base v%s is ready on device. Select your extracted v1.9.0 Update folder to apply it."),
                     h.version_name(h.installed_base_version));
        else
            snprintf(split_msg, sizeof split_msg,
                     "%s", tr("Step 1: Select your Base folder (v1.0.0-v1.8.2). Step 2: Add your extracted v1.9.0 Update folder."));

        ImFont *sf = font(F_SESSION);
        float fsz;
        {
            SizeOverride so(12.0f);
            fsz = size(F_SESSION);
        }
        ImVec2 sp = ImGui::GetCursorScreenPos();
        ImGui::PushFont(sf);
        ImGui::SetWindowFontScale(fsz / (sf->FontSize * ImGui::GetIO().FontGlobalScale));
        ImGui::PushTextWrapPos((sp.x + w - 4 * k) - ImGui::GetWindowPos().x);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col::text_secondary));
        ImGui::TextUnformatted(split_msg);
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
        ImGui::SetWindowFontScale(1.0f);
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(w, 8 * k));

        float bgap = 8 * k, bw = (w - bgap) * 0.5f;
        if (button("Select Base Folder", B_SECONDARY, I_COPY, false, h.busy, bw))
            h.android_call(g_settings.files_in_place ? "pickGameFolderInPlace" : "pickGameFolder");
        ImGui::SameLine(0, bgap);
        if (button("Add v1.9.0 Update", B_PRIMARY, I_PLUS, false, h.busy, bw))
            h.android_call(g_settings.files_in_place ? "pickGameUpdateFolderInPlace" : "pickGameUpdateFolder");
    }
#endif

    if (!h.busy && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        ImGui::CloseCurrentPopup();
    modal_end();
    return true;
}

static float home_button_height(const char *name, const char *desc, bool primary_gold, float w) {
    using namespace ui;
    Font nf = primary_gold ? F_PLAY : F_HOME_BUTTON;
    float padx = (primary_gold ? 20 : 18) * k, pady = (primary_gold ? 14 : 12) * k;
    float isz = primary_gold ? 32.0f : 28.0f, gap = (primary_gold ? 15 : 14) * k;
    const char *d = tr(desc);
    float tw = w - 2 * padx - isz * k - gap - 26 * k;
    float dh = 0, nh = size(nf);
    {
        SizeOverride so(13);
        dh = text_size(F_SESSION, d, tw, 1.35f).y;
    }
    float th = nh + 3 * k + dh;
    return fmaxf((primary_gold ? 72 : 64) * k, 2 * pady + fmaxf(th, isz * k));
}

static bool home_button(const char *id, int kind, ui::SheikahIcon ic, const char *name, const char *desc, bool enabled,
                        float w) {
    using namespace ui;
    bool primary_gold = (kind == 0);
    bool locked_play = (kind == 0 && ic == S_PLAY && !enabled);
    Font nf = primary_gold ? F_PLAY : F_HOME_BUTTON;
    float padx = (primary_gold ? 20 : 18) * k, pady = (primary_gold ? 14 : 12) * k;
    float isz = primary_gold ? 32.0f : 28.0f, gap = (primary_gold ? 15 : 14) * k;
    const char *n = tr(name), *d = tr(desc);
    float tw = w - 2 * padx - isz * k - gap - 26 * k;
    float dh = 0, nh = size(nf);
    {
        SizeOverride so(13);
        dh = text_size(F_SESSION, d, tw, 1.35f).y;
    }
    float th = nh + 3 * k + dh;
    float h = fmaxf((primary_gold ? 72 : 64) * k, 2 * pady + fmaxf(th, isz * k));
    ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + w, a.y + h);
    ImGui::PushID(id);
    ImGui::BeginDisabled(!enabled);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, 0);
    bool hit = ImGui::InvisibleButton("##home", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    bool foc = nav_focused(), held = ImGui::IsItemActive();
    ImGuiID bid = ImGui::GetItemID();
    bool hov = ImGui::IsItemHovered() && ImGui::GetIO().MouseSource == ImGuiMouseSource_Mouse;
    ImGui::EndDisabled();
    ImGui::PopID();

    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    float r = (primary_gold ? 14 : 13) * k;
    GlassKind gk = primary_gold ? (enabled ? GLASS_GOLD : GLASS_MIST) : (kind == 2 ? GLASS_PANEL : GLASS_MIST);
    glass_rect(dl, a, b, r, gk, ImVec2(0, 0), ds, kDefaultBgFocusX, primary_gold && enabled);
    if (!enabled) {
        dl->AddRectFilled(a, b, UI_RGBA(0x0A, 0x12, 0x14, 0x7A), r, ImDrawFlags_RoundCornersAll);
    } else if (hov) {
        dl->AddRectFilled(a, b, primary_gold ? UI_RGBA(0xFF, 0xF3, 0xC8, 0x26) : UI_RGBA(0xFF, 0xFF, 0xFF, 0x16),
                          r, ImDrawFlags_RoundCornersAll);
    }
    press_ripple_update(bid, enabled && held, enabled && hit, opt_touch_scroll_active(), ImGui::GetIO().MousePos);
    press_ripple_draw(dl, bid, a, b, r, primary_gold && enabled);

    float al = enabled ? 1.0f : 0.48f;
    float cy = (a.y + b.y) * 0.5f, x = a.x + padx;
    sicon(dl, locked_play ? S_LOCK : ic, ImVec2(x + isz * k * 0.5f, cy), isz, al);
    x += isz * k + gap;
    float ty = cy - th * 0.5f;
    ImU32 title_col = (primary_gold && enabled) ? UI_RGBA(0xFF, 0xFD, 0xF4, 0xFF) : col::text_primary;
    ImU32 desc_col = (primary_gold && enabled) ? UI_RGBA(0xF5, 0xEE, 0xD8, 0xE8) : col::text_secondary;
    if (primary_gold && enabled) text(dl, nf, ImVec2(x, ty + 1.0f), UI_RGBA(0x14, 0x1A, 0x12, 0x78), n, tw);
    text(dl, nf, ImVec2(x, ty), alpha(title_col, al), n, tw);
    {
        SizeOverride so(13);
        text(dl, F_SESSION, ImVec2(x, ty + nh + 3 * k), alpha(desc_col, al), d, tw, 1.35f);
    }
    icon(dl, locked_play ? I_LOCK : I_ARROW_RIGHT, ImVec2(b.x - padx - 10 * k, cy), primary_gold ? 21 : 19,
         alpha((primary_gold && enabled) ? UI_RGBA(0xFF, 0xFD, 0xF4, 0xFF) : col::text_primary, 0.85f * al));
    if (foc) focus_ring(dl, a, b, r);
    return hit && enabled;
}

static float g_pill_anchor_k = 1.0f, g_pill_anchor_y = 0.0f, g_pill_anchor_x = 0.0f;

void launcher_glass_get_pill_anchor(float *out_k, float *out_y, float *out_right_x) {
    if (out_k) *out_k = g_pill_anchor_k;
    if (out_y) *out_y = g_pill_anchor_y;
    if (out_right_x) *out_right_x = g_pill_anchor_x;
}

void launcher_glass_home_draw(const LauncherGlassHost &h, ImVec2 ds, float s) {
    using namespace ui;
    frame_begin(ds.y);
    {
        ImDrawList *bg = ImGui::GetBackgroundDrawList();
        background(bg, ImVec2(0, 0), ds);
    }
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec4 in = insets();
    ImVec2 A(in.x, in.y), B(ds.x - in.z, ds.y - in.w);
    float W = B.x - A.x, H = B.y - A.y;
    bool ready = h.status.empty();
    bool low = H / k < 650;
    {
        float need = low ? 580.0f : 640.0f;
        k = fminf(k, H / need);
    }
    bool mid = W / k <= 1050;

    float hx = 24 * k, hy = (low ? 16 : 24) * k, mark = 38 * k;
    {
        ImVec2 m0(A.x + hx, A.y + hy);
        icon(dl, I_CREST, ImVec2(m0.x + 18 * k, m0.y + mark * 0.5f), 28, UI_RGBA(0xF2, 0xDF, 0xA8, 0xFA));
        float tx = m0.x + 42 * k, l1 = size(F_BRAND), l2;
        {
            SizeOverride so(9);
            l2 = size(F_BADGE);
        }
        float ty = m0.y + (mark - (l1 + 4 * k + l2)) * 0.5f;
        float bw = text_size(F_BRAND, "BOTW", 0, 0, -0.4f).x;
        text(dl, F_BRAND, ImVec2(tx, ty), col::text_primary, "BOTW", 0, 0, -0.4f);
        {
            SizeOverride so(21);
            text(dl, F_VALUE, ImVec2(tx + bw, ty), UI_RGBA(0xDA, 0xE3, 0xDF, 0xFF), "Recomp", 0, 0, -0.4f);
        }
        SizeOverride so(9);
        text(dl, F_BADGE, ImVec2(tx, ty + l1 + 4 * k), col::text_secondary, "ANDROID", 0, 0, 4.2f);
    }

    // Top-right pills: Discord (preserved from v0.8.2-beta), [HOTFIX]/[BUNDLED], and BETA
    float badge_right = B.x - hx;
    float pill_bottom = A.y + hy + mark;
    {
        float dh = 36 * k;
        ImVec2 dsz = discord_size(dh);
        if (discord_button(ImVec2(badge_right - dsz.x, A.y + hy + (mark - dh) * 0.5f), dh) && h.open_url)
            h.open_url(DISCORD_INVITE);
        pill_bottom = fmaxf(pill_bottom, A.y + hy + (mark + dh) * 0.5f);
        badge_right -= dsz.x + 8 * k;
    }
    {
        const char *hbg = getenv("LARECOMP_HOTFIX_BADGE");
        const char *ht = (hbg && *hbg) ? hbg : "[BUNDLED]";
        bool is_hf = strncmp(ht, "[HOTFIX", 7) == 0;
        SizeOverride so(11);
        ImVec2 hts = text_size(F_BADGE, ht, 0, 0, 1.3f);
        ImVec2 hb1(badge_right, A.y + hy + mark * 0.5f + (hts.y + 14 * k) * 0.5f);
        ImVec2 hb0(hb1.x - hts.x - 22 * k, hb1.y - hts.y - 14 * k);
        glass_rect(dl, hb0, hb1, (hb1.y - hb0.y) * 0.5f, is_hf ? GLASS_GOLD : GLASS_MIST, ImVec2(0, 0), ds, kDefaultBgFocusX, false);
        text(dl, F_BADGE, ImVec2(hb0.x + 11 * k, hb0.y + 7 * k),
             is_hf ? col::gold : col::text_primary, ht, 0, 0, 1.3f);
        pill_bottom = fmaxf(pill_bottom, hb1.y);
        badge_right = hb0.x - 8 * k;
    }
    if (h.app_version.find("beta") != std::string::npos) {
        SizeOverride so(11);
        const char *t = "BETA";
        ImVec2 ts = text_size(F_BADGE, t, 0, 0, 1.6f);
        ImVec2 b1(badge_right, A.y + hy + mark * 0.5f + (ts.y + 14 * k) * 0.5f);
        ImVec2 b0(b1.x - ts.x - 22 * k, b1.y - ts.y - 14 * k);
        glass_rect(dl, b0, b1, (b1.y - b0.y) * 0.5f, GLASS_MIST, ImVec2(0, 0), ds, kDefaultBgFocusX, false);
        text(dl, F_BADGE, ImVec2(b0.x + 11 * k, b0.y + 7 * k), col::gold, t, 0, 0, 1.6f);
        pill_bottom = fmaxf(pill_bottom, b1.y);
    }
    g_pill_anchor_k = k;
    g_pill_anchor_y = pill_bottom + 8 * k;
    g_pill_anchor_x = B.x - hx;
    float head_h = hy + mark + (low ? 8 : 14) * k;

    // Bottom frosted glass dock
    float foot_h = (low ? 54 : 60) * k, foot_y = B.y - foot_h;
    int state = h.busy ? 2 : ready ? 0 : h.job_failed ? 3 : 1;
    {
        glass_rect(dl, ImVec2(0, foot_y), ds, 0.0f, GLASS_DOCK, ImVec2(0, 0), ds, kDefaultBgFocusX, false);
        float x = A.x + hx, cy = foot_y + foot_h * 0.5f;
        ImU32 dot_col = state == 0 ? col::status_online : col::status_connecting;
        if (state == 2) dot_col = alpha(dot_col, 0.35f + 0.65f * (0.5f + 0.5f * cosf((float)ImGui::GetTime() * 6.2832f)));
        dl->AddCircleFilled(ImVec2(x + 4 * k, cy), 4 * k, dot_col, 14);
        x += 14 * k;
        const char *inst = tr(state == 0 ? "Installation ready" : state == 2 ? "Setting up BotW v1.9.0" : "BotW v1.9.0 required");
        text(dl, F_APP, ImVec2(x, cy - size(F_APP) * 0.5f), col::text_primary, inst);
        x += text_size(F_APP, inst).x + 14 * k;
        dl->AddLine(ImVec2(x, cy - 6 * k), ImVec2(x, cy + 6 * k), UI_RGBA(0xFF, 0xFF, 0xFF, 0x36), fmaxf(1, k));
        x += 14 * k;
        const char *gv = tr(ready ? "Game v1.9.0" : "v1.9.0 locked");
        text(dl, F_APP, ImVec2(x, cy - size(F_APP) * 0.5f), col::text_secondary, gv);

        const char *q = tr("Quit");
        float qw;
        {
            SizeOverride so(13.5f);
            qw = text_size(F_BUTTON, q).x + 18 * k + 26 * k;
        }
        float qh = 34 * k;
        ImVec2 q0(B.x - hx - qw, cy - qh * 0.5f), q1(q0.x + qw, q0.y + qh);
        ImGui::SetCursorScreenPos(q0);
        ImGui::PushStyleColor(ImGuiCol_NavCursor, 0);
        bool qhit = ImGui::InvisibleButton("##quit", ImVec2(qw, qh), ImGuiButtonFlags_EnableNav);
        ImGui::PopStyleColor();
        bool qf = nav_focused(), qheld = ImGui::IsItemActive();
        ImGuiID qid = ImGui::GetItemID();
        glass_rect(dl, q0, q1, qh * 0.5f, GLASS_MIST, ImVec2(0, 0), ds, kDefaultBgFocusX, false);
        press_ripple_update(qid, qheld, qhit, opt_touch_scroll_active(), ImGui::GetIO().MousePos);
        press_ripple_draw(dl, qid, q0, q1, qh * 0.5f, false);
        if (qhit) ImGui::OpenPopup("##quit_app");
        {
            SizeOverride so(13.5f);
            text(dl, F_BUTTON, ImVec2(q0.x + 12 * k, cy - size(F_BUTTON) * 0.5f), col::text_primary, q);
        }
        sicon(dl, S_EXIT, ImVec2(q1.x - 16 * k, cy), 19, 0.9f);
        if (qf) focus_ring(dl, q0, q1, qh * 0.5f);
        if (!h.app_version.empty()) {
            std::string vl = std::string(tr("Version")) + " " +
                             (h.app_version[0] == 'v' ? h.app_version.substr(1) : h.app_version);
            SizeOverride so(11);
            float vw = text_size(F_APP, vl.c_str()).x;
            text(dl, F_APP, ImVec2(q0.x - 18 * k - vw, cy - size(F_APP) * 0.5f), col::text_secondary, vl.c_str());
        }
        if (confirm("##quit_app", "Close the app?", "BOTWRecompAndroid closes. Your saves stay as they are.", "Close") == 1) {
            if (h.exit_app) h.exit_app();
        }
    }

    // Body: clean 2-button floating Liquid Glass hero card on the left
    float body_y = A.y + head_h, body_h = foot_y - body_y;
    float bx = hx, bt = (low ? 8 : 14) * k, bb = (low ? 12 : 18) * k;
    ImGui::SetCursorScreenPos(ImVec2(A.x, body_y));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(bx, bt));
    ImGui::BeginChild("##home_body", ImVec2(W, body_h), ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NavFlattened | ImGuiWindowFlags_NoScrollbar |
                          ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(2);
    ImGui::SetScrollY(0);
    dl = ImGui::GetWindowDrawList();
    ImVec2 c0 = ImGui::GetCursorScreenPos();
    float cw = ImGui::GetContentRegionAvail().x, ch = body_h - bt - bb;

    float pad = (low ? 18 : 24) * k;
    float max_card_w = fminf(mid ? 420 * k : 455 * k, fminf(cw, W * 0.56f));
    float inner_w = max_card_w - 2 * pad;
    float hero_size = low ? 44 : 54;
    float eyebrow_h = 20 * k;
    float title_h;
    {
        SizeOverride so(hero_size);
        title_h = text_size(F_HERO, "Breath of\nthe Wild", 0, 0.98f, -2.1f).y;
    }
    float intro_h = text_size(F_VALUE, tr("Hyrule in the palm of your hand."), inner_w, 1.35f).y;

    const char *code_off = codemods_turned_off();
    char off_line[300] = "";
    if (ready && !h.dlc_mixed && *code_off) snprintf(off_line, sizeof off_line, tr(h.k_mod_code_off), code_off);

    std::string warn_note;
    if (*off_line) warn_note = off_line;
    else if (h.dlc_mixed) warn_note = std::string(tr(h.k_dlc_mixed)) + ". " + tr(h.k_dlc_mixed_hint);
    else if (!ready) {
        if (state == 3 && !h.job.empty()) {
            warn_note = tr(h.job.c_str());
        } else if (h.v190_unreachable) {
            warn_note = tr("v1.9.0 files unreachable — tap Set Up Game Files.");
        } else if (h.old_version > 0) {
            char ob[128];
            snprintf(ob, sizeof ob, tr("Found v%s — v1.9.0 is required to play."), h.version_name(h.old_version));
            warn_note = ob;
        }
    }

    float pill_h = 28 * k;
    float warn_h = 0;
    ImFont *note_font = font(F_SESSION);
    float note_fsz;
    {
        SizeOverride so(12.5f);
        note_fsz = size(F_SESSION);
    }
    if (!warn_note.empty()) {
        warn_h = note_font->CalcTextSizeA(note_fsz, FLT_MAX, inner_w - 4 * k, warn_note.c_str()).y + 10 * k;
    }

    const char *b1_name = ready ? "Play" : (h.old_version > 0 ? "Update to v1.9.0" : "Set Up Game Files");
    const char *b1_desc = ready ? "Start the game"
                        : (h.old_version > 0 ? "Add v1.9.0 update or select full dump" : "Choose mode and select BotW v1.9.0");
    float b1_h = home_button_height(b1_name, b1_desc, true, inner_w);
    float b2_h = home_button_height("Settings", "Picture, audio, controls and files", false, inner_w);
    float acts_h = b1_h + 10 * k + b2_h;

    float card_h = 2 * pad + eyebrow_h + 10 * k + title_h + 10 * k + intro_h + 14 * k + pill_h + 14 * k + warn_h + acts_h;
    float card_y = c0.y + fmaxf(0.0f, (ch - card_h) * 0.5f);
    ImVec2 card_a(c0.x, card_y), card_b(c0.x + max_card_w, card_y + card_h);
    glass_rect(dl, card_a, card_b, 20 * k, GLASS_HERO, ImVec2(0, 0), ds, kDefaultBgFocusX, true);

    float x = card_a.x + pad, y = card_a.y + pad;
    {
        SizeOverride so(11.5f);
        float lh = size(F_TAB);
        dl->AddLine(ImVec2(x, y + lh * 0.5f), ImVec2(x + 22 * k, y + lh * 0.5f), col::gold, fmaxf(1.2f, 1.4f * k));
        text(dl, F_TAB, ImVec2(x + 30 * k, y), col::gold, "THE LEGEND OF ZELDA", 0, 0, 2.8f);
        y += eyebrow_h + 10 * k;
    }
    {
        SizeOverride so(hero_size);
        y += text(dl, F_HERO, ImVec2(x, y), col::text_primary, "Breath of\nthe Wild", 0, 0.98f, -2.1f);
    }
    y += 10 * k;
    y += text(dl, F_VALUE, ImVec2(x, y), col::text_secondary, tr("Hyrule in the palm of your hand."), inner_w, 1.35f);
    y += 14 * k;

    {
        const char *badge_lbl = ready ? tr("Game Version 1.9.0 Verified")
                                      : tr(state == 2 ? "Setting up BotW v1.9.0..." : "BotW v1.9.0 Required");
        SizeOverride so(12.5f);
        float tw = text_size(F_BUTTON, badge_lbl).x;
        float pw = fminf(inner_w, tw + 38 * k);
        ImVec2 pa(x, y), pb(x + pw, y + pill_h);
        glass_rect(dl, pa, pb, pill_h * 0.5f, ready ? GLASS_MIST : GLASS_AMBER, ImVec2(0, 0), ds, kDefaultBgFocusX, false);
        ImU32 pcol = ready ? col::status_online : col::status_connecting;
        if (state == 2) pcol = alpha(pcol, 0.35f + 0.65f * (0.5f + 0.5f * cosf((float)ImGui::GetTime() * 6.2832f)));
        dl->AddCircleFilled(ImVec2(pa.x + 14 * k, (pa.y + pb.y) * 0.5f), 4 * k, pcol, 14);
        text(dl, F_BUTTON, ImVec2(pa.x + 25 * k, (pa.y + pb.y - size(F_BUTTON)) * 0.5f),
             ready ? col::text_primary : col::gold, badge_lbl, pw - 32 * k);
        y += pill_h + 14 * k;
    }

    if (!warn_note.empty()) {
        ImGui::SetCursorScreenPos(ImVec2(x + 2 * k, y));
        ImGui::PushFont(note_font);
        ImGui::SetWindowFontScale(note_fsz / (note_font->FontSize * ImGui::GetIO().FontGlobalScale));
        ImGui::PushTextWrapPos((x + inner_w - 2 * k) - ImGui::GetWindowPos().x);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(ready ? col::notice_text : col::gold));
        ImGui::TextUnformatted(warn_note.c_str());
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
        ImGui::SetWindowFontScale(1.0f);
        ImGui::PopFont();
        y += warn_h;
    }

    ImGui::SetCursorScreenPos(ImVec2(x, y));
    static bool focused_once;
    if (!focused_once) ImGui::SetKeyboardFocusHere(), focused_once = true;
    if (ready) {
        bool pressed = home_button("play", 0, S_PLAY, b1_name, b1_desc, !h.busy, inner_w);
        if (pressed) {
            if (!g_settings.aspect_asked) ImGui::OpenPopup("##aspect");
            else if (!g_settings.menu_tip_seen) ImGui::OpenPopup("##menutip");
            else if (h.play) *h.play = true;
        }
        if (h.tip_test && *h.tip_test) {
            ImGui::OpenPopup(g_settings.aspect_asked ? "##menutip" : "##aspect");
            *h.tip_test = false;
        }
        if (launcher_glass_aspect_prompt(s)) {
            if (g_settings.menu_tip_seen) {
                if (h.play) *h.play = true;
            } else {
                ImGui::OpenPopup("##menutip");
            }
        }
        if (launcher_glass_menu_tip(s)) {
            if (h.play) *h.play = true;
        }
    } else {
        if (h.refocus && *h.refocus == h.refocus_setup_val) ImGui::SetKeyboardFocusHere(), *h.refocus = 0;
        if (home_button("setup_modal", 0, S_FILES, b1_name, b1_desc, !h.busy, inner_w) && h.open_setup_modal)
            *h.open_setup_modal = true;
    }

    ImGui::SetCursorScreenPos(ImVec2(x, ImGui::GetCursorScreenPos().y + 10 * k));
    if (h.refocus && *h.refocus == h.refocus_settings_val) ImGui::SetKeyboardFocusHere(), *h.refocus = 0;
    if (home_button("settings", 1, S_SETTINGS, "Settings", "Picture, audio, controls and files", true, inner_w)) {
        if (h.open_settings) h.open_settings();
    }

    ImGui::EndChild();
    toast_draw();
}

void launcher_glass_progress_overlay(const LauncherGlassHost &h, ImVec2 ds, bool test_busy) {
    if (!h.busy && !test_busy) return;
    ui::frame_begin(ds.y);
    float k = ui::k;
    ImDrawList *fg = ImGui::GetForegroundDrawList();
    ImVec2 o = ImGui::GetMainViewport()->Pos;
    fg->AddRectFilled(o, ImVec2(o.x + ds.x, o.y + ds.y), ui::col::modal_backdrop);
    float f = test_busy ? 0.42f : h.extract_progress;
    bool recompiling = h.build_frac >= 0;
    const char *title = tr(recompiling ? "Recompiling BotW v1.9.0" : "Preparing BotW v1.9.0");
    const char *notes[2];
    int nnotes = 0;
    if (recompiling) notes[nnotes++] = tr("This only needs to be done once and may take a while.");
    if (h.dlc_mixed) notes[nnotes++] = tr(h.k_dlc_mixed);
    ImVec2 ts = ui::text_size(ui::F_MODAL_TITLE, title);
    float line_h = ui::size(ui::F_HELP) * 1.3f;
    float pw = fminf(ds.x * 0.72f, 560 * k);
    for (int i = 0; i < nnotes; i++)
        pw = fmaxf(pw, ui::text_size(ui::F_HELP, notes[i]).x + 64 * k);
    pw = fminf(fmaxf(pw, ts.x + 64 * k), ds.x - 32 * k);
    float pad = 28 * k;
    float ph = pad + ts.y + 20 * k + 14 * k + 18 * k + line_h + (nnotes ? 10 * k + nnotes * line_h : 0) + pad;
    ImVec2 a(o.x + (ds.x - pw) * 0.5f, o.y + (ds.y - ph) * 0.5f), b(a.x + pw, a.y + ph);
    ui::glass_rect(fg, a, b, 20 * k, ui::GLASS_MODAL, o, ds, ui::kDefaultBgFocusX, true);
    ui::text(fg, ui::F_MODAL_TITLE, ImVec2((a.x + b.x - ts.x) * 0.5f, a.y + pad), ui::col::gold, title);
    ImVec2 ba(a.x + 32 * k, a.y + pad + ts.y + 20 * k), bb(b.x - 32 * k, a.y + pad + ts.y + 34 * k);
    fg->AddRectFilled(ba, bb, ui::col::slider_track, 7 * k);
    if (f > 0) fg->AddRectFilled(ba, ImVec2(ba.x + (bb.x - ba.x) * f, bb.y), ui::col::gold, 7 * k);
    char line[200];
#ifdef __ANDROID__
    if (!test_busy && h.job == "Looking for the game files..." && h.searched_count > 0)
        snprintf(line, sizeof line, "%s   (%d)", tr(h.job.c_str()), h.searched_count);
    else
#endif
    snprintf(line, sizeof line, "%s   %d%%", tr(test_busy ? "Setting up the game files..." : h.job.c_str()),
             (int)(f * 100));
    ImVec2 ls = ui::text_size(ui::F_HELP, line);
    ui::text(fg, ui::F_HELP, ImVec2((a.x + b.x - ls.x) * 0.5f, bb.y + 18 * k), ui::col::text_primary, line);
    for (int i = 0; i < nnotes; i++) {
        ImVec2 ns = ui::text_size(ui::F_HELP, notes[i]);
        ui::text(fg, ui::F_HELP, ImVec2((a.x + b.x - ns.x) * 0.5f, bb.y + 18 * k + (i + 1) * line_h + 10 * k),
                 ui::col::text_secondary, notes[i]);
    }
}
