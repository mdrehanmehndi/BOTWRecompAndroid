#!/usr/bin/env bash
# Zero-root automated AnTuTu (com.antutu.ABenchMark) benchmark via Shizuku `rish`.
# Token-safe: prints ONLY bench_result.json + ls -lh bench_shot.png
# (plus tail -n 15 botwrecomp-log.txt ONLY if bench_result.json is missing).
set -euo pipefail

SO_PATH="${1:-/storage/emulated/0/Download/libmain-v082-fsr4-phase4_2-cbuf-mrt-hotfix.so}"
PKG="com.antutu.ABenchMark"
HOTFIX_DIR="/storage/emulated/0/Download/BOTWRecompHotfix"
LOG_DIR="/storage/emulated/0/Log"
TRIGGER="${LOG_DIR}/bench_run.txt"
SHOT_FLAG="${LOG_DIR}/bench_shot_now.txt"
RESULT="${LOG_DIR}/bench_result.json"
SHOT="${LOG_DIR}/bench_shot.png"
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
echo "phase4.2" > "$TRIGGER"

ACTIVITY=$(rish -c "cmd package resolve-activity --brief ${PKG}" | tail -n 1 | tr -d '\r')
rish -c "am force-stop ${PKG}" >/dev/null 2>&1 || true
sleep 1
rish -c "am start -n ${ACTIVITY}" >/dev/null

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
