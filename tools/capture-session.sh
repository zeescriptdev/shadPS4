#!/bin/zsh
ROOT="${0:A:h:h}"
MAX_WAIT="${1:-600}"
MAX_RUN="${2:-900}"
INTERVAL="${3:-8}"
OUT="$ROOT/logs/captures/$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT/shots"
WID_BIN="$ROOT/tools/.wid"
if [[ ! -x "$WID_BIN" || "$ROOT/tools/wid.swift" -nt "$WID_BIN" ]]; then
  swiftc -O -o "$WID_BIN" "$ROOT/tools/wid.swift" 2> "$OUT/swiftc.log" || { echo "wid build failed, see $OUT/swiftc.log"; exit 1; }
fi
find_pid() { ps -Ao pid=,comm= | awk '$2 ~ /\/shadps4$/ {print $1; exit}'; }
T0=$(date +%s)
PID=""
while [[ -z "$PID" ]]; do
  PID="$(find_pid)"
  [[ -n "$PID" ]] && break
  (( $(date +%s) - T0 > MAX_WAIT )) && { echo "no game started within ${MAX_WAIT}s"; rmdir "$OUT/shots" "$OUT" 2>/dev/null; exit 2; }
  sleep 3
done
echo "pid=$PID" > "$OUT/info.txt"
ps -o command= -p "$PID" >> "$OUT/info.txt"
T1=$(date +%s)
N=0
LAST_SAMPLE=0
while kill -0 "$PID" 2>/dev/null; do
  NOW=$(date +%s)
  EL=$((NOW - T1))
  (( EL > MAX_RUN )) && break
  WIN="$("$WID_BIN" "$PID" 2>/dev/null | awk '$2 > 400 {print $1; exit}')"
  if [[ -n "$WIN" ]]; then
    N=$((N+1))
    screencapture -x -o -l "$WIN" "$OUT/shots/$(printf '%03d' $N)-t${EL}.png" 2>/dev/null
  fi
  if (( EL - LAST_SAMPLE >= 60 && EL >= 60 )); then
    LAST_SAMPLE=$EL
    sample "$PID" 3 -file "$OUT/sample-t${EL}.txt" >/dev/null 2>&1
  fi
  sleep "$INTERVAL"
done
echo "shots=$N" >> "$OUT/info.txt"
echo "ended=$(date '+%H:%M:%S')" >> "$OUT/info.txt"
ln -sfn "$OUT" "$ROOT/logs/captures/latest"
echo "capture done: $OUT ($N screenshots)"
