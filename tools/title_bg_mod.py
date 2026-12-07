#!/usr/bin/env python3
"""
Non-destructive Title Screen artwork extractor/repacker for BOTWRecompAndroid (Switch v1.9.0).

Reads Pack/Title.pack -> Layout/Title.sblarc -> timg/__Combined.bntx read-only from the user's
game dump and writes modded overrides to mods/TitleArt_7x5/romfs/Pack/Title.pack (never modifies
the original Game/romfs files).

Title artwork textures inside Pack/Title.pack -> Layout/Title.sblarc -> timg/__Combined.bntx:
  TitleBGMainA_00^o   1920x1080  (BC7 / ASTC 0x1a06)
  TitleBGMainA_01^q   1920x800   (BC6H 0x1c06)
  TitleBGMainB_00^o   1920x1080  (0x1a06)
  TitleBGMainB_01^q   1920x1080  (0x1c06)
  TitleBGLink_00^q     624x900   (0x1c06)
  TitleBG_00^o        1347x720   (0x1a06)
  TitleBG_01^q         732x800   (0x1c06)
  TitleBG_02^q         876x840   (0x1c06)
  TitleBG_03^q        1000x709   (0x1c06)
  TitleBG_04^q         828x778   (0x1c06)

Usage:
  python3 title_bg_mod.py list   --game-romfs "/storage/emulated/0/The Legend of Zelda Breath of the Wild/Game/romfs"
  python3 title_bg_mod.py extract --game-romfs "..." --out ./title_work
  python3 title_bg_mod.py repack  --work ./title_work --mod-dir "./mods/TitleArt_7x5"
"""

import argparse
import os
import struct


def decomp_yaz0(data: bytes) -> bytes:
    if data[:4] != b"Yaz0":
        return data
    uncomp_size = struct.unpack(">I", data[4:8])[0]
    out = bytearray()
    src = 16
    code = 0
    bits = 0
    while len(out) < uncomp_size and src < len(data):
        if bits == 0:
            code = data[src]
            src += 1
            bits = 8
        if code & 0x80:
            out.append(data[src])
            src += 1
        else:
            b1, b2 = data[src], data[src + 1]
            src += 2
            dist = ((b1 & 0x0F) << 8) | b2
            copy_src = len(out) - (dist + 1)
            n = b1 >> 4
            if n == 0:
                n = data[src] + 0x12
                src += 1
            else:
                n += 2
            for _ in range(n):
                out.append(out[copy_src])
                copy_src += 1
        code <<= 1
        bits -= 1
    return bytes(out)


def comp_yaz0_store(data: bytes) -> bytes:
    """Fast valid Yaz0 container (uncompressed literal stream; loaded natively by BOTW)."""
    out = bytearray(b"Yaz0")
    out += struct.pack(">I", len(data))
    out += b"\x00" * 8
    pos = 0
    n = len(data)
    while pos < n:
        out.append(0xFF)
        chunk = data[pos : pos + 8]
        out.extend(chunk)
        if len(chunk) < 8:
            out.extend(b"\x00" * (8 - len(chunk)))
        pos += 8
    return bytes(out)


def parse_sarc(data: bytes):
    assert data[:4] == b"SARC", "Not a SARC archive"
    end = "<" if data[6:8] == b"\xff\xfe" else ">"
    doff = struct.unpack(end + "I", data[12:16])[0]
    cnt = struct.unpack(end + "H", data[0x1A:0x1C])[0]
    hash_mult = struct.unpack(end + "I", data[0x1C:0x20])[0]
    sfnt_off = 0x20 + cnt * 16 + 8
    entries = []
    for i in range(cnt):
        nhash, na, fs, fe = struct.unpack(end + "IIII", data[0x20 + i * 16 : 0x20 + (i + 1) * 16])
        no = (na & 0xFFFFFF) * 4
        ne = data.find(b"\x00", sfnt_off + no)
        name = data[sfnt_off + no : ne].decode("utf-8")
        entries.append((name, data[doff + fs : doff + fe]))
    return end, hash_mult, entries


def sarc_hash(name: str, mult: int) -> int:
    h = 0
    for b in name.encode("utf-8"):
        h = (h * mult + b) & 0xFFFFFFFF
    return h


def pack_sarc(end: str, hash_mult: int, entries) -> bytes:
    def align(v, a):
        return (v + a - 1) & ~(a - 1)

    sfat_cnt = len(entries)
    items = sorted(((sarc_hash(n, hash_mult), n, d) for n, d in entries), key=lambda x: x[0])

    sfnt_names = bytearray()
    name_offs = []
    for _, name, _ in items:
        cur = align(len(sfnt_names), 4)
        sfnt_names.extend(b"\x00" * (cur - len(sfnt_names)))
        name_offs.append(cur // 4)
        sfnt_names.extend(name.encode("utf-8") + b"\x00")
    sfnt_pad = align(len(sfnt_names), 4)
    sfnt_names.extend(b"\x00" * (sfnt_pad - len(sfnt_names)))

    header_end = 0x14 + 0x0C + sfat_cnt * 16 + 8 + len(sfnt_names)
    data_off = align(header_end, 0x100)

    data_blob = bytearray()
    sfat_nodes = bytearray()
    for (nh, _, payload), noff in zip(items, name_offs):
        fstart = align(len(data_blob), 0x100)
        data_blob.extend(b"\x00" * (fstart - len(data_blob)))
        fend = fstart + len(payload)
        data_blob.extend(payload)
        sfat_nodes.extend(struct.pack(end + "IIII", nh, 0x01000000 | noff, fstart, fend))

    total_len = data_off + len(data_blob)
    bom = 0xFEFF if end == "<" else 0xFEFF
    hdr = struct.pack(end + "4sHHIII", b"SARC", 0x14, bom, total_len, data_off, 0x0100)
    sfat = struct.pack(end + "4sHHI", b"SFAT", 0x0C, sfat_cnt, hash_mult)
    sfnt = struct.pack(end + "4sHH", b"SFNT", 0x08, 0)
    pad = b"\x00" * (data_off - header_end)
    return bytes(hdr + sfat + sfat_nodes + sfnt + sfnt_names + pad + data_blob)


def parse_bntx(data: bytes):
    assert data[:4] == b"BNTX"
    nx_off = data.find(b"NX  ")
    cnt = struct.unpack("<I", data[nx_off + 4 : nx_off + 8])[0]
    info_arr = struct.unpack("<Q", data[nx_off + 8 : nx_off + 16])[0]
    res = []
    for i in range(cnt):
        brti = struct.unpack("<Q", data[info_arr + i * 8 : info_arr + (i + 1) * 8])[0]
        fmt, _, w, h = struct.unpack("<IIII", data[brti + 0x1C : brti + 0x2C])
        np = struct.unpack("<Q", data[brti + 0x60 : brti + 0x68])[0]
        nl = struct.unpack("<H", data[np : np + 2])[0]
        name = data[np + 2 : np + 2 + nl].decode("utf-8", "replace")
        res.append((name, w, h, fmt))
    return res


def cmd_list(game_romfs: str):
    pack_path = os.path.join(game_romfs, "Pack", "Title.pack")
    with open(pack_path, "rb") as f:
        _, _, top = parse_sarc(decomp_yaz0(f.read()))
    sblarc = dict(top)["Layout/Title.sblarc"]
    _, _, sub = parse_sarc(decomp_yaz0(sblarc))
    bntx = dict(sub)["timg/__Combined.bntx"]
    print(f"Source (read-only): {pack_path} -> Layout/Title.sblarc -> timg/__Combined.bntx")
    for name, w, h, fmt in parse_bntx(bntx):
        print(f"  {name:32s} {w:4d} x {h:4d}  fmt=0x{fmt:x}")


def cmd_extract(game_romfs: str, out_dir: str):
    os.makedirs(out_dir, exist_ok=True)
    pack_path = os.path.join(game_romfs, "Pack", "Title.pack")
    with open(pack_path, "rb") as f:
        end, mult, top = parse_sarc(decomp_yaz0(f.read()))
    sblarc_raw = decomp_yaz0(dict(top)["Layout/Title.sblarc"])
    _, _, sub = parse_sarc(sblarc_raw)
    for rel, blob in sub:
        dst = os.path.join(out_dir, rel)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        with open(dst, "wb") as wf:
            wf.write(blob)
    meta = os.path.join(out_dir, "_pack_meta.txt")
    with open(meta, "w", encoding="utf-8") as mf:
        mf.write(f"end={end}\nmult={mult}\n")
    print(f"Extracted Title.sblarc contents to {out_dir}")
    print("Edit or replace timg/__Combined.bntx (e.g. with Switch Toolbox / BNTX Injector after outpainting to 7:5),")
    print("then run `repack` to emit a standalone non-destructive mods/TitleArt_7x5/romfs/Pack/Title.pack.")


def cmd_repack(work_dir: str, mod_dir: str):
    sub = []
    for root, _, files in os.walk(work_dir):
        for fn in sorted(files):
            if fn.startswith("_"):
                continue
            full = os.path.join(root, fn)
            rel = os.path.relpath(full, work_dir).replace(os.sep, "/")
            with open(full, "rb") as rf:
                sub.append((rel, rf.read()))
    sblarc = comp_yaz0_store(pack_sarc("<", 0x65, sub))
    title_pack = pack_sarc("<", 0x65, [("Layout/Title.sblarc", sblarc)])
    out_pack = os.path.join(mod_dir, "romfs", "Pack", "Title.pack")
    os.makedirs(os.path.dirname(out_pack), exist_ok=True)
    with open(out_pack, "wb") as wf:
        wf.write(title_pack)
    print(f"Wrote standalone mod override: {out_pack} ({len(title_pack)} bytes)")


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    p_ls = sub.add_parser("list")
    p_ls.add_argument("--game-romfs", required=True)
    p_ex = sub.add_parser("extract")
    p_ex.add_argument("--game-romfs", required=True)
    p_ex.add_argument("--out", default="./title_work")
    p_rp = sub.add_parser("repack")
    p_rp.add_argument("--work", default="./title_work")
    p_rp.add_argument("--mod-dir", default="./mods/TitleArt_7x5")
    args = ap.parse_args()
    if args.cmd == "list":
        cmd_list(args.game_romfs)
    elif args.cmd == "extract":
        cmd_extract(args.game_romfs, args.out)
    elif args.cmd == "repack":
        cmd_repack(args.work, args.mod_dir)


if __name__ == "__main__":
    main()
