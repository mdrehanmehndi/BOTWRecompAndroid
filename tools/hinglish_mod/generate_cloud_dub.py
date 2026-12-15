#!/usr/bin/env python3
"""
Generate emotional Hinglish Zelda voice clips from opening_script.json using
Vertex AI / Gemini TTS (Python stdlib only; no edge-tts fallback).
Post-processes with ffmpeg (telepathic Shrine-of-Resurrection echo, loudnorm,
trailing silence pad to original .bfstm duration, 32 kHz stereo pcm_s16le WAV),
then stages /sdcard/Download/hinglish_dub_preview/ and hinglish_dub_audio.zip.
"""

import argparse
import base64
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.error
import urllib.parse
import urllib.request
import wave
import zipfile
from pathlib import Path

MOD_DIR = Path(__file__).resolve().parent
DEFAULT_SCRIPT = MOD_DIR / "opening_script.json"
DEFAULT_ZIP = Path("/sdcard/Download/hinglish_dub_audio.zip")
DEFAULT_PREVIEW_DIR = Path("/sdcard/Download/hinglish_dub_preview")

CANDIDATE_MODELS = [
    "gemini-2.5-flash-tts",
    "gemini-2.5-flash-preview-tts",
    "gemini-3.1-flash-tts-preview",
    "gemini-2.5-pro-tts",
    "gemini-2.5-pro-preview-tts",
]

ENDPOINTS = [
    ("aiplatform-v1beta1", "https://aiplatform.googleapis.com/v1beta1/publishers/google/models/{model}:generateContent?key={key}", False),
    ("aiplatform-v1", "https://aiplatform.googleapis.com/v1/publishers/google/models/{model}:generateContent?key={key}", False),
    ("generativelanguage-v1beta", "https://generativelanguage.googleapis.com/v1beta/models/{model}:generateContent", True),
]

VOICE_CANDIDATES = ["Leda", "Aoede"]

ACTING_PROMPTS = {
    "Demo169_0_Text003": (
        'Speak in a very soft, breathless, ethereal whisper like a princess telepathically '
        'calling to a sleeping hero in a dream, slow and gentle with tender urgency: "अपनी आँखें खोलो..."'
    ),
    "Demo102_0_Text004": (
        'Speak in a soft, echoing, ethereal whisper with gentle warmth: "अपनी आँखें खोलो..."'
    ),
    "Demo102_0_Text005": (
        'Speak softly and clearly with hopeful, urgent warmth: "अपनी आँखें खोलो।"'
    ),
    "Demo102_0_Text006": (
        'Speak softly with emotional relief and gentle urgency, pausing slightly before the name: "जागो... लिंक।"'
    ),
}


def is_silence_or_punct_only(entry: dict) -> bool:
    en = re.sub(r"\{\{TAG:[^}]+\}\}", "", entry.get("en_text", ""))
    sub = re.sub(r"\{\{TAG:[^}]+\}\}", "", entry.get("hinglish_sub", ""))
    has_word_en = bool(re.search(r"[A-Za-z0-9]", en))
    has_word_sub = bool(re.search(r"[A-Za-z0-9]", sub))
    return not (has_word_en or has_word_sub)


def ffprobe_duration(path: Path) -> float:
    out = subprocess.check_output(
        [
            "ffprobe",
            "-v",
            "error",
            "-show_entries",
            "format=duration",
            "-of",
            "default=noprint_wrappers=1:nokey=1",
            str(path),
        ],
        text=True,
    ).strip()
    return float(out)


def ffprobe_stream(path: Path) -> dict:
    out = subprocess.check_output(
        [
            "ffprobe",
            "-v",
            "error",
            "-show_entries",
            "stream=codec_name,sample_rate,channels,duration",
            "-of",
            "json",
            str(path),
        ],
        text=True,
    )
    return json.loads(out)["streams"][0]


def call_tts_request(ep_name: str, url_tmpl: str, use_header: bool, model: str, voice: str, prompt_text: str, api_key: str) -> tuple[bytes, str]:
    if use_header:
        url = url_tmpl.format(model=model)
        headers = {"Content-Type": "application/json", "x-goog-api-key": api_key}
    else:
        url = url_tmpl.format(model=model, key=urllib.parse.quote(api_key, safe=""))
        headers = {"Content-Type": "application/json"}

    payload = {
        "contents": [{"role": "user", "parts": [{"text": prompt_text}]}],
        "generationConfig": {
            "responseModalities": ["AUDIO"],
            "speechConfig": {
                "voiceConfig": {
                    "prebuiltVoiceConfig": {
                        "voiceName": voice,
                    }
                }
            },
        },
    }
    req = urllib.request.Request(url, data=json.dumps(payload).encode("utf-8"), headers=headers, method="POST")
    with urllib.request.urlopen(req, timeout=90) as resp:
        body = json.loads(resp.read().decode("utf-8"))

    candidates = body.get("candidates") or []
    if not candidates:
        raise RuntimeError(f"No candidates in response: {json.dumps(body)[:400]}")
    parts = (candidates[0].get("content") or {}).get("parts") or []
    for part in parts:
        inline = part.get("inlineData") or part.get("inline_data")
        if inline and inline.get("data"):
            raw = base64.b64decode(inline["data"])
            mime = inline.get("mimeType") or inline.get("mime_type") or "audio/L16;rate=24000"
            return raw, mime
    raise RuntimeError(f"No inlineData audio found in response: {json.dumps(body)[:400]}")


def probe_and_synthesize(prompt_text: str, api_key: str, winner: dict | None) -> tuple[bytes, str, dict]:
    if winner is not None:
        raw, mime = call_tts_request(
            winner["ep_name"],
            winner["url_tmpl"],
            winner["use_header"],
            winner["model"],
            winner["voice"],
            prompt_text,
            api_key,
        )
        return raw, mime, winner

    attempts = []
    for ep_name, url_tmpl, use_header in ENDPOINTS:
        for model in CANDIDATE_MODELS:
            for voice in VOICE_CANDIDATES:
                try:
                    raw, mime = call_tts_request(ep_name, url_tmpl, use_header, model, voice, prompt_text, api_key)
                    chosen = {
                        "ep_name": ep_name,
                        "url_tmpl": url_tmpl,
                        "use_header": use_header,
                        "model": model,
                        "voice": voice,
                    }
                    print(f"[probe] WINNER: endpoint={ep_name}, model={model}, voice={voice}, mime={mime}")
                    return raw, mime, chosen
                except urllib.error.HTTPError as e:
                    err_body = e.read().decode("utf-8", "replace")
                    attempts.append(f"  {ep_name} | {model} | {voice} -> HTTP {e.code}: {err_body}")
                    # If voice Leda isn't the issue (401/403/404), skip trying Aoede on the same endpoint+model
                    if e.code in (401, 403, 404):
                        break
                except Exception as e:
                    attempts.append(f"  {ep_name} | {model} | {voice} -> {type(e).__name__}: {e}")
                    break

    print("ERROR: All Vertex AI / Gemini TTS endpoints/models rejected the request:", file=sys.stderr)
    for line in attempts:
        print(line, file=sys.stderr)
    sys.exit(1)


def decode_audio_to_wav(raw: bytes, mime: str, out_raw_wav: Path) -> None:
    mime_low = mime.lower()
    if "l16" in mime_low or "pcm" in mime_low:
        rate_m = re.search(r"rate=(\d+)", mime_low)
        ch_m = re.search(r"channels=(\d+)", mime_low)
        rate = int(rate_m.group(1)) if rate_m else 24000
        ch = int(ch_m.group(1)) if ch_m else 1
        with wave.open(str(out_raw_wav), "wb") as wf:
            wf.setnchannels(ch)
            wf.setsampwidth(2)
            wf.setframerate(rate)
            wf.writeframes(raw)
        return

    ext = ".wav"
    if "mp3" in mime_low or "mpeg" in mime_low:
        ext = ".mp3"
    elif "ogg" in mime_low or "opus" in mime_low:
        ext = ".ogg"
    elif "flac" in mime_low:
        ext = ".flac"

    tmp_in = out_raw_wav.with_suffix(ext)
    tmp_in.write_bytes(raw)
    if ext != ".wav":
        subprocess.run(
            ["ffmpeg", "-y", "-i", str(tmp_in), "-c:a", "pcm_s16le", str(out_raw_wav)],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )


def postprocess_cinematic(raw_wav: Path, out_wav: Path, target_dur: float) -> tuple[float, float]:
    raw_dur = ffprobe_duration(raw_wav)
    out_wav.parent.mkdir(parents=True, exist_ok=True)
    filters = [
        "aecho=0.8:0.88:95|190:0.28|0.16",
        "loudnorm=I=-16:TP=-1.5:LRA=7",
        f"apad=whole_dur={target_dur:.3f}",
    ]
    subprocess.run(
        [
            "ffmpeg",
            "-y",
            "-i",
            str(raw_wav),
            "-af",
            ",".join(filters),
            "-ar",
            "32000",
            "-ac",
            "2",
            "-c:a",
            "pcm_s16le",
            str(out_wav),
        ],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    final_dur = ffprobe_duration(out_wav)
    return raw_dur, final_dur


def main() -> None:
    ap = argparse.ArgumentParser(description="Generate emotional Hinglish Zelda dub via Vertex AI / Gemini TTS")
    ap.add_argument("--script", type=Path, default=DEFAULT_SCRIPT)
    ap.add_argument("--out-zip", type=Path, default=DEFAULT_ZIP)
    ap.add_argument("--preview-dir", type=Path, default=DEFAULT_PREVIEW_DIR)
    args = ap.parse_args()

    api_key = os.environ.get("GOOGLE_CLOUD_API_KEY") or os.environ.get("GEMINI_API_KEY") or ""
    if not api_key:
        print("ERROR: GOOGLE_CLOUD_API_KEY (or GEMINI_API_KEY) is not set.", file=sys.stderr)
        sys.exit(1)

    script = json.loads(args.script.read_text(encoding="utf-8"))
    entries = script["entries"]

    args.preview_dir.mkdir(parents=True, exist_ok=True)
    for old in args.preview_dir.glob("*.wav"):
        old.unlink()

    winner = None
    generated = []

    with tempfile.TemporaryDirectory() as tmp:
        tmp_dir = Path(tmp)
        for entry in entries:
            label = entry["label"]
            if is_silence_or_punct_only(entry):
                print(f"[skip] {label}: punctuation/silence only ({entry['en_text']!r}) -> keeping vanilla .bfstm")
                continue

            prompt_text = ACTING_PROMPTS.get(label) or f'Speak softly with gentle emotion: "{entry["devanagari_tts"]}"'
            target_dur = float(entry.get("duration_s", 4.5))
            wav_rel = entry["wav_rel_path"]
            raw_wav = tmp_dir / f"{label}_raw.wav"
            out_wav = tmp_dir / "pack" / wav_rel

            print(f"[tts]  {label} -> {prompt_text}")
            raw_audio, mime, winner = probe_and_synthesize(prompt_text, api_key, winner)
            decode_audio_to_wav(raw_audio, mime, raw_wav)
            raw_dur, final_dur = postprocess_cinematic(raw_wav, out_wav, target_dur)
            info = ffprobe_stream(out_wav)

            preview_wav = args.preview_dir / Path(wav_rel).name
            shutil.copy2(out_wav, preview_wav)
            generated.append((out_wav, wav_rel, preview_wav, raw_dur, final_dur, info))
            print(
                f"[ok]   {label}: raw={raw_dur:.3f}s -> final={final_dur:.3f}s "
                f"({info['sample_rate']}Hz {info['channels']}ch) -> {preview_wav}"
            )

        args.out_zip.parent.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(args.out_zip, "w", zipfile.ZIP_DEFLATED) as zf:
            for out_wav, wav_rel, *_ in generated:
                zf.write(out_wav, arcname=wav_rel)

    print("\n=== SUMMARY ===")
    if winner:
        print(f"Endpoint: {winner['ep_name']} | Model: {winner['model']} | Voice: {winner['voice']}")
    print(f"Bundle zip: {args.out_zip} ({args.out_zip.stat().st_size} bytes)")
    print(f"Preview dir: {args.preview_dir}")
    for _, wav_rel, preview_wav, _, final_dur, info in generated:
        print(f"  - {preview_wav.name}: {final_dur:.3f}s ({info['codec_name']}, {info['sample_rate']} Hz, {info['channels']} ch) [{wav_rel}]")


if __name__ == "__main__":
    main()
