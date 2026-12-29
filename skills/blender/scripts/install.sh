#!/usr/bin/env bash
# Seed the host agent's app UI knowledge tree with the pre-learned Blender
# knowledge (levels learned from ui_inspect: root, F3 Search, Add Menu,
# Add Menu / Mesh, Cube Selected). The file lives at
# ~/.wanyi-host/apps/Blender.yaml (or $WANYI_APP_KNOWLEDGE_DIR).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
src="$here/../reference/blender_ui_knowledge.yaml"
dir="${WANYI_APP_KNOWLEDGE_DIR:-$HOME/.wanyi-host/apps}"
mkdir -p "$dir"
if [ -e "$dir/Blender.yaml" ] && [ "${1:-}" != "--force" ]; then
  echo "Blender.yaml already exists at $dir/Blender.yaml (use --force to overwrite)"
  exit 0
fi
cp "$src" "$dir/Blender.yaml"
echo "installed $dir/Blender.yaml ($(wc -l < "$dir/Blender.yaml") lines)"
