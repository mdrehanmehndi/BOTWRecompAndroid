import ast, os, re, shutil, struct, subprocess, sys
import numpy as np
from PIL import Image, ImageDraw

HOME      = os.path.expanduser("~")
REPO      = os.path.join(HOME, "BOTWRecompAndroid")
PATCH_PY  = os.path.join(REPO, "tools/patch_shield_dodge_flurry_assets.py")
TUT_PY    = os.path.join(HOME, "fix_tutorials_mat0_and_single_weap.py")
MOD_ROMFS = "/storage/emulated/0/Download/BOTWRecompHotfix/mods/romfs"
UI_ASSETS = "/storage/emulated/0/Download/BOTWRecompHotfix/ui_assets"
OUT_ATLAS = "/sdcard/Download/preview_tutorial_atlas_512.png"
OUT_JOY   = "/sdcard/Download/preview_joystick_font_glyphs.png"

# ==============================================================================
# STEP 1: Update tools/patch_shield_dodge_flurry_assets.py
#         (Single-ring bold-arrow Joystick glyphs + clean Shield/Parry/Surf text)
# ==============================================================================
print("=== STEP 1: Updating joystick glyphs & tips in patch_shield_dodge_flurry_assets.py ===")
src = open(PATCH_PY, "r", encoding="utf-8").read()
bak_py = PATCH_PY + ".pre_polish_bak"
if not os.path.exists(bak_py):
    shutil.copy2(PATCH_PY, bak_py)

NEW_JOY_FN = '''def make_joystick_glyph(direction: str = "") -> Image.Image:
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

    return im.resize((120, 120), Image.Resampling.LANCZOS)'''

m_joy = re.search(
    r"def make_joystick_glyph\(.*?\n    return im\.resize\(\(120, 120\), Image\.Resampling\.LANCZOS\)",
    src,
    flags=re.S,
)
assert m_joy, "Could not locate make_joystick_glyph() in patch_shield_dodge_flurry_assets.py"
src = src[:m_joy.start()] + NEW_JOY_FN + src[m_joy.end():]

if "JOY_LR" not in src:
    anchor = 'JOY_DOWN    = "{Tag:0:1:0200}{G:E052}{Tag:0:1:ffff}"'
    assert anchor in src, "Could not locate JOY_DOWN constant"
    src = src.replace(
        anchor,
        anchor + '\nJOY_LR      = "{Tag:0:1:0200}{G:E054}{Tag:0:1:ffff}"',
        1,
    )

def replace_dict_entry(text: str, key: str, new_block: str) -> str:
    pat = re.compile(rf'"{re.escape(key)}":\s*\((?:[^()]|\([^()]*\))*\),', re.S)
    m = pat.search(text)
    assert m, f"Could not find multiline dict entry {key!r}"
    return text[:m.start()] + f'"{key}": (\n{new_block}\n        ),' + text[m.end():]

src = replace_dict_entry(
    src, "Player_07",
    '            f"Quickly tap {SHIELD_NORM}, then tap-and-drag on the 2nd tap (or guard with\\n"\n'
    '            f"{SHIELD_NORM}/{SHIELD_LOCK}, press {JUMP_GLYPH}, and tap screen midair) to surf. Steer with\\n"\n'
    '            f"{JOY_ANY}—uses shield durability, but lets you travel downhill fast!"'
)

src = replace_dict_entry(
    src, "Wolf_03",
    '            f"Parry: guard ({SHIELD_NORM} or {SHIELD_LOCK}) and drag {SHIELD_NORM} right before impact.\\n"\n'
    '            f"Shield Surf: quickly tap {SHIELD_NORM}, then tap-and-drag on the 2nd tap\\n"\n'
    '            f"(or guard + {JUMP_GLYPH} + tap screen midair)!"'
)

src = replace_dict_entry(
    src, "Tactics_26",
    '            f"When equipped with a shield, guard ({SHIELD_NORM} or {SHIELD_LOCK}) and drag {SHIELD_NORM}\\n"\n'
    '            f"right before an attack lands to deflect it for a chance to counter."'
)

src = replace_dict_entry(
    src, "0000",
    '            f"Guard ({SHIELD_NORM} or {SHIELD_LOCK}) and drag {SHIELD_NORM} right\\n"\n'
    '            f"before an attack lands to execute a\\n"\n'
    '            f"{{Tag:0:3:0000}}Perfect Guard{{Tag:0:3:ffff}}."'
)

src = replace_dict_entry(
    src, "0002",
    '            f"Shield Surf: quickly tap {SHIELD_NORM}, then\\n"\n'
    '            f"tap-and-drag on the 2nd tap\\n"\n'
    '            f"(or guard + {JUMP_GLYPH} + tap midair)."'
)

NEW_OP_GUIDE = '''    "EventFlowMsg/OperationGuide.msbt": {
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
    },'''

m_op = re.search(r'    "EventFlowMsg/OperationGuide\.msbt":\s*\{.*?\n    \},', src, flags=re.S)
assert m_op, "Could not locate OperationGuide.msbt block"
src = src[:m_op.start()] + NEW_OP_GUIDE + src[m_op.end():]

open(PATCH_PY, "w", encoding="utf-8").write(src)
print("  [OK] Updated patch_shield_dodge_flurry_assets.py")

# Save visual preview of the new joystick font glyphs right away
ns_joy = {"Image": Image, "ImageDraw": ImageDraw}
exec(NEW_JOY_FN, ns_joy)
jfn = ns_joy["make_joystick_glyph"]
dirs = [("", "Neutral"), ("up", "Up"), ("down", "Down"), ("lr", "Sideways"), ("left", "Left"), ("right", "Right")]
jprev = Image.new("RGBA", (len(dirs) * 160 + 20, 220), (16, 20, 24, 255))
jd = ImageDraw.Draw(jprev)
for i, (dk, lbl) in enumerate(dirs):
    g120 = jfn(dk)
    g40 = g120.resize((40, 40), Image.Resampling.LANCZOS)
    ox = 20 + i * 160
    # 120x120 closeup
    rgba120 = Image.new("RGBA", (120, 120), (255, 255, 255, 0)); rgba120.putalpha(g120)
    jprev.alpha_composite(rgba120, (ox + 10, 14))
    # Actual 40x40 in-game size
    rgba40 = Image.new("RGBA", (40, 40), (255, 255, 255, 0)); rgba40.putalpha(g40)
    jprev.alpha_composite(rgba40, (ox + 50, 148))
    jd.text((ox + 42, 196), lbl, fill=(170, 235, 215, 255))
jprev.convert("RGB").save(OUT_JOY)
print(f"  [OK] Saved joystick glyph preview -> {OUT_JOY}")

# ==============================================================================
# STEP 2: Run patch_shield_dodge_flurry_assets.py (rebuilds Font_US, Bootup_USen,
#         Bootup.pack w/ Flurry Rush restore, RSTB, and mirrors via rish)
# ==============================================================================
print("\n=== STEP 2: Running patch_shield_dodge_flurry_assets.py ===")
r = subprocess.run([sys.executable, PATCH_PY], check=False)
if r.returncode != 0:
    print(f"[ERR] patch_shield_dodge_flurry_assets.py exited with {r.returncode}")
    sys.exit(r.returncode)

# ==============================================================================
# STEP 3: Load Yaz0 / SARC / RG8 helpers cleanly from fix_tutorials_mat0_and_single_weap.py
#         (AST-filtered: imports, constants, and functions ONLY — no top-level run)
# ==============================================================================
print("\n=== STEP 3: Upgrading Ability Controls atlas to crisp 512x512 (Option A Dual-Shield) ===")
tut_src = open(TUT_PY, "r", encoding="utf-8").read()
tree = ast.parse(tut_src)
helper_nodes = []
for node in tree.body:
    if node.lineno > 215:
        break
    if isinstance(node, (ast.Import, ast.ImportFrom, ast.Assign, ast.FunctionDef)):
        helper_nodes.append(node)
mod_ast = ast.Module(body=helper_nodes, type_ignores=[])
H = {}
exec(compile(mod_ast, TUT_PY, "exec"), H)

def make_single_ring_joystick_hi() -> Image.Image:
    s = 256
    im = Image.new("L", (s, s), 0)
    d = ImageDraw.Draw(im)
    d.ellipse((24, 24, s - 24, s - 24), outline=255, width=15)
    d.ellipse((92, 92, s - 92, s - 92), fill=255)
    return im

def load_alpha_hi(stem: str) -> Image.Image:
    if stem == "__JOYSTICK__": return make_single_ring_joystick_hi()
    if stem == "__RIPPLE__":   return H["make_tap_ripple"]()
    if stem == "__MAP__":      return H["make_clean_map"]()
    p = os.path.join(UI_ASSETS, f"{stem}.png")
    if os.path.exists(p):
        im = Image.open(p).convert("RGBA")
        a = im.getchannel("A")
        return im.convert("L") if np.asarray(a).min() >= 250 else a
    return H["load_icon_alpha"](stem)

def paste_crisp_icon(canvas: Image.Image, stem: str, cx: int, cy: int, max_sz: int, with_ring: bool = True, ring_mult: float = 1.46):
    if with_ring:
        ring_p = os.path.join(UI_ASSETS, "ring_small.png")
        rs = int(round(max_sz * ring_mult))
        if os.path.exists(ring_p):
            ra = Image.open(ring_p).convert("RGBA").getchannel("A").resize((rs, rs), Image.Resampling.LANCZOS)
            rr = Image.new("RGBA", (rs, rs), (255, 255, 255, 0)); rr.putalpha(ra)
            canvas.alpha_composite(rr, (cx - rs // 2, cy - rs // 2))
        else:
            d = ImageDraw.Draw(canvas)
            r = rs // 2
            d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=(255, 255, 255, 235), width=max(2, rs // 22))
    ico = load_alpha_hi(stem)
    sa = np.asarray(ico, dtype=np.uint8)
    ys, xs = np.where(sa > 16)
    if len(xs) == 0:
        return
    crop = ico.crop((int(xs.min()), int(ys.min()), int(xs.max()) + 1, int(ys.max()) + 1))
    iw, ih = crop.size
    sc = min(max_sz / float(iw), max_sz / float(ih))
    nw, nh = max(1, int(round(iw * sc))), max(1, int(round(ih * sc)))
    res = crop.resize((nw, nh), Image.Resampling.LANCZOS)
    rarr = np.clip(np.power(np.asarray(res, dtype=np.float32) / 255.0, 0.72) * 1.18, 0.0, 1.0)
    rgba = Image.new("RGBA", (nw, nh), (255, 255, 255, 0))
    rgba.putalpha(Image.fromarray((rarr * 255.0).round().astype(np.uint8), "L"))
    canvas.alpha_composite(rgba, (cx - nw // 2, cy - nh // 2))

weap_swap_stem = "res_063_white" if os.path.exists(os.path.join(UI_ASSETS, "res_063_white.png")) else "switch_arrow"
ATLAS_ICONS = [
    "menu_settings_bag",  #  0: Plus / Inventory
    "map_btn",            #  1: Minus / Map
    "action_sword",       #  2: Y / Weapon / Flurry
    "jump",               #  3: X / Jump
    "__RIPPLE__",         #  4: A / Tap Screen
    "cross",              #  5: B / Cancel
    "rune_2_magnesis",    #  6: L / Runes
    "action_throw",       #  7: R / Throw
    "__DUAL_SHIELD__",    #  8: ZL / Option A: Shield Lock + Normal Shield paired
    "action_bow",         #  9: ZR / Bow
    "__JOYSTICK__",       # 10: L-Stick / R-Stick (single clean ring + dot)
    "crouch",             # 11: L3 / Crouch
    "scope",              # 12: R3 / Scope
    "rune_2_magnesis",    # 13: D-Up / Rune Fan
    "action_horse",       # 14: D-Down / Whistle
    weap_swap_stem,       # 15: D-Right / D-Left / Weapon Swap
]

# Render at 1024x1024 (256x256 per cell), downscale to 512x512 (128x128 per cell)
atlas_hi = Image.new("RGBA", (1024, 1024), (0, 0, 0, 0))
for idx, st in enumerate(ATLAS_ICONS):
    c, r_idx = idx % 4, idx // 4
    cx, cy = c * 256 + 128, r_idx * 256 + 128
    if st == "__DUAL_SHIELD__":
        # Option A: Shield Lock (left) + Normal Shield (right), crisp & balanced inside cell
        paste_crisp_icon(atlas_hi, "action_ability", cx - 58, cy, 74, with_ring=True, ring_mult=1.42)
        paste_crisp_icon(atlas_hi, "action_shield",  cx + 58, cy, 74, with_ring=True, ring_mult=1.42)
    elif st in ("__JOYSTICK__", "__RIPPLE__"):
        # NO outer ring_small wrapper so joystick is strictly 1 ring + 1 dot!
        paste_crisp_icon(atlas_hi, st, cx, cy, 192, with_ring=False)
    else:
        paste_crisp_icon(atlas_hi, st, cx, cy, 134, with_ring=True, ring_mult=1.46)

atlas_512 = atlas_hi.resize((512, 512), Image.Resampling.LANCZOS)
rg8_512 = H["rgba_to_rg8"](atlas_512)

# Save visual preview on dark BOTW card background
prev_bg = Image.new("RGBA", (512, 512), (18, 24, 28, 255))
prev_bg.alpha_composite(atlas_512, (0, 0))
pd = ImageDraw.Draw(prev_bg)
for k in range(1, 4):
    pd.line([(k * 128, 0), (k * 128, 512)], fill=(48, 62, 68, 255), width=1)
    pd.line([(0, k * 128), (512, k * 128)], fill=(48, 62, 68, 255), width=1)
prev_bg.convert("RGB").save(OUT_ATLAS)
print(f"  [OK] Saved 512x512 tutorial atlas preview -> {OUT_ATLAS}")

# Inject 512x512 atlas into Bootup.pack -> Layout/Common.sblarc -> timg/__Combined.bntx
bp_fp = os.path.join(MOD_ROMFS, "Pack/Bootup.pack")
bpe, bp_entries = H["parse_sarc"](open(bp_fp, "rb").read())
bp_map = dict(bp_entries)
ce, c_entries = H["parse_sarc"](bp_map["Layout/Common.sblarc"])
c_map = dict(c_entries)
bntx = bytearray(c_map["timg/__Combined.bntx"])

nx = bntx.find(b"NX  ")
tcnt, arr_ptr = struct.unpack_from("<IQ", bntx, nx + 4)
targets = {}
for i in range(tcnt):
    br = struct.unpack_from("<Q", bntx, arr_ptr + i * 8)[0]
    nm_ptr = struct.unpack_from("<Q", bntx, br + 0x60)[0]
    nlen = struct.unpack_from("<H", bntx, nm_ptr)[0]
    tname = bntx[nm_ptr + 2 : nm_ptr + 2 + nlen].decode("utf-8", "ignore")
    if tname in ("Nt_GamePadIllustSnn_00^f", "Nt_GamePadIllustSnn_01^f", "Nt_GamePadIllustSnn_02^f", "Nt_GamePadIllustSnn_03^f"):
        pof = struct.unpack_from("<Q", bntx, br + 0x70)[0]
        targets[tname] = {
            "br": br,
            "pof": pof,
            "mip0": struct.unpack_from("<Q", bntx, pof)[0],
            "isz": struct.unpack_from("<I", bntx, br + 0x50)[0],
            "bhl": struct.unpack_from("<I", bntx, br + 0x34)[0] & 7,
        }

assert len(targets) == 4, f"Expected 4 Nt_GamePadIllustSnn textures, found {len(targets)}"
ordered = [targets[f"Nt_GamePadIllustSnn_0{k}^f"] for k in range(4)]
base_mip0 = ordered[0]["mip0"]
contiguous = all(ordered[k]["mip0"] == base_mip0 + k * 0x20000 and ordered[k]["isz"] == 0x20000 for k in range(4))

if contiguous:
    swz_512 = H["swizzle_rg8"](rg8_512, 0x80000, 4)
    assert np.array_equal(rg8_512, H["deswizzle_rg8"](swz_512, 512, 512, 4)), "512x512 RG8 swizzle round-trip failed!"
    bntx[base_mip0 : base_mip0 + 0x80000] = swz_512
    for k, info in enumerate(ordered):
        br = info["br"]
        struct.pack_into("<II", bntx, br + 0x24, 512, 512)
        struct.pack_into("<I",  bntx, br + 0x34, 4)
        struct.pack_into("<I",  bntx, br + 0x50, 0x80000)
        struct.pack_into("<Q",  bntx, info["pof"], base_mip0)
    print(f"  [BNTX] Upgraded Nt_GamePadIllustSnn_00..03^f IN-PLACE to 512x512 RG8 (0x80000 @ 0x{base_mip0:X}, zero BNTX growth!)")
else:
    # Safe fallback: 256x256 fits inside each individual 0x20000 buffer
    atlas_256 = atlas_hi.resize((256, 256), Image.Resampling.LANCZOS)
    rg8_256 = H["rgba_to_rg8"](atlas_256)
    swz_256 = H["swizzle_rg8"](rg8_256, 0x20000, 4)
    assert np.array_equal(rg8_256, H["deswizzle_rg8"](swz_256, 256, 256, 4))
    for k, info in enumerate(ordered):
        br = info["br"]
        bntx[info["mip0"] : info["mip0"] + 0x20000] = swz_256
        struct.pack_into("<II", bntx, br + 0x24, 256, 256)
    print("  [BNTX] Upgraded Nt_GamePadIllustSnn_00..03^f to 256x256 RG8")

c_map["timg/__Combined.bntx"] = bytes(bntx)
com_comp = H["yaz0_enc"](H["build_sarc"](list(c_map.items()), ce))
bp_map["Layout/Common.sblarc"] = com_comp
bp_out = H["build_sarc"](list(bp_map.items()), bpe)
open(bp_fp, "wb").write(bp_out)
print(f"  [OK] Repacked {bp_fp} ({len(bp_out):,} bytes, Common.sblarc={len(com_comp):,} bytes Yaz0)")

# Mirror updated Bootup.pack via rish to Android app data
rish_bin = shutil.which("rish") or (os.path.join(HOME, "rish") if os.path.exists(os.path.join(HOME, "rish")) else None)
mirror_dsts = [
    "/storage/emulated/0/Android/data/com.botwrecomp.android/files/hotfix/mods/romfs/Pack/Bootup.pack",
    "/storage/emulated/0/Android/data/com.botwrecomp.android/files/mods/romfs/Pack/Bootup.pack",
]
if rish_bin:
    cmd = " && ".join(f'cp -f "{bp_fp}" "{d}"' for d in mirror_dsts)
    mr = subprocess.run([rish_bin, "-c", cmd], capture_output=True, text=True)
    if mr.returncode == 0:
        print("  [OK] Mirrored updated Bootup.pack to Android app data via rish")
    else:
        print(f"  [WARN] rish mirror returned {mr.returncode}: {mr.stderr.strip()}")
else:
    print("  [INFO] rish not found in PATH — Bootup.pack updated in Download/BOTWRecompHotfix/mods/romfs/Pack/")

print("\nALL DONE! Open these two previews in your Gallery to inspect before launching:")
print("  1)", OUT_ATLAS)
print("  2)", OUT_JOY)
