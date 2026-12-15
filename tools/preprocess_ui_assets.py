#!/usr/bin/env python3
"""
Preprocesses all BOTW custom gameplay HUD assets into /storage/emulated/0/Download/BOTWRecompHotfix/ui_assets/:
- cross.png from /storage/emulated/0/Download/cross.png (preserving ink splatter + adding subtle sumi-e flecks,
  plus tight inner bloom cross_glow_inner.png and wide outer halo cross_glow.png)
- High-res 512x512 Japanese sumi-e restyled border_action.png & border_joystick.png (+ 512x512 glows)
- High-res 256x256 sumi-wash frosted light-grey thumb knob (joystick_knob.png)
- Organic hand-painted Japanese sumi-e switch_arrow.png & switch_bow.png at 4x supersampling
- Tightly centered, enlarged crouch.png (dead-center dense body crop)
- All 8 crisp pure-white (#FFFFFF) BOTW Rune icons (rune_0..7) + thin glows + enso cutout rings
- Japanese sumi-e enso ring_small + 10 combat cutout rings + 512x48 sumi-e XP bar & upward glow
"""

from collections import deque
import json
import math
import os
import sys
import numpy as np
from PIL import Image, ImageDraw, ImageFilter

SRC_DIR = "/storage/emulated/0/Download/UI"
CUSTOM_CROSS = "/storage/emulated/0/Download/cross.png"
DST_DIR = "/storage/emulated/0/Download/BOTWRecompHotfix/ui_assets"

SMALL_TILE = 160
RUNE_TILE = 192
HIRES_TILE = 512
KNOB_TILE = 256

# Standard small/icon sprites (160x160 in Atlas 1 & 2; borders handled separately at 512x512)
SMALL_ASSET_MAP = [
    ("action sword.png", "action_sword"),
    ("action_ability.png", "action_ability"),
    ("action_bow.png", "action_bow"),
    ("action_dash.png", "action_dash"),
    ("action_horse.png", "action_horse"),
    ("action_shield.png", "action_shield"),
    ("cross.png", "cross"),
    ("crouch.png", "crouch"),
    ("jump.png", "jump"),
    ("menu_settings_bag.png", "menu_settings_bag"),
    ("menu_settings_cloth.png", "menu_settings_cloth"),
    ("menu_settings_helmet.png", "menu_settings_helmet"),
    ("menu_settings_setting.png", "menu_settings_setting"),
    ("menu_settings_weapon.png", "menu_settings_weapon"),
    ("res_063_white.png", "res_063_white"),
    ("ring small.png", "ring_small"),
    ("scope.png", "scope"),
]

CUTOUT_RING_SPECS = [
    ("ring_cut_sword",        "action_sword",   0.88, 9),
    ("ring_cut_bow",          "action_bow",     0.88, 9),
    ("ring_cut_shield",       "action_shield",  0.86, 8),
    ("ring_cut_ability",      "action_ability", 0.86, 8),
    ("ring_cut_jump",         "jump",           0.88, 8),
    ("ring_cut_crouch",       "crouch",         0.90, 9),
    ("ring_cut_quick_weap",   "res_063_white",  0.86, 8),
    ("ring_cut_switch_bow",   "switch_bow",     0.86, 8),
    ("ring_cut_switch_arrow", "switch_arrow",   0.88, 9),
    ("ring_cut_cancel",       "cross",          0.84, 8),
]

RUNE_SPECS = [
    (0, "rune_0_bomb"),
    (1, "rune_1_cube"),
    (2, "rune_2_magnesis"),
    (3, "rune_3_stasis"),
    (4, "rune_4_cryonis"),
    (5, "rune_5_camera"),
    (6, "rune_6_cycle"),
    (7, "rune_7_amiibo"),
]

CUSTOM_RUNE_FILES = {
    0: "/storage/emulated/0/Download/rune/round bomb.png",
    1: "/storage/emulated/0/Download/rune/square bomb.png",
    2: "/storage/emulated/0/Download/rune/magnesis.png",
    3: "/storage/emulated/0/Download/rune/magnet.png",
    4: "/storage/emulated/0/Download/rune/cryonis.png",
    5: "/storage/emulated/0/Download/rune/camera.png",
    7: "/storage/emulated/0/Download/rune/amibbo.png",
}

CONTEXTUAL_SPECS = [
    ("action_throw",     "ring_cut_throw",     0.86, 8),
    ("action_soothe",    "ring_cut_soothe",    0.86, 8),
    ("action_underfoot", "ring_cut_underfoot", 0.86, 8),
    ("action_push",      "ring_cut_push",      0.86, 8),
    ("action_pull",      "ring_cut_pull",      0.86, 8),
    ("action_pin",       "ring_cut_pin",       0.84, 8),
    ("action_capture",   "ring_cut_capture",   0.86, 8),
    ("action_selfie",    "ring_cut_selfie",    0.86, 8),
]


def smoothstep(edge0: float, edge1: float, x: np.ndarray) -> np.ndarray:
    t = np.clip((x - edge0) / (edge1 - edge0), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


def make_value_noise(h: int, w: int, grid_y: int, grid_x: int, seed: int) -> np.ndarray:
    rng = np.random.default_rng(seed)
    coarse = rng.random((grid_y, grid_x), dtype=np.float32)
    im = Image.fromarray((coarse * 255.0).astype(np.uint8), mode="L")
    up = im.resize((w, h), Image.Resampling.BICUBIC)
    return np.asarray(up, dtype=np.float32) / 255.0


def apply_painterly_brush_texture(alpha: np.ndarray, seed: int, strength: float = 0.25) -> np.ndarray:
    h, w = alpha.shape
    n1 = make_value_noise(h, w, 22, 22, seed)
    n2 = make_value_noise(h, w, 64, 64, seed + 17)
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    ang = np.arctan2(yy - h * 0.5, xx - w * 0.5)
    ang_mod = 0.5 + 0.5 * (np.sin(ang * 7.0 + 1.3) * 0.6 + np.cos(ang * 13.0 - 0.7) * 0.4)
    brush = 0.48 * n1 + 0.36 * n2 + 0.16 * ang_mod

    edge_blur = np.asarray(
        Image.fromarray((alpha * 255.0).round().astype(np.uint8), mode="L").filter(ImageFilter.GaussianBlur(radius=1.3)),
        dtype=np.float32,
    ) / 255.0
    is_edge = (alpha > 0.02) & (edge_blur < 0.96)
    out = alpha.copy()
    interior_tex = 1.0 - strength * 0.55 * np.clip(1.0 - brush * 1.25, 0.0, 1.0)
    out *= interior_tex
    out[is_edge] *= np.clip(0.56 + 0.64 * brush[is_edge], 0.18, 1.0)
    out[out < (3.0 / 255.0)] = 0.0
    return np.clip(out, 0.0, 1.0)


def extract_clean_alpha(im: Image.Image) -> np.ndarray:
    arr = np.asarray(im.convert("RGBA"), dtype=np.float32) / 255.0
    r, g, b, a = arr[:, :, 0], arr[:, :, 1], arr[:, :, 2], arr[:, :, 3]
    lum_max = np.maximum(np.maximum(r, g), b)

    corners_lum = np.mean([lum_max[0, 0], lum_max[0, -1], lum_max[-1, 0], lum_max[-1, -1]])
    corners_alpha = np.mean([a[0, 0], a[0, -1], a[-1, 0], a[-1, -1]])
    opaque_mask = a > 0.25
    dark_opaque_frac = float(np.mean(lum_max[opaque_mask] < 0.08)) if np.any(opaque_mask) else 0.0

    if (corners_alpha > 0.5 and corners_lum < 0.12) or dark_opaque_frac > 0.05:
        key_a = smoothstep(0.03, 0.26, lum_max)
        alpha = np.minimum(a, key_a)
    else:
        alpha = a.copy()
        near_black = lum_max < 0.03
        alpha[near_black] *= smoothstep(0.0, 0.03, lum_max[near_black])

    alpha[alpha < (3.0 / 255.0)] = 0.0
    return np.clip(alpha, 0.0, 1.0)


def fit_centered_square(alpha: np.ndarray, out_size: int, fill_ratio: float,
                        center_by_mass: bool = False) -> Image.Image:
    ys, xs = np.where(alpha > (8.0 / 255.0))
    if len(xs) == 0 or len(ys) == 0:
        return Image.new("RGBA", (out_size, out_size), (255, 255, 255, 0))

    x0, x1 = int(xs.min()), int(xs.max()) + 1
    y0, y1 = int(ys.min()), int(ys.max()) + 1
    crop_a = (alpha[y0:y1, x0:x1] * 255.0).round().astype(np.uint8)
    mask_im = Image.fromarray(crop_a, mode="L")

    cw, ch = mask_im.size
    target_dim = max(1, int(round(out_size * fill_ratio)))
    scale = min(target_dim / float(cw), target_dim / float(ch))
    nw = max(1, int(round(cw * scale)))
    nh = max(1, int(round(ch * scale)))

    resized_a = mask_im.resize((nw, nh), Image.Resampling.LANCZOS)
    canvas_a = Image.new("L", (out_size, out_size), 0)

    if center_by_mass:
        ra = np.asarray(resized_a, dtype=np.float32)
        yy, xx = np.mgrid[0:nh, 0:nw].astype(np.float32)
        wsum = float(ra.sum()) + 1e-5
        cx_mass = float((xx * ra).sum()) / wsum
        cy_mass = float((yy * ra).sum()) / wsum
        ox = int(round(out_size * 0.5 - cx_mass))
        oy = int(round(out_size * 0.5 - cy_mass))
        ox = max(2, min(out_size - nw - 2, ox))
        oy = max(2, min(out_size - nh - 2, oy))
    else:
        ox = (out_size - nw) // 2
        oy = (out_size - nh) // 2

    canvas_a.paste(resized_a, (ox, oy))
    white = Image.new("L", (out_size, out_size), 255)
    return Image.merge("RGBA", (white, white, white, canvas_a))


def make_thin_rim_glow(sprite_rgba: Image.Image, radius_rim: float = 2.8, radius_core: float = 1.5) -> Image.Image:
    w, h = sprite_rgba.size
    alpha_l = sprite_rgba.getchannel("A")

    blur_rim = alpha_l.filter(ImageFilter.GaussianBlur(radius=radius_rim))
    blur_core = alpha_l.filter(ImageFilter.GaussianBlur(radius=radius_core))

    a_src = np.asarray(alpha_l, dtype=np.float32) / 255.0
    a_rim = np.asarray(blur_rim, dtype=np.float32) / 255.0
    a_core = np.asarray(blur_core, dtype=np.float32) / 255.0

    outer_corona = np.clip(a_rim - a_src * 0.42, 0.0, 1.0)
    glow = np.clip(np.power(outer_corona, 1.32) * 1.18 + np.power(a_core, 1.52) * 0.44, 0.0, 1.0)

    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    nx = np.abs(xx / (w - 1.0) * 2.0 - 1.0)
    ny = np.abs(yy / (h - 1.0) * 2.0 - 1.0)
    edge_fade = 1.0 - smoothstep(0.92, 0.995, np.maximum(nx, ny))
    glow *= edge_fade

    glow_u8 = (np.clip(glow, 0.0, 1.0) * 255.0).round().astype(np.uint8)
    white = Image.new("L", (w, h), 255)
    return Image.merge("RGBA", (white, white, white, Image.fromarray(glow_u8, mode="L")))


def make_wide_outer_halo(sprite_rgba: Image.Image, radius: float = 9.0) -> Image.Image:
    """Wide luminous Gaussian outer aura (zero offset) for glowing white close X."""
    w, h = sprite_rgba.size
    alpha_l = sprite_rgba.getchannel("A")
    blur = alpha_l.filter(ImageFilter.GaussianBlur(radius=radius))
    a_b = np.asarray(blur, dtype=np.float32) / 255.0
    glow = np.clip(np.power(a_b, 0.85) * 1.35, 0.0, 1.0)

    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    nx = np.abs(xx / (w - 1.0) * 2.0 - 1.0)
    ny = np.abs(yy / (h - 1.0) * 2.0 - 1.0)
    edge_fade = 1.0 - smoothstep(0.88, 0.99, np.maximum(nx, ny))
    glow *= edge_fade

    glow_u8 = (np.clip(glow, 0.0, 1.0) * 255.0).round().astype(np.uint8)
    white = Image.new("L", (w, h), 255)
    return Image.merge("RGBA", (white, white, white, Image.fromarray(glow_u8, mode="L")))


def process_cross_with_splatter(cross_path: str) -> tuple:
    """
    Loads /storage/emulated/0/Download/cross.png, keys black background cleanly while
    preserving all existing ink splatter/flecks, adds tasteful sumi-e dust flecks near
    the tapered stroke ends, and returns (cross_rgba, cross_glow_outer, cross_glow_inner).
    """
    with Image.open(cross_path) as im:
        clean_a = extract_clean_alpha(im)

    # Fit centered at 160x160 with room for wide outer aura
    cross_im = fit_centered_square(clean_a, SMALL_TILE, 0.74)
    a_arr = np.asarray(cross_im.getchannel("A"), dtype=np.float32) / 255.0

    # Add a few tiny organic sumi-e ink-brush splatter flecks near tapered stroke ends
    fleck_layer = Image.new("L", (SMALL_TILE, SMALL_TILE), 0)
    fd = ImageDraw.Draw(fleck_layer)
    rng = np.random.default_rng(771)
    # Four stroke-end anchor regions around the X
    anchors = [(0.24, 0.22), (0.76, 0.21), (0.21, 0.78), (0.77, 0.79)]
    for ax, ay in anchors:
        for _ in range(3):
            fx = (ax + rng.uniform(-0.07, 0.07)) * SMALL_TILE
            fy = (ay + rng.uniform(-0.07, 0.07)) * SMALL_TILE
            fr = rng.uniform(0.9, 2.0)
            fd.ellipse((fx - fr, fy - fr, fx + fr, fy + fr), fill=int(rng.integers(140, 235)))
    fleck_arr = np.asarray(fleck_layer.filter(ImageFilter.GaussianBlur(radius=0.45)), dtype=np.float32) / 255.0
    combined_a = np.clip(np.maximum(a_arr, fleck_arr * 0.85), 0.0, 1.0)

    white = Image.new("L", (SMALL_TILE, SMALL_TILE), 255)
    cross_rgba = Image.merge("RGBA", (white, white, white,
                                      Image.fromarray((combined_a * 255.0).round().astype(np.uint8), mode="L")))

    # Two dedicated glow layers: wide soft outer aura + tight bright inner bloom
    glow_outer = make_wide_outer_halo(cross_rgba, radius=8.8)
    glow_inner_l = cross_rgba.getchannel("A").filter(ImageFilter.GaussianBlur(radius=2.2))
    gi_arr = np.clip(np.power(np.asarray(glow_inner_l, dtype=np.float32) / 255.0, 0.78) * 1.35, 0.0, 1.0)
    glow_inner = Image.merge("RGBA", (white, white, white,
                                      Image.fromarray((gi_arr * 255.0).round().astype(np.uint8), mode="L")))
    return cross_rgba, glow_outer, glow_inner


def process_crouch_centered(crouch_path: str) -> Image.Image:
    """
    Crops /storage/emulated/0/Download/UI/crouch.png to its dense crouching silhouette
    (trimming sparse wispy ground-dust whiskers on the sides that pushed it off-center),
    centers its visual mass dead-center, and scales it boldly inside 160x160.
    """
    with Image.open(crouch_path) as im:
        clean_a = extract_clean_alpha(im)

    h, w = clean_a.shape
    # Keep columns & rows belonging to the solid crouching figure (ignore sparse wispy edges)
    dense = clean_a > 0.35
    col_mass = dense.sum(axis=0)
    row_mass = dense.sum(axis=1)
    c_thr = max(6, int(col_mass.max() * 0.06))
    r_thr = max(6, int(row_mass.max() * 0.05))
    xs = np.where(col_mass >= c_thr)[0]
    ys = np.where(row_mass >= r_thr)[0]
    if len(xs) > 0 and len(ys) > 0:
        pad_x = max(12, int((xs.max() - xs.min()) * 0.04))
        pad_y = max(12, int((ys.max() - ys.min()) * 0.04))
        x0 = max(0, int(xs.min()) - pad_x)
        x1 = min(w, int(xs.max()) + pad_x)
        y0 = max(0, int(ys.min()) - pad_y)
        y1 = min(h, int(ys.max()) + pad_y)
        cropped = clean_a[y0:y1, x0:x1]
    else:
        cropped = clean_a

    return fit_centered_square(cropped, SMALL_TILE, 0.88, center_by_mass=True)


def generate_border_action_512(src_path: str) -> tuple:
    """
    Restores the clean circular silhouette and compact proportions of /storage/emulated/0/Download/UI/border action.png
    at 512x512, applying only a subtle 2-3px organic Japanese sumi-e ink-brush softening so the 4 compact
    cardinal notches are gently curved with light dry-brush bristle grain (zero circle distortion or inflation).
    """
    with Image.open(src_path) as im:
        clean_a = extract_clean_alpha(im)

    # Supersample to 1024x1024 (2x of 512x512) with original compact proportions (0.88 fill)
    s = HIRES_TILE * 2
    base_1024 = fit_centered_square(clean_a, s, 0.88)
    a_im = base_1024.getchannel("A")

    # Gentle core reinforcement + 4.5px (@1024 = ~2.25px @512) signed-level softening so straight
    # cardinal notch edges subtly curve into organic ink strokes without inflating notches or warping the circle
    a_raw = np.asarray(a_im, dtype=np.float32) / 255.0
    a_dil = np.asarray(a_im.filter(ImageFilter.MaxFilter(3)), dtype=np.float32) / 255.0
    a_core = np.clip(0.55 * a_raw + 0.45 * a_dil, 0.0, 1.0)

    soft_im = Image.fromarray((a_core * 255.0).round().astype(np.uint8), mode="L").filter(ImageFilter.GaussianBlur(radius=4.2))
    a_soft = np.asarray(soft_im, dtype=np.float32) / 255.0
    curved = smoothstep(0.26, 0.64, a_soft)

    # Light stroke-width variation & dry-brush bristle grain without distorting circular geometry
    yy, xx = np.mgrid[0:s, 0:s].astype(np.float32)
    ang = np.arctan2(yy - s * 0.5, xx - s * 0.5)
    n_coarse = make_value_noise(s, s, 28, 28, 601)
    n_bristle = make_value_noise(s, s, 140, 140, 623)

    bristle_mod = np.clip(0.90 + 0.14 * (n_bristle - 0.35) + 0.08 * np.sin(ang * 3.0 + 0.8) + 0.06 * (n_coarse - 0.5), 0.72, 1.04)
    # Apply subtle dry-brush variation mainly near edges to keep crisp inner/outer ring spacing
    is_edge = (curved > 0.02) & (curved < 0.96)
    alpha_1024 = curved * np.clip(0.94 + 0.08 * (n_coarse - 0.5), 0.82, 1.0)
    alpha_1024[is_edge] *= bristle_mod[is_edge]
    alpha_1024[alpha_1024 < (4.0 / 255.0)] = 0.0

    a_hi = Image.fromarray((np.clip(alpha_1024, 0.0, 1.0) * 255.0).round().astype(np.uint8), mode="L")
    a_lo = a_hi.resize((HIRES_TILE, HIRES_TILE), Image.Resampling.LANCZOS)
    white = Image.new("L", (HIRES_TILE, HIRES_TILE), 255)
    border_rgba = Image.merge("RGBA", (white, white, white, a_lo))
    glow_rgba = make_thin_rim_glow(border_rgba, radius_rim=4.6, radius_core=2.1)
    return border_rgba, glow_rgba


def generate_border_joystick_512() -> tuple:
    """
    Procedurally generates border_joystick.png at 4x supersampling (2048x2048 -> Lanczos -> 512x512)
    with ZERO Gaussian blur on the base sprite: razor-sharp concentric outer & inner Japanese
    sumi-e ink-brush arcs, tapered calligraphic ends, bristle grain, and crisp dotted/dashed ticks.
    """
    s = 2048
    yy, xx = np.mgrid[0:s, 0:s].astype(np.float32)
    dx = xx - s * 0.5
    dy = yy - s * 0.5
    r = np.sqrt(dx * dx + dy * dy) / (s * 0.5)
    ang = np.arctan2(dy, dx)  # [-pi, pi]

    n_coarse = make_value_noise(s, s, 32, 32, 653)
    n_med = make_value_noise(s, s, 96, 96, 661)
    n_bristle = make_value_noise(s, s, 220, 220, 677)
    bristle_rad = 0.0050 * (n_bristle - 0.5) + 0.0030 * (n_med - 0.5)

    def arc_taper(ang_arr: np.ndarray, start_deg: float, end_deg: float, fade_rad: float = 0.16) -> np.ndarray:
        a0 = math.radians(start_deg)
        a1 = math.radians(end_deg)
        # Signed angular distance modulo 2*pi (use +4*pi so zero phase shift!)
        d_start = (ang_arr - a0 + math.pi * 4.0) % (math.pi * 2.0)
        d_end = (a1 - ang_arr + math.pi * 4.0) % (math.pi * 2.0)
        span = (a1 - a0 + math.pi * 4.0) % (math.pi * 2.0)
        inside = (d_start <= span)
        t_s = np.where(inside, smoothstep(0.0, fade_rad, d_start), 0.0)
        t_e = np.where(inside, smoothstep(0.0, fade_rad, d_end), 0.0)
        return np.minimum(t_s, t_e)

    # 1. Primary outer Japanese sumi-e circle with crisp artistic gap on left-lower rim (142..166 deg)
    r_main = 0.842 + 0.004 * np.sin(ang * 2.0 + 0.8) + 0.0045 * (n_coarse - 0.5)
    w_main = 0.030 * (0.80 + 0.32 * np.sin(ang + 1.1) + 0.20 * (n_coarse - 0.5))
    t_main = arc_taper(ang, 166.0, 142.0, fade_rad=0.14)
    a_main = (1.0 - smoothstep(w_main * 0.52, w_main * 0.86, np.abs(r - r_main) + bristle_rad)) * (0.18 + 0.82 * t_main) * (t_main > 0.01)

    # 2. Inner upper & lower concentric calligraphic arcs (matching original double-arc joystick feel)
    r_in_top = 0.772 + 0.0035 * np.cos(ang * 3.0 - 0.4) + 0.0035 * (n_coarse - 0.5)
    t_top = arc_taper(ang, -142.0, -32.0, fade_rad=0.22)
    w_top = 0.021 * (0.40 + 0.72 * t_top)
    a_top = (1.0 - smoothstep(w_top * 0.50, w_top * 0.85, np.abs(r - r_in_top) + bristle_rad * 0.85)) * t_top

    r_in_bot = 0.776 + 0.0035 * np.sin(ang * 3.0 + 0.7) + 0.0035 * (n_coarse - 0.5)
    t_bot = arc_taper(ang, 36.0, 134.0, fade_rad=0.22)
    w_bot = 0.020 * (0.40 + 0.72 * t_bot)
    a_bot = (1.0 - smoothstep(w_bot * 0.50, w_bot * 0.85, np.abs(r - r_in_bot) + bristle_rad * 0.85)) * t_bot

    # 3. Crisp outer accent arc on right rim & opposite subtle outer sliver
    r_acc = 0.892 + 0.0025 * (n_coarse - 0.5)
    t_acc = arc_taper(ang, -28.0, 46.0, fade_rad=0.18)
    w_acc = 0.014 * (0.40 + 0.68 * t_acc)
    a_acc = (1.0 - smoothstep(w_acc * 0.50, w_acc * 0.84, np.abs(r - r_acc) + bristle_rad * 0.7)) * t_acc * 0.94

    alpha = np.maximum.reduce([a_main, a_top, a_bot, a_acc])

    # 4. Crisp dotted / dashed sumi-e rim ticks around upper/lower/cardinal zones
    tick_specs = [
        # (angle_deg, radius_norm, radial_thick, angular_span_deg, is_dot)
        (-90.0, 0.905, 0.012, 0.0, True),
        (-102.0, 0.896, 0.009, 5.5, False),
        (-78.0, 0.896, 0.009, 5.5, False),
        (-118.0, 0.735, 0.009, 6.0, False),
        (-62.0, 0.735, 0.009, 6.0, False),
        (90.0, 0.904, 0.012, 0.0, True),
        (78.0, 0.895, 0.009, 5.0, False),
        (102.0, 0.895, 0.009, 5.0, False),
        (158.0, 0.842, 0.011, 0.0, True),
        (166.0, 0.846, 0.008, 0.0, True),
        (-164.0, 0.885, 0.009, 7.0, False),
        (18.0, 0.778, 0.009, 6.5, False),
    ]
    for td, tr, tw, tspan, is_dot in tick_specs:
        ta = math.radians(td)
        if is_dot:
            px_d = math.cos(ta) * tr
            py_d = math.sin(ta) * tr
            dist_dot = np.sqrt((dx / (s * 0.5) - px_d) ** 2 + (dy / (s * 0.5) - py_d) ** 2)
            a_t = 1.0 - smoothstep(tw * 0.72, tw * 1.15, dist_dot + bristle_rad * 0.35)
        else:
            d_a = np.abs(((ang - ta + math.pi) % (math.pi * 2.0)) - math.pi)
            span_r = math.radians(tspan) * 0.5
            len_m = 1.0 - smoothstep(span_r * 0.60, span_r * 1.05, d_a)
            rad_m = 1.0 - smoothstep(tw * 0.55, tw * 0.95, np.abs(r - tr) + bristle_rad * 0.5)
            a_t = len_m * rad_m
        alpha = np.maximum(alpha, a_t)

    # Crisp dry-brush fiber texture (zero blur)
    fiber = np.clip(0.88 + 0.20 * (n_bristle - 0.35) + 0.10 * (n_med - 0.5), 0.62, 1.0)
    alpha = np.clip(alpha * fiber, 0.0, 1.0)
    alpha[alpha < (4.0 / 255.0)] = 0.0

    a_hi = Image.fromarray((alpha * 255.0).round().astype(np.uint8), mode="L")
    a_lo = a_hi.resize((HIRES_TILE, HIRES_TILE), Image.Resampling.LANCZOS)
    white = Image.new("L", (HIRES_TILE, HIRES_TILE), 255)
    border_rgba = Image.merge("RGBA", (white, white, white, a_lo))
    glow_rgba = make_thin_rim_glow(border_rgba, radius_rim=5.0, radius_core=2.3)
    return border_rgba, glow_rgba


def generate_joy_knob_256() -> Image.Image:
    """
    Procedurally generates joy_knob.png at 4x supersampling (1024x1024 -> Lanczos -> 256x256)
    with ZERO Gaussian blur: a sharp-edged single-tone frosted translucent light-grey disc
    framed by a crisp, subtly textured Japanese ink-brush outer rim ring and subtle paper-grain
    interior texture (zero cloud blur, zero noisy static blotch, zero bullseye dot).
    """
    s = 1024
    yy, xx = np.mgrid[0:s, 0:s].astype(np.float32)
    dx = xx - s * 0.5
    dy = yy - s * 0.5
    r = np.sqrt(dx * dx + dy * dy) / (s * 0.5)
    ang = np.arctan2(dy, dx)

    # Subtle directional washi paper-grain texture (clean delicate fibers, zero coarse blotch)
    n_grain1 = make_value_noise(s, s, 96, 96, 809)
    n_grain2 = make_value_noise(s, s, 220, 44, 821)
    n_rim_br = make_value_noise(s, s, 160, 160, 829)
    paper_tex = np.clip(0.97 + 0.025 * (n_grain1 - 0.5) + 0.020 * (n_grain2 - 0.5), 0.94, 1.0)

    # Clean sharp outer boundary around r_rim = 0.80 (~205px diameter inside 256x256)
    r_rim = 0.800 + 0.003 * np.sin(ang * 3.0 + 0.6) + 0.002 * np.cos(ang * 5.0 - 1.2)

    # Sharp anti-aliased frosted disc fill (zero blurry fade)
    disc_mask = 1.0 - smoothstep(r_rim - 0.003, r_rim + 0.003, r)
    disc_alpha = disc_mask * 0.56 * paper_tex

    # Crisp subtly textured Japanese ink-brush outer rim ring framing the frosted disc
    rim_w = 0.026 + 0.005 * np.sin(ang * 2.0 + 1.1) + 0.003 * (n_rim_br - 0.5)
    rim_edge_j = 0.0028 * (n_rim_br - 0.5)
    rim_mask = 1.0 - smoothstep(rim_w * 0.54, rim_w * 0.86, np.abs(r - (r_rim - rim_w * 0.35)) + rim_edge_j)
    rim_alpha = rim_mask * np.clip(0.94 + 0.08 * (n_rim_br - 0.4), 0.82, 1.0)

    alpha = np.clip(np.maximum(disc_alpha, rim_alpha), 0.0, 1.0)
    alpha[alpha < (4.0 / 255.0)] = 0.0

    a_hi = Image.fromarray((alpha * 255.0).round().astype(np.uint8), mode="L")
    a_lo = a_hi.resize((KNOB_TILE, KNOB_TILE), Image.Resampling.LANCZOS)
    white = Image.new("L", (KNOB_TILE, KNOB_TILE), 255)
    return Image.merge("RGBA", (white, white, white, a_lo))


def generate_enso_brush_ring(out_size: int = SMALL_TILE) -> Image.Image:
    s = 640
    yy, xx = np.mgrid[0:s, 0:s].astype(np.float32)
    dx = xx - s * 0.5
    dy = yy - s * 0.5
    r = np.sqrt(dx * dx + dy * dy)
    ang = np.arctan2(dy, dx)

    n_coarse = make_value_noise(s, s, 24, 24, 303)
    n_fine = make_value_noise(s, s, 88, 88, 311)
    bristle = np.zeros_like(r)
    for k, amp, ph in ((23, 0.35, 0.4), (47, 0.30, 1.9), (83, 0.25, 3.1)):
        bristle += amp * np.sin((r / (s * 0.025)) * 2.2 + ang * 2.0 + ph) * (0.5 + 0.5 * np.cos(ang * k * 0.15))
    bristle = np.clip(0.5 + bristle, 0.0, 1.0)

    r_base = s * 0.398 + (s * 0.009) * np.sin(ang * 2.0 + 0.7) + (s * 0.005) * np.cos(ang * 3.0 - 1.1) + (n_coarse - 0.5) * (s * 0.011)
    stroke_w = (s * 0.038) * (0.86 + 0.26 * np.sin(ang + 1.1) + 0.14 * np.cos(ang * 2.0 - 0.5) + 0.22 * (n_coarse - 0.5))

    dist_from_ring = np.abs(r - r_base)
    half_w = stroke_w * 0.56
    edge_noise = (n_fine - 0.5) * (s * 0.009) + (bristle - 0.5) * (s * 0.007)
    ring_a = 1.0 - smoothstep(half_w * 0.56, half_w * 1.16, dist_from_ring + edge_noise)
    dryness = np.clip(0.92 + 0.20 * bristle + 0.14 * (n_fine - 0.5) - 0.10 * (1.0 - np.sin(ang + 1.1)) * (1.0 - bristle), 0.58, 1.0)
    alpha_hi = np.clip(ring_a * dryness, 0.0, 1.0)

    a_im = Image.fromarray((alpha_hi * 255.0).round().astype(np.uint8), mode="L")
    a_lo = a_im.resize((out_size, out_size), Image.Resampling.LANCZOS)
    a_arr = np.asarray(a_lo, dtype=np.float32) / 255.0
    a_arr[a_arr < (3.0 / 255.0)] = 0.0
    a_u8 = (np.clip(a_arr, 0.0, 1.0) * 255.0).round().astype(np.uint8)
    white = Image.new("L", (out_size, out_size), 255)
    return Image.merge("RGBA", (white, white, white, Image.fromarray(a_u8, mode="L")))


def _brush_stroke_polyline(canvas_sz: int, pts: list, width_fn, seed: int) -> np.ndarray:
    """Renders an organic variable-width dry-brush calligraphy stroke on a float32 [0..1] mask."""
    yy, xx = np.mgrid[0:canvas_sz, 0:canvas_sz].astype(np.float32)
    dist_min = np.full((canvas_sz, canvas_sz), 1e6, dtype=np.float32)
    half_w_map = np.ones((canvas_sz, canvas_sz), dtype=np.float32)

    for i in range(len(pts) - 1):
        x0, y0 = pts[i]
        x1, y1 = pts[i + 1]
        vx, vy = x1 - x0, y1 - y0
        l2 = vx * vx + vy * vy + 1e-6
        t = np.clip(((xx - x0) * vx + (yy - y0) * vy) / l2, 0.0, 1.0)
        px = x0 + t * vx
        py = y0 + t * vy
        d = np.sqrt((xx - px) ** 2 + (yy - py) ** 2)
        t_global = (i + t) / float(len(pts) - 1)
        hw = width_fn(t_global) * 0.5
        closer = d < dist_min
        dist_min[closer] = d[closer]
        half_w_map[closer] = hw[closer] if isinstance(hw, np.ndarray) else hw

    n_fine = make_value_noise(canvas_sz, canvas_sz, 48, 48, seed)
    edge_j = (n_fine - 0.5) * (canvas_sz * 0.012)
    a = 1.0 - smoothstep(half_w_map * 0.62, half_w_map * 1.15, dist_min + edge_j)
    a *= np.clip(0.86 + 0.24 * n_fine, 0.65, 1.0)
    return np.clip(a, 0.0, 1.0)


def _draw_organic_cycle_arrows_hi(s: int = 640, r_frac: float = 0.34, w_frac: float = 0.044) -> np.ndarray:
    """
    Procedurally paints expressive tapered Japanese dry-brush curved cycle arrows
    with calligraphic swells and bristled tips at 4x supersampling.
    """
    cx, cy = s * 0.5, s * 0.5
    r = s * r_frac

    def make_arc(deg0: float, deg1: float, seed: int) -> np.ndarray:
        n_pts = 28
        pts = []
        for i in range(n_pts):
            t = i / float(n_pts - 1)
            ang = math.radians(deg0 + (deg1 - deg0) * t)
            wob = s * 0.005 * math.sin(t * 9.0 + seed)
            pts.append((cx + math.cos(ang) * (r + wob), cy + math.sin(ang) * (r + wob)))

        # Calligraphic swell: tapered tail -> thick expressive body -> pointed brush arrowhead
        a_arc = _brush_stroke_polyline(
            s, pts,
            lambda t: s * w_frac * (0.28 + 0.92 * np.sin(np.power(t, 0.72) * math.pi)),
            seed=seed,
        )

        # Brush-painted curved arrowhead at end tip
        tip_ang = math.radians(deg1)
        tx, ty = cx + math.cos(tip_ang) * r, cy + math.sin(tip_ang) * r
        dir_sign = 1.0 if deg1 > deg0 else -1.0
        tan_x, tan_y = -math.sin(tip_ang) * dir_sign, math.cos(tip_ang) * dir_sign
        rad_x, rad_y = math.cos(tip_ang), math.sin(tip_ang)

        head_len = s * w_frac * 2.25
        wing_w = s * w_frac * 1.35
        tip_pt = (tx + tan_x * head_len * 0.70, ty + tan_y * head_len * 0.70)
        w1 = (tx - tan_x * head_len * 0.45 + rad_x * wing_w, ty - tan_y * head_len * 0.45 + rad_y * wing_w)
        w2 = (tx - tan_x * head_len * 0.45 - rad_x * wing_w, ty - tan_y * head_len * 0.45 - rad_y * wing_w)
        a_h1 = _brush_stroke_polyline(s, [w1, tip_pt], lambda t: s * w_frac * (0.72 - 0.48 * t), seed + 3)
        a_h2 = _brush_stroke_polyline(s, [w2, tip_pt], lambda t: s * w_frac * (0.72 - 0.48 * t), seed + 5)
        # Fill core of arrowhead
        hm = Image.new("L", (s, s), 0)
        ImageDraw.Draw(hm).polygon([tip_pt, w1, (tx - tan_x * head_len * 0.15, ty - tan_y * head_len * 0.15), w2], fill=255)
        a_hc = np.asarray(hm.filter(ImageFilter.GaussianBlur(radius=1.2)), dtype=np.float32) / 255.0
        return np.clip(np.maximum.reduce([a_arc, a_h1, a_h2, a_hc]), 0.0, 1.0)

    arc1 = make_arc(-132.0, 18.0, 701)
    arc2 = make_arc(48.0, 198.0, 719)
    return np.clip(np.maximum(arc1, arc2), 0.0, 1.0)


def build_organic_switch_bow(bow_src_path: str) -> Image.Image:
    s = 640
    a_cycle = _draw_organic_cycle_arrows_hi(s, r_frac=0.36, w_frac=0.044)
    with Image.open(bow_src_path) as bim:
        bow_a = extract_clean_alpha(bim)
    bow_im = fit_centered_square(bow_a, s, 0.50)
    a_bow = np.asarray(bow_im.getchannel("A"), dtype=np.float32) / 255.0

    # Cutout gap where central organic bow crosses cycle strokes
    bow_dil = np.asarray(
        bow_im.getchannel("A").filter(ImageFilter.MaxFilter(25)).filter(ImageFilter.GaussianBlur(radius=2.2)),
        dtype=np.float32,
    ) / 255.0
    a_gap = smoothstep(0.10, 0.55, bow_dil)
    combined = np.clip(np.maximum(a_cycle * (1.0 - a_gap), a_bow), 0.0, 1.0)
    return fit_centered_square(combined, SMALL_TILE, 0.82)


def build_organic_switch_arrow() -> Image.Image:
    s = 640
    # Slightly smaller cycle arrows so the hand-brushed diagonal arrow dominates boldly
    a_cycle = _draw_organic_cycle_arrows_hi(s, r_frac=0.31, w_frac=0.036)

    cx, cy = s * 0.50, s * 0.50
    ux, uy = math.cos(math.radians(-45.0)), math.sin(math.radians(-45.0))
    px, py = -uy, ux

    shaft_half = s * 0.265
    p_tail = (cx - ux * shaft_half * 1.12, cy - uy * shaft_half * 1.12)
    p_head = (cx + ux * shaft_half * 0.62, cy + uy * shaft_half * 0.62)
    p_tip = (cx + ux * shaft_half * 1.38, cy + uy * shaft_half * 1.38)

    # Hand-brushed shaft with slight calligraphic swell
    a_shaft = _brush_stroke_polyline(
        s,
        [p_tail, (cx, cy), p_head],
        lambda t: s * (0.048 + 0.012 * np.sin(t * math.pi)),
        seed=743,
    )

    # Hand-brushed barbed broadhead tip
    barb_back = s * 0.092
    barb_w = s * 0.125
    b_l = (p_head[0] - ux * barb_back + px * barb_w, p_head[1] - uy * barb_back + py * barb_w)
    b_r = (p_head[0] - ux * barb_back - px * barb_w, p_head[1] - uy * barb_back - py * barb_w)
    hm = Image.new("L", (s, s), 0)
    ImageDraw.Draw(hm).polygon([p_tip, b_l, (p_head[0] - ux * s * 0.015, p_head[1] - uy * s * 0.015), b_r], fill=255)
    a_head_poly = np.asarray(hm.filter(ImageFilter.GaussianBlur(radius=1.5)), dtype=np.float32) / 255.0
    a_edge1 = _brush_stroke_polyline(s, [b_l, p_tip], lambda t: s * (0.034 - 0.016 * t), 751)
    a_edge2 = _brush_stroke_polyline(s, [b_r, p_tip], lambda t: s * (0.034 - 0.016 * t), 757)

    # Painterly feathered fletching vanes
    fw = s * 0.105
    fb = s * 0.102
    a_fletch = np.zeros((s, s), dtype=np.float32)
    for idx_v, step in enumerate((0.0, s * 0.078)):
        bp = (p_tail[0] + ux * step, p_tail[1] + uy * step)
        v_l = (bp[0] - ux * fb + px * fw, bp[1] - uy * fb + py * fw)
        v_r = (bp[0] - ux * fb - px * fw, bp[1] - uy * fb - py * fw)
        a_fletch = np.maximum(a_fletch, _brush_stroke_polyline(s, [bp, v_l], lambda t: s * (0.042 - 0.022 * t), 761 + idx_v * 7))
        a_fletch = np.maximum(a_fletch, _brush_stroke_polyline(s, [bp, v_r], lambda t: s * (0.042 - 0.022 * t), 763 + idx_v * 7))

    a_arrow = np.clip(np.maximum.reduce([a_shaft, a_head_poly, a_edge1, a_edge2, a_fletch]), 0.0, 1.0)
    a_arrow = apply_painterly_brush_texture(a_arrow, seed=773, strength=0.14)

    arrow_im = Image.fromarray((a_arrow * 255.0).round().astype(np.uint8), mode="L")
    gap_dil = np.asarray(arrow_im.filter(ImageFilter.MaxFilter(25)).filter(ImageFilter.GaussianBlur(radius=2.2)), dtype=np.float32) / 255.0
    a_gap = smoothstep(0.10, 0.55, gap_dil)

    combined = np.clip(np.maximum(a_cycle * (1.0 - a_gap), a_arrow), 0.0, 1.0)
    return fit_centered_square(combined, SMALL_TILE, 0.84)


def _poly_mask(s: int, pts: list) -> np.ndarray:
    im = Image.new("L", (s, s), 0)
    ImageDraw.Draw(im).polygon(pts, fill=255)
    return np.asarray(im, dtype=np.float32) / 255.0


def _arc_pts(cx: float, cy: float, rx: float, ry: float, deg0: float, deg1: float, n: int = 24) -> list:
    return [(cx + math.cos(math.radians(deg0 + (deg1 - deg0) * i / float(n - 1))) * rx,
             cy + math.sin(math.radians(deg0 + (deg1 - deg0) * i / float(n - 1))) * ry)
            for i in range(n)]


def generate_botw_rune_icon(rune_idx: int) -> Image.Image:
    """
    Procedurally paints ALL 8 dynamic BOTW Rune icons at 4x supersampling (768x768 -> 192x192)
    in a cohesive, expressive Japanese sumi-e ink-brush style with calligraphic strokes,
    dry-brush bristle breaks, and crisp #FFFFFF silhouettes (including redesigned Stasis & Cryonis).
    """
    s = 768
    cx, cy = s * 0.5, s * 0.5
    yy, xx = np.mgrid[0:s, 0:s].astype(np.float32)
    a = np.zeros((s, s), dtype=np.float32)

    if rune_idx == 0:
        # Round Remote Bomb: expressive brushed sphere + Sheikah diamond cutout + fuse + calligraphy sparks
        cy_b = cy + s * 0.06
        r = s * 0.245
        dist_c = np.sqrt((xx - cx) ** 2 + (yy - cy_b) ** 2) / r
        ang_c = np.arctan2(yy - cy_b, xx - cx)
        r_var = 1.0 + 0.025 * np.sin(ang_c * 3.0 + 0.4)
        a = np.maximum(a, 1.0 - smoothstep(r_var - 0.03, r_var + 0.03, dist_c))
        # Inner Sheikah diamond negative groove + luminous center dot
        dr = s * 0.088
        cut_d = _poly_mask(s, [(cx, cy_b - dr), (cx + dr, cy_b), (cx, cy_b + dr), (cx - dr, cy_b)])
        a *= (1.0 - cut_d)
        a = np.maximum(a, 1.0 - smoothstep(s * 0.026, s * 0.034, np.sqrt((xx - cx) ** 2 + (yy - cy_b) ** 2)))
        # Brushed collar & curved swinging fuse + spark bursts
        a = np.maximum(a, _brush_stroke_polyline(s, [(cx - s * 0.065, cy_b - r - s * 0.015), (cx + s * 0.065, cy_b - r - s * 0.015)],
                                                 lambda t: s * 0.060, 501))
        fuse_pts = [(cx, cy_b - r - s * 0.03), (cx + s * 0.02, cy_b - r - s * 0.12),
                    (cx + s * 0.10, cy_b - r - s * 0.16), (cx + s * 0.17, cy_b - r - s * 0.11)]
        a = np.maximum(a, _brush_stroke_polyline(s, fuse_pts, lambda t: s * (0.040 - 0.014 * t), 503))
        sx, sy = fuse_pts[-1]
        for k, a_deg in enumerate(range(0, 360, 55)):
            ar = math.radians(a_deg)
            p2 = (sx + math.cos(ar) * s * 0.075, sy + math.sin(ar) * s * 0.075)
            a = np.maximum(a, _brush_stroke_polyline(s, [(sx + math.cos(ar) * s * 0.02, sy + math.sin(ar) * s * 0.02), p2],
                                                     lambda t: s * (0.026 - 0.020 * t), 505 + k))

    elif rune_idx == 1:
        # Square Cube Remote Bomb: calligraphic tilted square + inner Sheikah bevel cutout + brushed fuse
        cy_b = cy + s * 0.06
        hs = s * 0.21
        body = _poly_mask(s, [(cx - hs, cy_b - hs * 0.92), (cx + hs, cy_b - hs * 0.96),
                              (cx + hs * 0.95, cy_b + hs), (cx - hs * 0.96, cy_b + hs * 0.95)])
        outline_b = _brush_stroke_polyline(
            s,
            [(cx - hs, cy_b - hs * 0.92), (cx + hs, cy_b - hs * 0.96),
             (cx + hs * 0.95, cy_b + hs), (cx - hs * 0.96, cy_b + hs * 0.95), (cx - hs, cy_b - hs * 0.92)],
            lambda t: s * 0.042, 511,
        )
        a = np.maximum(body, outline_b)
        # Inner Sheikah square cutout + central glyph
        ih = hs * 0.62
        cut_sq = _brush_stroke_polyline(
            s,
            [(cx - ih, cy_b - ih), (cx + ih, cy_b - ih), (cx + ih, cy_b + ih), (cx - ih, cy_b + ih), (cx - ih, cy_b - ih)],
            lambda t: s * 0.028, 513,
        )
        a *= (1.0 - cut_sq)
        a = np.maximum(a, _brush_stroke_polyline(s, [(cx - s * 0.06, cy_b - hs - s * 0.01), (cx + s * 0.06, cy_b - hs - s * 0.01)],
                                                 lambda t: s * 0.055, 515))
        fuse_pts = [(cx, cy_b - hs - s * 0.03), (cx + s * 0.03, cy_b - hs - s * 0.12), (cx + s * 0.14, cy_b - hs - s * 0.15)]
        a = np.maximum(a, _brush_stroke_polyline(s, fuse_pts, lambda t: s * (0.038 - 0.014 * t), 517))
        sx, sy = fuse_pts[-1]
        for k, a_deg in enumerate(range(-20, 340, 72)):
            ar = math.radians(a_deg)
            p2 = (sx + math.cos(ar) * s * 0.065, sy + math.sin(ar) * s * 0.065)
            a = np.maximum(a, _brush_stroke_polyline(s, [(sx, sy), p2], lambda t: s * (0.022 - 0.016 * t), 519 + k))

    elif rune_idx == 2:
        # Magnesis: expressive sumi-e U-shaped horseshoe magnet with pole notches & calligraphic magnetic waves
        w_m, h_m = s * 0.215, s * 0.23
        u_pts = [(cx - w_m, cy - h_m * 0.72)] + _arc_pts(cx, cy + s * 0.05, w_m, h_m * 0.78, 180.0, 0.0, 26) + [(cx + w_m, cy - h_m * 0.72)]
        a = np.maximum(a, _brush_stroke_polyline(s, u_pts, lambda t: s * (0.088 + 0.012 * np.sin(t * math.pi)), 521))
        # Crisp negative-space pole bands
        band_y = cy - h_m * 0.36
        band_l = _brush_stroke_polyline(s, [(cx - w_m - s * 0.06, band_y), (cx - w_m + s * 0.06, band_y)],
                                        lambda t: s * 0.024, 523)
        band_r = _brush_stroke_polyline(s, [(cx + w_m - s * 0.06, band_y), (cx + w_m + s * 0.06, band_y)],
                                        lambda t: s * 0.024, 525)
        a *= (1.0 - np.maximum(band_l, band_r))
        # Tapered magnetic field arcs above poles
        for idx_w, (ry_w, rx_w, wid) in enumerate(((s * 0.11, s * 0.12, 0.026), (s * 0.18, s * 0.20, 0.022))):
            w_pts = _arc_pts(cx, cy - h_m * 0.80, rx_w, ry_w * 0.55, 205.0, 335.0, 18)
            a = np.maximum(a, _brush_stroke_polyline(s, w_pts, lambda t, wd=wid: s * wd * (0.30 + 0.90 * np.sin(t * math.pi)), 527 + idx_w))

    elif rune_idx == 3:
        # Stasis (REDESIGNED): BOTW's iconic vertical pointed-tip Sheikah hourglass/lock emblem
        # Top & bottom pointed spires pinching cleanly into a waist + glowing central core dot + diagonal chain/lock strokes
        top_tip = (cx, cy - s * 0.345)
        bot_tip = (cx, cy + s * 0.345)
        ul = (cx - s * 0.165, cy - s * 0.135)
        ur = (cx + s * 0.165, cy - s * 0.135)
        ll = (cx - s * 0.165, cy + s * 0.135)
        lr = (cx + s * 0.165, cy + s * 0.135)
        w_l = (cx - s * 0.040, cy)
        w_r = (cx + s * 0.040, cy)

        # Solid brushed upper & lower hourglass chambers
        upper_cone = _poly_mask(s, [top_tip, ur, w_r, w_l, ul])
        lower_cone = _poly_mask(s, [bot_tip, lr, w_r, w_l, ll])
        outline_top = _brush_stroke_polyline(s, [w_l, ul, top_tip, ur, w_r],
                                             lambda t: s * (0.028 + 0.016 * np.sin(t * math.pi)), 531)
        outline_bot = _brush_stroke_polyline(s, [w_l, ll, bot_tip, lr, w_r],
                                             lambda t: s * (0.028 + 0.016 * np.sin(t * math.pi)), 533)
        a = np.maximum.reduce([upper_cone, lower_cone, outline_top, outline_bot])

        # Clean negative-space inner Sheikah hourglass ring carving around the waist
        waist_ring = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2)
        ring_cut = (1.0 - smoothstep(s * 0.068, s * 0.080, waist_ring)) * smoothstep(s * 0.022, s * 0.032, waist_ring)
        a *= (1.0 - ring_cut * 0.92)
        # Glowing crisp central core dot at constriction
        a = np.maximum(a, 1.0 - smoothstep(s * 0.032, s * 0.042, waist_ring))

        # Horizontal waist collar bar cutout accents & iconic diagonal chain/lock brush strokes on left & right
        chain_strokes = [
            [(cx - s * 0.145, cy - s * 0.045), (cx - s * 0.255, cy - s * 0.125)],
            [(cx - s * 0.145, cy + s * 0.045), (cx - s * 0.255, cy + s * 0.125)],
            [(cx + s * 0.145, cy - s * 0.045), (cx + s * 0.255, cy - s * 0.125)],
            [(cx + s * 0.145, cy + s * 0.045), (cx + s * 0.255, cy + s * 0.125)],
            # Vertical curved lock-bracket arcs framing the waist
            _arc_pts(cx, cy, s * 0.205, s * 0.150, 148.0, 212.0, 12),
            _arc_pts(cx, cy, s * 0.205, s * 0.150, -32.0, 32.0, 12),
        ]
        for idx_c, pts_c in enumerate(chain_strokes):
            a = np.maximum(a, _brush_stroke_polyline(
                s, pts_c, lambda t: s * (0.024 + 0.012 * np.sin(t * math.pi)), 535 + idx_c))

    elif rune_idx == 4:
        # Cryonis (REDESIGNED): Tall, jagged crystalline ice pillar with sharp vertical crystal facets
        # and swirling sumi-e frost/water waves at its base (NOT a flat pentagon)
        y_base = cy + s * 0.165
        # Central tall spire + jagged flanking crystalline spires
        p_center = [(cx - s * 0.075, y_base), (cx - s * 0.088, cy - s * 0.10),
                    (cx + s * 0.005, cy - s * 0.355), (cx + s * 0.088, cy - s * 0.08), (cx + s * 0.072, y_base)]
        p_left = [(cx - s * 0.185, y_base + s * 0.005), (cx - s * 0.165, cy - s * 0.05),
                  (cx - s * 0.112, cy - s * 0.195), (cx - s * 0.068, cy - s * 0.01), (cx - s * 0.065, y_base)]
        p_right = [(cx + s * 0.065, y_base), (cx + s * 0.068, cy + s * 0.01),
                   (cx + s * 0.125, cy - s * 0.155), (cx + s * 0.175, cy - s * 0.02), (cx + s * 0.188, y_base + s * 0.005)]

        a_c = np.maximum(_poly_mask(s, p_center),
                         _brush_stroke_polyline(s, p_center + [p_center[0]], lambda t: s * (0.028 - 0.008 * t), 541))
        a_l = np.maximum(_poly_mask(s, p_left),
                         _brush_stroke_polyline(s, p_left + [p_left[0]], lambda t: s * 0.024, 543))
        a_r = np.maximum(_poly_mask(s, p_right),
                         _brush_stroke_polyline(s, p_right + [p_right[0]], lambda t: s * 0.024, 545))
        a = np.maximum.reduce([a_c, a_l, a_r])

        # Sharp vertical negative-space crystal facet seams cleaving the spires
        facet_cuts = [
            [(cx, cy - s * 0.32), (cx - s * 0.012, y_base - s * 0.01)],
            [(cx - s * 0.072, cy - s * 0.07), (cx - s * 0.075, y_base - s * 0.01)],
            [(cx + s * 0.072, cy - s * 0.05), (cx + s * 0.075, y_base - s * 0.01)],
            [(cx + s * 0.005, cy - s * 0.14), (cx + s * 0.075, cy - s * 0.06)],
            [(cx - s * 0.005, cy - s * 0.17), (cx - s * 0.075, cy - s * 0.09)],
        ]
        for idx_f, fpts in enumerate(facet_cuts):
            cut_f = _brush_stroke_polyline(s, fpts, lambda t: s * (0.016 - 0.004 * t), 547 + idx_f)
            a *= (1.0 - cut_f * 0.88)

        # Swirling sumi-e frost & water waves curling around the base
        wave1 = _arc_pts(cx - s * 0.02, y_base - s * 0.01, s * 0.30, s * 0.11, 8.0, 174.0, 24)
        wave2 = _arc_pts(cx + s * 0.03, y_base + s * 0.045, s * 0.22, s * 0.085, 16.0, 162.0, 20)
        curl_l = [(cx - s * 0.29, y_base - s * 0.01), (cx - s * 0.32, y_base - s * 0.06), (cx - s * 0.26, y_base - s * 0.10)]
        curl_r = [(cx + s * 0.28, y_base - s * 0.01), (cx + s * 0.31, y_base - s * 0.055), (cx + s * 0.25, y_base - s * 0.09)]
        for idx_w, wpts in enumerate((wave1, wave2, curl_l, curl_r)):
            a = np.maximum(a, _brush_stroke_polyline(
                s, wpts, lambda t: s * (0.018 + 0.022 * np.sin(t * math.pi)), 551 + idx_w))

        # Tapered upward frost crystal shards flanking the pillar
        for idx_s, spts in enumerate((
            [(cx - s * 0.21, cy + s * 0.04), (cx - s * 0.24, cy - s * 0.09)],
            [(cx + s * 0.21, cy + s * 0.03), (cx + s * 0.245, cy - s * 0.08)],
        )):
            a = np.maximum(a, _brush_stroke_polyline(s, spts, lambda t: s * (0.028 - 0.020 * t), 557 + idx_s))

    elif rune_idx == 5:
        # Sheikah Camera: brushed Slate body + concentric lens eye + top shutter
        bw, bh = s * 0.275, s * 0.195
        slate = _poly_mask(s, [(cx - bw, cy - bh), (cx + bw, cy - bh), (cx + bw, cy + bh), (cx - bw, cy + bh)])
        slate_br = _brush_stroke_polyline(s, [(cx - bw, cy - bh), (cx + bw, cy - bh), (cx + bw, cy + bh), (cx - bw, cy + bh), (cx - bw, cy - bh)],
                                          lambda t: s * 0.050, 561)
        shutter = _brush_stroke_polyline(s, [(cx - s * 0.085, cy - bh - s * 0.025), (cx + s * 0.085, cy - bh - s * 0.025)],
                                         lambda t: s * 0.055, 563)
        a = np.maximum.reduce([slate, slate_br, shutter])
        lr = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2)
        # Sheikah eye lens negative cutout + bright inner iris + tiny pupil cutout
        a *= smoothstep(s * 0.120, s * 0.132, lr)
        a = np.maximum(a, 1.0 - smoothstep(s * 0.082, s * 0.092, lr))
        a *= smoothstep(s * 0.028, s * 0.038, lr)

    elif rune_idx == 6:
        # Master Cycle Zero: bold sumi-e side-profile motorcycle with brushed wheels & unicorn fairing
        wr = s * 0.115
        y_w = cy + s * 0.145
        for idx_w, wx in enumerate((cx - s * 0.22, cx + s * 0.22)):
            w_pts = _arc_pts(wx, y_w, wr, wr, 0.0, 360.0, 26)
            a = np.maximum(a, _brush_stroke_polyline(s, w_pts, lambda t: s * 0.044, 571 + idx_w))
        chassis = [
            (cx - s * 0.23, y_w - s * 0.03),
            (cx - s * 0.11, cy - s * 0.085),
            (cx + s * 0.06, cy - s * 0.06),
            (cx + s * 0.19, cy - s * 0.205),
            (cx + s * 0.30, cy - s * 0.255),
            (cx + s * 0.23, cy - s * 0.03),
            (cx + s * 0.10, y_w - s * 0.01),
            (cx - s * 0.12, y_w - s * 0.01),
        ]
        a = np.maximum(a, _poly_mask(s, chassis))
        a = np.maximum(a, _brush_stroke_polyline(s, chassis + [chassis[0]], lambda t: s * 0.030, 575))
        # Handlebars accent
        a = np.maximum(a, _brush_stroke_polyline(s, [(cx + s * 0.08, cy - s * 0.08), (cx + s * 0.04, cy - s * 0.18)],
                                                 lambda t: s * 0.026, 577))

    else:
        # Amiibo (7): sumi-e pedestal base + central energy beam + orb + dual crest arcs
        base_pts = _arc_pts(cx, cy + s * 0.19, s * 0.23, s * 0.065, 0.0, 360.0, 24)
        a = np.maximum(a, _brush_stroke_polyline(s, base_pts, lambda t: s * 0.052, 581))
        a = np.maximum(a, _poly_mask(s, [(cx - s * 0.21, cy + s * 0.19), (cx + s * 0.21, cy + s * 0.19),
                                         (cx + s * 0.16, cy + s * 0.24), (cx - s * 0.16, cy + s * 0.24)]))
        a = np.maximum(a, _brush_stroke_polyline(s, [(cx, cy + s * 0.16), (cx, cy - s * 0.14)],
                                                 lambda t: s * (0.115 - 0.052 * t), 583))
        orb_r = np.sqrt((xx - cx) ** 2 + (yy - (cy - s * 0.205)) ** 2)
        a = np.maximum(a, 1.0 - smoothstep(s * 0.065, s * 0.075, orb_r))
        crest_pts = _arc_pts(cx, cy - s * 0.14, s * 0.22, s * 0.18, 200.0, 340.0, 20)
        a = np.maximum(a, _brush_stroke_polyline(s, crest_pts, lambda t: s * (0.018 + 0.018 * np.sin(t * math.pi)), 585))

    a_arr = apply_painterly_brush_texture(np.clip(a, 0.0, 1.0), seed=590 + rune_idx * 13, strength=0.18)
    return fit_centered_square(a_arr, RUNE_TILE, 0.82)


def load_custom_rune_tile(rune_idx: int, out_size: int, fill_ratio: float = 0.82):
    """Load custom colored rune PNG from Download/rune, strip corner speck artifacts, and return (color_rgba, white_rgba)."""
    path = CUSTOM_RUNE_FILES.get(rune_idx)
    if not path or not os.path.isfile(path):
        return None
    src = Image.open(path).convert("RGBA")
    arr = np.asarray(src, dtype=np.uint8).copy()
    # Strip faint isolated dust specks outside main opaque content (e.g. alpha<=90 in bottom-right corner)
    ys_hi, xs_hi = np.where(arr[:, :, 3] > 90)
    if len(xs_hi) == 0 or len(ys_hi) == 0:
        return None
    pad = 16
    x0 = max(0, int(xs_hi.min()) - pad)
    x1 = min(arr.shape[1], int(xs_hi.max()) + 1 + pad)
    y0 = max(0, int(ys_hi.min()) - pad)
    y1 = min(arr.shape[0], int(ys_hi.max()) + 1 + pad)
    crop = arr[y0:y1, x0:x1, :]
    ys, xs = np.where(crop[:, :, 3] > 8)
    if len(xs) == 0 or len(ys) == 0:
        return None
    cx0, cx1 = int(xs.min()), int(xs.max()) + 1
    cy0, cy1 = int(ys.min()), int(ys.max()) + 1
    tight_im = Image.fromarray(crop[cy0:cy1, cx0:cx1, :], mode="RGBA")
    cw, ch = tight_im.size
    target_dim = max(1, int(round(out_size * fill_ratio)))
    scale = min(target_dim / float(cw), target_dim / float(ch))
    nw = max(1, int(round(cw * scale)))
    nh = max(1, int(round(ch * scale)))
    resized = tight_im.resize((nw, nh), Image.Resampling.LANCZOS)
    ox = (out_size - nw) // 2
    oy = (out_size - nh) // 2
    color_out = Image.new("RGBA", (out_size, out_size), (0, 0, 0, 0))
    color_out.paste(resized, (ox, oy))
    white = Image.new("L", (out_size, out_size), 255)
    white_out = Image.merge("RGBA", (white, white, white, color_out.getchannel("A")))
    return color_out, white_out


def generate_contextual_icon(stem: str) -> Image.Image:
    """
    Procedurally paints 5 expressive Japanese sumi-e contextual HUD icons at 4x supersampling
    (640x640 -> 160x160): action_throw, action_soothe, action_underfoot, action_push, action_pull.
    """
    s = 640
    cx, cy = s * 0.5, s * 0.5
    yy, xx = np.mgrid[0:s, 0:s].astype(np.float32)
    a = np.zeros((s, s), dtype=np.float32)

    if stem == "action_throw":
        # Sweeping sumi-e throw arc + launching spearhead/projectile + trailing motion streaks
        arc_pts = _arc_pts(cx + s * 0.14, cy + s * 0.22, s * 0.44, s * 0.42, 198.0, 294.0, 26)
        a = np.maximum(a, _brush_stroke_polyline(
            s, arc_pts, lambda t: s * (0.022 + 0.044 * np.power(t, 0.7)), 851))
        # Launching arrowhead at upper-right end of arc
        tip = (cx + s * 0.30, cy - s * 0.24)
        base_l = (cx + s * 0.08, cy - s * 0.24)
        base_r = (cx + s * 0.24, cy - s * 0.04)
        a = np.maximum(a, _poly_mask(s, [tip, base_l, (cx + s * 0.18, cy - s * 0.14), base_r]))
        a = np.maximum(a, _brush_stroke_polyline(s, [base_l, tip], lambda t: s * (0.036 - 0.016 * t), 853))
        a = np.maximum(a, _brush_stroke_polyline(s, [base_r, tip], lambda t: s * (0.036 - 0.016 * t), 855))
        # Expressive projectile orb / motion streaks near lower-left launch origin
        orb_r = np.sqrt((xx - (cx - s * 0.14)) ** 2 + (yy - (cy + s * 0.16)) ** 2)
        a = np.maximum(a, 1.0 - smoothstep(s * 0.085, s * 0.098, orb_r))
        s1 = _arc_pts(cx + s * 0.16, cy + s * 0.26, s * 0.34, s * 0.33, 210.0, 274.0, 18)
        a = np.maximum(a, _brush_stroke_polyline(
            s, s1, lambda t: s * (0.014 + 0.018 * np.sin(t * math.pi)), 857))

    elif stem == "action_soothe":
        # Gentle Japanese sumi-e heart motif with radiating calm wave arcs above
        t_vals = np.linspace(0.0, 2.0 * math.pi, 64)
        hx = cx + (16.0 * np.sin(t_vals) ** 3) * (s * 0.0155)
        hy = cy + s * 0.06 - (13.0 * np.cos(t_vals) - 5.0 * np.cos(2 * t_vals)
                              - 2.0 * np.cos(3 * t_vals) - np.cos(4 * t_vals)) * (s * 0.0155)
        h_pts = list(zip(hx.tolist(), hy.tolist()))
        a = np.maximum(a, _poly_mask(s, h_pts))
        a = np.maximum(a, _brush_stroke_polyline(s, h_pts, lambda t: s * 0.032, 861))
        # Soft inner calligraphic highlight cut
        hx2 = cx + (16.0 * np.sin(t_vals) ** 3) * (s * 0.0082)
        hy2 = cy + s * 0.06 - (13.0 * np.cos(t_vals) - 5.0 * np.cos(2 * t_vals)
                               - 2.0 * np.cos(3 * t_vals) - np.cos(4 * t_vals)) * (s * 0.0082)
        a *= (1.0 - _poly_mask(s, list(zip(hx2.tolist(), hy2.tolist()))) * 0.45)
        # Calm waves radiating above the heart
        for idx_w, (rx_w, ry_w, wid) in enumerate(((s * 0.16, s * 0.09, 0.028), (s * 0.26, s * 0.15, 0.022))):
            w_pts = _arc_pts(cx, cy - s * 0.18, rx_w, ry_w, 205.0, 335.0, 18)
            a = np.maximum(a, _brush_stroke_polyline(
                s, w_pts, lambda t, wd=wid: s * wd * (0.28 + 0.92 * np.sin(t * math.pi)), 863 + idx_w))

    elif stem == "action_underfoot":
        # Bold downward sumi-e arrow plunging into a frosted water/ice ripple ring below
        a = np.maximum(a, _brush_stroke_polyline(
            s, [(cx, cy - s * 0.30), (cx, cy + s * 0.05)],
            lambda t: s * (0.044 + 0.018 * np.sin(t * math.pi)), 871))
        tip = (cx, cy + s * 0.15)
        wl = (cx - s * 0.16, cy - s * 0.03)
        wr = (cx + s * 0.16, cy - s * 0.03)
        a = np.maximum(a, _poly_mask(s, [tip, wl, (cx, cy + s * 0.01), wr]))
        a = np.maximum(a, _brush_stroke_polyline(s, [wl, tip], lambda t: s * (0.042 - 0.018 * t), 873))
        a = np.maximum(a, _brush_stroke_polyline(s, [wr, tip], lambda t: s * (0.042 - 0.018 * t), 875))
        # Ice ripple ellipse at link's feet
        rip1 = _arc_pts(cx, cy + s * 0.22, s * 0.29, s * 0.085, 0.0, 360.0, 30)
        a = np.maximum(a, _brush_stroke_polyline(
            s, rip1, lambda t: s * (0.028 + 0.012 * np.sin(t * 2.0 * math.pi)), 877))
        rip2 = _arc_pts(cx, cy + s * 0.25, s * 0.18, s * 0.045, 18.0, 162.0, 18)
        a = np.maximum(a, _brush_stroke_polyline(
            s, rip2, lambda t: s * (0.020 * np.sin(t * math.pi) + 0.010), 879))

    elif stem == "action_push":
        # Upward double Japanese brush chevron (Magnesis Push Farther)
        for idx_c, y_off in enumerate((-s * 0.11, s * 0.13)):
            pts_l = [(cx - s * 0.24, cy + y_off + s * 0.13), (cx, cy + y_off - s * 0.11)]
            pts_r = [(cx, cy + y_off - s * 0.11), (cx + s * 0.24, cy + y_off + s * 0.13)]
            a = np.maximum(a, _brush_stroke_polyline(
                s, pts_l, lambda t: s * (0.046 + 0.020 * t), 881 + idx_c * 4))
            a = np.maximum(a, _brush_stroke_polyline(
                s, pts_r, lambda t: s * (0.066 - 0.020 * t), 883 + idx_c * 4))
        # Top energy arc
        top_arc = _arc_pts(cx, cy - s * 0.22, s * 0.18, s * 0.08, 200.0, 340.0, 18)
        a = np.maximum(a, _brush_stroke_polyline(
            s, top_arc, lambda t: s * (0.016 + 0.016 * np.sin(t * math.pi)), 889))

    elif stem == "action_pin":
        # Japanese sumi-e Sheikah Beacon Pin: expressive calligraphic teardrop silhouette + tapered spire + Sheikah eye
        pin_cy = cy - s * 0.08
        pin_pts = _arc_pts(cx, pin_cy, s * 0.215, s * 0.215, 148.0, 392.0, 28)
        poly_pts = pin_pts + [(cx + s * 0.055, cy + s * 0.21), (cx, cy + s * 0.36), (cx - s * 0.055, cy + s * 0.21)]
        a = np.maximum(a, _poly_mask(s, poly_pts))
        a = np.maximum(a, _brush_stroke_polyline(
            s, poly_pts + [poly_pts[0]], lambda t: s * (0.044 + 0.012 * np.sin(t * math.pi)), 911))
        # Inner Sheikah diamond cutout + crisp luminous center pupil
        dr = s * 0.092
        eye_cut = _poly_mask(s, [(cx, pin_cy - dr), (cx + dr, pin_cy), (cx, pin_cy + dr), (cx - dr, pin_cy)])
        a *= (1.0 - eye_cut)
        p_r = np.sqrt((xx - cx) ** 2 + (yy - pin_cy) ** 2)
        a = np.maximum(a, 1.0 - smoothstep(s * 0.032, s * 0.040, p_r))
        # Subtle calligraphic base ripple / beacon sparkle beneath pin tip
        b_arc = _arc_pts(cx, cy + s * 0.35, s * 0.16, s * 0.048, 12.0, 168.0, 18)
        a = np.maximum(a, _brush_stroke_polyline(s, b_arc, lambda t: s * (0.024 * np.sin(t * math.pi) + 0.008), 913))

    elif stem == "action_capture":
        # Distinct Japanese sumi-e Sheikah Camera Shutter: brushed octagon aperture ring + shutter blades + central lens eye
        oct_pts = _arc_pts(cx, cy, s * 0.265, s * 0.265, 0.0, 360.0, 9)
        a = np.maximum(a, _brush_stroke_polyline(
            s, oct_pts, lambda t: s * (0.048 + 0.010 * np.sin(t * 4.0 * math.pi)), 915))
        # Subtle corner viewfinder brackets accentuating shutter frame
        br = s * 0.315
        blen = s * 0.095
        for sx_c, sy_c in ((-1, -1), (1, -1), (1, 1), (-1, 1)):
            c_pts = [(cx + sx_c * (br - blen), cy + sy_c * br),
                     (cx + sx_c * br, cy + sy_c * br),
                     (cx + sx_c * br, cy + sy_c * (br - blen))]
            a = np.maximum(a, _brush_stroke_polyline(s, c_pts, lambda t: s * (0.026 + 0.008 * np.sin(t * math.pi)), 917))
        # Diagonal sumi-e iris shutter blades tangent to central diamond lens
        for k_ang in (35.0, 125.0, 215.0, 305.0):
            r0, r1 = math.radians(k_ang), math.radians(k_ang + 52.0)
            p0 = (cx + math.cos(r0) * s * 0.115, cy + math.sin(r0) * s * 0.115)
            p1 = (cx + math.cos(r1) * s * 0.215, cy + math.sin(r1) * s * 0.215)
            a = np.maximum(a, _brush_stroke_polyline(s, [p0, p1], lambda t: s * (0.028 - 0.008 * t), 919))
        # Crisp Sheikah lens iris diamond & gleaming center dot
        ir_d = s * 0.096
        lens_pts = [(cx, cy - ir_d), (cx + ir_d, cy), (cx, cy + ir_d), (cx - ir_d, cy), (cx, cy - ir_d)]
        a = np.maximum(a, _brush_stroke_polyline(s, lens_pts, lambda t: s * 0.028, 921))
        c_dist = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2)
        a = np.maximum(a, 1.0 - smoothstep(s * 0.036, s * 0.044, c_dist))

    elif stem == "action_selfie":
        # Japanese sumi-e Self-Portrait / Selfie: minimalist brushed portrait silhouette + camera-flip cycle arc
        h_cx, h_cy = cx - s * 0.02, cy - s * 0.055
        head_pts = _arc_pts(h_cx, h_cy, s * 0.115, s * 0.125, 0.0, 360.0, 24)
        a = np.maximum(a, _brush_stroke_polyline(
            s, head_pts, lambda t: s * (0.036 + 0.009 * np.sin(t * 2.0 * math.pi)), 923))
        sh_pts = _arc_pts(h_cx, cy + s * 0.255, s * 0.22, s * 0.16, 198.0, 342.0, 22)
        a = np.maximum(a, _brush_stroke_polyline(
            s, sh_pts, lambda t: s * (0.042 * np.sin(t * math.pi) + 0.016), 925))
        arc1 = _arc_pts(cx, cy, s * 0.305, s * 0.305, -135.0, 20.0, 28)
        a = np.maximum(a, _brush_stroke_polyline(
            s, arc1, lambda t: s * (0.026 + 0.016 * np.sin(t * math.pi)), 927))
        tip1 = arc1[-1]
        ang1 = math.radians(20.0 + 95.0)
        for da in (-2.55, 2.55):
            pa = (tip1[0] + math.cos(ang1 + da) * s * 0.095, tip1[1] + math.sin(ang1 + da) * s * 0.095)
            a = np.maximum(a, _brush_stroke_polyline(s, [tip1, pa], lambda t: s * (0.032 - 0.014 * t), 929))
        arc2 = _arc_pts(cx, cy, s * 0.305, s * 0.305, 55.0, 175.0, 22)
        a = np.maximum(a, _brush_stroke_polyline(
            s, arc2, lambda t: s * (0.022 + 0.014 * np.sin(t * math.pi)), 931))
        tip2 = arc2[-1]
        ang2 = math.radians(175.0 + 95.0)
        for da in (-2.55, 2.55):
            pa = (tip2[0] + math.cos(ang2 + da) * s * 0.085, tip2[1] + math.sin(ang2 + da) * s * 0.085)
            a = np.maximum(a, _brush_stroke_polyline(s, [tip2, pa], lambda t: s * (0.030 - 0.012 * t), 933))

    else:
        # action_pull: Downward double Japanese brush chevron (Magnesis Pull Closer)
        for idx_c, y_off in enumerate((-s * 0.13, s * 0.11)):
            pts_l = [(cx - s * 0.24, cy + y_off - s * 0.13), (cx, cy + y_off + s * 0.11)]
            pts_r = [(cx, cy + y_off + s * 0.11), (cx + s * 0.24, cy + y_off - s * 0.13)]
            a = np.maximum(a, _brush_stroke_polyline(
                s, pts_l, lambda t: s * (0.046 + 0.020 * t), 891 + idx_c * 4))
            a = np.maximum(a, _brush_stroke_polyline(
                s, pts_r, lambda t: s * (0.066 - 0.020 * t), 893 + idx_c * 4))
        bot_arc = _arc_pts(cx, cy + s * 0.22, s * 0.18, s * 0.08, 20.0, 160.0, 18)
        a = np.maximum(a, _brush_stroke_polyline(
            s, bot_arc, lambda t: s * (0.016 + 0.016 * np.sin(t * math.pi)), 899))

    a_arr = apply_painterly_brush_texture(np.clip(a, 0.0, 1.0), seed=907, strength=0.18)
    return fit_centered_square(a_arr, SMALL_TILE, 0.82)


def build_menu_sumie_icon(stem: str, ring_src_path: str) -> Image.Image:
    """
    Replaces mismatched menu icons with 4x-supersampled (640->160) pure-white (#FFFFFF)
    Japanese sumi-e interiors centered cleanly inside the extracted organic menu enso ring:
    - menu_settings_helmet: Adventure Log (tall vertical faceted hexagon + top brush accent + center dot)
    - menu_settings_cloth:  Album (sumi-e framed mountain peaks + sun dot)
    - menu_settings_weapon: System (three stacked calligraphic lines with left ink dots)
    """
    with Image.open(ring_src_path) as im:
        ring_raw = extract_clean_alpha(im)
    ring_im = fit_centered_square(ring_raw, SMALL_TILE, 0.85)
    ring_a = np.asarray(ring_im.getchannel("A"), dtype=np.float32) / 255.0
    yy_r, xx_r = np.mgrid[0:SMALL_TILE, 0:SMALL_TILE].astype(np.float32)
    rr = np.sqrt((xx_r - SMALL_TILE * 0.5) ** 2 + (yy_r - SMALL_TILE * 0.5) ** 2)
    outer_ring_a = ring_a * smoothstep(SMALL_TILE * 0.285, SMALL_TILE * 0.315, rr)

    s = 640
    cx, cy = s * 0.50, s * 0.50
    yy, xx = np.mgrid[0:s, 0:s].astype(np.float32)
    a = np.zeros((s, s), dtype=np.float32)

    if stem == "menu_settings_helmet":
        # Adventure Log: tall vertical faceted hexagon frame + subtle top brush accent + bold center dot
        hw, hh = s * 0.132, s * 0.215
        sh_y = hh * 0.44
        hex_pts = [
            (cx, cy - hh),
            (cx + hw, cy - sh_y),
            (cx + hw, cy + sh_y),
            (cx, cy + hh),
            (cx - hw, cy + sh_y),
            (cx - hw, cy - sh_y),
            (cx, cy - hh),
        ]
        a = np.maximum(a, _brush_stroke_polyline(
            s, hex_pts, lambda t: s * (0.028 + 0.008 * np.sin(t * 6.0 * math.pi)), 921))
        # Subtle calligraphic top brush accent above apex
        crown = [(cx - s * 0.075, cy - hh - s * 0.025),
                 (cx + s * 0.008, cy - hh - s * 0.048),
                 (cx + s * 0.088, cy - hh - s * 0.032)]
        a = np.maximum(a, _brush_stroke_polyline(
            s, crown, lambda t: s * (0.012 + 0.018 * np.sin(t * math.pi)), 923))
        # Bold center ink dot
        cdist = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2)
        a = np.maximum(a, 1.0 - smoothstep(s * 0.046, s * 0.056, cdist))
        seed = 925

    elif stem == "menu_settings_cloth":
        # Album: sumi-e framed landscape picture (mountains + sun dot)
        bw, bh = s * 0.185, s * 0.142
        frame_pts = [
            (cx - bw, cy - bh),
            (cx + bw, cy - bh),
            (cx + bw, cy + bh),
            (cx - bw, cy + bh),
            (cx - bw, cy - bh),
        ]
        a = np.maximum(a, _brush_stroke_polyline(
            s, frame_pts, lambda t: s * (0.028 + 0.006 * np.cos(t * 4.0 * math.pi)), 931))
        # Left tall mountain + right ridge peak filled cleanly along bottom of picture
        yb = cy + bh - s * 0.008
        m_left = [
            (cx - bw + s * 0.014, yb),
            (cx - s * 0.042, cy - s * 0.032),
            (cx + s * 0.095, yb),
        ]
        m_right = [
            (cx - s * 0.005, yb),
            (cx + s * 0.092, cy + s * 0.006),
            (cx + bw - s * 0.014, yb),
        ]
        a = np.maximum(a, _poly_mask(s, m_left))
        a = np.maximum(a, _poly_mask(s, m_right))
        a = np.maximum(a, _brush_stroke_polyline(s, m_left[:2], lambda t: s * 0.020, 933))
        a = np.maximum(a, _brush_stroke_polyline(s, m_right[:2], lambda t: s * 0.018, 935))
        # Crisp circular sun dot in upper right
        sdist = np.sqrt((xx - (cx + s * 0.088)) ** 2 + (yy - (cy - s * 0.068)) ** 2)
        a = np.maximum(a, 1.0 - smoothstep(s * 0.032, s * 0.040, sdist))
        seed = 937

    else:
        # System (menu_settings_weapon): 3 stacked horizontal calligraphic lines with bold left ink dots
        ys_rows = (cy - s * 0.115, cy, cy + s * 0.115)
        for idx_r, yr in enumerate(ys_rows):
            dot_x = cx - s * 0.145
            ddist = np.sqrt((xx - dot_x) ** 2 + (yy - yr) ** 2)
            a = np.maximum(a, 1.0 - smoothstep(s * 0.030, s * 0.038, ddist))
            bar_pts = [(cx - s * 0.072, yr), (cx + s * 0.045, yr - s * 0.003), (cx + s * 0.172, yr + s * 0.002)]
            a = np.maximum(a, _brush_stroke_polyline(
                s, bar_pts, lambda t: s * (0.030 + 0.010 * np.sin(t * math.pi)), 941 + idx_r * 3))
        seed = 949

    a = apply_painterly_brush_texture(np.clip(a, 0.0, 1.0), seed=seed, strength=0.14)
    in_im = Image.fromarray((a * 255.0).round().astype(np.uint8), mode="L").resize(
        (SMALL_TILE, SMALL_TILE), Image.Resampling.LANCZOS)
    in_a = np.asarray(in_im, dtype=np.float32) / 255.0
    combined_a = np.clip(np.maximum(outer_ring_a, in_a), 0.0, 1.0)
    combined_a[combined_a < (3.0 / 255.0)] = 0.0
    white = Image.new("L", (SMALL_TILE, SMALL_TILE), 255)
    return Image.merge("RGBA", (white, white, white, Image.fromarray((combined_a * 255.0).round().astype(np.uint8), mode="L")))


def generate_rune_fan_arch(w: int = 608, h: int = 304) -> Image.Image:
    """
    Authentic Japanese sumi-e ink-brush enso semicircle arch (4x supersampled -> 608x304).
    Features organic brush-pressure swell, tapered dry-brush split tips at both arc ends,
    and expressive double ink rims matching border_action and xp_brush_bar.
    Fits Atlas 3 at (464, 764) -> (1072, 1068).
    """
    sw, sh = w * 4, h * 4
    yy, xx = np.mgrid[0:sh, 0:sw].astype(np.float32)
    cx = sw * 0.50
    cy = sh * 0.96
    dx = xx - cx
    dy = yy - cy
    rr = np.sqrt(dx * dx + dy * dy)
    ang = np.arctan2(dy, dx)  # -pi (left) .. -pi/2 (top) .. 0 (right)

    # Organic hand-brushed pressure curve along arc: thick expressive apex, tapered calligraphic tips
    t = np.clip((ang + np.pi) / np.pi, 0.0, 1.0)
    pressure = np.power(np.clip(np.sin(t * np.pi), 0.0, 1.0), 0.36)
    outer_wobble = (0.014 * np.sin(3.0 * ang + 0.45) + 0.007 * np.cos(5.0 * ang - 0.8)) * sh
    inner_wobble = (0.009 * np.sin(2.0 * ang + 1.15) + 0.005 * np.sin(4.0 * ang + 0.35)) * sh

    ri = sh * (0.370 + 0.018 * (1.0 - pressure)) + inner_wobble
    ro = sh * (0.918 - 0.045 * (1.0 - pressure)) + outer_wobble
    aa = 5.0

    # Dry-brush radial bristle streaks fading into the left/right tips
    radial_norm = np.clip((rr - ri) / np.maximum(1.0, ro - ri), 0.0, 1.0)
    bristle_wave = 0.5 + 0.5 * (
        0.58 * np.sin(radial_norm * 26.0 + 0.7)
        + 0.42 * np.cos(radial_norm * 47.0 - 1.2)
    )
    end_fade = smoothstep(-np.pi - 0.02, -np.pi + 0.095, ang) * (1.0 - smoothstep(-0.095, 0.02, ang))
    end_bristle = smoothstep(0.0, 0.42, end_fade + 0.32 * bristle_wave * end_fade)
    ang_mask = smoothstep(-np.pi - 0.02, -np.pi + 0.022, ang) * (1.0 - smoothstep(-0.022, 0.02, ang)) * end_bristle

    # Silky sumi wash body with soft radial density + slight directional calligraphy fiber
    fiber_n = make_value_noise(sh // 4, sw // 4, 24, 48, 811)
    fiber = np.asarray(
        Image.fromarray((fiber_n * 255.0).astype(np.uint8), mode="L").resize((sw, sh), Image.Resampling.BICUBIC),
        dtype=np.float32,
    ) / 255.0
    body_mask = smoothstep(ri - aa, ri + aa * 1.8, rr) * (1.0 - smoothstep(ro - aa, ro + aa, rr))
    wash_density = 0.72 + 0.16 * radial_norm + 0.08 * (fiber - 0.5)
    body_alpha = body_mask * np.clip(wash_density, 0.58, 0.92) * ang_mask

    # Expressive calligraphic outer enso stroke (swells at top, dry-brush split along edge) + subtle inner ink line
    outer_thick = sh * (0.011 + 0.015 * pressure)
    inner_thick = sh * (0.008 + 0.008 * pressure)
    outer_rim = np.exp(-0.5 * ((rr - (ro - outer_thick * 0.42)) / (outer_thick * 0.46)) ** 2) * ang_mask
    outer_rim *= np.clip(0.84 + 0.28 * fiber, 0.55, 1.0)
    inner_rim = np.exp(-0.5 * ((rr - (ri + inner_thick * 0.45)) / (inner_thick * 0.46)) ** 2) * ang_mask

    a = np.clip(np.maximum(body_alpha, np.maximum(outer_rim * 0.98, inner_rim * 0.82)), 0.0, 1.0)
    rgba = np.zeros((sh, sw, 4), dtype=np.uint8)
    rgba[:, :, 0:3] = 255
    rgba[:, :, 3] = np.clip(a * 255.0, 0.0, 255.0).round().astype(np.uint8)
    return Image.fromarray(rgba, mode="RGBA").resize((w, h), Image.Resampling.LANCZOS)



def make_cutout_ring(ring_rgba: Image.Image, icon_rgba: Image.Image,
                     icon_scale_on_ring: float, dilate_px: int) -> Image.Image:
    w, h = ring_rgba.size
    icon_a = icon_rgba.getchannel("A")
    sw = max(1, int(round(w * icon_scale_on_ring)))
    sh = max(1, int(round(h * icon_scale_on_ring)))
    scaled_icon = icon_a.resize((sw, sh), Image.Resampling.LANCZOS)

    placed = Image.new("L", (w, h), 0)
    placed.paste(scaled_icon, ((w - sw) // 2, (h - sh) // 2))

    ksize = max(3, int(dilate_px) * 2 + 1)
    dilated = placed.filter(ImageFilter.MaxFilter(ksize))
    feathered = dilated.filter(ImageFilter.GaussianBlur(radius=1.5))

    ring_arr = np.asarray(ring_rgba.getchannel("A"), dtype=np.float32) / 255.0
    eraser = smoothstep(0.08, 0.55, np.asarray(feathered, dtype=np.float32) / 255.0)
    cut_a = np.clip(ring_arr * (1.0 - eraser), 0.0, 1.0)

    cut_u8 = (cut_a * 255.0).round().astype(np.uint8)
    white = Image.new("L", (w, h), 255)
    return Image.merge("RGBA", (white, white, white, Image.fromarray(cut_u8, mode="L")))


def make_sumie_xp_bar_pair(out_w: int = 512, out_h: int = 48) -> tuple:
    yy, xx = np.mgrid[0:out_h, 0:out_w].astype(np.float32)
    nx = xx / (out_w - 1.0)
    ny_from_bot = (out_h - 1.0 - yy) / (out_h - 1.0)

    streak_coarse = make_value_noise(out_h, out_w, 18, 12, 931)
    streak_fine = make_value_noise(out_h, out_w, 36, 26, 941)
    bristle = 0.62 * streak_coarse + 0.38 * streak_fine

    tip_t = smoothstep(0.91, 1.0, nx)
    tip_profile = 1.0 - np.power(tip_t, 1.25) * 0.88
    start_taper = smoothstep(0.0, 0.012, nx)

    upper_wave = 0.06 * np.sin(nx * 23.0 + 0.4) + 0.04 * np.cos(nx * 51.0 - 0.8) + 0.11 * (streak_coarse - 0.5)
    top_edge = (0.58 + upper_wave) * tip_profile

    body_mask = 1.0 - smoothstep(top_edge - 0.14, top_edge + 0.10, ny_from_bot)
    bristle_tip_cut = np.where(tip_t > 0.15, np.clip(0.35 + 0.95 * bristle - tip_t * 0.55, 0.0, 1.0), 1.0)
    fiber_tex = np.clip(0.84 + 0.28 * (bristle - 0.35), 0.58, 1.0)

    bar_a = body_mask * start_taper * bristle_tip_cut * fiber_tex
    bar_a[bar_a < (3.0 / 255.0)] = 0.0

    bar_u8 = (np.clip(bar_a, 0.0, 1.0) * 255.0).round().astype(np.uint8)
    bar_a_im = Image.fromarray(bar_u8, mode="L")
    white = Image.new("L", (out_w, out_h), 255)
    bar_rgba = Image.merge("RGBA", (white, white, white, bar_a_im))

    glow_blur = bar_a_im.filter(ImageFilter.GaussianBlur(radius=6.0))
    g_arr = np.clip(np.power(np.asarray(glow_blur, dtype=np.float32) / 255.0, 0.90) * 0.88, 0.0, 1.0)
    g_arr *= start_taper * (1.0 - smoothstep(0.97, 1.0, nx))
    glow_rgba = Image.merge("RGBA", (white, white, white,
                                     Image.fromarray((g_arr * 255.0).round().astype(np.uint8), mode="L")))
    return bar_rgba, glow_rgba


def save_pair(stem: str, norm_rgba: Image.Image, glow_rgba: Image.Image, manifest: dict, src_label: str) -> None:
    norm_rgba.save(os.path.join(DST_DIR, f"{stem}.png"), format="PNG", optimize=True)
    glow_rgba.save(os.path.join(DST_DIR, f"{stem}_glow.png"), format="PNG", optimize=True)
    manifest["assets"].append({"source": src_label, "stem": stem, "size": list(norm_rgba.size)})
    print(f"[ui_assets] {src_label:28s} -> {stem}.png + _glow.png {norm_rgba.size}")


def generate_wheel_swirl_tex(w: int = 320, h: int = 320) -> Image.Image:
    """Procedural high-contrast black Sheikah wind-eddy / concentric swirl texture (no external image)."""
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    u = xx / float(w)
    v = yy / float(h)
    two_pi = 2.0 * math.pi

    # Gentle seamless periodic domain warp so swirl circles stay organic / hand-carved
    ax = two_pi * u
    ay = two_pi * v
    wx = 0.036 * np.sin(ax * 2.0 + 0.8 * np.cos(ay * 2.0)) + 0.018 * np.cos(ay * 3.0 - ax * 2.0)
    wy = 0.036 * np.cos(ay * 2.0 + 0.8 * np.sin(ax * 2.0)) + 0.018 * np.sin(ax * 3.0 + ay * 2.0)
    ux = (u + wx) % 1.0
    vy = (v + wy) % 1.0

    # Single smooth C^inf stream function psi = gentle wave + summed Gaussian swirl eddies
    # Level curves of psi naturally form nested concentric vortex eyes linked by bundled waves!
    psi = (
        0.34 * np.sin(two_pi * (ux * 2.0 + 0.35 * np.sin(two_pi * vy)))
        + 0.28 * np.cos(two_pi * (vy * 2.0 - 0.35 * np.cos(two_pi * ux)))
        + 0.14 * np.sin(two_pi * (ux * 3.0 + vy * 2.0))
    )

    eddies = [
        (0.16, 0.20, 0.15,  1.95),
        (0.52, 0.15, 0.13, -1.85),
        (0.84, 0.24, 0.14,  1.90),
        (0.33, 0.49, 0.16, -2.10),
        (0.71, 0.54, 0.16,  2.05),
        (0.15, 0.78, 0.14, -1.85),
        (0.49, 0.84, 0.15,  1.95),
        (0.86, 0.82, 0.14, -1.90),
        (0.59, 0.37, 0.10,  1.45),
        (0.17, 0.50, 0.10,  1.40),
        (0.87, 0.52, 0.10, -1.35),
    ]
    for cx_e, cy_e, sig, amp in eddies:
        dx = ((ux - cx_e + 0.5) % 1.0) - 0.5
        dy = ((vy - cy_e + 0.5) % 1.0) - 0.5
        r2 = dx * dx + dy * dy
        psi += amp * np.exp(-r2 / (2.0 * sig * sig))

    # Periodic central-difference gradient so contour strokes stay crisp & uniform thickness
    freq = 7.4 * math.pi
    phase = psi * freq
    dpx = 0.5 * (np.roll(phase, -1, axis=1) - np.roll(phase, 1, axis=1))
    dpy = 0.5 * (np.roll(phase, -1, axis=0) - np.roll(phase, 1, axis=0))
    grad = np.hypot(dpx, dpy)

    # Crisp pixel-space contour strokes (~1.05px half-width) with wide black troughs between lines
    dist_px = np.abs(np.cos(phase)) / np.maximum(grad, 1e-4)
    flat_damp = smoothstep(0.18, 0.52, grad)  # Flat saddle plateaus drop to deep black, zero fog
    ridge = np.clip(1.0 - smoothstep(0.28, 1.05, dist_px), 0.0, 1.0) * flat_damp

    # Subtle dry-ink paper grain & dark ink pools while keeping abundant swirl coverage
    fine_grain = make_value_noise(h, w, 96, 96, seed=733)
    pool_mask = make_value_noise(h, w, 9, 9, seed=409)
    ridge = ridge * np.clip(0.58 + 0.42 * fine_grain, 0.0, 1.0) * np.clip((pool_mask + 0.14) * 1.15, 0.34, 1.0)
    ridge = np.power(np.clip(ridge, 0.0, 1.0), 1.25)

    # Pure deep jet-black (#000000) in ~78% negative space + crisp muted slate-cyan swirl strokes
    lum = ridge * 175.0
    r_ch = np.clip(lum * 0.68, 0.0, 255.0).round().astype(np.uint8)
    g_ch = np.clip(lum * 0.90, 0.0, 255.0).round().astype(np.uint8)
    b_ch = np.clip(lum * 0.96, 0.0, 255.0).round().astype(np.uint8)
    # Translucent pure-black valleys (~128) + crisp higher-alpha swirl strokes (~244)
    a_ch = np.clip(128.0 + ridge * 116.0, 0.0, 244.0).round().astype(np.uint8)
    return Image.merge("RGBA", (
        Image.fromarray(r_ch, mode="L"),
        Image.fromarray(g_ch, mode="L"),
        Image.fromarray(b_ch, mode="L"),
        Image.fromarray(a_ch, mode="L"),
    ))


def main() -> int:
    if not os.path.isdir(SRC_DIR):
        print(f"ERROR: Source UI directory missing: {SRC_DIR}", file=sys.stderr)
        return 1

    os.makedirs(DST_DIR, exist_ok=True)
    manifest = {"source_dir": SRC_DIR, "output_dir": DST_DIR, "assets": [], "cutouts": []}
    exported_sprites = {}

    # 1. Process small/icon assets (160x160)
    for src_name, stem in SMALL_ASSET_MAP:
        src_path = os.path.join(SRC_DIR, src_name)
        if stem == "cross":
            use_path = CUSTOM_CROSS if os.path.isfile(CUSTOM_CROSS) else src_path
            if not os.path.isfile(use_path):
                print(f"ERROR: Missing cross asset: {use_path}", file=sys.stderr)
                return 1
            cross_im, glow_outer, glow_inner = process_cross_with_splatter(use_path)
            exported_sprites["cross"] = cross_im
            save_pair("cross", cross_im, glow_outer, manifest, use_path)
            glow_inner.save(os.path.join(DST_DIR, "cross_glow_inner.png"), format="PNG", optimize=True)
            print(f"[ui_assets] cross_inner_bloom            -> cross_glow_inner.png {glow_inner.size}")
            continue

        if not os.path.isfile(src_path):
            print(f"ERROR: Missing required asset: {src_path}", file=sys.stderr)
            return 1

        if stem == "ring_small":
            norm_rgba = generate_enso_brush_ring(SMALL_TILE)
        elif stem == "crouch":
            norm_rgba = process_crouch_centered(src_path)
        elif stem in ("menu_settings_helmet", "menu_settings_cloth", "menu_settings_weapon"):
            ring_src = os.path.join(SRC_DIR, "menu_settings_setting.png")
            norm_rgba = build_menu_sumie_icon(stem, ring_src if os.path.isfile(ring_src) else src_path)
        else:
            is_menu_ring = stem.startswith("menu_settings_")
            fill_ratio = 0.85 if is_menu_ring else 0.78
            with Image.open(src_path) as im:
                clean_a = extract_clean_alpha(im)
            if stem == "jump":
                clean_a = np.fliplr(clean_a)  # Flip horizontally so jumper faces LEFT toward combat arc
            norm_rgba = fit_centered_square(clean_a, SMALL_TILE, fill_ratio)

        exported_sprites[stem] = norm_rgba
        save_pair(stem, norm_rgba, make_thin_rim_glow(norm_rgba), manifest, src_name)

    # 2. High-res 512x512 compact circular border_action (from original UI/border action.png) & border_joystick
    ba_im, ba_glow = generate_border_action_512(os.path.join(SRC_DIR, "border action.png"))
    save_pair("border_action", ba_im, ba_glow, manifest, "border action.png (512px)")

    bj_im, bj_glow = generate_border_joystick_512()
    save_pair("border_joystick", bj_im, bj_glow, manifest, "procedural:border_joystick (512px)")

    # 3. High-res 256x256 frosted light-grey thumb knob with crisp Japanese ink-brush rim (1024px -> 256px)
    knob_im = generate_joy_knob_256()
    knob_im.save(os.path.join(DST_DIR, "joy_knob.png"), format="PNG", optimize=True)
    print(f"[ui_assets] sumi_knob                    -> joy_knob.png {knob_im.size}")

    # 4. Organic Japanese sumi-e switch_bow & switch_arrow (160x160)
    sw_bow = build_organic_switch_bow(os.path.join(SRC_DIR, "action_bow.png"))
    exported_sprites["switch_bow"] = sw_bow
    save_pair("switch_bow", sw_bow, make_thin_rim_glow(sw_bow), manifest, "organic:switch_bow")

    sw_arr = build_organic_switch_arrow()
    exported_sprites["switch_arrow"] = sw_arr
    save_pair("switch_arrow", sw_arr, make_thin_rim_glow(sw_arr), manifest, "organic:switch_arrow")

    # 5. All 8 BOTW Rune icons (Download/rune custom color + pure-white masks + matching glows + 192x192 enso cutout rings)
    enso_rune = generate_enso_brush_ring(RUNE_TILE)
    color_tile_sz = 384
    color_sheet = Image.new("RGBA", (color_tile_sz * 4, color_tile_sz * 2), (0, 0, 0, 0))
    old_color_path = os.path.join(DST_DIR, "wheel_runes_color.rgba")
    old_sheet = None
    if os.path.isfile(old_color_path):
        try:
            with open(old_color_path, "rb") as ocf:
                ow, oh = np.frombuffer(ocf.read(8), dtype="<u4")
                if ow == color_tile_sz * 4 and oh == color_tile_sz * 2:
                    old_sheet = Image.frombytes("RGBA", (int(ow), int(oh)), ocf.read(int(ow) * int(oh) * 4))
        except Exception:
            old_sheet = None

    for r_idx, r_stem in RUNE_SPECS:
        custom_mask = load_custom_rune_tile(r_idx, RUNE_TILE, 0.82)
        custom_col = load_custom_rune_tile(r_idx, color_tile_sz, 0.82)
        if custom_mask is not None and custom_col is not None:
            r_im = custom_mask[1]
            c_tile = custom_col[0]
            src_label = f"custom:{os.path.basename(CUSTOM_RUNE_FILES[r_idx])}"
        else:
            r_im = generate_botw_rune_icon(r_idx)
            src_label = f"procedural:{r_stem}"
            if old_sheet is not None:
                tx, ty = (r_idx % 4) * color_tile_sz, (r_idx // 4) * color_tile_sz
                c_tile = old_sheet.crop((tx, ty, tx + color_tile_sz, ty + color_tile_sz))
            else:
                c_tile = r_im.resize((color_tile_sz, color_tile_sz), Image.Resampling.LANCZOS)

        color_sheet.paste(c_tile, ((r_idx % 4) * color_tile_sz, (r_idx // 4) * color_tile_sz))
        exported_sprites[r_stem] = r_im
        save_pair(r_stem, r_im, make_thin_rim_glow(r_im, radius_rim=5.0, radius_core=2.2), manifest, src_label)
        rcut = make_cutout_ring(enso_rune, r_im, 0.86, 10)
        rcut_stem = f"ring_cut_{r_stem}"
        rcut.save(os.path.join(DST_DIR, f"{rcut_stem}.png"), format="PNG", optimize=True)
        manifest["cutouts"].append({"stem": rcut_stem, "icon": r_stem})

    import struct
    with open(old_color_path, "wb") as wcf:
        wcf.write(struct.pack("<II", color_sheet.width, color_sheet.height))
        wcf.write(color_sheet.tobytes("raw", "RGBA"))
    print(f"[ui_assets] wheel_runes_color.rgba         -> {color_sheet.size}")

    # 6. 10 combat enso cutout rings (160x160)
    enso_base = exported_sprites["ring_small"]
    for cut_stem, icon_stem, icon_scale, dilate_px in CUTOUT_RING_SPECS:
        cut_rgba = make_cutout_ring(enso_base, exported_sprites[icon_stem], icon_scale, dilate_px)
        cut_rgba.save(os.path.join(DST_DIR, f"{cut_stem}.png"), format="PNG", optimize=True)
        manifest["cutouts"].append({"stem": cut_stem, "icon": icon_stem})
        print(f"[ui_assets] enso_cutout:{icon_stem:16s} -> {cut_stem}.png")

    # 6b. 5 contextual sumi-e icons (160x160) + glows + enso cutout rings
    for ctx_stem, cut_stem, icon_scale, dilate_px in CONTEXTUAL_SPECS:
        c_im = generate_contextual_icon(ctx_stem)
        exported_sprites[ctx_stem] = c_im
        save_pair(ctx_stem, c_im, make_thin_rim_glow(c_im), manifest, f"procedural:{ctx_stem}")
        cut_rgba = make_cutout_ring(enso_base, c_im, icon_scale, dilate_px)
        cut_rgba.save(os.path.join(DST_DIR, f"{cut_stem}.png"), format="PNG", optimize=True)
        manifest["cutouts"].append({"stem": cut_stem, "icon": ctx_stem})
        print(f"[ui_assets] enso_cutout:{ctx_stem:16s} -> {cut_stem}.png")

    # 7. 512x48 horizontal sumi-e XP brush bar & upward glow + 512x256 sumi-e Rune fan arch
    xp_bar, xp_glow = make_sumie_xp_bar_pair(512, 48)
    xp_bar.save(os.path.join(DST_DIR, "xp_brush_bar.png"), format="PNG", optimize=True)
    xp_glow.save(os.path.join(DST_DIR, "xp_brush_glow.png"), format="PNG", optimize=True)

    fan_arch = generate_rune_fan_arch(608, 304)
    fan_arch.save(os.path.join(DST_DIR, "rune_fan_arch.png"), format="PNG", optimize=True)
    print(f"[ui_assets] sumi_arch                    -> rune_fan_arch.png {fan_arch.size}")

    swirl_tex = generate_wheel_swirl_tex(320, 320)
    swirl_tex.save(os.path.join(DST_DIR, "wheel_swirl_tex.png"), format="PNG", optimize=True)
    print(f"[ui_assets] wheel_swirl                  -> wheel_swirl_tex.png {swirl_tex.size}")

    with open(os.path.join(DST_DIR, "manifest.json"), "w", encoding="utf-8") as mf:
        json.dump(manifest, mf, indent=2)
    print(f"[ui_assets] Done: {len(manifest['assets'])} pairs, {len(manifest['cutouts'])} cutouts exported.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
