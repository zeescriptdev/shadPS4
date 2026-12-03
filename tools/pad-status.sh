#!/bin/zsh
MINUTES="${1:-30}"
NOW="$(hidutil list 2>/dev/null | grep -iE "Pro Controller|Cosmic Byte|Xbox360Gamepad|DualSense|DualShock|Wireless Controller" | awk '{$1=$1; print}' | sort -u)"
if [[ -z "$NOW" ]]; then
  echo "pad: none connected"
  MODE="none"
elif print -r -- "$NOW" | grep -q "Pro Controller"; then
  echo "pad: connected in Nintendo 'Pro Controller' mode (BAD: reconnects in a loop while the emulator runs)"
  MODE="pro"
elif print -r -- "$NOW" | grep -qiE "Cosmic Byte|Xbox360Gamepad"; then
  echo "pad: connected in Xbox 360 mode (the mode that worked)"
  MODE="xbox"
else
  echo "pad: connected, other type"
  MODE="other"
fi
[[ -n "$NOW" ]] && print -r -- "$NOW" | cut -c1-150
if [[ "$MINUTES" != "0" ]]; then
  EV="$(log show --last "${MINUTES}m" --style compact --predicate 'process == "gamecontrollerd" AND eventMessage CONTAINS "is a supported game controller"' 2>/dev/null | grep -A6 "Check <IOHIDDevice" | grep -E "Check <IOHIDDevice|product =" | paste - - | sed -E "s/^([0-9-]+ [0-9:]+)\.[0-9]+ .*product = '([^']*)'.*/\1 \2/")"
  N=0
  [[ -n "$EV" ]] && N="$(print -r -- "$EV" | grep -c .)"
  echo "attach events in the last ${MINUTES} min: $N"
  [[ -n "$EV" ]] && print -r -- "$EV" | tail -5
fi
case "$MODE" in
  pro) exit 2 ;;
  *) exit 0 ;;
esac
