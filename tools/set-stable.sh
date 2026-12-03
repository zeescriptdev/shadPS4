#!/bin/zsh
ROOT="${0:A:h:h}"
BUILD="${1:t}"
if [[ -z "$BUILD" ]]; then
  echo "stable -> $(readlink "$ROOT/stable" 2>/dev/null || echo none)"
  echo "usage: set-stable.sh <build-dir-name>"
  exit 0
fi
if [[ ! -x "$ROOT/$BUILD/shadps4" ]]; then
  echo "No build at $ROOT/$BUILD" >&2
  exit 1
fi
PREV="$(readlink "$ROOT/stable" 2>/dev/null)"
ln -sfn "$BUILD" "$ROOT/stable"
echo "$BUILD" > "$ROOT/STABLE_BUILD.txt"
echo "stable: ${PREV:-none} -> $BUILD"
