#!/usr/bin/env bash
# Zero-root automated AnTuTu (com.antutu.ABenchMark) benchmark via Shizuku `rish`.
# Token-safe: prints ONLY bench_result.json + ls -lh bench_shot.png
# (plus tail -n 15 botwrecomp-log.txt ONLY if bench_result.json is missing).
set -euo pipefail

RECORD=0
SO_PATH=""
for arg in "$@"; do
  case "$arg" in
    --record) RECORD=1 ;;
    *) SO_PATH="$arg" ;;
  esac
done
if [ -z "$SO_PATH" ]; then
  SO_PATH="/storage/emulated/0/Download/libmain-v090-fsr4-dualfg-hotfix.so"
fi
PKG="com.antutu.ABenchMark"
HOTFIX_DIR="/storage/emulated/0/Download/BOTWRecompHotfix"
LOG_DIR="/storage/emulated/0/Log"
TRIGGER="${LOG_DIR}/bench_run.txt"
SHOT_FLAG="${LOG_DIR}/bench_shot_now.txt"
RESULT="${LOG_DIR}/bench_result.json"
SHOT="${LOG_DIR}/bench_shot.png"
CLIP="${LOG_DIR}/bench_clip.mp4"
LOG_FILE="${LOG_DIR}/botwrecomp-log.txt"

if ! command -v rish >/dev/null 2>&1; then
  echo "ERROR: Shizuku 'rish' not found in PATH" >&2
  exit 1
fi
if [ ! -f "$SO_PATH" ]; then
  echo "ERROR: hotfix .so not found: $SO_PATH" >&2
  exit 1
fi

mkdir -p "$HOTFIX_DIR" "$LOG_DIR"
cp -f "$SO_PATH" "${HOTFIX_DIR}/libmain.so"
rm -f "$RESULT" "$SHOT" "$SHOT_FLAG"
if [ "$RECORD" -eq 1 ]; then rm -f "$CLIP"; fi
echo "phase4.2" > "$TRIGGER"

ACTIVITY=$(rish -c "cmd package resolve-activity --brief ${PKG}" | tail -n 1 | tr -d '\r')
rish -c "am force-stop ${PKG}" >/dev/null 2>&1 || true
sleep 1
rish -c "am start -n ${ACTIVITY}" >/dev/null

# Optional 12 s 1280x904 4 Mbps clip recording (off by default)
REC_PID=""
if [ "$RECORD" -eq 1 ]; then
  rish -c "screenrecord --size 1280x904 --bit-rate 4000000 --time-limit 12 ${CLIP}" >/dev/null 2>&1 &
  REC_PID=$!
fi

# Poll every 0.2s for up to 110s (550 iterations)
shot_done=0
for i in $(seq 1 550); do
  if [ "$shot_done" -eq 0 ] && [ -f "$SHOT_FLAG" ]; then
    rish -c "screencap -p ${SHOT}" >/dev/null 2>&1 || true
    rm -f "$SHOT_FLAG"
    shot_done=1
  fi
  if [ ! -f "$TRIGGER" ] && [ -f "$RESULT" ]; then
    break
  fi
  if [ $((i % 10)) -eq 0 ]; then
    if ! rish -c "pidof ${PKG}" >/dev/null 2>&1; then
      break
    fi
  fi
  sleep 0.2
done

if [ -n "$REC_PID" ]; then
  wait "$REC_PID" 2>/dev/null || true
fi

# Safety stop & restore Termux
rish -c "am force-stop ${PKG}" >/dev/null 2>&1 || true
rm -f "$TRIGGER" "$SHOT_FLAG"
rish -c "am start -n com.termux/.app.TermuxActivity" >/dev/null 2>&1 || true

echo "=== bench_result.json ==="
if [ -f "$RESULT" ]; then
  cat "$RESULT"
else
  echo "(missing)"
  if [ -f "$LOG_FILE" ]; then
    echo "=== tail -n 15 botwrecomp-log.txt ==="
    tail -n 15 "$LOG_FILE"
  fi
fi

echo "=== bench_shot.png ==="
if [ -f "$SHOT" ]; then
  ls -lh "$SHOT"
else
  echo "(missing)"
fi

if [ "$RECORD" -eq 1 ]; then
  echo "=== bench_clip.mp4 ==="
  if [ -f "$CLIP" ]; then
    ls -lh "$CLIP"
  else
    echo "(missing)"
  fi
fi
