#!/usr/bin/env bash
# Zero-root automated AnTuTu (com.antutu.ABenchMark) benchmark via Shizuku `rish`.
# Uses the user's Faron Tower rain save WITHOUT opening Pause/Save menus.
set -euo pipefail

SO_PATH="${1:-/storage/emulated/0/Download/libmain-v082-fsr4-phase4_1b-fbcopy-bench-hotfix.so}"
PKG="com.antutu.ABenchMark"
HOTFIX_DIR="/storage/emulated/0/Download/BOTWRecompHotfix"
LOG_DIR="/storage/emulated/0/Log"
TRIGGER="${LOG_DIR}/bench_run.txt"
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
rm -f "$RESULT" "$SHOT"
echo "phase4.1b" > "$TRIGGER"

ACTIVITY=$(rish -c "cmd package resolve-activity --brief ${PKG}" | tail -n 1 | tr -d '\r')
echo "Launching ${ACTIVITY}..."
rish -c "am force-stop ${PKG}" || true
sleep 1
rish -c "am start -n ${ACTIVITY}"

sleep 22
rish -c "screencap -p ${SHOT}" || true
echo "Captured screenshot: ${SHOT}"

# Wait up to 75s total for bench_runner _exit(0) (deletes bench_run.txt on exit)
for i in $(seq 1 53); do
  if [ ! -f "$TRIGGER" ] && [ -f "$RESULT" ]; then
    break
  fi
  if ! rish -c "pidof ${PKG}" >/dev/null 2>&1; then
    break
  fi
  sleep 1
done

# Safety stop & restore Termux
rish -c "am force-stop ${PKG}" || true
rm -f "$TRIGGER"
rish -c "am start -n com.termux/.app.TermuxActivity" >/dev/null 2>&1 || true

echo "=== bench_result.json ==="
[ -f "$RESULT" ] && cat "$RESULT" || echo "(missing)"
echo "=== summary lines ==="
if [ -f "$LOG_FILE" ]; then
  grep -E '\[bench|\[vk-xray\]|\[fsr4-prof\]|\[pace\]|\[vk-cap\] push|\[vk\] targets|\[hotfix\]' "$LOG_FILE" | tail -n 60 || true
else
  echo "(no ${LOG_FILE})"
fi
