#!/bin/zsh
ROOT="${0:A:h}"
GAME="/Users/zee/Games/CUSA33388"
PATCH="$ROOT/RE4_macOS_memory_patch.xml"
BUILD="${1:-nightly}"
if [[ "$BUILD" == "nightly" ]]; then
  exec "$HOME/Library/Application Support/shadPS4QtLauncher/versions/Pre-release-shadPS4-2026-11-30-8317cf4/shadps4" -p "$PATCH" -g "$GAME"
fi
DIR="$ROOT/$BUILD"
if [[ ! -x "$DIR/shadps4" ]]; then
  echo "No build at $DIR" >&2
  exit 1
fi
if hidutil list 2>/dev/null | grep -q "Pro Controller"; then
  echo "Warning: the gamepad is in Nintendo 'Pro Controller' mode; switch it to Xbox / X-input mode (see tools/pad-status.sh)." >&2
fi
"$ROOT/tools/apply-config.sh" "$BUILD"
export VK_DRIVER_FILES="$DIR/kosmickrisp_mesa_icd.json"
export DYLD_LIBRARY_PATH="$DIR"
export SDL_JOYSTICK_HIDAPI_SWITCH="${SDL_JOYSTICK_HIDAPI_SWITCH:-0}"
exec "$DIR/shadps4" -p "$PATCH" -g "$GAME"
