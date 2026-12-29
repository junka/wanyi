#!/usr/bin/env bash
# Run a Blender skill script headless (no GUI window, works while Blender is
# closed or open elsewhere):
#   run_blender.sh <script.py|script-name> [script args...]
# Example:
#   skills/blender/scripts/run_blender.sh cyber_character.py --out "$PWD/blender_out"
# The script receives its arguments after Blender's `--` separator.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
if [ "$#" -lt 1 ]; then
  echo "usage: run_blender.sh <script.py|name> [args...]" >&2
  exit 2
fi
script="$1"; shift
case "$script" in
  */*) ;;
  *) script="$here/$script" ;;
esac
if [ ! -f "$script" ]; then
  echo "no such script: $script" >&2
  exit 2
fi
blender_bin="${BLENDER_BIN:-blender}"
exec "$blender_bin" --background --factory-startup --python "$script" -- "$@"
