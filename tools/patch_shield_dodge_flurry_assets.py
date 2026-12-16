#!/usr/bin/env python3
"""
Patch Font_US.sbfarc, Bootup.pack (Nt_KeyTexY_00^d), Bootup_USen.pack (context-aware
Shield Lock vs Normal Shield vs Sword/Joystick tips & Shield Surfing tip), and RSTB.
Reads cleanly from .pre_flurry_bak backups (created on first run) so it is idempotent.
"""
import math
import os
import shutil
import struct
import subprocess
import tempfile
import zlib
import numpy as np
from PIL import Image, ImageDraw

HOME      = os.path.expanduser("~")
MOD_ROMFS = "/storage/emulated/0/Download/BOTWRecompHotfix/mods/romfs"
UI_ASSETS = "/storage/emulated/0/Download/BOTWRecompHotfix/ui_assets"
PREVIEW   = "/storage/emulated/0/Download/EXTERNAL_FONT_SHIELD_FLURRY.png"
DEC       = os.path.join(HOME, "botw_dec")
ENC       = os.path.join(HOME, "bffnt_tool")


def yaz0_dec(raw: bytes) -> bytes:
    if raw[:4] != b"Yaz0":
        return raw
    with tempfile.TemporaryDirectory() as td:
        pin, pout = f"{td}/in.sz", f"{td}/out.bin"
        open(pin, "wb").write(raw)
        p = subprocess.Popen([DEC], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        p.stdin.write(f"YAZ0 {pin}\t{pout}\n")
        p.stdin.flush()
        assert p.stdout.readline().strip() == "OK"
        p.stdin.close()
        p.wait()
        return open(pout, "rb").read()


def yaz0_enc(raw: bytes) -> bytes:
    with tempfile.TemporaryDirectory() as td:
        pin, pout = f"{td}/in.bin", f"{td}/out.sz"
        open(pin, "wb").write(raw)
        subprocess.run([ENC, "yaz0enc", pin, pout], check=True)
        return open(pout, "rb").read()


def parse_sarc(raw: bytes):
    raw = yaz0_dec(raw)
    e = "<" if raw[6:8] == b"\xff\xfe" else ">"
    hl = struct.unpack_from(e + "H", raw, 4)[0]
    doff = struct.unpack_from(e + "I", raw, 12)[0]
    sh, cnt = struct.unpack_from(e + "HH", raw, hl + 4)
    nodes = hl + sh
    sfnt = nodes + cnt * 16
    nb = sfnt + struct.unpack_from(e + "H", raw, sfnt + 4)[0]
    entries = []
    for i in range(cnt):
        hsh, fl, st, ed = struct.unpack_from(e + "IIII", raw, nodes + i * 16)
        if fl & 0x01000000:
            no = nb + (fl & 0xFFFFFF) * 4
            nm = raw[no:raw.find(b"\x00", no)].decode("utf-8", "replace")
        else:
            nm = f"unnamed_{i}_{hsh:08x}"
        entries.append((nm, raw[doff + st:doff + ed]))
    return e, entries


def align_up(v: int, a: int) -> int:
    return (v + a - 1) & ~(a - 1)


def data_align_for(name: str, blob: bytes) -> int:
    if blob[:4] == b"BNTX" or name.endswith(".bntx"):
        return 0x1000
    if blob[:4] in (b"FFNT", b"SARC", b"Yaz0"):
        return 0x100
    return 0x80


def build_sarc(entries, e: str = "<") -> bytes:
    # Sort by SARC hash as required by Nintendo SARC lookups
    def sarc_hash(s: str) -> int:
        h = 0
        for ch in s.encode("utf-8"):
            h = (h * 137 + ch) & 0xFFFFFFFF
        return h

    items = sorted(entries, key=lambda kv: sarc_hash(kv[0]))
    sfnt_buf = bytearray()
    name_offs = []
    for nm, _ in items:
        assert len(sfnt_buf) % 4 == 0
        name_offs.append(len(sfnt_buf) // 4)
        sfnt_buf += nm.encode("utf-8") + b"\x00"
        while len(sfnt_buf) % 4 != 0:
            sfnt_buf += b"\x00"

    hdr_sz = 0x14 + 0x0C + len(items) * 16 + 0x08 + len(sfnt_buf)
    first_align = data_align_for(items[0][0], items[0][1]) if items else 0x80
    data_start = align_up(hdr_sz, max(0x100, first_align))

    data_buf = bytearray()
    nodes_buf = bytearray()
    for (nm, blob), noff in zip(items, name_offs):
        al = data_align_for(nm, blob)
        pad = align_up(len(data_buf), al) - len(data_buf)
        data_buf += b"\x00" * pad
        st = len(data_buf)
        data_buf += blob
        ed = len(data_buf)
        nodes_buf += struct.pack(e + "IIII", sarc_hash(nm), 0x01000000 | noff, st, ed)

    total_sz = data_start + len(data_buf)
    bom = 0xFEFF if e == "<" else 0xFFFE
    out = bytearray()
    out += b"SARC"
    out += struct.pack(e + "HHIII", 0x14, bom, total_sz, data_start, 0x0100)
    out += b"SFAT" + struct.pack(e + "HHI", 0x0C, len(items), 137)
    out += nodes_buf
    out += b"SFNT" + struct.pack(e + "HH", 0x08, 0)
    out += sfnt_buf
    out += b"\x00" * (data_start - len(out))
    out += data_buf
    return bytes(out)


def parse_msbt(blob: bytes):
    assert blob[:8] == b"MsgStdBn"
    e = "<" if blob[8:10] == b"\xff\xfe" else ">"
    sc = struct.unpack_from(e + "H", blob, 0x0E)[0]
    pos = 0x20
    lbl1 = {}
    txt2 = []
    secs = []
    for _ in range(sc):
        tag = blob[pos:pos + 4]
        sz = struct.unpack_from(e + "I", blob, pos + 4)[0]
        hdr = blob[pos:pos + 16]
        body = blob[pos + 16:pos + 16 + sz]
        secs.append((tag, hdr, body))
        if tag == b"LBL1":
            buckets = struct.unpack_from(e + "I", body, 0)[0]
            for b in range(buckets):
                cnt, off = struct.unpack_from(e + "II", body, 4 + b * 8)
                cur = off
                for _ in range(cnt):
                    sl = body[cur]
                    nm = body[cur + 1:cur + 1 + sl].decode("utf-8", "replace")
                    idx = struct.unpack_from(e + "I", body, cur + 1 + sl)[0]
                    lbl1[idx] = nm
                    cur += 1 + sl + 4
        elif tag == b"TXT2":
            cnt = struct.unpack_from(e + "I", body, 0)[0]
            offs = [struct.unpack_from(e + "I", body, 4 + i * 4)[0] for i in range(cnt)]
            for i, o in enumerate(offs):
                nxt = offs[i + 1] if i + 1 < cnt else len(body)
                txt2.append(body[o:nxt])
        pos += 16 + align_up(sz, 16)
    return e, blob[:0x20], secs, lbl1, txt2


def rebuild_msbt(e: str, orig_hdr: bytes, secs, strings: list) -> bytes:
    new_txt2 = bytearray(struct.pack(e + "I", len(strings)))
    offs_pos = len(new_txt2)
    new_txt2 += b"\x00" * (4 * len(strings))
    for i, raw in enumerate(strings):
        struct.pack_into(e + "I", new_txt2, offs_pos + i * 4, len(new_txt2))
        new_txt2 += raw

    sec_blobs = bytearray()
    for tag, hdr, body in secs:
        bdata = bytes(new_txt2) if tag == b"TXT2" else body
        sec_blobs += tag + struct.pack(e + "I", len(bdata)) + hdr[8:16] + bdata
        pad = align_up(len(bdata), 16) - len(bdata)
        sec_blobs += b"\xab" * pad

    total = 0x20 + len(sec_blobs)
    h = bytearray(orig_hdr)
    struct.pack_into(e + "I", h, 0x12, total)
    return bytes(h) + bytes(sec_blobs)


def enc_msbt_str(s: str, e: str = "<") -> bytes:
    # Encode plain string + {G:XXXX} + {Tag:g:t:hex} + {T:n} into UTF-16 nul-terminated bytes
    out = bytearray()
    i = 0
    while i < len(s):
        if s[i] == "{":
            j = s.find("}", i)
            if j > i:
                tok = s[i + 1:j]
                if tok.startswith("G:"):
                    cp = int(tok[2:], 16)
                    out += struct.pack(e + "H", cp)
                    i = j + 1
                    continue
                elif tok.startswith("T:"):
                    b0 = int(tok[2:])
                    out += struct.pack(e + "HHHH", 0x000E, 1, 7, 1) + bytes([b0])
                    i = j + 1
                    continue
                elif tok.startswith("Tag:"):
                    parts = tok.split(":")
                    g, tp = int(parts[1]), int(parts[2])
                    pl = bytes.fromhex(parts[3]) if len(parts) > 3 and parts[3] else b""
                    out += struct.pack(e + "HHHH", 0x000E, g, tp, len(pl)) + pl
                    i = j + 1
                    continue
        out += struct.pack(e + "H", ord(s[i]))
        i += 1
    out += b"\x00\x00"
    return bytes(out)


def extract_title_tag(raw_bytes: bytes, e: str = "<") -> str:
    # Preserve exact title prefix (everything up to {Tag:0:4:...} inclusive)
    # In BOTW Tips MSBT, the title ends with Tag 0:4 (empty payload).
    p = 0
    title_end = None
    out = []
    while p + 1 < len(raw_bytes):
        c = struct.unpack_from(e + "H", raw_bytes, p)[0]
        p += 2
        if c == 0:
            break
        elif c == 0x0E and p + 6 <= len(raw_bytes):
            g, tp, pl = struct.unpack_from(e + "HHH", raw_bytes, p)
            p += 6
            payload = raw_bytes[p:p + pl]
            p += pl
            out.append(f"{{Tag:{g}:{tp}:{payload.hex()}}}")
            if g == 0 and tp == 4:
                title_end = "".join(out)
                break
        else:
            out.append(chr(c))
    return title_end or ""


def backup_once(path: str) -> str:
    bak = path + ".pre_flurry_bak"
    if not os.path.exists(bak):
        shutil.copy2(path, bak)
    return bak


def load_ui_alpha(stem: str) -> Image.Image:
    im = Image.open(os.path.join(UI_ASSETS, f"{stem}.png")).convert("RGBA")
    return im.getchannel("A")


def _load_map_btn_alpha() -> Image.Image:
    im = Image.open("/storage/emulated/0/Download/BOTWRecompHotfix/ui_assets/map_btn.png").convert("RGBA")
    a = im.getchannel("A")
    if np.asarray(a).min() >= 250:
        return im.convert("L")
    return a

def make_joystick_glyph(direction: str = "") -> Image.Image:
    """
    4x-supersampled (240x240) crisp single-ring Virtual Joystick silhouette
    with bold directional arrowheads (distinct from tap-ripple).
    """
    S = 240
    im = Image.new("L", (S, S), 0)
    d = ImageDraw.Draw(im)

    if direction == "":
        # Single clean ring + centered thumb dot (never double-circle)
        cx, cy, r = S * 0.5, S * 0.5, 88
        d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=255, width=14)
        d.ellipse((cx - 28, cy - 28, cx + 28, cy + 28), fill=255)
    elif direction == "up":
        # Bold UP triangle + clear gap + single ring & center dot
        d.polygon([(S * 0.5, 8), (S * 0.5 - 52, 72), (S * 0.5 + 52, 72)], fill=255)
        cx, cy, r = S * 0.5, 162, 64
        d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=255, width=13)
        d.ellipse((cx - 22, cy - 22, cx + 22, cy + 22), fill=255)
    elif direction == "down":
        # Single ring & center dot + clear gap + bold DOWN triangle
        cx, cy, r = S * 0.5, 78, 64
        d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=255, width=13)
        d.ellipse((cx - 22, cy - 22, cx + 22, cy + 22), fill=255)
        d.polygon([(S * 0.5, S - 8), (S * 0.5 - 52, S - 72), (S * 0.5 + 52, S - 72)], fill=255)
    elif direction == "lr":
        # Clean single ring + center dot + bold LEFT & RIGHT triangles with clean gap
        cx, cy, r = S * 0.5, S * 0.5, 50
        d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=255, width=12)
        d.ellipse((cx - 18, cy - 18, cx + 18, cy + 18), fill=255)
        d.polygon([(6, cy), (56, cy - 40), (56, cy + 40)], fill=255)
        d.polygon([(S - 6, cy), (S - 56, cy - 40), (S - 56, cy + 40)], fill=255)
    elif direction == "right":
        cx, cy, r = 78, S * 0.5, 64
        d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=255, width=13)
        d.ellipse((cx - 22, cy - 22, cx + 22, cy + 22), fill=255)
        d.polygon([(S - 8, cy), (S - 72, cy - 52), (S - 72, cy + 52)], fill=255)
    elif direction == "left":
        cx, cy, r = S - 78, S * 0.5, 64
        d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=255, width=13)
        d.ellipse((cx - 22, cy - 22, cx + 22, cy + 22), fill=255)
        d.polygon([(8, cy), (72, cy - 52), (72, cy + 52)], fill=255)

    return im.resize((120, 120), Image.Resampling.LANCZOS)


def fit_glyph_cell(src_alpha: Image.Image, target_w: int = 38, target_h: int = 38, oy_center: float = 25.0) -> Image.Image:
    sa = np.asarray(src_alpha, dtype=np.uint8)
    ys, xs = np.where(sa > 16)
    if len(xs) == 0:
        return Image.new("L", (50, 50), 0)
    crop = src_alpha.crop((int(xs.min()), int(ys.min()), int(xs.max()) + 1, int(ys.max()) + 1))
    cw, ch = crop.size
    sc = min(target_w / float(cw), target_h / float(ch))
    nw, nh = max(1, int(round(cw * sc))), max(1, int(round(ch * sc)))
    res = crop.resize((nw, nh), Image.Resampling.LANCZOS)
    rarr = np.asarray(res, dtype=np.float32) / 255.0
    rarr = np.clip(np.power(rarr, 0.72) * 1.16, 0.0, 1.0)
    res = Image.fromarray((rarr * 255.0).round().astype(np.uint8), mode="L")
    # Anchor left=2, centered cleanly in width 40 (x=2..42) and vertically centered at oy_center
    ox = 2 + max(0, (38 - nw) // 2)
    oy = max(1, min(50 - nh - 1, int(round(oy_center - nh * 0.5))))
    cell = Image.new("L", (50, 50), 0)
    cell.paste(res, (ox, oy))
    return cell


def gob_off(x_bytes: int, y: int, wg: int, bhl: int) -> int:
    gx, gy = x_bytes >> 6, y >> 3
    bhg = 1 << bhl
    addr = ((gy // bhg) * wg * bhg + gx * bhg + (gy % bhg)) * 512
    ix, iy = x_bytes & 63, y & 7
    return addr + (((ix & 0x20) << 3) | ((iy & 0x06) << 5) | ((ix & 0x10) << 1) | ((iy & 0x01) << 4) | (ix & 0x0F))


def mip_bhl(h_rows: int, base_bhl: int) -> int:
    bhl = base_bhl
    while bhl > 0 and ((1 << (bhl - 1)) * 8) >= h_rows:
        bhl -= 1
    return bhl


def encode_r8_bntx(alpha_im: Image.Image, bhl: int, dst: bytearray, off: int, max_len: int):
    w, h = alpha_im.size
    arr = np.asarray(alpha_im, dtype=np.uint8)
    mb, wg = mip_bhl(h, bhl), (w + 63) // 64
    for y in range(h):
        for x in range(w):
            o = gob_off(x, y, wg, mb)
            if o < max_len:
                dst[off + o] = arr[y, x]


# ==============================================================================
# PART 1: Font_US.sbfarc (External_00.bffnt)
# ==============================================================================
print("=== PART 1: Updating Font_US.sbfarc (External_00.bffnt) ===")
font_path = os.path.join(MOD_ROMFS, "Font/Font_US.sbfarc")
font_src = backup_once(font_path)
fe, f_entries = parse_sarc(open(font_src, "rb").read())
f_map = dict(f_entries)
b = bytearray(f_map["External_00.bffnt"])

t = b.find(b"TGLP")
bn = b.find(b"BNTX")
cw, ch = b[t + 8], b[t + 9]
cols, rows, sw, sh_px = struct.unpack_from("<HHHH", b, t + 20)
nx = b.find(b"NX  ", bn)
arr = struct.unpack_from("<Q", b, nx + 8)[0]
br = bn + struct.unpack_from("<Q", b, bn + arr)[0]
fmt = struct.unpack_from("<I", b, br + 0x1C)[0]
bhl = struct.unpack_from("<I", b, br + 0x34)[0] & 7
isz = struct.unpack_from("<I", b, br + 0x50)[0]
pof = struct.unpack_from("<Q", b, br + 0x70)[0]
mip0 = bn + struct.unpack_from("<Q", b, bn + pof)[0]

FONT_UPDATES = {
    3:  load_ui_alpha("action_sword"),      # U+E043 (Y / Attack / Flurry Rush)
    6:  load_ui_alpha("action_shield"),     # U+E046 (ZL / Normal Shield: Block/Parry/Surf)
    8:  load_ui_alpha("action_ability"),    # U+E048 (SL unused -> Shield Lock / Target Lock)
    12: _load_map_btn_alpha(),              # Map (map_btn.png)
        13: make_joystick_glyph("up"),          # U+E050 (L-Stick Up)
    14: make_joystick_glyph("up"),          # U+E051
    15: make_joystick_glyph("down"),        # U+E052 ({T:1} L-Stick Down / Pull Back)
    16: make_joystick_glyph("down"),        # U+E053
    17: make_joystick_glyph("lr"),          # U+E054 (L-Stick Left/Right)
    18: make_joystick_glyph("lr"),          # U+E055
    21: make_joystick_glyph("right"),       # U+E058 (L-Stick Right)
    23: make_joystick_glyph("left"),        # U+E05A (L-Stick Left)
    26: make_joystick_glyph(""),            # U+E05E ({T:0} Virtual Joystick)
}

with tempfile.TemporaryDirectory() as td:
    p_in, p_gray, p_out = f"{td}/s0.bin", f"{td}/s0.gray", f"{td}/s0_new.bin"
    open(p_in, "wb").write(b[mip0:mip0 + isz])
    subprocess.run([ENC, "dec", f"{fmt:x}", str(sw), str(sh_px), str(bhl), p_in, p_gray], check=True)
    up_im = Image.frombytes("L", (sw, sh_px), open(p_gray, "rb").read()).transpose(Image.FLIP_TOP_BOTTOM)

    for gi, img_a in sorted(FONT_UPDATES.items()):
        r, c = gi // cols, gi % cols
        x0, y0 = c * (cw + 1), r * (ch + 1)
        cell = fit_glyph_cell(img_a, 38, 38, 25.0)
        up_im.paste(cell, (x0, y0))
        print(f"  [FONT] gi={gi:2d} updated cleanly")

    # Save diagnostic sheet
    tw, th = 68, 72
    prev = Image.new("RGB", (10 * tw, 5 * th), (18, 22, 28))
    dr = ImageDraw.Draw(prev)
    for gi in range(50):
        sr, sc = gi // cols, gi % cols
        cell = up_im.crop((sc * (cw + 1), sr * (ch + 1), sc * (cw + 1) + cw, sr * (ch + 1) + ch))
        gr, gc = gi // 10, gi % 10
        gx, gy = gc * tw, gr * th
        col = (80, 235, 210) if gi in FONT_UPDATES else (55, 68, 82)
        dr.rectangle([gx, gy, gx + tw - 1, gy + th - 1], outline=col)
        dr.text((gx + 4, gy + 2), f"{gi:02d}", fill=col)
        prev.paste(Image.merge("RGB", (cell, cell, cell)), (gx + 9, gy + 18))
    prev.save(PREVIEW)

    open(p_gray, "wb").write(up_im.transpose(Image.FLIP_TOP_BOTTOM).tobytes())
    subprocess.run([ENC, "enc", f"{fmt:x}", str(sw), str(sh_px), str(bhl), p_gray, p_out], check=True)
    enc_b = open(p_out, "rb").read()
    assert len(enc_b) == isz
    b[mip0:mip0 + isz] = enc_b

# Force CWDH width (left=1, glyph_w=40, char_w=42) on all custom icon slots so zero clipping occurs
cwdh_off = b.find(b"CWDH")
gs, ge = struct.unpack_from("<HH", b, cwdh_off + 8)
max_aw = b[t + 11]
for gi in (2, 3, 6, 8, 13, 14, 15, 16, 17, 18, 19, 21, 23, 26, 28, 31, 32, 33, 34, 35):
    if gs <= gi <= ge:
        eo = cwdh_off + 16 + (gi - gs) * 3
        struct.pack_into("<bBB", b, eo, 1, 40, 42)
        max_aw = max(max_aw, 42)
b[t + 11] = min(255, max_aw)

f_map["External_00.bffnt"] = bytes(b)
dec_font_sarc = build_sarc(list(f_map.items()), fe)
open(font_path, "wb").write(yaz0_enc(dec_font_sarc))
print(f"  [OK] Wrote {font_path} (dec={len(dec_font_sarc)}, max_aw={b[t+11]})")


# ==============================================================================
# PART 2: Bootup.pack (Common.sblarc -> Nt_KeyTexY_00^d = action_sword.png)
# ==============================================================================
print("\n=== PART 2: Updating Bootup.pack (Nt_KeyTexY_00^d -> action_sword.png) ===")
bp_path = os.path.join(MOD_ROMFS, "Pack/Bootup.pack")
bp_src = backup_once(bp_path)
bpe, bp_entries = parse_sarc(open(bp_src, "rb").read())
bp_map = dict(bp_entries)
ce, c_entries = parse_sarc(bp_map["Layout/Common.sblarc"])
c_map = dict(c_entries)
bntx = bytearray(c_map["timg/__Combined.bntx"])

sw_alpha = load_ui_alpha("action_sword")
sa = np.asarray(sw_alpha, dtype=np.uint8)
ys, xs = np.where(sa > 16)
sw_crop = sw_alpha.crop((int(xs.min()), int(ys.min()), int(xs.max()) + 1, int(ys.max()) + 1))

def make_keytex_r8(w: int, h: int) -> Image.Image:
    pad = max(3, int(round(min(w, h) * 0.10)))
    tw, th = w - 2 * pad, h - 2 * pad
    sc = min(tw / float(sw_crop.width), th / float(sw_crop.height))
    nw, nh = max(1, int(round(sw_crop.width * sc))), max(1, int(round(sw_crop.height * sc)))
    res = sw_crop.resize((nw, nh), Image.Resampling.LANCZOS)
    rarr = np.clip(np.power(np.asarray(res, dtype=np.float32) / 255.0, 0.72) * 1.15, 0.0, 1.0)
    res = Image.fromarray((rarr * 255.0).round().astype(np.uint8), mode="L")
    canvas = Image.new("L", (w, h), 0)
    canvas.paste(res, ((w - nw) // 2, (h - nh) // 2))
    return canvas

nx = bntx.find(b"NX  ")
tcnt, arr_ptr = struct.unpack_from("<IQ", bntx, nx + 4)
replaced_y = False
for i in range(tcnt):
    br = struct.unpack_from("<Q", bntx, arr_ptr + i * 8)[0]
    nm_ptr = struct.unpack_from("<Q", bntx, br + 0x60)[0]
    nlen = struct.unpack_from("<H", bntx, nm_ptr)[0]
    tnm = bntx[nm_ptr + 2:nm_ptr + 2 + nlen].decode("utf-8", "ignore")
    if tnm == "Nt_KeyTexY_00^d":
        nmips = struct.unpack_from("<H", bntx, br + 0x16)[0]
        fmt = struct.unpack_from("<I", bntx, br + 0x1C)[0]
        w, h = struct.unpack_from("<II", bntx, br + 0x24)
        bhl = struct.unpack_from("<I", bntx, br + 0x34)[0] & 7
        isz = struct.unpack_from("<I", bntx, br + 0x50)[0]
        pof = struct.unpack_from("<Q", bntx, br + 0x70)[0]
        mip0 = struct.unpack_from("<Q", bntx, pof)[0]
        assert (fmt >> 8) in (1, 2), f"Unexpected Nt_KeyTexY_00^d fmt=0x{fmt:x}"
        for m in range(max(1, nmips)):
            mw, mh = max(1, w >> m), max(1, h >> m)
            moff = struct.unpack_from("<Q", bntx, pof + m * 8)[0]
            mlen = (mip0 + isz) - moff
            encode_r8_bntx(make_keytex_r8(mw, mh), bhl, bntx, moff, mlen)
        replaced_y = True
        print(f"  [BNTX] Nt_KeyTexY_00^d ({w}x{h} fmt=0x{fmt:x} mips={nmips}) -> action_sword.png")
assert replaced_y, "Nt_KeyTexY_00^d missing in Common.sblarc"

c_map["timg/__Combined.bntx"] = bytes(bntx)

# Unhide / restore N_Y_00 and Pa_Y_00 in blyt/DoCommand_00.bflyt to exact vanilla pos/scale/alpha
# (previously hidden at pos=(0,-9999), sc=(0,0), alpha=0 by an older Bootup.pack script),
# while keeping N_GuideNum_01 (L+[blank]) hidden.
dc_bf = bytearray(c_map["blyt/DoCommand_00.bflyt"])
pos_bf = struct.unpack_from("<H", dc_bf, 6)[0]
restored_y = []
while pos_bf + 8 <= len(dc_bf):
    tg = dc_bf[pos_bf:pos_bf + 4]
    sz_bf = struct.unpack_from("<I", dc_bf, pos_bf + 4)[0]
    if sz_bf < 8:
        break
    if tg in (b"pan1", b"prt1"):
        pnm_bf = dc_bf[pos_bf + 12:pos_bf + 36].split(b"\x00")[0].decode("ascii", "ignore")
        if pnm_bf == "N_Y_00":
            dc_bf[pos_bf + 8] = 0x00
            dc_bf[pos_bf + 10] = 255
            struct.pack_into("<fff", dc_bf, pos_bf + 44, 0.0, 0.0, 0.0)
            struct.pack_into("<ff", dc_bf, pos_bf + 68, 1.0, 1.0)
            restored_y.append("N_Y_00")
        elif pnm_bf == "Pa_Y_00":
            dc_bf[pos_bf + 8] = 0x03
            dc_bf[pos_bf + 10] = 255
            struct.pack_into("<fff", dc_bf, pos_bf + 44, 0.0, 0.0, 0.0)
            struct.pack_into("<ff", dc_bf, pos_bf + 68, 1.0, 1.0)
            restored_y.append("Pa_Y_00")
    pos_bf += sz_bf
assert len(restored_y) == 2, f"Expected N_Y_00 + Pa_Y_00 in DoCommand_00.bflyt, got {restored_y}"
c_map["blyt/DoCommand_00.bflyt"] = bytes(dc_bf)
print(f"  [BFLYT] DoCommand_00.bflyt: restored {restored_y} -> pos=(0,0) sc=(1,1) alpha=255")

dec_common = build_sarc(list(c_map.items()), ce)
bp_map["Layout/Common.sblarc"] = yaz0_enc(dec_common)
dec_bootup = build_sarc(list(bp_map.items()), bpe)
open(bp_path, "wb").write(dec_bootup)
print(f"  [OK] Wrote {bp_path} (dec={len(dec_bootup)}, Common dec={len(dec_common)})")


# ==============================================================================
# PART 3: Bootup_USen.pack (Context-Aware Shield Lock vs Normal Shield + Surf)
# ==============================================================================
print("\n=== PART 3: Updating Bootup_USen.pack MSBT tips & hints ===")
en_path = os.path.join(MOD_ROMFS, "Pack/Bootup_USen.pack")
en_src = backup_once(en_path)
ene, en_entries = parse_sarc(open(en_src, "rb").read())
en_map = dict(en_entries)
msge, msg_entries = parse_sarc(en_map["Message/Msg_USen.product.ssarc"])
msg_map = dict(msg_entries)

# Glyph shorthand:
#   {G:E048} = action_ability (Shield Lock / Target Lock)
#   {G:E046} = action_shield  (Normal Shield: Block / Parry / Shield Surf)
#   {G:E043} = action_sword   (Sword / Attack / Flurry Rush)
#   {G:E042} = jump           (Jump)
#   {G:E05E} = Joystick
#   {G:E052} = Joystick-Down  (Pull Back / L-down)
SHIELD_LOCK = "{Tag:0:1:0200}{G:E048}{Tag:0:1:ffff}"
SHIELD_NORM = "{Tag:0:1:0200}{G:E046}{Tag:0:1:ffff}"
SWORD_GLYPH = "{Tag:0:1:0200}{G:E043}{Tag:0:1:ffff}"
JUMP_GLYPH  = "{Tag:0:1:0200}{G:E042}{Tag:0:1:ffff}"
JOY_ANY     = "{Tag:0:1:0200}{G:E05E}{Tag:0:1:ffff}"
JOY_DOWN    = "{Tag:0:1:0200}{G:E052}{Tag:0:1:ffff}"
MAP_BTN_GLYPH = "{Tag:0:1:0200}{G:E04C}{Tag:0:1:ffff}"
JOY_LR      = "{Tag:0:1:0200}{G:E054}{Tag:0:1:ffff}"

# Helper for plain (non-title) MSBTs & titled Tips MSBTs:
TIP_BODY_UPDATES = {
    "Tips/TipsPlayer.msbt": {
        "Map_01": (
            f"Drop pins by tapping in your scope. Open the map ({MAP_BTN_GLYPH}) to drag,\n"
            f"pinch to zoom, and tap directly to add or delete pins."
        ),
        "Player_07": (
            f"Quickly tap {SHIELD_NORM}, then tap-and-drag on the 2nd tap (or guard with\n"
            f"{SHIELD_NORM}/{SHIELD_LOCK}, press {JUMP_GLYPH}, and tap screen midair) to surf. Steer with\n"
            f"{JOY_ANY}—uses shield durability, but lets you travel downhill fast!"
        ),
        "Player_10": (
            f"Tap or hold {SHIELD_LOCK} to quickly shift the camera behind Link.\n"
            f"If there's an object nearby that you can focus on, it will lock on to it."
        ),
        "Player_11": (
            f"Lock on with {SHIELD_LOCK} while near a monster or a person to target it.\n"
            f"When locked on to something, you can freely circle around it."
        ),
        "Player_12": (
            f"If you want to move side to side without changing the direction\n"
            f"you're facing, lock on with {SHIELD_LOCK} and move sideways."
        ),
        "Player_21": (
            f"While targeting an enemy ({SHIELD_LOCK}), execute a backflip by holding {JOY_DOWN}\n"
            f"and pressing {JUMP_GLYPH}. This move is useful for dodging enemy attacks."
        ),
        "Player_22": (
            f"Hold {JOY_DOWN} and press {JUMP_GLYPH} to kick off from the surface\n"
            f"you're currently climbing."
        ),
        "Player_23": (
            f"Hold {JOY_DOWN} and press {JUMP_GLYPH} to kick off from the surface you're\n"
            f"currently climbing. Use the paraglider right afterward to glide to new places."
        ),
        "Player_25": (
            f"When there are multiple targets, toggle {SHIELD_LOCK} off and back on\n"
            f"to switch your focus."
        ),
        "Horse_11": (
            f"As your horse's speed increases—between walk, trot, canter, and\n"
            f"gallop—their gait changes as well. Tap the screen to dash faster,\n"
            f"steer with {JOY_ANY}, and hold {JOY_DOWN} to slow or stop."
        ),
        "Horse_12": (
            f"While totally motionless, if you lock {SHIELD_LOCK}, your horse will take\n"
            f"careful steps in any direction with {JOY_ANY}. Use this when stuck."
        ),
        "Wolf_03": (
            f"Parry: guard ({SHIELD_NORM} or {SHIELD_LOCK}) and drag {SHIELD_NORM} right before impact.\n"
            f"Shield Surf: quickly tap {SHIELD_NORM}, then tap-and-drag on the 2nd tap\n"
            f"(or guard + {JUMP_GLYPH} + tap screen midair)!"
        ),
    },
    "Tips/TipsEnemy.msbt": {
        "Tactics_21": (
            f"When fighting on horseback, lock on with {SHIELD_LOCK} to focus your attention,\n"
            f"making it easier to aim."
        ),
        "Tactics_25": (
            f"While targeting ({SHIELD_LOCK}), backflip or side hop away from a monster's\n"
            f"attack at just the right moment, then rapidly tap {SWORD_GLYPH} for a Flurry Rush!"
        ),
        "Tactics_26": (
            f"When equipped with a shield, guard ({SHIELD_NORM} or {SHIELD_LOCK}) and drag {SHIELD_NORM}\n"
            f"right before an attack lands to deflect it for a chance to counter."
        ),
        "Tactics_27": (
            f"You can ready a charged attack by holding {SWORD_GLYPH}. Doing so depletes\n"
            f"your stamina, so be sure to time your attack carefully."
        ),
        "Tactics_28": (
            f"Perform a jump slash by pressing {SWORD_GLYPH} after jumping ({JUMP_GLYPH}) or while in\n"
            f"midair. The shock wave on landing can strike nearby monsters."
        ),
    },
}

PLAIN_UPDATES = {
    "LayoutMsg/MessageTipsRunTime_00.msbt": {
        "0000": (
            f"Guard ({SHIELD_NORM} or {SHIELD_LOCK}) and drag {SHIELD_NORM} right\n"
            f"before an attack lands to execute a\n"
            f"{{Tag:0:3:0000}}Perfect Guard{{Tag:0:3:ffff}}."
        ),
        "0002": (
            f"Shield Surf: quickly tap {SHIELD_NORM}, then\n"
            f"tap-and-drag on the 2nd tap\n"
            f"(or guard + {JUMP_GLYPH} + tap midair)."
        ),
    },
    "EventFlowMsg/OperationGuide.msbt": {
        "Guide_Surfing_Msg":    f"Quickly tap then tap-drag {SHIELD_NORM} (or guard, jump, and tap midair).",
        "Guide_Surfing_Sub00":  f"Tap, Tap-Drag {SHIELD_NORM}",
        "Guide_Surfing_Sub01":  f"Or Guard + {JUMP_GLYPH}",
        "Guide_Surfing_Sub02":  f"Tap midair",
        "Guide_Attack_Msg":     f"Tap {SWORD_GLYPH} in Melee Mode to attack.",
        "Guide_SpinAtack_Msg":  f"Hold {SWORD_GLYPH} in Melee Mode to charge.",
        "Guide_SpinAtack_Sub00":f"Hold {SWORD_GLYPH}",
        "Guide_JumpAtack_Sub00":f"{SWORD_GLYPH} in midair",
        "Guide_Attention_Msg":  f"Toggles shield hands-free for targeting and dodging.",
        "Guide_Attention_Sub00":f"Tap {SHIELD_LOCK}",
        "Guide_Shield_Msg":     f"Hold {SHIELD_NORM} to block, or tap {SHIELD_LOCK} hands-free.",
        "Guide_Shield_Sub00":   f"Hold {SHIELD_NORM}",
        "Guide_GurdJust_Msg":   f"Guard ({SHIELD_NORM} or {SHIELD_LOCK}), then drag {SHIELD_NORM} right before impact.",
        "Guide_GurdJust_Sub00": f"Guard {SHIELD_NORM}/{SHIELD_LOCK}",
        "Guide_GurdJust_Sub01": f"Drag {SHIELD_NORM}",
        "Guide_BackStep_Sub00": f"Lock {SHIELD_LOCK}",
        "Guide_BackStep_Sub01": f"{JOY_DOWN} Down",
        "Guide_BackStep_Sub02": f"Tap {JUMP_GLYPH}",
        "Guide_SideStep_Sub00": f"Lock {SHIELD_LOCK}",
        "Guide_SideStep_Sub01": f"{JOY_LR} Sideways",
        "Guide_SideStep_Sub02": f"Tap {JUMP_GLYPH}",
        "Guide_SandSeal_Sub02": f"Tap screen to dash",
    },
    "ActorType/Item.msbt": {
        "Obj_HeroSoul_Goron_Desc": (
            f"A protective power containing the perfect\ndefense of the Champion Daruk. It will\n"
            f"automatically protect you from all manner of\nattacks as long as you're holding {SHIELD_NORM}."
        ),
        "Obj_DLC_HeroSoul_Goron_Desc": (
            f"Champion Daruk's divine gift. So long as\nyou're holding {SHIELD_NORM}, it will automatically\n"
            f"protect you from all manner of attacks.\nIt now requires less time to recharge."
        ),
        "Obj_HeroSoul_Gerudo_Desc": (
            f"A destructive power born from the unbridled\nanger of the Champion Urbosa. Summons\n"
            f"powerful lightning to the surrounding area.\nTrigger with a charge attack by holding {SWORD_GLYPH}."
        ),
        "Obj_DLC_HeroSoul_Gerudo_Desc": (
            f"Champion Urbosa's divine gift. Summons\npowerful lightning to the surrounding area.\n"
            f"Trigger with a charge attack by holding {SWORD_GLYPH}.\nIt now requires less time to recharge."
        ),
    },
}

for fn, mapping in TIP_BODY_UPDATES.items():
    em, ohdr, secs, lbl, strs = parse_msbt(msg_map[fn])
    inv = {v: k for k, v in lbl.items()}
    for k, body in mapping.items():
        if k in inv:
            idx = inv[k]
            title_pfx = extract_title_tag(strs[idx], em)
            strs[idx] = enc_msbt_str(title_pfx + body, em)
            print(f"  [MSBT] {fn}::{k}")
    msg_map[fn] = rebuild_msbt(em, ohdr, secs, strs)

for fn, mapping in PLAIN_UPDATES.items():
    em, ohdr, secs, lbl, strs = parse_msbt(msg_map[fn])
    inv = {v: k for k, v in lbl.items()}
    for k, full_txt in mapping.items():
        if k in inv:
            idx = inv[k]
            strs[idx] = enc_msbt_str(full_txt, em)
            print(f"  [MSBT] {fn}::{k}")
    msg_map[fn] = rebuild_msbt(em, ohdr, secs, strs)

dec_msg = build_sarc(list(msg_map.items()), msge)
en_map["Message/Msg_USen.product.ssarc"] = yaz0_enc(dec_msg)
dec_en = build_sarc(list(en_map.items()), ene)
open(en_path, "wb").write(dec_en)
print(f"  [OK] Wrote {en_path} (dec={len(dec_en)}, Msg_USen dec={len(dec_msg)})")


# ==============================================================================
# PART 4: ResourceSizeTable.product.srsizetable + rish mirror
# ==============================================================================
print("\n=== PART 4: Updating ResourceSizeTable.product.srsizetable ===")
rstb_path = os.path.join(MOD_ROMFS, "System/Resource/ResourceSizeTable.product.srsizetable")
rstb_src = backup_once(rstb_path)
rb = bytearray(yaz0_dec(open(rstb_src, "rb").read()))
assert rb[:4] == b"RSTB"
crc_cnt = struct.unpack_from("<I", rb, 4)[0]
name_cnt = struct.unpack_from("<I", rb, 8)[0]

updates = {
    "Font/Font_US.bfarc":            len(dec_font_sarc),
    "Layout/Common.blarc":           len(dec_common),
    "Message/Msg_USen.product.sarc": len(dec_msg),
}
for res_path, new_dec_sz in updates.items():
    crc = zlib.crc32(res_path.encode("utf-8")) & 0xFFFFFFFF
    val = ((new_dec_sz + 0x100 + 31) // 32) * 32
    lo, hi = 0, crc_cnt - 1
    found = False
    while lo <= hi:
        mid = (lo + hi) // 2
        off = 12 + mid * 8
        mc, mv = struct.unpack_from("<II", rb, off)
        if mc == crc:
            if val > mv:
                struct.pack_into("<I", rb, off + 4, val)
                print(f"  [RSTB] {res_path:32s} 0x{mv:x} -> 0x{val:x}")
            else:
                print(f"  [RSTB] {res_path:32s} kept 0x{mv:x} (new<=0x{val:x})")
            found = True
            break
        elif mc < crc:
            lo = mid + 1
        else:
            hi = mid - 1
    assert found, f"RSTB missing CRC for {res_path}"

open(rstb_path, "wb").write(yaz0_enc(bytes(rb)))
print(f"  [OK] Wrote {rstb_path}")

rish = shutil.which("rish") or (os.path.join(HOME, "rish") if os.path.exists(os.path.join(HOME, "rish")) else None)
if rish:
    rels = [
        "Font/Font_US.sbfarc",
        "Pack/Bootup.pack",
        "Pack/Bootup_USen.pack",
        "System/Resource/ResourceSizeTable.product.srsizetable",
    ]
    for dst_root in (
        "/storage/emulated/0/Android/data/com.botwrecomp.android/files/hotfix/mods/romfs",
        "/storage/emulated/0/Android/data/com.botwrecomp.android/files/mods/romfs",
    ):
        for rel in rels:
            src_f = f"{MOD_ROMFS}/{rel}"
            dst_f = f"{dst_root}/{rel}"
            r = subprocess.run([rish, "-c", f'mkdir -p "{os.path.dirname(dst_f)}" && cp "{src_f}" "{dst_f}"'],
                               capture_output=True)
            if r.returncode == 0:
                print(f"  [MIRROR] -> {dst_f}")

print("ALL_ROMFS_UPDATES_DONE")
