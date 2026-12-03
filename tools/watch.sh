#!/bin/zsh
ROOT="${0:A:h:h}"
NOW=$(date +%s)
echo "== $(date '+%H:%M:%S')"
G="$(ps -Ao pid=,etime=,%cpu=,comm= | awk '$4 ~ /\/shadps4$/ {n=split($4,a,"/"); print "game pid="$1" up="$2" cpu="$3"% build="a[n-1]}')"
echo "${G:-game: none}"
B="$(ps -Ao pid=,etime=,%cpu=,comm= | awk '$4 ~ /(ninja|cmake|meson|clang|cc1plus)$/ {print $4}' | awk -F/ '{print $NF}' | sort | uniq -c | awk '{printf "%s x%s  ", $2, $1}')"
echo "builds: ${B:-none}"
W="$(ps -Ao pid=,etime=,command= | grep -E "codex exec|tools/measure.py|tools/agent-run.sh" | grep -v grep | awk '{c=$3; for(i=4;i<=7&&i<=NF;i++) c=c" "$i; print "  pid="$1" up="$2" "c}' | cut -c1-140)"
echo "workers/runs:"
print -r -- "${W:-  none}"
echo "slot: lock=$(/bin/cat "$ROOT/logs/.game-lock/tag" 2>/dev/null || echo free) hold=$([[ -e "$ROOT/logs/.game-hold" ]] && echo ON || echo off) queue=$(/bin/ls "$ROOT/logs/.game-queue" 2>/dev/null | grep -c .)"
LAST="$(/bin/ls -t "$ROOT/logs/agent-runs" 2>/dev/null | head -1)"
if [[ -n "$LAST" ]]; then
  T="$ROOT/logs/agent-runs/$LAST/terminal.log"
  AGE="n/a"
  [[ -f "$T" ]] && AGE="$(( NOW - $(stat -f %m "$T") ))s"
  FPS="$(grep 'DBG fps' "$T" 2>/dev/null | tail -1 | sed -n 's/.*DBG fps: \(flips=[0-9.]*\/s draws=[0-9]*\/s\).*/\1/p')"
  echo "last run: $LAST log_age=$AGE ${FPS:-no fps line} $(grep -E '^(end|exit_code)=' "$ROOT/logs/agent-runs/$LAST/run.txt" 2>/dev/null | tr '\n' ' ')"
fi
for f in "$ROOT"/logs/workers/*.log(Nom[1,3]); do
  echo "worker log: ${f:t} age=$(( NOW - $(stat -f %m "$f") ))s size=$(stat -f %z "$f")"
done
TOP="$(ps -Ao %cpu=,comm= -r | awk '$2 !~ /shadps4$/ {n=split($2,a,"/"); printf "%s %.0f%%  ", a[n], $1; c++} c==3 {exit}')"
echo "other load: $TOP"
