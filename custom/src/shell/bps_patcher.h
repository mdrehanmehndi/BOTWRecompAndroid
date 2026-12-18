#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bnp.h"

#ifdef __cplusplus
extern "C" {
#endif

// Applies a BPS1 binary patch in memory. Returns malloc'd output buffer (caller frees), or NULL on error.
uint8_t *bps_apply(const uint8_t *src, size_t src_len, const uint8_t *pat, size_t pat_len, size_t *out_len);

// Applies the bundled in-game UI .bps patches (RSTB, Font_US, Bootup, Bootup_USen, Title_tall, Title_wide) for BOTW v1.9.0
// into mods/romfs/ so they overlay via v0.8.2-beta's fast RomFS overlay without hurting arena indexing.
void bps_apply_bundled_ui_patches(BnpRead read, void *ud, bool enabled);
bool bps_bundled_ui_patches_ok(void);
int bps_title_pack_tier(void);
void bps_patcher_reset(void);

#ifdef __cplusplus
}
#endif
