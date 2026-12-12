#pragma once

#include <stddef.h>
#include <stdint.h>

#include "imgui.h"

// Runtime Nintendo Switch BOTW font loader (BFFNT inside Font_*.sbfarc).
// Reads strictly from the user's own RomFS at runtime — zero copyrighted font assets in repo.

bool botw_font_ready(void);
void botw_font_reload(void);

// Returns true if botw_font_ready() and every non-control UTF-8 glyph in [text, end) exists in the loaded BFFNT.
bool botw_font_has_glyphs(const char *text, const char *end = NULL);

// Measures single-line or multi-line (\n) text at target pixel height. Falls back to ImGui's active font if not ready.
ImVec2 botw_font_calc_size(float height_px, const char *text, const char *end = NULL, float tracking_px = 0.0f);

// Returns the end pointer for one wrapped line fitting within max_width_px (matching ImFont::CalcWordWrapPositionA).
const char *botw_font_word_wrap(float height_px, const char *text, const char *end, float max_width_px);

// Draws text at pos with optional drop shadow. Falls back cleanly to ImGui's active font if not ready or for missing glyphs.
void botw_font_draw_text(ImDrawList *dl, ImVec2 pos, float height_px, ImU32 col, const char *text,
                         bool drop_shadow = false, const char *end = NULL, float tracking_px = 0.0f,
                         float italic_shear = 0.0f, bool bold = false);

// Diagnostics: returns the loaded archive/font name, BNTX format code, glyph count, and sheet count.
void botw_font_get_info(char *name_out, size_t name_cap, uint32_t *bntx_fmt_out,
                        int *glyph_count_out, int *sheet_count_out);
