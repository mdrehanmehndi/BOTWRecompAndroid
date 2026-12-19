#pragma once

#include <stdbool.h>
#include <SDL3/SDL_events.h>
#include "imgui.h"

#ifdef __cplusplus
extern "C" {
#endif

// Draws the full-bleed l1.jpg frosted-glass GitHub Cloud Login screen.
// Returns true once the user has signed in or chosen "Play Offline".
bool cloud_ui_draw_login_screen(ImVec2 ds, float s);

// Draws the compact translucent Account & Cloud Status pill + popover in a floating overlay.
void cloud_ui_draw_account_pill(ImVec2 ds, float k, float top_y, float right_x, bool *out_open_login);

// Draws the frosted-glass Save Conflict Modal (or startup sync wait modal) in the launcher.
// Returns true if a modal is currently blocking game boot.
bool cloud_ui_draw_modals(ImVec2 ds, float k, bool wants_play, bool *out_proceed_play, bool *out_cancel_play);

// Unified SDL touch/mouse router for pill, popover, login card, and conflict modal.
bool cloud_ui_handle_event(const SDL_Event *e, ImVec2 ds, bool pill_visible,
                           bool login_screen_active, bool *out_open_login);

// Releases Vulkan ImTextureIDs before launcher ImGui context shutdown.
void cloud_ui_shutdown(void);

#ifdef __cplusplus
}
#endif
