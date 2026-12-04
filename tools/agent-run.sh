#!/bin/zsh
ROOT="${0:A:h:h}"
GAME="/Users/zee/Games/CUSA33388"
PATCH="$ROOT/RE4_macOS_memory_patch.xml"
BUILD="$1"
MAX_RUN="${2:-300}"
TAG="${3:-run}"
MAX_WAIT="${AGENT_RUN_MAX_WAIT:-1500}"
if [[ -z "$BUILD" ]]; then
  echo "usage: agent-run.sh <build-dir-name> [max_run_seconds=300] [tag]" >&2
  exit 1
fi
DIR="$ROOT/$BUILD"
[[ "$BUILD" = /* ]] && DIR="$BUILD"
if [[ ! -x "$DIR/shadps4" ]]; then
  echo "No build at $DIR" >&2
  exit 1
fi
LOCK="$ROOT/logs/.game-lock"
EMU_LOG="$HOME/Library/Application Support/shadPS4/log/shad_log.txt"
mkdir -p "$ROOT/logs/agent-runs"
HOLD="$ROOT/logs/.game-hold"
QUEUE="$ROOT/logs/.game-queue"
mkdir -p "$QUEUE"
TICKET="$QUEUE/$(date +%s)-$$"
echo "$TAG" > "$TICKET"
running() { ps -Ao comm | grep -q "/shadps4$"; }
my_turn() {
  local t p
  for t in "$QUEUE"/*(N); do
    p="${t##*-}"
    if kill -0 "$p" 2>/dev/null; then
      [[ "$t" == "$TICKET" ]]
      return
    fi
    rm -f "$t"
  done
  return 0
}
T0=$(date +%s)
HAVE=0
while (( HAVE == 0 )); do
  if [[ ! -e "$HOLD" ]] && my_turn && ! running && mkdir "$LOCK" 2>/dev/null; then
    echo $$ > "$LOCK/pid"
    echo "$TAG" > "$LOCK/tag"
    if running; then
      rm -rf "$LOCK"
    else
      HAVE=1
      rm -f "$TICKET"
      break
    fi
  fi
  if [[ -d "$LOCK" ]] && ! running; then
    AGE=$(( $(date +%s) - $(stat -f %m "$LOCK" 2>/dev/null || date +%s) ))
    HP="$(/bin/cat "$LOCK/pid" 2>/dev/null)"
    if (( AGE > 20 )) && { [[ -z "$HP" ]] || ! kill -0 "$HP" 2>/dev/null; }; then
      rm -rf "$LOCK"
      continue
    fi
  fi
  if (( $(date +%s) - T0 > MAX_WAIT )); then
    [[ -e "$HOLD" ]] && echo "HOLD: the user asked for no game windows right now (logs/.game-hold exists)."
    echo "BUSY: another game instance or test run held the slot for ${MAX_WAIT}s (holder tag: $(/bin/cat "$LOCK/tag" 2>/dev/null || echo user-or-unknown)). Nothing was launched."
    rm -f "$TICKET"
    exit 3
  fi
  /bin/sleep 10
done
EMU=""
cleanup() {
  rm -f "$TICKET"
  [[ -n "$EMU" ]] && kill -0 "$EMU" 2>/dev/null && kill -9 "$EMU" 2>/dev/null
  rm -rf "$LOCK"
}
trap cleanup EXIT
trap 'exit 130' INT TERM
OUT="$ROOT/logs/agent-runs/$(date +%Y%m%d-%H%M%S)-$TAG"
mkdir -p "$OUT"
"$ROOT/tools/apply-config.sh" "$DIR" > "$OUT/settings.txt" 2>&1
MARK="$OUT/.start"
touch "$MARK"
export VK_DRIVER_FILES="${AGENT_RUN_ICD:-$DIR/kosmickrisp_mesa_icd.json}"
export DYLD_LIBRARY_PATH="${AGENT_RUN_LIBDIR:-$DIR}"
export SDL_JOYSTICK_HIDAPI_SWITCH="${SDL_JOYSTICK_HIDAPI_SWITCH:-0}"
{
  echo "build=$DIR"
  echo "tag=$TAG"
  echo "started=$(date '+%Y-%m-%d %H:%M:%S')"
  echo "max_run=$MAX_RUN"
  echo "binary_mtime=$(stat -f '%Sm' "$DIR/shadps4")"
  echo "driver=$VK_DRIVER_FILES"
  echo "load_at_start:"
  ps -Ao %cpu,comm -r | head -6
  env | grep -E '^(SHADPS4_|MESA_|KK_|SDL_)' | sort
} > "$OUT/run.txt"
"$DIR/shadps4" -p "$PATCH" -g "$GAME" > "$OUT/terminal.log" 2>&1 &
EMU=$!
echo "pid=$EMU" >> "$OUT/run.txt"
echo "OUT=$OUT"
echo "PID=$EMU"
T1=$(date +%s)
END="exited"
while kill -0 "$EMU" 2>/dev/null; do
  if [[ -e "$OUT/.stop" ]] || (( $(date +%s) - T1 >= MAX_RUN )); then
    END="timeout"
    [[ -e "$OUT/.stop" ]] && END="stopped"
    kill "$EMU" 2>/dev/null
    for i in 1 2 3 4 5; do
      kill -0 "$EMU" 2>/dev/null || break
      /bin/sleep 1
    done
    kill -0 "$EMU" 2>/dev/null && kill -9 "$EMU" 2>/dev/null
    break
  fi
  /bin/sleep 2
done
wait "$EMU" 2>/dev/null
CODE=$?
EMU=""
cp "$EMU_LOG" "$OUT/shad_log.txt" 2>/dev/null
/bin/sleep 3
find "$HOME/Library/Logs/DiagnosticReports" -name 'shadps4-*.ips' -newer "$MARK" -exec cp {} "$OUT/" \; 2>/dev/null
rm -f "$MARK"
{
  echo "end=$END"
  echo "exit_code=$CODE"
  echo "duration_s=$(( $(date +%s) - T1 ))"
  echo "crash_reports=$(/bin/ls "$OUT" | grep -c '\.ips$')"
} >> "$OUT/run.txt"
echo "END=$END EXIT_CODE=$CODE DURATION=$(( $(date +%s) - T1 ))s CRASH_REPORTS=$(/bin/ls "$OUT" | grep -c '\.ips$')"
grep 'DBG fps' "$OUT/terminal.log" | sed -n 's/.*flips=\([0-9.]*\).*/\1/p' | awk '{n++; s+=$1} END{if(n) printf "FPS_SECONDS=%d AVG_FLIPS=%.1f\n", n, s/n}'
