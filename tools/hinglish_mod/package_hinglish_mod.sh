#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
STAGING_ROOT="$SCRIPT_DIR/staging"
PACK_DIR="$STAGING_ROOT/HinglishDubSub"
ROMFS_DIR="$PACK_DIR/romfs"
VOICE_DIR="$ROMFS_DIR/Voice/USen"

DUB_ZIP="${1:-/sdcard/Download/hinglish_dub_audio.zip}"
OUT_ZIP="/sdcard/Download/BOTW_Hinglish_POC_Mod.zip"
HOTFIX_MODS_DIR="${LARECOMP_HOTFIX_DIR:-/storage/emulated/0/Download/BOTWRecompHotfix}/mods"
APP_MODS_DIR="/storage/emulated/0/Android/data/com.botwrecomp.android/files/v190/mods"

if [ ! -f "$ROMFS_DIR/Pack/Bootup_USen.pack" ]; then
    echo "[packager] Bootup_USen.pack not found in staging; running msbt_hinglish_builder.py..."
    python3 "$SCRIPT_DIR/msbt_hinglish_builder.py"
fi

# 1. Unzip optional Chatterbox TTS dubbed audio if present
if [ -f "$DUB_ZIP" ]; then
    echo "[packager] Importing dubbed audio from $DUB_ZIP ..."
    TMP_UNZIP="$(mktemp -d)"
    unzip -q -o "$DUB_ZIP" -d "$TMP_UNZIP"
    mkdir -p "$VOICE_DIR"
    if [ -d "$TMP_UNZIP/Voice/USen" ]; then
        cp -rf "$TMP_UNZIP/Voice/USen/." "$VOICE_DIR/"
    elif [ -d "$TMP_UNZIP/romfs/Voice/USen" ]; then
        cp -rf "$TMP_UNZIP/romfs/Voice/USen/." "$VOICE_DIR/"
    else
        cp -rf "$TMP_UNZIP/." "$VOICE_DIR/"
    fi
    rm -rf "$TMP_UNZIP"
    echo "[packager] Installed sidecar WAV files:"
    find "$VOICE_DIR" -type f \( -name "*.wav" -o -name "*.opus" \) | sort
else
    echo "[packager] Note: $DUB_ZIP not found (building subtitle pack; add audio zip later anytime)."
fi

# 2. Write mod_info.json and README.txt (displayed in BOTWRecompAndroid Mods tab)
cat > "$PACK_DIR/mod_info.json" << 'EOF'
{
  "id": "HinglishDubSub",
  "name": "BOTW Hinglish Dub + Sub (POC)",
  "version": "0.1.0",
  "author": "BOTWRecompAndroid Community",
  "target_scenes": ["Demo169_0", "Demo102_0"],
  "description": "Standalone optional Hinglish voice dub + subtitle proof-of-concept for the opening 5 voiced lines. Drop into mods/HinglishDubSub/ to enable, or delete the folder to restore 100% vanilla."
}
EOF

cat > "$PACK_DIR/README.txt" << 'EOF'
BOTW Hinglish Dub + Sub (Opening 5 Lines POC)
Targets: Demo169_0 (Text002, Text003) and Demo102_0 (Text004, Text005, Text006).
Optional standalone pack: keeps base romfs untouched.
To uninstall: turn off in Mods menu or delete the HinglishDubSub/ folder.
EOF

# 3. Build shareable zip
echo "[packager] Creating shareable mod archive -> $OUT_ZIP"
rm -f "$OUT_ZIP"
(cd "$STAGING_ROOT" && zip -qr "$OUT_ZIP" "HinglishDubSub")
ls -lh "$OUT_ZIP"

# 4. Install into accessible mods/ directory for immediate testing
INSTALLED_TO=""
if mkdir -p "$HOTFIX_MODS_DIR" 2>/dev/null && [ -w "$HOTFIX_MODS_DIR" ]; then
    rm -rf "$HOTFIX_MODS_DIR/HinglishDubSub"
    cp -rf "$PACK_DIR" "$HOTFIX_MODS_DIR/HinglishDubSub"
    INSTALLED_TO="$HOTFIX_MODS_DIR/HinglishDubSub"
    echo "[packager] Installed -> $INSTALLED_TO"
fi

if [ -d "$(dirname "$APP_MODS_DIR")" ] && [ -w "$(dirname "$APP_MODS_DIR")" ]; then
    mkdir -p "$APP_MODS_DIR"
    rm -rf "$APP_MODS_DIR/HinglishDubSub"
    cp -rf "$PACK_DIR" "$APP_MODS_DIR/HinglishDubSub"
    echo "[packager] Also installed -> $APP_MODS_DIR/HinglishDubSub"
fi

if [ -z "$INSTALLED_TO" ]; then
    echo "[packager] Warning: could not write to $HOTFIX_MODS_DIR; import $OUT_ZIP manually."
fi
echo "[packager] Done."
