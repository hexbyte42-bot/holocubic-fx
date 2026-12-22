#!/bin/sh
# Rebuild the PocketJS lyric bundle + host profile export.
# Needs Bun and a pocketjs checkout (POCKETJS_DIR, default ../../pocketjs
# relative to this repo) for the CLI and @pocketjs/framework.
set -e
cd "$(dirname "$0")/../pocket"
POCKETJS_DIR="${POCKETJS_DIR:-../../pocketjs}"
python3 ../tools/make_pocket_assets.py
bun install
bun "$POCKETJS_DIR/tools/pocket.ts" compile \
  --config pocket.host.config.ts --project-root . --output lyric.pkb
bun "$POCKETJS_DIR/tools/pocket.ts" host export \
  --config pocket.host.config.ts --out profile-export
