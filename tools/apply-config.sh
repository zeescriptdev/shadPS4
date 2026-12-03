#!/bin/zsh
APPLY_ROOT="${0:A:h:h}"
APPLY_BUILD="${1:t}"
APPLY_DST="$HOME/Library/Application Support/shadPS4/custom_configs/CUSA33388.json"
APPLY_SRC="$APPLY_ROOT/config/$APPLY_BUILD.json"
[[ -f "$APPLY_SRC" ]] || APPLY_SRC="$APPLY_ROOT/config/default.json"
if [[ -f "$APPLY_SRC" ]]; then
  cp "$APPLY_SRC" "$APPLY_DST" && echo "settings: ${APPLY_SRC:t} applied for $APPLY_BUILD"
else
  echo "settings: no snapshot found, per-game settings left as they are" >&2
fi
