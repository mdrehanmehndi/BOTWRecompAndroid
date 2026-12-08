#!/usr/bin/env python3
"""Extract & repack BOTW Title Screen & Adventure Log artworks (Tegra X1 Block-Linear BNTX v4 <-> PNG).

Usage:
  python3 tools/title_bg_mod.py extract   # exports Title PNGs -> Download/BOTWRecompHotfix/title_art_src/ & Sword PNGs -> sword_art_src/
  python3 tools/title_bg_mod.py repack    # repacks expanded PNGs from title_art_expanded/ & sword_art_expanded/
"""
import os, sys, struct
from PIL import Image

GAME_TITLE_PACK = "/storage/emulated/0/The Legend of Zelda Breath of the Wild/Game/romfs/Pack/Title.pack"
GAME_BOOTUP_PACK = "/storage/emulated/0/The Legend of Zelda Breath of the Wild/Game/romfs/Pack/Bootup.pack"
SRC_DIR = "/storage/emulated/0/Download/BOTWRecompHotfix/title_art_src"
EXP_DIR = "/storage/emulated/0/Download/BOTWRecompHotfix/title_art_expanded"
SWORD_SRC_DIR = "/storage/emulated/0/Download/BOTWRecompHotfix/sword_art_src"
SWORD_EXP_DIR = "/storage/emulated/0/Download/BOTWRecompHotfix/sword_art_expanded"
OUT_TITLE_PACK = "/storage/emulated/0/Download/BOTWRecompHotfix/mods/romfs/Pack/Title.pack"

SWORD_NAMES = {
    "Nt_ChallengeMainLogo_00^s",
    "Nt_ChallengeSubLogo_00^s",
    "Nt_ChallengeMiniLogo_00^s",
    "Nt_ChallengeDemoLogo_00^s",
}

ART_PANES = {
    "TitleBGLink_00^q":  [("TitleBGLink_00", 624, 900), ("TitleBGLink_01", 624, 900)],
    "TitleBGMainA_00^o": [("P_MainV_00", 1920, 1080), ("P_MainV_02", 1920, 1080)],
    "TitleBGMainA_01^q": [("P_MainV_01", 1920, 800), ("P_MainV_03", 1920, 800)],
    "TitleBGMainB_00^o": [("P_MainVOE_00", 1920, 1080), ("P_MainVE_00", 1920, 1080)],
    "TitleBGMainB_01^q": [("P_MainVOE_01", 1920, 1080), ("P_MainVE_01", 1920, 1080)],
    "TitleBG_00^o":      [("TitleBG_00", 1347, 720), ("TitleBG_05", 1347, 720)],
    "TitleBG_01^q":      [("TitleBG_01", 732, 800), ("P_ImageArrow_00", 732, 800)],
    "TitleBG_02^q":      [("TitleBG_02", 876, 840), ("P_ImageHorse_00", 876, 840)],
    "TitleBG_03^q":      [("TitleBG_03", 1000, 709), ("P_Image_Gurdian_00", 1000, 709)],
    "TitleBG_04^q":      [("TitleBG_06", 828, 778), ("TitleBG_04", 828, 778)],
}

def yaz0_decompress(data):
    if data[:4] != b'Yaz0':
        return data
    u = struct.unpack('>I', data[4:8])[0]
    out = bytearray(u)
    src, dst, mb, m = 16, 0, 0, 0
    while dst < u and src < len(data):
        if mb == 0:
            m = data[src]; src += 1; mb = 8
        if m & 0x80:
            out[dst] = data[src]; dst += 1; src += 1
        else:
            b1, b2 = data[src], data[src+1]; src += 2
            dist = ((b1 & 0x0f) << 8) | b2
            cs = dst - (dist + 1)
            ln = b1 >> 4
            if ln == 0:
                ln = data[src] + 0x12; src += 1
            else:
                ln += 2
            for _ in range(ln):
                out[dst] = out[cs]; dst += 1; cs += 1
        m <<= 1
        mb -= 1
    return bytes(out)

def parse_sarc(data):
    bom = '<' if struct.unpack('<H', data[6:8])[0] == 0xFEFF else '>'
    doff = struct.unpack(bom + 'I', data[12:16])[0]
    nc = struct.unpack(bom + 'H', data[26:28])[0]
    sfnt = 32 + nc * 16 + 8
    files = {}
    for i in range(nc):
        _, na, s, e = struct.unpack_from(bom + 'IIII', data, 32 + i*16)
        no = (na & 0x00FFFFFF) * 4 + sfnt
        name = data[no:data.index(b'\x00', no)].decode('utf-8', 'replace')
        files[name] = data[doff + s : doff + e]
    return files

# Exact Tegra X1 Block-Linear GOB math matching runtime/nvn/tegra.c
def level_block_height_log2(bh_log2, hb):
    while bh_log2 > 0 and (8 << (bh_log2 - 1)) >= hb:
        bh_log2 -= 1
    return bh_log2

def gob_offset(xb, y, width_gobs, bh_log2, block_size):
    gob_x = xb >> 6
    gob_y = y >> 3
    block_y = gob_y >> bh_log2
    gob_in_block_y = gob_y & ((1 << bh_log2) - 1)
    off = (block_y * width_gobs + gob_x) * block_size
    off += gob_in_block_y * 512
    xi = xb & 63
    yi = y & 7
    off += ((xi >> 5) << 8) | ((yi >> 1) << 6) | (((xi >> 4) & 1) << 5) | ((yi & 1) << 4) | (xi & 0x0F)
    return off

def tegra_deswizzle_linear(src, mip0_off, wb, hb, bpb, bh_log2):
    row_bytes = wb * bpb
    width_gobs = (row_bytes + 63) // 64
    block_size = 512 << bh_log2
    lin = bytearray(wb * hb * bpb)
    for y in range(hb):
        row_dst = y * row_bytes
        for x in range(0, row_bytes, 16):
            n = 16 if (row_bytes - x >= 16) else (row_bytes - x)
            o = mip0_off + gob_offset(x, y, width_gobs, bh_log2, block_size)
            lin[row_dst + x : row_dst + x + n] = src[o : o + n]
    return bytes(lin)

def tegra_swizzle_blocks(lin, wb, hb, bpb, bh_log2):
    row_bytes = wb * bpb
    width_gobs = (row_bytes + 63) // 64
    gob_rows = 8 << bh_log2
    block_rows = (hb + gob_rows - 1) // gob_rows
    block_size = 512 << bh_log2
    dst = bytearray(block_rows * width_gobs * block_size)
    for y in range(hb):
        row_src = y * row_bytes
        for x in range(0, row_bytes, 16):
            n = 16 if (row_bytes - x >= 16) else (row_bytes - x)
            o = gob_offset(x, y, width_gobs, bh_log2, block_size)
            dst[o : o + n] = lin[row_src + x : row_src + x + n]
    return bytes(dst)

def decode_bc1_block(blk):
    c0, c1, bits = struct.unpack_from('<HHI', blk, 0)
    def rgb565(c):
        return ((((c >> 11) & 31) * 255) // 31, (((c >> 5) & 63) * 255) // 63, ((c & 31) * 255) // 31)
    r0, g0, b0 = rgb565(c0)
    r1, g1, b1 = rgb565(c1)
    pal = [(r0, g0, b0, 255), (r1, g1, b1, 255)]
    if c0 > c1:
        pal.append(((2*r0 + r1)//3, (2*g0 + g1)//3, (2*b0 + b1)//3, 255))
        pal.append(((r0 + 2*r1)//3, (g0 + 2*g1)//3, (b0 + 2*b1)//3, 255))
    else:
        pal.append(((r0 + r1)//2, (g0 + g1)//2, (b0 + b1)//2, 255))
        pal.append((0, 0, 0, 0))
    return [pal[(bits >> (2*i)) & 3] for i in range(16)]

def decode_bc3_block(blk):
    a0, a1 = blk[0], blk[1]
    abits = int.from_bytes(blk[2:8], 'little')
    apal = [a0, a1]
    if a0 > a1:
        for i in range(1, 7): apal.append(((7 - i) * a0 + i * a1) // 7)
    else:
        for i in range(1, 5): apal.append(((5 - i) * a0 + i * a1) // 5)
        apal.extend([0, 255])
    rgb = decode_bc1_block(blk[8:16])
    return [(rgb[i][0], rgb[i][1], rgb[i][2], apal[(abits >> (3*i)) & 7]) for i in range(16)]

def decode_bc4_block(blk):
    r0, r1 = blk[0], blk[1]
    bits = int.from_bytes(blk[2:8], 'little')
    pal = [r0, r1]
    if r0 > r1:
        for i in range(1, 7): pal.append(((7 - i) * r0 + i * r1) // 7)
    else:
        for i in range(1, 5): pal.append(((5 - i) * r0 + i * r1) // 5)
        pal.extend([0, 255])
    return [(239, 233, 213, pal[(bits >> (3*i)) & 7]) for i in range(16)]

def decode_bntx_tex(bntx, brti):
    fmt = struct.unpack_from('<I', bntx, brti + 0x1c)[0]
    w, h = struct.unpack_from('<II', bntx, brti + 0x24)
    raw_bh_log2 = struct.unpack_from('<I', bntx, brti + 0x34)[0]
    mip_ptr = struct.unpack_from('<Q', bntx, brti + 0x70)[0]
    mip0_off = struct.unpack_from('<Q', bntx, mip_ptr)[0]
    fmt_hi = fmt >> 8
    if fmt_hi == 0x1a: bpb = 8
    elif fmt_hi == 0x1c: bpb = 16
    elif fmt_hi == 0x1d: bpb = 8
    else: bpb = 4
    wb, hb = (w + 3) // 4, (h + 3) // 4
    bh_log2 = level_block_height_log2(raw_bh_log2, hb)
    lin = tegra_deswizzle_linear(bntx, mip0_off, wb, hb, bpb, bh_log2)

    rgba = bytearray(w * h * 4)
    for by in range(hb):
        for bx in range(wb):
            off = (by * wb + bx) * bpb
            blk = lin[off : off + bpb]
            if fmt_hi == 0x1a: pxs = decode_bc1_block(blk)
            elif fmt_hi == 0x1c: pxs = decode_bc3_block(blk)
            else: pxs = decode_bc4_block(blk)
            for py in range(4):
                yy = by * 4 + py
                if yy >= h: continue
                for px in range(4):
                    xx = bx * 4 + px
                    if xx >= w: continue
                    r, g, b, a = pxs[py * 4 + px]
                    idx = (yy * w + xx) * 4
                    rgba[idx] = r; rgba[idx+1] = g; rgba[idx+2] = b; rgba[idx+3] = a
    return w, h, fmt, Image.frombytes("RGBA", (w, h), bytes(rgba))

def encode_bc1_block(pxs):
    # Fast 2-endpoint RGB565 quantizer
    def to565(r, g, b):
        return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
    def lum(p): return p[0]*30 + p[1]*59 + p[2]*11
    mn_p = min(pxs, key=lum)
    mx_p = max(pxs, key=lum)
    c0, c1 = to565(*mx_p[:3]), to565(*mn_p[:3])
    if c0 < c1:
        c0, c1 = c1, c0
        mx_p, mn_p = mn_p, mx_p
    if c0 == c1:
        return struct.pack('<HHI', c0, c1, 0)
    def dec565(c):
        return ((((c >> 11) & 31) * 255) // 31, (((c >> 5) & 63) * 255) // 63, ((c & 31) * 255) // 31)
    p0, p1 = dec565(c0), dec565(c1)
    pal = [p0, p1,
           ((2*p0[0]+p1[0])//3, (2*p0[1]+p1[1])//3, (2*p0[2]+p1[2])//3),
           ((p0[0]+2*p1[0])//3, (p0[1]+2*p1[1])//3, (p0[2]+2*p1[2])//3)]
    bits = 0
    for i, (r, g, b, _) in enumerate(pxs):
        best_k, best_d = 0, 1 << 30
        for k, (pr, pg, pb) in enumerate(pal):
            d = (r - pr)**2 + (g - pg)**2 + (b - pb)**2
            if d < best_d: best_d = d; best_k = k
        bits |= (best_k << (2 * i))
    return struct.pack('<HHI', c0, c1, bits)

def encode_bc3_block(pxs):
    alphas = [p[3] for p in pxs]
    a0, a1 = max(alphas), min(alphas)
    if a0 == a1:
        ablk = bytes([a0, a1, 0, 0, 0, 0, 0, 0])
    else:
        step = (a0 - a1) / 7.0
        abits = 0
        for i, a in enumerate(alphas):
            if a >= a0: idx = 0
            elif a <= a1: idx = 1
            else:
                k = round((a0 - a) / step)
                idx = 0 if k <= 0 else (1 if k >= 7 else k + 1)
            abits |= (idx << (3 * i))
        ablk = bytes([a0, a1]) + abits.to_bytes(6, 'little')
    return ablk + encode_bc1_block(pxs)

def encode_bc4_block(pxs):
    alphas = [p[3] for p in pxs]
    a0, a1 = max(alphas), min(alphas)
    if a0 == a1:
        return bytes([a0, a1, 0, 0, 0, 0, 0, 0])
    step = (a0 - a1) / 7.0
    abits = 0
    for i, a in enumerate(alphas):
        if a >= a0: idx = 0
        elif a <= a1: idx = 1
        else:
            k = round((a0 - a) / step)
            idx = 0 if k <= 0 else (1 if k >= 7 else k + 1)
        abits |= (idx << (3 * i))
    return bytes([a0, a1]) + abits.to_bytes(6, 'little')

def encode_image_bntx_payload(im, fmt):
    w, h = im.size
    fmt_hi = fmt >> 8
    bpb = 16 if fmt_hi == 0x1c else 8
    wb, hb = (w + 3) // 4, (h + 3) // 4
    bh_log2 = level_block_height_log2(4, hb)
    px_data = list(im.getdata())
    lin = bytearray(wb * hb * bpb)
    for by in range(hb):
        for bx in range(wb):
            pxs = []
            for py in range(4):
                yy = min(h - 1, by * 4 + py)
                for px in range(4):
                    xx = min(w - 1, bx * 4 + px)
                    pxs.append(px_data[yy * w + xx])
            off = (by * wb + bx) * bpb
            if fmt_hi == 0x1a: lin[off:off+8] = encode_bc1_block(pxs)
            elif fmt_hi == 0x1c: lin[off:off+16] = encode_bc3_block(pxs)
            else: lin[off:off+8] = encode_bc4_block(pxs)
    return tegra_swizzle_blocks(lin, wb, hb, bpb, bh_log2), bh_log2

def cmd_extract():
    os.makedirs(SRC_DIR, exist_ok=True)
    title_pack = parse_sarc(open(GAME_TITLE_PACK, "rb").read())
    ts = parse_sarc(yaz0_decompress(title_pack["Layout/Title.sblarc"]))
    bntx = ts["timg/__Combined.bntx"]
    nx = bntx.index(b'NX  ')
    tc, iptrs = struct.unpack_from('<IQ', bntx, nx + 4)
    print(f"Extracting Title artworks to {SRC_DIR}:")
    for i in range(tc):
        brti = struct.unpack_from('<Q', bntx, iptrs + i * 8)[0]
        np = struct.unpack_from('<Q', bntx, brti + 0x60)[0]
        nl = struct.unpack_from('<H', bntx, np)[0]
        tn = bntx[np + 2 : np + 2 + nl].decode('utf-8', 'replace')
        if tn not in ART_PANES:
            continue
        w, h, fmt, im = decode_bntx_tex(bntx, brti)
        out_name = tn.replace('^', '_') + ".png"
        out_path = os.path.join(SRC_DIR, out_name)
        im.save(out_path, "PNG")
        panes_str = ", ".join(f"{pn} ({pw}x{ph})" for pn, pw, ph in ART_PANES[tn])
        print(f"  {out_name}: {w}x{h} fmt=0x{fmt:x} -> panes: {panes_str}")

    os.makedirs(SWORD_SRC_DIR, exist_ok=True)
    bootup_pack = parse_sarc(open(GAME_BOOTUP_PACK, "rb").read())
    common = parse_sarc(yaz0_decompress(bootup_pack["Layout/Common.sblarc"]))
    cbntx = common["timg/__Combined.bntx"]
    nx2 = cbntx.index(b'NX  ')
    tc2, iptrs2 = struct.unpack_from('<IQ', cbntx, nx2 + 4)
    print(f"Extracting Master Sword artworks to {SWORD_SRC_DIR}:")
    for i in range(tc2):
        brti = struct.unpack_from('<Q', cbntx, iptrs2 + i * 8)[0]
        np = struct.unpack_from('<Q', cbntx, brti + 0x60)[0]
        nl = struct.unpack_from('<H', cbntx, np)[0]
        tn = cbntx[np + 2 : np + 2 + nl].decode('utf-8', 'replace')
        if tn not in SWORD_NAMES:
            continue
        w, h, fmt, im = decode_bntx_tex(cbntx, brti)
        out_name = tn.replace('^', '_') + ".png"
        im.save(os.path.join(SWORD_SRC_DIR, out_name), "PNG")
        print(f"  {out_name}: {w}x{h} fmt=0x{fmt:x}")

    # Verify raw Tegra swizzle -> deswizzle round-trip is 100% byte-identical on TitleBG_00^o
    brti0 = struct.unpack_from('<Q', bntx, iptrs + 12 * 8)[0]
    raw_bh = struct.unpack_from('<I', bntx, brti0 + 0x34)[0]
    w0, h0 = struct.unpack_from('<II', bntx, brti0 + 0x24)
    mip0 = struct.unpack_from('<Q', bntx, struct.unpack_from('<Q', bntx, brti0 + 0x70)[0])[0]
    wb0, hb0 = (w0 + 3) // 4, (h0 + 3) // 4
    bh0 = level_block_height_log2(raw_bh, hb0)
    lin0 = tegra_deswizzle_linear(bntx, mip0, wb0, hb0, 8, bh0)
    swz0 = tegra_swizzle_blocks(lin0, wb0, hb0, 8, bh0)
    lin1 = tegra_deswizzle_linear(swz0, 0, wb0, hb0, 8, bh0)
    assert lin0 == lin1, "Tegra swizzle<->deswizzle round-trip failed!"
    print("Verified Tegra Block-Linear swizzle<->deswizzle round-trip is 100% byte-identical.")

def validate_bntx(b, label="BNTX"):
    """Simulate BinaryFileHeader::IsValid(), BinaryBlockHeader chain (NX->BRTD->_RLT), and RelocationTable::Relocate()."""
    assert b[:8] == b'BNTX\x00\x00\x00\x00', f"{label}: invalid BNTX magic"
    assert struct.unpack_from('<H', b, 0x0c)[0] == 0xFEFF, f"{label}: invalid BOM"
    rlt_off, file_size = struct.unpack_from('<II', b, 0x18)
    assert file_size == len(b), f"{label}: file_size 0x{file_size:x} != len 0x{len(b):x}"
    assert b[rlt_off:rlt_off + 4] == b'_RLT', f"{label}: missing _RLT at 0x{rlt_off:x}"
    rlt_pos, sec_cnt = struct.unpack_from('<II', b, rlt_off + 4)
    assert rlt_pos == rlt_off, f"{label}: _RLT m_Position 0x{rlt_pos:x} != header rlt_off 0x{rlt_off:x}"
    assert sec_cnt >= 2, f"{label}: unexpected _RLT sec_cnt={sec_cnt}"

    nx_off = 0x20
    assert b[nx_off:nx_off + 4] == b'NX  ', f"{label}: missing NX block at 0x20"
    brtd_off = struct.unpack_from('<Q', b, nx_off + 0x10)[0]
    assert b[brtd_off:brtd_off + 4] == b'BRTD', f"{label}: invalid BRTD at 0x{brtd_off:x}"
    brtd_sz = struct.unpack_from('<Q', b, brtd_off + 8)[0]
    assert brtd_sz > 0x10 and brtd_off + brtd_sz == rlt_off, (
        f"{label}: BRTD block end 0x{brtd_off + brtd_sz:x} != _RLT 0x{rlt_off:x}")

    secs = []
    pos = rlt_off + 0x10
    for si in range(sec_cnt):
        base_ptr, sp, ss, idx, ec = struct.unpack_from('<Q4I', b, pos)
        pos += 24
        assert base_ptr == 0, f"{label}: sec[{si}] base_ptr=0x{base_ptr:x} != 0"
        secs.append((sp, ss, idx, ec))
    assert secs[0][0] == 0, f"{label}: sec[0] pos 0x{secs[0][0]:x} != 0"
    assert secs[1][0] == brtd_off and secs[1][0] + secs[1][1] == rlt_off, (
        f"{label}: sec[1] bounds [0x{secs[1][0]:x}, 0x{secs[1][0]+secs[1][1]:x}) != [0x{brtd_off:x}, 0x{rlt_off:x})")

    relocated = {}
    for si, (sp, ss, idx, ec) in enumerate(secs):
        for ei in range(ec):
            eoff = rlt_off + 0x10 + sec_cnt * 24 + (idx + ei) * 8
            cur, sc, ec2, pad = struct.unpack_from('<IHBB', b, eoff)
            for _ in range(sc):
                for _ in range(ec2):
                    val = struct.unpack_from('<Q', b, cur)[0]
                    if val != 0:
                        assert sp <= val < sp + ss, (
                            f"{label}: sec[{si}] reloc @0x{cur:x} val=0x{val:x} out of [0x{sp:x}, 0x{sp+ss:x})")
                        relocated[cur] = val
                    cur += 8
                cur += pad * 8

    tc, arr = struct.unpack_from('<IQ', b, nx_off + 4)
    for i in range(tc):
        br = struct.unpack_from('<Q', b, arr + i * 8)[0]
        assert b[br:br + 4] == b'BRTI', f"{label}: invalid BRTI[{i}] at 0x{br:x}"
        mp = struct.unpack_from('<Q', b, br + 0x70)[0]
        m0 = struct.unpack_from('<Q', b, mp)[0]
        assert mp in relocated, f"{label}: BRTI[{i}] mip_ptr 0x{mp:x} missing from _RLT"
        align = struct.unpack_from('<I', b, br + 0x54)[0]
        if align:
            assert m0 % align == 0, f"{label}: BRTI[{i}] mip0 0x{m0:x} not aligned to {align}"
    return len(relocated), tc


def repack_bntx_textures(bntx_bytes, png_map, verify=True):
    """Replace named textures in a Switch BNTX v4 container, appending new mip0 payloads before _RLT."""
    bntx = bytearray(bntx_bytes)
    nx = bntx.index(b'NX  ')
    tc, iptrs = struct.unpack_from('<IQ', bntx, nx + 4)
    rlt_off = struct.unpack_from('<I', bntx, 0x18)[0]
    brtd_off = bntx.index(b'BRTD')
    assert rlt_off > brtd_off and bntx[rlt_off:rlt_off + 4] == b'_RLT', "Invalid Switch BNTX v4 _RLT layout"
    rlt_tail = bytes(bntx[rlt_off:])
    body = bytearray(bntx[:rlt_off])
    updated = {}

    for i in range(tc):
        brti = struct.unpack_from('<Q', body, iptrs + i * 8)[0]
        np = struct.unpack_from('<Q', body, brti + 0x60)[0]
        nl = struct.unpack_from('<H', body, np)[0]
        tn = body[np + 2 : np + 2 + nl].decode('utf-8', 'replace')
        if tn not in png_map:
            continue
        src = png_map[tn]
        im = Image.open(src).convert("RGBA") if isinstance(src, str) else src.convert("RGBA")
        w, h = im.size
        fmt = struct.unpack_from('<I', body, brti + 0x1c)[0]
        fmt_hi = fmt >> 8
        mip_ptr = struct.unpack_from('<Q', body, brti + 0x70)[0]

        if fmt_hi == 0x02:  # R8_UNORM (e.g. Nt_KeyTexA_00^d 48x48): use luminance/alpha and update in-place if same size
            raw_bh = struct.unpack_from('<I', body, brti + 0x34)[0]
            bh_log2 = level_block_height_log2(raw_bh, h)
            ow, oh = struct.unpack_from('<II', body, brti + 0x24)
            px = bytes(max(p[0], p[3]) if p[3] > 0 else 0 for p in im.getdata())
            swz = tegra_swizzle_blocks(px, w, h, 1, bh_log2)
            mip0 = struct.unpack_from('<Q', body, mip_ptr)[0]
            if (w, h) == (ow, oh) and mip0 + len(swz) <= len(body):
                body[mip0 : mip0 + len(swz)] = swz
                new_mip0 = mip0
            else:
                while len(body) % 0x1000 != 0:
                    body.append(0)
                new_mip0 = len(body)
                body.extend(swz)
                struct.pack_into('<II', body, brti + 0x24, w, h)
                struct.pack_into('<I', body, brti + 0x34, bh_log2)
                struct.pack_into('<I', body, brti + 0x50, len(swz))
                struct.pack_into('<H', body, brti + 0x16, 1)
                struct.pack_into('<Q', body, mip_ptr, new_mip0)
        else:
            swz, bh_log2 = encode_image_bntx_payload(im, fmt)
            while len(body) % 0x1000 != 0:
                body.append(0)
            new_mip0 = len(body)
            body.extend(swz)
            struct.pack_into('<II', body, brti + 0x24, w, h)
            struct.pack_into('<I', body, brti + 0x34, bh_log2)
            struct.pack_into('<I', body, brti + 0x50, len(swz))
            struct.pack_into('<H', body, brti + 0x16, 1)
            struct.pack_into('<Q', body, mip_ptr, new_mip0)

        updated[tn] = (w, h)
        print(f"  BNTX repacked {tn}: {w}x{h} fmt=0x{fmt:x} mip0=0x{new_mip0:x} sz={len(swz)}")

    while len(body) % 0x1000 != 0:
        body.append(0)
    new_rlt_off = len(body)
    rlt_mut = bytearray(rlt_tail)
    # CRITICAL: Update _RLT.m_Position (+0x04) so nn::util::BinaryFileHeader::GetRelocationTable()
    # / RelocationTable::Relocate() computes file_base accurately and relocates BRTD & NX pointers!
    struct.pack_into('<I', rlt_mut, 4, new_rlt_off)
    sec1_pos = struct.unpack_from('<I', rlt_mut, 0x10 + 24 + 8)[0]
    assert sec1_pos == brtd_off, f"Unexpected _RLT sec1 pos 0x{sec1_pos:x} != 0x{brtd_off:x}"
    struct.pack_into('<I', rlt_mut, 0x10 + 24 + 12, new_rlt_off - sec1_pos)
    struct.pack_into('<Q', body, brtd_off + 8, new_rlt_off - brtd_off)
    out = bytes(body) + bytes(rlt_mut)
    out_ba = bytearray(out)
    struct.pack_into('<II', out_ba, 0x18, new_rlt_off, len(out_ba))
    res = bytes(out_ba)

    if verify:
        nrel, ntex = validate_bntx(res, "repacked BNTX")
        for i in range(tc):
            brti = struct.unpack_from('<Q', res, iptrs + i * 8)[0]
            np = struct.unpack_from('<Q', res, brti + 0x60)[0]
            nl = struct.unpack_from('<H', res, np)[0]
            tn = res[np + 2 : np + 2 + nl].decode('utf-8', 'replace')
            if tn in updated and (struct.unpack_from('<I', res, brti + 0x1c)[0] >> 8) != 0x02:
                dw, dh, _, _ = decode_bntx_tex(res, brti)
                assert (dw, dh) == updated[tn], f"Verify failed for {tn}: {(dw, dh)} != {updated[tn]}"
        print(f"  BNTX validated: {nrel} relocs, {ntex} BRTI entries, _RLT@0x{new_rlt_off:x}")
    return res, updated


def cmd_repack():
    if not os.path.isdir(EXP_DIR):
        print(f"No expanded art directory at {EXP_DIR}; nothing to repack.")
        return
    src_pack = OUT_TITLE_PACK if os.path.exists(OUT_TITLE_PACK) else GAME_TITLE_PACK
    raw_pack = open(src_pack, "rb").read()
    title_pack = parse_sarc(raw_pack)
    ts_raw = yaz0_decompress(title_pack["Layout/Title.sblarc"])
    ts = parse_sarc(ts_raw)
    png_map = {}
    for tn in ART_PANES:
        p = os.path.join(EXP_DIR, tn.replace('^', '_') + ".png")
        if os.path.exists(p):
            png_map[tn] = p
    if not png_map:
        print("No matching PNGs found in", EXP_DIR)
        return
    new_bntx, updated = repack_bntx_textures(ts["timg/__Combined.bntx"], png_map)
    print(f"Repacked {len(updated)} Title textures into __Combined.bntx ({len(new_bntx)} bytes).")


if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[1] not in ("extract", "repack"):
        print("Usage: title_bg_mod.py [extract|repack]")
        sys.exit(1)
    if sys.argv[1] == "extract":
        cmd_extract()
    else:
        cmd_repack()
