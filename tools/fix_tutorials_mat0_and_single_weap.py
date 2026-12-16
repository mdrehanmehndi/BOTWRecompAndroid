#!/usr/bin/env python3
import os, struct, subprocess, tempfile
import numpy as np
from PIL import Image, ImageDraw

HOME      = os.path.expanduser("~")
ROMFS     = "/storage/emulated/0/The Legend of Zelda Breath of the Wild/Game/romfs"
MOD_ROMFS = "/storage/emulated/0/Download/BOTWRecompHotfix/mods/romfs"
UI_ASSETS = "/storage/emulated/0/Download/BOTWRecompHotfix/ui_assets"
PREV_DIR  = "/storage/emulated/0/Download/BOTW_UI_Preview"
DEC       = os.path.join(HOME, "botw_dec")
ENC       = os.path.join(HOME, "bffnt_tool")
os.makedirs(PREV_DIR, exist_ok=True)

def yaz0_dec(raw: bytes) -> bytes:
    if raw[:4] != b"Yaz0":
        return raw
    with tempfile.TemporaryDirectory() as td:
        pin, pout = f"{td}/i", f"{td}/o"
        open(pin, "wb").write(raw)
        p = subprocess.Popen([DEC], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        p.stdin.write(f"YAZ0 {pin}\t{pout}\n"); p.stdin.flush()
        assert p.stdout.readline().strip() == "OK"
        p.stdin.close(); p.wait()
        return open(pout, "rb").read()

def yaz0_enc(raw: bytes) -> bytes:
    with tempfile.TemporaryDirectory() as td:
        pin, pout = f"{td}/i", f"{td}/o"
        open(pin, "wb").write(raw)
        subprocess.run([ENC, "yaz0enc", pin, pout], check=True)
        return open(pout, "rb").read()

def sarc_hash(name: str, mult: int = 0x65) -> int:
    h = 0
    for c in name.encode("utf-8"):
        h = (h * mult + c) & 0xFFFFFFFF
    return h

def parse_sarc(raw: bytes):
    d = yaz0_dec(raw)
    e = "<" if d[6:8] == b"\xff\xfe" else ">"
    hl = struct.unpack_from(e + "H", d, 4)[0]
    doff = struct.unpack_from(e + "I", d, 12)[0]
    sh, cnt = struct.unpack_from(e + "HH", d, hl + 4)
    nodes = hl + sh; sfnt = nodes + cnt * 16
    nb = sfnt + struct.unpack_from(e + "H", d, sfnt + 4)[0]
    entries = []
    for i in range(cnt):
        h, fl, st, ed = struct.unpack_from(e + "IIII", d, nodes + i * 16)
        if fl & 0x01000000:
            no = nb + (fl & 0xFFFFFF) * 4
            nm = d[no:d.find(b"\x00", no)].decode("utf-8", "ignore")
        else:
            nm = f"__h_{h:08x}"
        entries.append((nm, d[doff + st:doff + ed]))
    return e, entries

def build_sarc(entries, e: str = "<", align: int = 0x1000) -> bytes:
    items = sorted(entries, key=lambda kv: sarc_hash(kv[0]))
    sfnt_buf = bytearray()
    name_offs = []
    for nm, _ in items:
        name_offs.append(len(sfnt_buf) // 4)
        sfnt_buf += nm.encode("utf-8") + b"\x00"
        while len(sfnt_buf) % 4 != 0:
            sfnt_buf.append(0)
    raw_hdr_end = 0x14 + (0x0C + len(items) * 16) + (0x08 + len(sfnt_buf))
    data_off = (raw_hdr_end + align - 1) & ~(align - 1)
    data_buf = bytearray()
    node_meta = []
    for i, (nm, blob) in enumerate(items):
        a = 0x1000 if (nm.endswith((".bntx", ".bffnt", ".sblarc", ".ssarc")) or blob[:4] in (b"BNTX", b"FFNT", b"SARC", b"Yaz0")) else 0x80
        while (data_off + len(data_buf)) % a != 0:
            data_buf.append(0)
        st = len(data_buf)
        data_buf += blob
        ed = len(data_buf)
        node_meta.append((sarc_hash(nm), 0x01000000 | name_offs[i], st, ed))
    total_sz = data_off + len(data_buf)
    out = bytearray()
    out += b"SARC" + struct.pack(e + "H", 0x14) + (b"\xff\xfe" if e == "<" else b"\xfe\xff")
    out += struct.pack(e + "IIHH", total_sz, data_off, 0x0100, 0)
    out += b"SFAT" + struct.pack(e + "HHI", 0x0C, len(items), 0x65)
    for h, fl, st, ed in node_meta:
        out += struct.pack(e + "IIII", h, fl, st, ed)
    out += b"SFNT" + struct.pack(e + "HH", 0x08, 0) + sfnt_buf
    out += b"\x00" * (data_off - len(out))
    out += data_buf
    return bytes(out)

def gob_off(x_bytes: int, y: int, wg: int, bhl: int) -> int:
    gx, gy = x_bytes >> 6, y >> 3
    bhg = 1 << bhl
    addr = ((gy // bhg) * wg * bhg + gx * bhg + (gy % bhg)) * 512
    ix, iy = x_bytes & 63, y & 7
    return addr + (((ix & 0x20) << 3) | ((iy & 0x06) << 5) | ((ix & 0x10) << 1) | ((iy & 0x01) << 4) | (ix & 0x0F))

def swizzle_rg8(rg8: np.ndarray, isz: int, bhl: int) -> bytes:
    h, w, _ = rg8.shape
    wg = (w * 2 + 63) // 64
    out = bytearray(isz)
    for y in range(h):
        for x in range(w):
            o = gob_off(x * 2, y, wg, bhl)
            if o + 1 < isz:
                out[o] = int(rg8[y, x, 0])
                out[o + 1] = int(rg8[y, x, 1])
    return bytes(out)

def deswizzle_rg8(buf: bytes, w: int, h: int, bhl: int) -> np.ndarray:
    wg = (w * 2 + 63) // 64
    out = np.zeros((h, w, 2), dtype=np.uint8)
    for y in range(h):
        for x in range(w):
            o = gob_off(x * 2, y, wg, bhl)
            out[y, x, 0] = buf[o]
            out[y, x, 1] = buf[o + 1]
    return out

def rgba_to_rg8(im: Image.Image) -> np.ndarray:
    arr = np.asarray(im.convert("RGBA"), dtype=np.uint8)
    luma = np.round(0.299 * arr[:, :, 0] + 0.587 * arr[:, :, 1] + 0.114 * arr[:, :, 2]).astype(np.uint8)
    out = np.zeros((arr.shape[0], arr.shape[1], 2), dtype=np.uint8)
    out[:, :, 0] = luma
    out[:, :, 1] = arr[:, :, 3]
    return out

def make_bold_joystick() -> Image.Image:
    s = 256
    im = Image.new("L", (s, s), 0)
    d = ImageDraw.Draw(im)
    d.ellipse((16, 16, s - 16, s - 16), outline=255, width=22)
    d.ellipse((84, 84, s - 84, s - 84), fill=255)
    return im

def make_tap_ripple() -> Image.Image:
    s = 256
    im = Image.new("L", (s, s), 0)
    d = ImageDraw.Draw(im)
    d.ellipse((16, 16, s - 16, s - 16), outline=140, width=10)
    d.ellipse((54, 54, s - 54, s - 54), outline=215, width=13)
    d.ellipse((98, 98, s - 98, s - 98), fill=255)
    return im

def make_clean_map() -> Image.Image:
    s = 256
    im = Image.new("L", (s, s), 0)
    d = ImageDraw.Draw(im)
    d.polygon([(24, 58), (88, 36), (88, 200), (24, 222)], fill=255)
    d.polygon([(102, 42), (154, 62), (154, 220), (102, 200)], fill=255)
    d.polygon([(168, 56), (232, 34), (232, 198), (168, 220)], fill=255)
    return im

def load_icon_alpha(stem: str) -> Image.Image:
    if stem == "__JOYSTICK__": return make_bold_joystick()
    if stem == "__RIPPLE__":   return make_tap_ripple()
    if stem == "__MAP__":      return make_clean_map()
    for cand in (f"{stem}.png", "switch_arrow.png", "action_ability.png"):
        p = os.path.join(UI_ASSETS, cand)
        if os.path.exists(p):
            return Image.open(p).convert("RGBA").getchannel("A")
    return make_bold_joystick()

def paste_white_icon(canvas: Image.Image, stem: str, cx: int, cy: int, max_sz: int, with_ring: bool = True):
    if with_ring:
        ring_p = os.path.join(UI_ASSETS, "ring_small.png")
        rs = int(round(max_sz * 1.50))
        if os.path.exists(ring_p):
            ra = Image.open(ring_p).convert("RGBA").getchannel("A").resize((rs, rs), Image.Resampling.LANCZOS)
            rr = Image.new("RGBA", (rs, rs), (255, 255, 255, 0)); rr.putalpha(ra)
            canvas.alpha_composite(rr, (cx - rs // 2, cy - rs // 2))
        else:
            d = ImageDraw.Draw(canvas)
            r = rs // 2
            d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=(255, 255, 255, 235), width=max(2, rs // 22))
    ico = load_icon_alpha(stem)
    sa = np.asarray(ico, dtype=np.uint8)
    ys, xs = np.where(sa > 16)
    if len(xs) == 0:
        return
    crop = ico.crop((int(xs.min()), int(ys.min()), int(xs.max()) + 1, int(ys.max()) + 1))
    iw, ih = crop.size
    sc = min(max_sz / float(iw), max_sz / float(ih))
    nw, nh = max(1, int(round(iw * sc))), max(1, int(round(ih * sc)))
    res = crop.resize((nw, nh), Image.Resampling.LANCZOS)
    rarr = np.clip(np.power(np.asarray(res, dtype=np.float32) / 255.0, 0.78) * 1.15, 0.0, 1.0)
    rgba = Image.new("RGBA", (nw, nh), (255, 255, 255, 0))
    rgba.putalpha(Image.fromarray((rarr * 255.0).round().astype(np.uint8), "L"))
    canvas.alpha_composite(rgba, (cx - nw // 2, cy - nh // 2))

def parse_flyt_tree(blyt: bytearray):
    nodes, stack = [], []
    p = struct.unpack_from("<H", blyt, 6)[0]
    last_idx = -1
    while p < len(blyt) - 8:
        tag = bytes(blyt[p : p + 4])
        sz = struct.unpack_from("<I", blyt, p + 4)[0]
        if sz < 8: break
        if tag == b"pas1":
            if last_idx >= 0: stack.append(last_idx)
        elif tag == b"pae1":
            if stack: stack.pop()
        elif tag in (b"pan1", b"pic1", b"txt1", b"wnd1", b"bnd1", b"prt1"):
            pname = blyt[p + 12 : p + 36].split(b"\x00")[0].decode("ascii", "ignore")
            par = stack[-1] if stack else -1
            idx = len(nodes)
            nd = {"idx": idx, "tag": tag, "off": p, "sz": sz, "name": pname, "parent": par, "children": []}
            nodes.append(nd)
            if par >= 0:
                nodes[par]["children"].append(idx)
            last_idx = idx
        p += sz
    return nodes

# ==============================================================================
# 1. Load current Bootup.pack + pristine vanilla tutorial BFLYT/BFLAN
# ==============================================================================
bp_fp = os.path.join(MOD_ROMFS, "Pack/Bootup.pack")
bpe, bp_entries = parse_sarc(open(bp_fp, "rb").read())
bp_map = dict(bp_entries)
ce, c_entries = parse_sarc(bp_map["Layout/Common.sblarc"])
c_map = dict(c_entries)

van_src = os.path.join(MOD_ROMFS, "Pack/Bootup.pack.pre_hub_bak")
if not os.path.exists(van_src):
    van_src = os.path.join(ROMFS, "Pack/Bootup.pack")
_, vbp_entries = parse_sarc(open(van_src, "rb").read())
_, vc_entries  = parse_sarc(dict(vbp_entries)["Layout/Common.sblarc"])
vc_map = dict(vc_entries)

# ==============================================================================
# 2. Rebuild 4x4 Sumi-e atlas into Nt_GamePadIllustSnn_00..03^f (mat=0 target)
# ==============================================================================
print("=== 1. Writing crisp 4x4 Sumi-e tutorial atlas into Nt_GamePadIllustSnn_00..03^f ===")
weap_swap_stem = "res_063_white" if os.path.exists(os.path.join(UI_ASSETS, "res_063_white.png")) else "switch_arrow"
ATLAS_ICONS = [
    "menu_settings_bag",  #  0: Plus / Open Inventory
    "__MAP__",            #  1: Minus / Map
    "action_sword",       #  2: Y / Use Weapon
    "jump",               #  3: X / Jump
    "__RIPPLE__",         #  4: A / Interact
    "cross",              #  5: B / Cancel
    "rune_2_magnesis",    #  6: L / Runes
    "action_throw",       #  7: R / Throw
    "action_shield",      #  8: ZL / Shield / Parry
    "action_bow",         #  9: ZR / Bow
    "__JOYSTICK__",       # 10: L-Stick / R-Stick
    "crouch",             # 11: L3 / Crouch
    "scope",              # 12: R3 / Scope
    "rune_2_magnesis",    # 13: D-Up / Rune Fan
    "action_horse",       # 14: D-Down / Whistle
    weap_swap_stem,       # 15: D-Right / D-Left / Change Weapon
]
atlas_hi = Image.new("RGBA", (912, 912), (0, 0, 0, 0))
for idx, st in enumerate(ATLAS_ICONS):
    c, r = idx % 4, idx // 4
    paste_white_icon(atlas_hi, st, c * 228 + 114, r * 228 + 114, 108, with_ring=True)
atlas_228 = atlas_hi.resize((228, 228), Image.Resampling.LANCZOS)
rg8_atlas = rgba_to_rg8(atlas_228)

bntx = bytearray(c_map["timg/__Combined.bntx"])
nx = bntx.find(b"NX  ")
tcnt, arr_ptr = struct.unpack_from("<IQ", bntx, nx + 4)
for i in range(tcnt):
    br = struct.unpack_from("<Q", bntx, arr_ptr + i * 8)[0]
    nm_ptr = struct.unpack_from("<Q", bntx, br + 0x60)[0]
    nlen = struct.unpack_from("<H", bntx, nm_ptr)[0]
    tname = bntx[nm_ptr + 2 : nm_ptr + 2 + nlen].decode("utf-8", "ignore")
    w, h = struct.unpack_from("<II", bntx, br + 0x24)
    bhl = struct.unpack_from("<I", bntx, br + 0x34)[0] & 7
    isz = struct.unpack_from("<I", bntx, br + 0x50)[0]
    pof = struct.unpack_from("<Q", bntx, br + 0x70)[0]
    mip0 = struct.unpack_from("<Q", bntx, pof)[0]
    if tname in ("Nt_GamePadIllustSnn_00^f", "Nt_GamePadIllustSnn_01^f", "Nt_GamePadIllustSnn_02^f", "Nt_GamePadIllustSnn_03^f"):
        swz = swizzle_rg8(rg8_atlas, isz, bhl)
        assert np.array_equal(rg8_atlas, deswizzle_rg8(swz, w, h, bhl))
        bntx[mip0 : mip0 + isz] = swz
        print(f"  [BNTX] {tname} ({w}x{h} RG8) updated")
    elif tname in ("Nt_CircleController_00^t", "Nt_CircleControllerL_00^t", "Nt_CircleControllerS_00^t", "Nt_ArrowAction_00^t"):
        bntx[mip0 : mip0 + isz] = b"\x00" * isz
c_map["timg/__Combined.bntx"] = bytes(bntx)

# ==============================================================================
# 3. Patch PaMessageTipsDrcImageNN_00.bflyt: LEAVE mat1 100% UNTOUCHED,
#    bind every active button pane straight to mat_idx = 0 (P_DrcImage_00)!
# ==============================================================================
print("\n=== 2. Patching PaMessageTipsDrcImageNN_00.bflyt (mat_idx=0, zero mat1 edits) ===")
blyt_tut = bytearray(vc_map["blyt/PaMessageTipsDrcImageNN_00.bflyt"])
nodes = parse_flyt_tree(blyt_tut)

def get_path(idx: int):
    out, cur = [], idx
    while cur >= 0:
        out.append(nodes[cur]["name"])
        cur = nodes[cur]["parent"]
    return list(reversed(out))

def cell_for_path(path_names) -> int:
    s = "/".join(path_names).lower()
    if "plus" in s: return 0
    if "minus" in s: return 1
    if "lstick" in s:
        return 11 if any(k in s for k in ("push", "press", "click")) else 10
    if "rstick" in s:
        return 12 if any(k in s for k in ("push", "press", "click")) else 10
    if "cross" in s or "key" in s or "dpad" in s:
        if "up" in s or "u_" in s: return 13
        if "down" in s or "d_" in s: return 14
        return 15
    if any(k in s for k in ("_zl", "zl_", "n_zl")): return 8
    if any(k in s for k in ("_zr", "zr_", "n_zr")): return 9
    if any(k in s for k in ("n_l_", "p_l_", "_l_00", "/l_")): return 6
    if any(k in s for k in ("n_r_", "p_r_", "_r_00", "/r_")): return 7
    if any(k in s for k in ("_y", "btny", "y_00", "/y")): return 2
    if any(k in s for k in ("_x", "btnx", "x_00", "/x")): return 3
    if any(k in s for k in ("_a", "btna", "a_00", "/a")): return 4
    if any(k in s for k in ("_b", "btnb", "b_00", "/b")): return 5
    return 10

def hide_pane_safe(blyt: bytearray, nd):
    off = nd["off"]
    struct.pack_into("<ff", blyt, off + 0x4C, 0.0, 0.0)
    if not nd["children"]:
        blyt[off + 8] &= ~0x01
        blyt[off + 10] = 0

by_parent = {}
for nd in nodes:
    if nd["tag"] != b"pic1": continue
    nm = nd["name"]
    if nm == "P_DrcImage_00" or nm.startswith("P_ArrowCommon_"):
        hide_pane_safe(blyt_tut, nd)
    else:
        by_parent.setdefault(nd["parent"], []).append(nd)

remapped = 0
for par_idx, pics in by_parent.items():
    def prio(nd):
        nm = nd["name"]
        if nm.startswith("P_Color_"): return 0
        if nm.startswith("P_Point_"): return 1
        return 2
    pics_sorted = sorted(pics, key=prio)
    winner = pics_sorted[0]
    for loser in pics_sorted[1:]:
        hide_pane_safe(blyt_tut, loser)

    path = get_path(winner["idx"])
    cell = cell_for_path(path)
    col, row = cell % 4, cell // 4
    u0, u1 = col / 4.0 + 0.008, (col + 1) / 4.0 - 0.008
    v0, v1 = row / 4.0 + 0.008, (row + 1) / 4.0 - 0.008

    # Center button's non-root ancestors
    cur = winner["parent"]
    while cur >= 0:
        an = nodes[cur]
        if an["parent"] >= 0 and nodes[an["parent"]]["parent"] >= 0:
            if not any(k in an["name"] for k in ("Root", "InOut", "All", "Guide", "Bg", "Frame")):
                struct.pack_into("<ff", blyt_tut, an["off"] + 0x2C, 0.0, 0.0)
                struct.pack_into("<ff", blyt_tut, an["off"] + 0x44, 1.0, 1.0)
                blyt_tut[an["off"] + 10] = 255
        cur = an["parent"]

    off = winner["off"]
    blyt_tut[off + 8] |= 0x01
    blyt_tut[off + 10] = 255
    struct.pack_into("<ff", blyt_tut, off + 0x2C, 0.0, 0.0)
    struct.pack_into("<ff", blyt_tut, off + 0x44, 1.0, 1.0)
    struct.pack_into("<ff", blyt_tut, off + 0x4C, 136.0, 136.0)
    struct.pack_into("<16B", blyt_tut, off + 0x54, *([255] * 16))
    # CRITICAL FIX: bind directly to untouched vanilla mat_idx = 0 (P_DrcImage_00)!
    struct.pack_into("<H", blyt_tut, off + 0x64, 0)
    uv_cnt = blyt_tut[off + 0x66]
    if uv_cnt >= 1:
        struct.pack_into("<8f", blyt_tut, off + 0x68, u0, v0, u1, v0, u0, v1, u1, v1)
    remapped += 1
    print(f"  [TUT] {'/'.join(path[-3:]):48s} -> cell #{cell:2d} ({ATLAS_ICONS[cell]})")

c_map["blyt/PaMessageTipsDrcImageNN_00.bflyt"] = bytes(blyt_tut)
# Neutralize pulse/color animation on P_Color_* and P_Point_*
for lk in ("anim/PaMessageTipsDrcImageNN_00_Loop.bflan", "anim/PaMessageTipsDrcImage_00_Loop.bflan"):
    if lk in vc_map:
        c_map[lk] = vc_map[lk].replace(b"P_Color_", b"X_Color_").replace(b"P_Point_", b"X_Point_")
print(f"  [OK] Bound {remapped} tutorial button groups cleanly to mat_idx=0")

# ==============================================================================
# 4. Collapse 2-icon tutorial box (Change Weapon: Hold-Slide Swap + Pick weapon)
#    into ONE centered Weapon Swap icon inside MessageTipsRunTime_00.bflyt!
# ==============================================================================
print("\n=== 3. Collapsing 2-icon tutorial box -> single centered icon ===")
for k in sorted(c_map):
    if not (k.startswith("blyt/") and k.endswith(".bflyt")):
        continue
    if b"PaMessageTipsDrcImage" not in c_map[k] or k == "blyt/PaMessageTipsDrcImageNN_00.bflyt":
        continue
    mb = bytearray(vc_map.get(k, c_map[k]))
    mnodes = parse_flyt_tree(mb)
    # Find all prt1 panes instantiating PaMessageTipsDrcImage
    drc_prts = []
    for nd in mnodes:
        if nd["tag"] == b"prt1" and b"PaMessageTipsDrcImage" in mb[nd["off"] : nd["off"] + nd["sz"]]:
            tx, ty = struct.unpack_from("<ff", mb, nd["off"] + 0x2C)
            drc_prts.append((nd, tx, ty))
    print(f"  Inspecting {k}: {len(drc_prts)} DrcImage prt1 panes -> {[(n['name'], round(x,1), round(y,1)) for n, x, y in drc_prts]}")
    # Group by parent container (or top-level 2-image group)
    by_par = {}
    for nd, tx, ty in drc_prts:
        by_par.setdefault(nd["parent"], []).append((nd, tx, ty))

    changed = False
    for par_idx, plist in by_par.items():
        if len(plist) < 2:
            continue
        # Sort left-to-right by X coordinate
        plist.sort(key=lambda it: it[1])
        left_nd, lx, ly = plist[0]
        right_nd, rx, ry = plist[-1]
        if rx - lx < 40.0:
            continue
        # Center the left DrcImage box at X=0, hide the right DrcImage box
        struct.pack_into("<f", mb, left_nd["off"] + 0x2C, 0.0)
        struct.pack_into("<ff", mb, right_nd["off"] + 0x4C, 0.0, 0.0)
        mb[right_nd["off"] + 8] &= ~0x01
        mb[right_nd["off"] + 10] = 0
        print(f"    [SINGLE] Centered {left_nd['name']} (x {lx:.1f}->0.0) & hid {right_nd['name']} (x={rx:.1f})")
        # Also center left sub-caption txt1 and hide right sub-caption txt1 & middle arrow pic1 under same parent
        par_nd = mnodes[par_idx] if par_idx >= 0 else None
        if par_nd:
            for cid in par_nd["children"]:
                cnd = mnodes[cid]
                if cnd["idx"] in (left_nd["idx"], right_nd["idx"]):
                    continue
                cx, cy = struct.unpack_from("<ff", mb, cnd["off"] + 0x2C)
                nm_l = cnd["name"].lower()
                if cnd["tag"] == b"txt1" or "txt" in nm_l or "text" in nm_l or "guide" in nm_l:
                    if cx < -25.0:
                        struct.pack_into("<f", mb, cnd["off"] + 0x2C, 0.0)
                        print(f"    [SINGLE] Centered left caption {cnd['name']} (x {cx:.1f}->0.0)")
                    elif cx > 25.0:
                        struct.pack_into("<ff", mb, cnd["off"] + 0x4C, 0.0, 0.0)
                        mb[cnd["off"] + 8] &= ~0x01
                        mb[cnd["off"] + 10] = 0
                        print(f"    [SINGLE] Hid right caption {cnd['name']} (x={cx:.1f})")
                elif "arrow" in nm_l or "ya" in nm_l or (cnd["tag"] == b"pic1" and abs(cx) < 35.0 and abs(cy - ly) < 70.0):
                    struct.pack_into("<ff", mb, cnd["off"] + 0x4C, 0.0, 0.0)
                    mb[cnd["off"] + 8] &= ~0x01
                    mb[cnd["off"] + 10] = 0
                    print(f"    [SINGLE] Hid middle arrow/divider {cnd['name']} (x={cx:.1f}, y={cy:.1f})")
                elif cx > 40.0 and cnd["tag"] in (b"pan1", b"pic1", b"wnd1"):
                    # Right-side sub-container (e.g. N_ImageR_00 / P_BaseR_00)
                    struct.pack_into("<ff", mb, cnd["off"] + 0x4C, 0.0, 0.0)
                    mb[cnd["off"] + 8] &= ~0x01
                    mb[cnd["off"] + 10] = 0
                    print(f"    [SINGLE] Hid right-side container {cnd['name']} (x={cx:.1f})")
                elif cx < -40.0 and cnd["tag"] in (b"pan1", b"pic1", b"wnd1"):
                    struct.pack_into("<f", mb, cnd["off"] + 0x2C, 0.0)
                    print(f"    [SINGLE] Centered left-side container {cnd['name']} (x {cx:.1f}->0.0)")
        changed = True
    # Also handle case where the two prt1 panes live in separate sibling containers (e.g. N_ImageL / N_ImageR)
    if not changed and len(drc_prts) >= 2:
        # Check parent containers of the two prt1 panes
        parents = []
        for nd, tx, ty in drc_prts:
            if nd["parent"] >= 0:
                pnd = mnodes[nd["parent"]]
                px, py = struct.unpack_from("<ff", mb, pnd["off"] + 0x2C)
                parents.append((pnd, px, py))
        if len(parents) >= 2:
            parents.sort(key=lambda it: it[1])
            lp, lx, _ = parents[0]
            rp, rx, _ = parents[-1]
            if rx - lx > 40.0 and lp["parent"] == rp["parent"]:
                struct.pack_into("<f", mb, lp["off"] + 0x2C, 0.0)
                struct.pack_into("<ff", mb, rp["off"] + 0x4C, 0.0, 0.0)
                mb[rp["off"] + 8] &= ~0x01
                mb[rp["off"] + 10] = 0
                print(f"    [SINGLE-GRP] Centered {lp['name']} (x {lx:.1f}->0.0) & hid {rp['name']} (x={rx:.1f})")
                if lp["parent"] >= 0:
                    for cid in mnodes[lp["parent"]]["children"]:
                        cnd = mnodes[cid]
                        if cnd["idx"] in (lp["idx"], rp["idx"]): continue
                        if "arrow" in cnd["name"].lower() or cnd["tag"] == b"pic1":
                            struct.pack_into("<ff", mb, cnd["off"] + 0x4C, 0.0, 0.0)
                            mb[cnd["off"] + 8] &= ~0x01
                            mb[cnd["off"] + 10] = 0
                            print(f"    [SINGLE-GRP] Hid middle arrow {cnd['name']}")
                changed = True
    if changed:
        c_map[k] = bytes(mb)
        print(f"  [OK] Updated {k} for single centered icon")

com_comp = yaz0_enc(build_sarc(list(c_map.items()), ce))
bp_map["Layout/Common.sblarc"] = com_comp
bp_out = build_sarc(list(bp_map.items()), bpe)
open(bp_fp, "wb").write(bp_out)
print(f"\n=== ALL DONE! Saved Bootup.pack ({len(bp_out):,} B, real Yaz0). Relaunch BOTW! ===")
