#!/usr/bin/env python3
"""
Pure-Python Yaz0 + SARC + MSBT extractor and Hinglish subtitle repacker for BOTW.
Termux/aarch64-safe: uses Python standard library only (no oead or native wheels).
"""

import argparse
import json
import os
import struct
import time
import wave
from pathlib import Path

DEFAULT_BOOTUP_PACK = "/storage/emulated/0/The Legend of Zelda Breath of the Wild/Game/romfs/Pack/Bootup_USen.pack"
MOD_DIR = Path(__file__).resolve().parent
DEFAULT_SCRIPT_JSON = MOD_DIR / "opening_script.json"
DEFAULT_REF_WAV_DIR = MOD_DIR / "ref_wavs"
DEFAULT_STAGING_PACK = MOD_DIR / "staging" / "HinglishDubSub" / "romfs" / "Pack" / "Bootup_USen.pack"

TARGET_MSBTS = [
    "DemoMsg/Demo169_0.msbt",
    "DemoMsg/Demo102_0.msbt",
]

# Curated natural Hinglish translations (preserving fantasy terms & all MSBT binary tags)
HINGLISH_LINES = {
    ("DemoMsg/Demo169_0.msbt", "Demo169_0_Text002"): {
        "hinglish_sub": "...",
        "devanagari_tts": "आह... सुनो...",
        "tts_gain_db": -8.0,
        "voice_rel_path": "Voice/USen/Stream_Demo169_0/Demo169_0_Text002.bfstm",
        "wav_rel_path": "Stream_Demo169_0/Demo169_0_Text002.wav",
    },
    ("DemoMsg/Demo169_0.msbt", "Demo169_0_Text003"): {
        "hinglish_sub": "{{TAG:0000_0002_5000}}...Apni aankhein kholo...{{TAG:0000_0002_6400}}",
        "devanagari_tts": "अपनी आँखें खोलो...",
        "tts_gain_db": 0.0,
        "voice_rel_path": "Voice/USen/Stream_Demo169_0/Demo169_0_Text003.bfstm",
        "wav_rel_path": "Stream_Demo169_0/Demo169_0_Text003.wav",
    },
    ("DemoMsg/Demo102_0.msbt", "Demo102_0_Text004"): {
        "hinglish_sub": "Apni aankhein kholo...",
        "devanagari_tts": "अपनी आँखें खोलो...",
        "tts_gain_db": 0.0,
        "voice_rel_path": "Voice/USen/Stream_Demo102_0/Demo102_0_Text004.bfstm",
        "wav_rel_path": "Stream_Demo102_0/Demo102_0_Text004.wav",
    },
    ("DemoMsg/Demo102_0.msbt", "Demo102_0_Text005"): {
        "hinglish_sub": "Apni aankhein kholo.",
        "devanagari_tts": "अपनी आँखें खोलो.",
        "tts_gain_db": 0.0,
        "voice_rel_path": "Voice/USen/Stream_Demo102_0/Demo102_0_Text005.bfstm",
        "wav_rel_path": "Stream_Demo102_0/Demo102_0_Text005.wav",
    },
    ("DemoMsg/Demo102_0.msbt", "Demo102_0_Text006"): {
        "hinglish_sub": "Jaago, Link.",
        "devanagari_tts": "जागो, Link.",
        "tts_gain_db": 0.0,
        "voice_rel_path": "Voice/USen/Stream_Demo102_0/Demo102_0_Text006.bfstm",
        "wav_rel_path": "Stream_Demo102_0/Demo102_0_Text006.wav",
    },
}


# ---------------------------------------------------------------------------
# Pure-Python Yaz0
# ---------------------------------------------------------------------------
def yaz0_decompress(data: bytes) -> bytes:
    if data[:4] != b"Yaz0":
        raise ValueError(f"Not Yaz0 data (magic={data[:4]!r})")
    uncomp_size = struct.unpack_from(">I", data, 4)[0]
    out = bytearray(uncomp_size)
    src = 16
    dst = 0
    src_len = len(data)
    while dst < uncomp_size and src < src_len:
        flags = data[src]
        src += 1
        for bit in range(7, -1, -1):
            if dst >= uncomp_size or src >= src_len:
                break
            if flags & (1 << bit):
                out[dst] = data[src]
                dst += 1
                src += 1
            else:
                if src + 1 >= src_len:
                    raise ValueError("Truncated Yaz0 backreference")
                b1 = data[src]
                b2 = data[src + 1]
                src += 2
                dist = ((b1 & 0x0F) << 8 | b2) + 1
                length = b1 >> 4
                if length == 0:
                    if src >= src_len:
                        raise ValueError("Truncated Yaz0 extended length")
                    length = data[src] + 0x12
                    src += 1
                else:
                    length += 2
                if dist > dst:
                    raise ValueError(f"Invalid Yaz0 distance {dist} at {dst}")
                for _ in range(length):
                    out[dst] = out[dst - dist]
                    dst += 1
    if dst != uncomp_size:
        raise ValueError(f"Yaz0 size mismatch: got {dst}, expected {uncomp_size}")
    return bytes(out)


def yaz0_compress(src: bytes) -> bytes:
    """Fast pure-Python Yaz0 compressor using a 4 KiB hash-chain over 3-byte keys."""
    n = len(src)
    WIN = 0x1000
    MAXM = 0x111
    HBITS = 15
    HMASK = (1 << HBITS) - 1
    TRIES = 16

    head = [-1] * (1 << HBITS)
    prev = [-1] * WIN

    out = bytearray(b"Yaz0" + struct.pack(">III", n, 0, 0))
    mv = memoryview(src)

    i = 0
    bit = 8
    flag_at = 0

    while i < n:
        if bit == 8:
            flag_at = len(out)
            out.append(0)
            bit = 0

        best = 0
        best_dist = 0
        if i + 2 < n:
            lim = min(MAXM, n - i)
            h = ((src[i] << 16 | src[i + 1] << 8 | src[i + 2]) * 2654435761) >> (32 - HBITS) & HMASK
            c = head[h]
            tries = 0
            while c >= 0 and tries < TRIES and (i - c) <= WIN:
                if src[c + best] == src[i + best]:
                    l = 0
                    while l < lim and src[c + l] == src[i + l]:
                        l += 1
                    if l > best:
                        best = l
                        best_dist = i - c
                        if l == lim:
                            break
                nx = prev[c % WIN]
                if nx >= c:
                    break
                c = nx
                tries += 1

        if best >= 3:
            d = best_dist - 1
            if best >= 0x12:
                out.append((d >> 8) & 0x0F)
                out.append(d & 0xFF)
                out.append(best - 0x12)
            else:
                out.append(((best - 2) << 4) | ((d >> 8) & 0x0F))
                out.append(d & 0xFF)
            end_ins = min(i + best, n - 2)
            for p in range(i, end_ins):
                h = ((src[p] << 16 | src[p + 1] << 8 | src[p + 2]) * 2654435761) >> (32 - HBITS) & HMASK
                prev[p % WIN] = head[h]
                head[h] = p
            i += best
        else:
            out[flag_at] |= 0x80 >> bit
            out.append(src[i])
            if i + 2 < n:
                h = ((src[i] << 16 | src[i + 1] << 8 | src[i + 2]) * 2654435761) >> (32 - HBITS) & HMASK
                prev[i % WIN] = head[h]
                head[h] = i
            i += 1
        bit += 1

    return bytes(out)


# ---------------------------------------------------------------------------
# Pure-Python SARC
# ---------------------------------------------------------------------------
def sarc_hash(name: str, mul: int = 0x65) -> int:
    h = 0
    for b in name.encode("utf-8"):
        h = (h * mul + b) & 0xFFFFFFFF
    return h


def align_up(val: int, align: int) -> int:
    return (val + align - 1) & ~(align - 1)


def sarc_parse(data: bytes) -> tuple[int, dict[str, tuple[bytes, int]]]:
    if data[:4] != b"SARC":
        raise ValueError("Not a SARC archive")
    hsz, bom, fsz, doff = struct.unpack_from("<HHII", data, 4)
    if hsz != 0x14 or bom != 0xFEFF:
        raise ValueError(f"Unsupported SARC header: hsz={hsz} bom={hex(bom)}")
    sfat_m, sfat_hsz, count, mul = struct.unpack_from("<4sHHI", data, 0x14)
    if sfat_m != b"SFAT" or sfat_hsz != 0x0C:
        raise ValueError("Invalid SFAT header")
    sfnt_off = 0x20 + count * 16
    sfnt_m, sfnt_hsz, _ = struct.unpack_from("<4sHH", data, sfnt_off)
    if sfnt_m != b"SFNT":
        raise ValueError("Invalid SFNT header")
    names_base = sfnt_off + sfnt_hsz

    files: dict[str, tuple[bytes, int]] = {}
    prev_start = 0
    for i in range(count):
        nh, flags, start, end = struct.unpack_from("<IIII", data, 0x20 + i * 16)
        noff = names_base + (flags & 0xFFFFFF) * 4
        nend = data.find(b"\x00", noff, doff)
        if nend < 0:
            raise ValueError(f"Unterminated SARC filename at entry {i}")
        name = data[noff:nend].decode("utf-8")
        blob = data[doff + start : doff + end]
        align = 0x1000 if blob[:4] in (b"BNTX", b"BNSH") else 4
        files[name] = (blob, align)
        prev_start = start
    return mul, files


def sarc_build(files: dict[str, tuple[bytes, int]], hash_mul: int = 0x65) -> bytes:
    entries = []
    for name, (blob, align) in files.items():
        al = align if align and (align & (align - 1)) == 0 else 4
        if blob[:4] in (b"BNTX", b"BNSH"):
            al = max(al, 0x1000)
        entries.append((sarc_hash(name, hash_mul), name, blob, al))
    entries.sort(key=lambda e: e[0])

    max_align = 4
    name_offsets = []
    names_buf = bytearray()
    for _, name, _, al in entries:
        if al > max_align:
            max_align = al
        name_offsets.append(len(names_buf) // 4)
        nb = name.encode("utf-8") + b"\x00"
        names_buf.extend(nb)
        while len(names_buf) % 4 != 0:
            names_buf.append(0)

    sfat_off = 0x14
    sfnt_off = sfat_off + 0x0C + len(entries) * 16
    sfnt_end = sfnt_off + 8 + len(names_buf)
    data_off = align_up(sfnt_end, max_align)

    pos = 0
    starts = []
    for _, _, blob, al in entries:
        pos = align_up(pos, al)
        starts.append(pos)
        pos += len(blob)

    total = data_off + pos
    out = bytearray(total)
    struct.pack_into("<4sHHIIHH", out, 0, b"SARC", 0x14, 0xFEFF, total, data_off, 0x0100, 0)
    struct.pack_into("<4sHHI", out, sfat_off, b"SFAT", 0x0C, len(entries), hash_mul)
    for idx, (nh, _, blob, _) in enumerate(entries):
        st = starts[idx]
        struct.pack_into(
            "<IIII",
            out,
            sfat_off + 0x0C + idx * 16,
            nh,
            0x01000000 | name_offsets[idx],
            st,
            st + len(blob),
        )
        if blob:
            out[data_off + st : data_off + st + len(blob)] = blob
    struct.pack_into("<4sHH", out, sfnt_off, b"SFNT", 8, 0)
    out[sfnt_off + 8 : sfnt_off + 8 + len(names_buf)] = names_buf
    return bytes(out)


# ---------------------------------------------------------------------------
# Pure-Python MSBT (preserving all 0x000E binary tags byte-for-byte)
# ---------------------------------------------------------------------------
def label_slot(label: str, slots: int) -> int:
    h = 0
    for b in label.encode("utf-8"):
        h = (h * 0x492 + b) & 0xFFFFFFFF
    return h % slots


def msbt_decode_entry(raw_u16: bytes) -> tuple[str, list[dict]]:
    """Decode UTF-16LE MSBT text entry into placeholder string + tag metadata."""
    if len(raw_u16) % 2 != 0:
        raise ValueError("Odd-length UTF-16LE MSBT entry")
    units = [struct.unpack_from("<H", raw_u16, i)[0] for i in range(0, len(raw_u16), 2)]
    out_parts = []
    tags = []
    i = 0
    n = len(units)
    while i < n:
        u = units[i]
        if u == 0x0000:
            break
        if u == 0x000E:
            if i + 3 >= n:
                raise ValueError("Truncated MSBT 0x000E tag")
            group = units[i + 1]
            tag_type = units[i + 2]
            param_bytes = units[i + 3]
            param_units = (param_bytes + 1) // 2
            if i + 4 + param_units > n:
                raise ValueError("Truncated MSBT tag parameters")
            raw_tag = raw_u16[i * 2 : (i + 4 + param_units) * 2]
            param_raw = raw_u16[(i + 4) * 2 : (i + 4) * 2 + param_bytes]
            placeholder = f"{{{{TAG:{group:04x}_{tag_type:04x}_{param_raw.hex()}}}}}"
            out_parts.append(placeholder)
            tags.append({
                "placeholder": placeholder,
                "group": group,
                "type": tag_type,
                "param_bytes": param_bytes,
                "param_hex": param_raw.hex(),
                "raw_hex": raw_tag.hex(),
            })
            i += 4 + param_units
        else:
            # Handle UTF-16 surrogate pairs cleanly if any
            if 0xD800 <= u <= 0xDBFF and i + 1 < n and 0xDC00 <= units[i + 1] <= 0xDFFF:
                ch_bytes = struct.pack("<HH", u, units[i + 1])
                out_parts.append(ch_bytes.decode("utf-16-le"))
                i += 2
            else:
                out_parts.append(struct.pack("<H", u).decode("utf-16-le"))
                i += 1
    return "".join(out_parts), tags


def msbt_encode_entry(text_with_tags: str) -> bytes:
    """Encode placeholder string back to UTF-16LE bytes with exact 0x000E binary tags + NUL."""
    out = bytearray()
    i = 0
    n = len(text_with_tags)
    while i < n:
        if text_with_tags.startswith("{{TAG:", i):
            end = text_with_tags.find("}}", i)
            if end < 0:
                raise ValueError(f"Unclosed TAG placeholder in: {text_with_tags!r}")
            body = text_with_tags[i + 6 : end]
            parts = body.split("_")
            if len(parts) != 3:
                raise ValueError(f"Malformed TAG placeholder: {body!r}")
            group = int(parts[0], 16)
            tag_type = int(parts[1], 16)
            param_raw = bytes.fromhex(parts[2])
            out.extend(struct.pack("<HHHH", 0x000E, group, tag_type, len(param_raw)))
            out.extend(param_raw)
            if len(param_raw) % 2 != 0:
                out.append(0)
            i = end + 2
        else:
            ch = text_with_tags[i]
            out.extend(ch.encode("utf-16-le"))
            i += 1
    out.extend(b"\x00\x00")
    return bytes(out)


class MsbtFile:
    def __init__(self, data: bytes):
        if len(data) < 0x20 or data[:8] != b"MsgStdBn":
            raise ValueError("Invalid MSBT magic")
        bom = struct.unpack_from("<H", data, 8)[0]
        if bom != 0xFEFF or data[0x0C] != 1:
            raise ValueError("Expected UTF-16LE Switch MSBT")
        self.header = bytearray(data[:0x20])
        nsec = struct.unpack_from("<H", data, 0x0E)[0]
        self.sections: list[tuple[bytes, bytes]] = []
        o = 0x20
        lbl_body = b""
        txt_body = b""
        for _ in range(nsec):
            magic = data[o : o + 4]
            sz = struct.unpack_from("<I", data, o + 4)[0]
            body = data[o + 16 : o + 16 + sz]
            self.sections.append((magic, body))
            if magic == b"LBL1":
                lbl_body = body
            elif magic == b"TXT2":
                txt_body = body
            o = (o + 16 + sz + 15) & ~15

        self.slots = struct.unpack_from("<I", lbl_body, 0)[0]
        self.labels: list[tuple[str, int]] = []
        for s in range(self.slots):
            cnt, loff = struct.unpack_from("<II", lbl_body, 4 + 8 * s)
            for _ in range(cnt):
                ln = lbl_body[loff]
                name = lbl_body[loff + 1 : loff + 1 + ln].decode("utf-8")
                idx = struct.unpack_from("<I", lbl_body, loff + 1 + ln)[0]
                self.labels.append((name, idx))
                loff += 1 + ln + 4

        tcnt = struct.unpack_from("<I", txt_body, 0)[0]
        self.texts: list[bytes] = []
        for i in range(tcnt):
            st = struct.unpack_from("<I", txt_body, 4 + 4 * i)[0]
            en = struct.unpack_from("<I", txt_body, 8 + 4 * i)[0] if i + 1 < tcnt else len(txt_body)
            self.texts.append(txt_body[st:en])

    def set_text(self, label: str, raw_u16: bytes) -> None:
        for lbl, idx in self.labels:
            if lbl == label:
                self.texts[idx] = raw_u16
                return
        raise KeyError(f"MSBT label not found: {label}")

    def to_bytes(self) -> bytes:
        out = bytearray(self.header)
        struct.pack_into("<H", out, 0x0E, len(self.sections))
        for magic, body in self.sections:
            if magic == b"LBL1":
                b = bytearray(4 + self.slots * 8)
                struct.pack_into("<I", b, 0, self.slots)
                for s in range(self.slots):
                    off = len(b)
                    cnt = 0
                    for lbl, idx in self.labels:
                        if label_slot(lbl, self.slots) == s:
                            lb = lbl.encode("utf-8")
                            b.append(len(lb))
                            b.extend(lb)
                            b.extend(struct.pack("<I", idx))
                            cnt += 1
                    struct.pack_into("<II", b, 4 + 8 * s, cnt, off)
                sec_body = bytes(b)
            elif magic == b"TXT2":
                hdr_sz = 4 + len(self.texts) * 4
                b = bytearray(hdr_sz)
                struct.pack_into("<I", b, 0, len(self.texts))
                for i, raw in enumerate(self.texts):
                    struct.pack_into("<I", b, 4 + 4 * i, len(b))
                    b.extend(raw)
                sec_body = bytes(b)
            else:
                sec_body = body

            out.extend(magic)
            out.extend(struct.pack("<I", len(sec_body)))
            out.extend(b"\x00" * 8)
            out.extend(sec_body)
            pad = (16 - (len(out) % 16)) % 16
            if pad:
                out.extend(b"\xAB" * pad)

        struct.pack_into("<I", out, 0x12, len(out))
        return bytes(out)


def read_wav_info(wav_path: Path) -> dict:
    if not wav_path.exists():
        return {}
    with wave.open(str(wav_path), "rb") as w:
        sr = w.getframerate()
        ch = w.getnchannels()
        nf = w.getnframes()
        return {
            "duration_s": round(nf / sr, 6),
            "sample_rate": sr,
            "channels": ch,
            "samples": nf,
        }


def build_all(bootup_pack: Path, script_json: Path, ref_wav_dir: Path, staging_pack: Path) -> None:
    t0 = time.time()
    print(f"[1/4] Reading {bootup_pack} ...")
    pack_mul, pack_files = sarc_parse(bootup_pack.read_bytes())
    ssarc_key = "Message/Msg_USen.product.ssarc"
    if ssarc_key not in pack_files:
        raise FileNotFoundError(f"{ssarc_key} missing from {bootup_pack}")

    ssarc_comp, ssarc_align = pack_files[ssarc_key]
    msg_sarc_raw = yaz0_decompress(ssarc_comp)
    msg_mul, msg_files = sarc_parse(msg_sarc_raw)
    print(f"      Unpacked {ssarc_key}: {len(msg_sarc_raw)} bytes, {len(msg_files)} MSBT files")

    entries = []
    for msbt_path in TARGET_MSBTS:
        msbt_bytes, msbt_align = msg_files[msbt_path]
        msbt = MsbtFile(msbt_bytes)
        idx_to_label = {idx: lbl for lbl, idx in msbt.labels}
        for idx, raw_u16 in enumerate(msbt.texts):
            lbl = idx_to_label.get(idx, f"index_{idx}")
            en_text, tags = msbt_decode_entry(raw_u16)
            meta = HINGLISH_LINES.get((msbt_path, lbl))
            if meta is None:
                raise KeyError(f"Missing Hinglish mapping for ({msbt_path}, {lbl})")

            # Verify tag preservation between en_text and hinglish_sub
            for t in tags:
                if t["placeholder"] not in meta["hinglish_sub"]:
                    raise ValueError(
                        f"Tag {t['placeholder']} from {lbl} missing in hinglish_sub: {meta['hinglish_sub']!r}"
                    )

            wav_name = Path(meta["wav_rel_path"]).with_suffix(".wav").name
            wav_info = read_wav_info(ref_wav_dir / wav_name)

            entries.append({
                "msbt_file": msbt_path,
                "label": lbl,
                "en_text": en_text,
                "tags": tags,
                "hinglish_sub": meta["hinglish_sub"],
                "devanagari_tts": meta["devanagari_tts"],
                "tts_gain_db": meta["tts_gain_db"],
                "voice_rel_path": meta["voice_rel_path"],
                "wav_rel_path": meta["wav_rel_path"],
                **wav_info,
            })

            new_raw_u16 = msbt_encode_entry(meta["hinglish_sub"])
            msbt.set_text(lbl, new_raw_u16)

        msg_files[msbt_path] = (msbt.to_bytes(), msbt_align)

    script_json.parent.mkdir(parents=True, exist_ok=True)
    script_payload = {
        "pack_source": str(bootup_pack),
        "target_msbts": TARGET_MSBTS,
        "entries": entries,
    }
    script_json.write_text(json.dumps(script_payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"[2/4] Wrote {script_json} ({len(entries)} entries)")

    print("[3/4] Rebuilding Msg_USen.product.ssarc (Yaz0 + SARC)...")
    new_msg_sarc = sarc_build(msg_files, hash_mul=msg_mul)
    print(f"      New Msg_USen.product.sarc uncompressed size: {len(new_msg_sarc)} bytes (delta {len(new_msg_sarc) - len(msg_sarc_raw):+d})")
    new_ssarc_comp = yaz0_compress(new_msg_sarc)
    pack_files[ssarc_key] = (new_ssarc_comp, ssarc_align)
    new_pack_bytes = sarc_build(pack_files, hash_mul=pack_mul)

    staging_pack.parent.mkdir(parents=True, exist_ok=True)
    staging_pack.write_bytes(new_pack_bytes)
    print(f"[4/4] Wrote {staging_pack} ({len(new_pack_bytes)} bytes) in {time.time() - t0:.2f}s")

    verify_repack(bootup_pack, staging_pack, script_json)


def verify_repack(orig_pack: Path, repacked_pack: Path, script_json: Path) -> None:
    print("[verify] Running round-trip verification...")
    _, orig_pf = sarc_parse(orig_pack.read_bytes())
    orig_msg_raw = yaz0_decompress(orig_pf["Message/Msg_USen.product.ssarc"][0])
    _, orig_mf = sarc_parse(orig_msg_raw)

    pmul, new_pf = sarc_parse(repacked_pack.read_bytes())
    assert pmul == 0x65
    new_msg_raw = yaz0_decompress(new_pf["Message/Msg_USen.product.ssarc"][0])
    mmul, new_mf = sarc_parse(new_msg_raw)
    assert set(orig_mf.keys()) == set(new_mf.keys()), "MSBT file set mismatch!"

    script = json.loads(script_json.read_text(encoding="utf-8"))
    by_file: dict[str, dict[str, dict]] = {}
    for e in script["entries"]:
        by_file.setdefault(e["msbt_file"], {})[e["label"]] = e

    for msbt_path, expected_map in by_file.items():
        orig_msbt = MsbtFile(orig_mf[msbt_path][0])
        new_msbt = MsbtFile(new_mf[msbt_path][0])
        assert len(orig_msbt.labels) == len(new_msbt.labels)
        assert len(orig_msbt.texts) == len(new_msbt.texts)
        idx_map = {lbl: idx for lbl, idx in new_msbt.labels}
        for lbl, exp in expected_map.items():
            raw = new_msbt.texts[idx_map[lbl]]
            decoded_text, decoded_tags = msbt_decode_entry(raw)
            assert decoded_text == exp["hinglish_sub"], f"Mismatch for {lbl}: {decoded_text!r}"
            assert [t["raw_hex"] for t in decoded_tags] == [t["raw_hex"] for t in exp["tags"]], (
                f"Tag bytes mismatch for {lbl}!"
            )

    print(f"[verify] PASS: {len(new_mf)} MSBTs intact, all {len(script['entries'])} Hinglish lines & binary tags verified byte-for-byte.")


def main() -> None:
    ap = argparse.ArgumentParser(description="BOTW Hinglish MSBT extractor & pure-Python repacker")
    ap.add_argument("--bootup-pack", type=Path, default=Path(DEFAULT_BOOTUP_PACK))
    ap.add_argument("--script-json", type=Path, default=DEFAULT_SCRIPT_JSON)
    ap.add_argument("--ref-wav-dir", type=Path, default=DEFAULT_REF_WAV_DIR)
    ap.add_argument("--staging-pack", type=Path, default=DEFAULT_STAGING_PACK)
    ap.add_argument("--verify-only", action="store_true")
    args = ap.parse_args()

    if args.verify_only:
        verify_repack(args.bootup_pack, args.staging_pack, args.script_json)
    else:
        build_all(args.bootup_pack, args.script_json, args.ref_wav_dir, args.staging_pack)


if __name__ == "__main__":
    main()
