#!/usr/bin/env python3
"""Extract & repack BOTW Title Screen artworks (BC1_SRGB / BC3_SRGB BNTX v4 <-> lossless PNG).

Usage:
  python3 tools/title_bg_mod.py extract   # exports Title artworks -> Download/BOTWRecompHotfix/title_art_src/
  python3 tools/title_bg_mod.py repack    # repacks expanded PNGs from Download/BOTWRecompHotfix/title_art_expanded/ -> mods/romfs/Pack/Title.pack
"""
import os, sys, struct
from PIL import Image

GAME_TITLE_PACK = "/storage/emulated/0/The Legend of Zelda Breath of the Wild/Game/romfs/Pack/Title.pack"
SRC_DIR = "/storage/emulated/0/Download/BOTWRecompHotfix/title_art_src"
EXP_DIR = "/storage/emulated/0/Download/BOTWRecompHotfix/title_art_expanded"
OUT_TITLE_PACK = "/storage/emulated/0/Download/BOTWRecompHotfix/mods/romfs/Pack/Title.pack"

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

def tegra_gob_addr(x_bytes, y, width_bytes, bh_gobs):
    gob_x = x_bytes // 64
    gob_y = y // 8
    gobs_per_row = (width_bytes + 63) // 64
    block_y = gob_y // bh_gobs
    gob_in_block_y = gob_y % bh_gobs
    gob_off = ((block_y * gobs_per_row + gob_x) * bh_gobs + gob_in_block_y) * 512
    xb = x_bytes % 64
    yb = y % 8
    return gob_off + (((xb & 0x20) << 3) | ((yb & 0x06) << 5) | ((xb & 0x10) << 2) | ((yb & 0x01) << 4) | (xb & 0x0f))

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
        pal.append(((r0 + r1)//2, (g0 + r1*0 + g1)//2, (b0 + b1)//2, 255))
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

def decode_bntx_tex(bntx, brti):
    fmt = struct.unpack_from('<I', bntx, brti + 0x1c)[0]
    w, h = struct.unpack_from('<II', bntx, brti + 0x24)
    mip_ptr = struct.unpack_from('<Q', bntx, brti + 0x70)[0]
    mip0_off = struct.unpack_from('<Q', bntx, mip_ptr)[0]
    bpb = 8 if (fmt >> 8) == 0x1a else 16
    bw, bh = (w + 3) // 4, (h + 3) // 4
    w_bytes = bw * bpb
    gobs_y = (bh + 7) // 8
    bh_gobs = 1
    while bh_gobs < 16 and bh_gobs < gobs_y:
        bh_gobs *= 2

    rgba = bytearray(w * h * 4)
    for by in range(bh):
        for bx in range(bw):
            off = mip0_off + tegra_gob_addr(bx * bpb, by, w_bytes, bh_gobs)
            blk = bntx[off : off + bpb]
            pxs = decode_bc1_block(blk) if bpb == 8 else decode_bc3_block(blk)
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

def cmd_repack():
    if not os.path.isdir(EXP_DIR):
        print(f"No expanded art directory at {EXP_DIR}; nothing to repack.")
        return
    # Load existing Title.pack (from mods/romfs if present, else stock)
    src_pack = OUT_TITLE_PACK if os.path.exists(OUT_TITLE_PACK) else GAME_TITLE_PACK
    raw_pack = open(src_pack, "rb").read()
    title_pack = parse_sarc(raw_pack)
    ts_raw = yaz0_decompress(title_pack["Layout/Title.sblarc"])
    ts = parse_sarc(ts_raw)
    bntx = bytearray(ts["timg/__Combined.bntx"])
    nx = bntx.index(b'NX  ')
    tc, iptrs = struct.unpack_from('<IQ', bntx, nx + 4)
    changed = False
    pane_updates = {}

    for i in range(tc):
        brti = struct.unpack_from('<Q', bntx, iptrs + i * 8)[0]
        np = struct.unpack_from('<Q', bntx, brti + 0x60)[0]
        nl = struct.unpack_from('<H', bntx, np)[0]
        tn = bntx[np + 2 : np + 2 + nl].decode('utf-8', 'replace')
        if tn not in ART_PANES:
            continue
        png_path = os.path.join(EXP_DIR, tn.replace('^', '_') + ".png")
        if not os.path.exists(png_path):
            continue
        im = Image.open(png_path).convert("RGBA")
        w, h = im.size
        fmt = struct.unpack_from('<I', bntx, brti + 0x1c)[0]
        bpb = 8 if (fmt >> 8) == 0x1a else 16
        bw, bh = (w + 3) // 4, (h + 3) // 4
        w_bytes = bw * bpb
        gobs_y = (bh + 7) // 8
        bh_gobs = 1
        while bh_gobs < 16 and bh_gobs < gobs_y:
            bh_gobs *= 2
        gobs_per_row = (w_bytes + 63) // 64
        block_rows = (gobs_y + bh_gobs - 1) // bh_gobs
        tex_sz = block_rows * bh_gobs * gobs_per_row * 512
        tex_buf = bytearray(tex_sz)
        px_data = list(im.getdata())
        for by in range(bh):
            for bx in range(bw):
                pxs = []
                for py in range(4):
                    yy = min(h - 1, by * 4 + py)
                    for px in range(4):
                        xx = min(w - 1, bx * 4 + px)
                        pxs.append(px_data[yy * w + xx])
                off = tegra_gob_addr(bx * bpb, by, w_bytes, bh_gobs)
                tex_buf[off : off + bpb] = encode_bc1_block(pxs) if bpb == 8 else encode_bc3_block(pxs)

        while len(bntx) % 0x1000 != 0:
            bntx.append(0)
        new_mip0 = len(bntx)
        bntx.extend(tex_buf)
        struct.pack_into('<II', bntx, brti + 0x24, w, h)
        struct.pack_into('<H', bntx, brti + 0x16, 1)
        mip_ptr = struct.unpack_from('<Q', bntx, brti + 0x70)[0]
        struct.pack_into('<Q', bntx, mip_ptr, new_mip0)
        for pn, pw, ph in ART_PANES[tn]:
            pane_updates[pn] = (float(w), float(h))
        changed = True
        print(f"  Repacked {tn}: {w}x{h} (+{tex_sz} bytes)")

    if not changed:
        print("No matching PNGs found in", EXP_DIR)
        return
    brtd = bntx.index(b'BRTD')
    struct.pack_into('<Q', bntx, brtd + 8, len(bntx) - brtd)
    struct.pack_into('<I', bntx, 0x1c, len(bntx))
    print("BNTX updated; run build_mods_romfs.py or rebuild Title.sblarc/Title.pack with updated Title_00.bflyt.")

if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[1] not in ("extract", "repack"):
        print("Usage: title_bg_mod.py [extract|repack]")
        sys.exit(1)
    if sys.argv[1] == "extract":
        cmd_extract()
    else:
        cmd_repack()
