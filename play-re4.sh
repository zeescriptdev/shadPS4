#!/bin/zsh
ROOT="${0:A:h}"
GAME="/Users/zee/Games/CUSA33388"
PATCH="$ROOT/RE4_macOS_memory_patch.xml"
RECORD=0
FORCE_PAD=0
BUILD="$(readlink "$ROOT/stable" 2>/dev/null)"
BUILD="${BUILD:-build-gfx11}"
for ARG in "$@"; do
  case "$ARG" in
    -r|--record) RECORD=1 ;;
    --force-pad) FORCE_PAD=1 ;;
    -h|--help) echo "usage: play-re4.sh [--record] [--force-pad] [build-dir-name]   (default: the stable build, now $BUILD; --record saves logs to logs/sessions/)"; exit 0 ;;
    -*) echo "unknown option: $ARG" >&2; exit 1 ;;
    *) BUILD="$ARG" ;;
  esac
done
DIR="$ROOT/$BUILD"
EMU_LOG="$HOME/Library/Application Support/shadPS4/log/shad_log.txt"
if [[ ! -x "$DIR/shadps4" ]]; then
  echo "No build at $DIR" >&2
  exit 1
fi
if ps -Ao comm | grep -q "/shadps4$"; then
  echo "shadPS4 is already running (maybe a test run). Close it or wait, then try again." >&2
  exit 1
fi
if (( FORCE_PAD == 0 )) && [[ "${SDL_JOYSTICK_HIDAPI_SWITCH:-0}" != "0" ]] && hidutil list 2>/dev/null | grep -q "Pro Controller"; then
  echo "The gamepad is in Nintendo 'Pro Controller' mode. In that mode it reconnects in a loop while the emulator runs (crash, no input)." >&2
  echo "Switch the pad to its Xbox / X-input mode, replug it, check with tools/pad-status.sh, then start again. To start anyway: --force-pad" >&2
  exit 1
fi
"$ROOT/tools/apply-config.sh" "$BUILD"
export VK_DRIVER_FILES="$DIR/kosmickrisp_mesa_icd.json"
export DYLD_LIBRARY_PATH="$DIR"
export SDL_JOYSTICK_HIDAPI_SWITCH="${SDL_JOYSTICK_HIDAPI_SWITCH:-0}"
if (( RECORD == 0 )); then
  exec "$DIR/shadps4" -p "$PATCH" -g "$GAME"
fi
STAMP="$(date +%Y%m%d-%H%M%S)"
SESSION="$ROOT/logs/sessions/$STAMP-$BUILD"
mkdir -p "$SESSION"
START_MARK="$SESSION/.start"
touch "$START_MARK"
export SHADPS4_DBG_FPS="${SHADPS4_DBG_FPS:-1}"
{
  echo "build=$BUILD"
  echo "started=$(date '+%Y-%m-%d %H:%M:%S')"
  echo "binary_mtime=$(stat -f '%Sm' "$DIR/shadps4")"
  echo "driver_mtime=$(stat -f '%Sm' "$DIR/libvulkan_kosmickrisp.dylib")"
  env | grep -E '^(SHADPS4_|MESA_|SDL_)' | sort
} > "$SESSION/session.txt"
echo "Recording this session to $SESSION"
"$DIR/shadps4" -p "$PATCH" -g "$GAME" > "$SESSION/terminal.log" 2>&1 &
EMU=$!
echo "pid=$EMU" >> "$SESSION/session.txt"
print -- "time\telapsed_s\tcpu\trss_mb\tflips\tdraws\tdispatches" > "$SESSION/stats.tsv"
SLOW=0
SAMPLES=0
T0=$(date +%s)
while kill -0 $EMU 2>/dev/null; do
  sleep 10
  kill -0 $EMU 2>/dev/null || break
  NOW=$(date +%s)
  PSLINE=(${(s: :)$(ps -o %cpu=,rss= -p $EMU 2>/dev/null)})
  FPS_LINE="$(grep 'DBG fps' "$SESSION/terminal.log" 2>/dev/null | tail -1)"
  FLIPS="$(print -r -- "$FPS_LINE" | sed -n 's/.*flips=\([0-9.]*\).*/\1/p')"
  DRAWS="$(print -r -- "$FPS_LINE" | sed -n 's/.*draws=\([0-9]*\).*/\1/p')"
  DISP="$(print -r -- "$FPS_LINE" | sed -n 's/.*dispatches=\([0-9]*\).*/\1/p')"
  print -- "$(date +%H:%M:%S)\t$((NOW-T0))\t${PSLINE[1]:-0}\t$(( ${PSLINE[2]:-0} / 1024 ))\t${FLIPS:-}\t${DRAWS:-}\t${DISP:-}" >> "$SESSION/stats.tsv"
  if [[ -n "$FLIPS" ]] && (( ${FLIPS%.*} < 5 )) && (( NOW - T0 > 60 )); then
    SLOW=$((SLOW+1))
  else
    SLOW=0
  fi
  if (( SLOW >= 2 && SAMPLES < 6 )); then
    SAMPLES=$((SAMPLES+1))
    sample $EMU 3 -file "$SESSION/sample-$SAMPLES-at-$((NOW-T0))s.txt" >/dev/null 2>&1
    SLOW=0
  fi
done
wait $EMU
CODE=$?
END=$(date +%s)
cp "$EMU_LOG" "$SESSION/shad_log.txt" 2>/dev/null
sleep 3
find "$HOME/Library/Logs/DiagnosticReports" -name 'shadps4-*.ips' -newer "$START_MARK" -exec cp {} "$SESSION/" \; 2>/dev/null
{
  echo "build=$BUILD"
  echo "duration_s=$((END-T0))"
  echo "exit_code=$CODE"
  grep 'DBG fps' "$SESSION/terminal.log" | sed -n 's/.*flips=\([0-9.]*\).*/\1/p' | awk '{n++; s+=$1; if($1<5)low++; if($1>=25)ok++} END{if(n) printf "fps_seconds=%d\navg_flips=%.1f\nseconds_below_5=%d\nseconds_at_25_or_more=%d\n", n, s/n, low, ok}'
  echo "crash_reports=$(/bin/ls "$SESSION" | grep -c '\.ips$')"
  echo "samples_taken=$SAMPLES"
  echo "--- last error lines"
  sed -E $'s/\x1b\\[[0-9;]*m//g' "$SESSION/terminal.log" | grep -E '<Critical>|Assertion|access violation|Unreachable' | tail -5
  echo "--- message kinds (count)"
  grep -v 'DBG fps' "$SESSION/terminal.log" | sed -E $'s/\x1b\\[[0-9;]*m//g' | sed -E 's/^\[([^]]*)\] <([A-Za-z]*)> \([^)]*\) ([^ ]+:[0-9]+) ([A-Za-z_:]*).*/\2 \3 \4/' | sort | uniq -c | sort -rn | head -15
} > "$SESSION/summary.txt"
rm -f "$START_MARK"
ln -sfn "$SESSION" "$ROOT/logs/sessions/latest"
echo
cat "$SESSION/summary.txt" | head -9
echo
echo "Session saved: $SESSION"
echo "Tell Claude: \"check the latest session\""
