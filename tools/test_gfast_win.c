// Host/Bionic unit tests for placed-heap GMap window calculation (runtime/nvn/vulkan/gfast_win.h).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvn/vulkan/gfast_win.h"

int main(void) {
    enum { GMAP_MAX = 32 };
    uint32_t tab[(GMAP_MAX + 1) * 4];
    uint64_t base = 0xdeadbeefull, reach = 0xdeadbeefull;
    const uint64_t GB = 1024ull << 20;
    const uint64_t MB = 1024ull << 10;
    const uint64_t GMEM = 3120ull * MB;
    const uint64_t MAX_R = (2ull * GB) - 4ull;  // 0x7ffffffc (2048 MB - 4, 2 GB Adreno storage limit)

    // 1. Empty ranges anchor window cleanly at 0 with full_reach.
    memset(tab, 0xaa, sizeof tab);
    assert(gfast_win_build(NULL, 0, GMEM, MAX_R, 256, GMAP_MAX, tab, &base, &reach) == 0);
    assert(base == 0 && reach == (MAX_R & ~3ull) && tab[GMAP_MAX * 4] == 0);

    // 2. sbuf + ubuf entirely above 2 GB (exact H.2 nn::vfx rain compute scenario: ~2399-2533 MB).
    const GfastWinRange hi_ranges[] = {
        {2399ull * MB, 2401ull * MB},
        {2423ull * MB, 2424ull * MB},
        {2533ull * MB, 2534ull * MB},
    };
    memset(tab, 0, sizeof tab);
    assert(gfast_win_build(hi_ranges, 3, GMEM, MAX_R, 256, GMAP_MAX, tab, &base, &reach) == 3);
    assert(base == 2399ull * MB);
    assert(reach == GMEM - base);
    assert(tab[GMAP_MAX * 4] == 3);
    assert(tab[0] == (uint32_t)(2399ull * MB) && tab[1] == (uint32_t)(2ull * MB) && tab[2] == 0);
    assert(tab[4] == (uint32_t)(2423ull * MB) && tab[5] == (uint32_t)(1ull * MB) &&
           tab[6] == (uint32_t)((24ull * MB) >> 2));
    assert(tab[8] == (uint32_t)(2533ull * MB) && tab[9] == (uint32_t)(1ull * MB) &&
           tab[10] == (uint32_t)((134ull * MB) >> 2));

    // 3. Split span across maxStorageBufferRange: 100 MB (covered by gmem_) + 2423 MB + 2533 MB.
    // Window must shift to 2423 MB instead of dropping 2423/2533 MB!
    const GfastWinRange split_ranges[] = {
        {100ull * MB, 101ull * MB},
        {2423ull * MB, 2424ull * MB},
        {2533ull * MB, 2534ull * MB},
    };
    memset(tab, 0, sizeof tab);
    assert(gfast_win_build(split_ranges, 3, GMEM, MAX_R, 256, GMAP_MAX, tab, &base, &reach) == 2);
    assert(base == 2423ull * MB);
    assert(reach == GMEM - base);
    assert(tab[GMAP_MAX * 4] == 2);
    assert(tab[0] == (uint32_t)(2423ull * MB) && tab[2] == 0);
    assert(tab[4] == (uint32_t)(2533ull * MB) && tab[6] == (uint32_t)((110ull * MB) >> 2));

    // 4. Range straddling maxStorageBufferRange (2046-2049 MB) + low range + tail range (3100-3101 MB).
    // Window must anchor at the straddling range so both straddler and tail are mapped.
    const GfastWinRange straddle_ranges[] = {
        {64ull * MB, 65ull * MB},
        {2046ull * MB, 2049ull * MB},
        {3100ull * MB, 3101ull * MB},
    };
    memset(tab, 0, sizeof tab);
    assert(gfast_win_build(straddle_ranges, 3, GMEM, MAX_R, 256, GMAP_MAX, tab, &base, &reach) == 2);
    assert(base == 2046ull * MB);
    assert(reach == GMEM - base);
    assert(tab[0] == (uint32_t)(2046ull * MB) && tab[1] == (uint32_t)(3ull * MB) && tab[2] == 0);
    assert(tab[4] == (uint32_t)(3100ull * MB) && tab[5] == (uint32_t)(1ull * MB) &&
           tab[6] == (uint32_t)((1054ull * MB) >> 2));

    // 5. Coarse 64 KB minStorageBufferOffsetAlignment rounding.
    const GfastWinRange unaligned_ranges[] = {
        {2400ull * MB + 4096ull, 2400ull * MB + 8192ull},
        {2401ull * MB, 2401ull * MB + 4096ull},
    };
    memset(tab, 0, sizeof tab);
    assert(gfast_win_build(unaligned_ranges, 2, GMEM, MAX_R, 65536, GMAP_MAX, tab, &base, &reach) == 2);
    assert(base == 2400ull * MB);
    assert(tab[0] == (uint32_t)(2400ull * MB + 4096ull));
    assert(tab[2] == (uint32_t)(4096ull >> 2));

    // 6. More merged ranges than GMAP_MAX: reject partial window (return 0) so caller falls back to gfast_buf copy.
    GfastWinRange many[40];
    for (int i = 0; i < 40; i++) {
        many[i].lo = 2300ull * MB + (uint64_t)i * 65536ull;
        many[i].hi = many[i].lo + 4096ull;
    }
    memset(tab, 0xaa, sizeof tab);
    assert(gfast_win_build(many, 40, GMEM, MAX_R, 256, GMAP_MAX, tab, &base, &reach) == 0);
    assert(base == 0 && reach == (MAX_R & ~3ull) && tab[GMAP_MAX * 4] == 0);

    // 7. Tail range beyond win_reach on smaller maxStorageBufferRange (e.g. 1 GB limit): reject partial window -> return 0.
    const GfastWinRange wide_hi[] = {
        {1500ull * MB, 1502ull * MB},
        {2800ull * MB, 2802ull * MB},
    };
    memset(tab, 0xaa, sizeof tab);
    assert(gfast_win_build(wide_hi, 2, GMEM, 1024ull * MB, 256, GMAP_MAX, tab, &base, &reach) == 0);
    assert(base == 0 && reach == 1024ull * MB && tab[GMAP_MAX * 4] == 0);

    // 8. Diagnostic reason codes on gfast_win_build_ex() for Adreno 750 (128 MB maxStorageBufferRange).
    int reason = -1;
    const GfastWinRange a750_span[] = {
        {2400ull * MB, 2401ull * MB},
        {2600ull * MB, 2601ull * MB},
    };
    memset(tab, 0, sizeof tab);
    assert(gfast_win_build_ex(a750_span, 2, GMEM, 128ull * MB, 4, GMAP_MAX, tab, &base, &reach, &reason) == 0);
    assert(reason == 3); // span > win_reach (128 MB)

    reason = -1;
    assert(gfast_win_build_ex(many, 40, GMEM, MAX_R, 256, GMAP_MAX, tab, &base, &reach, &reason) == 0);
    assert(reason == 2); // GMAP_MAX exceeded

    // 9. Fallback gfast_copy_build(): read-only UBO ranges stay writable=false while sbuf stays writable=true.
    const GfastCopyRange cp_in[] = {
        {2400ull * MB, 2400ull * MB + 65536ull, true},  // sbuf (copy back)
        {2600ull * MB, 2600ull * MB + 4096ull,  false}, // ubuf (read-only: NEVER copy back)
    };
    GfastCopyOp ops[GMAP_MAX];
    uint64_t bytes = 0;
    memset(tab, 0, sizeof tab);
    assert(gfast_copy_build(cp_in, 2, 32ull * MB, GMAP_MAX, tab, ops, &bytes) == 2);
    assert(ops[0].writable == true && ops[0].dst_off == 0 && ops[0].size == 65536ull);
    assert(ops[1].writable == false && ops[1].dst_off == 65536ull && ops[1].size == 4096ull);
    assert(tab[GMAP_MAX * 4] == 2);
    assert(tab[4] == (uint32_t)(2600ull * MB) && tab[6] == (uint32_t)(65536ull >> 2));
    assert(bytes == 65536ull + 4096ull);

    printf("test_gfast_win: all tests passed!\n");
    return 0;
}
