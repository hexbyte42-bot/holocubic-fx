#!/bin/sh
# Rebuild the PocketJS lyric bundle + host profile export.
# Needs Bun and a pocketjs checkout (POCKETJS_DIR, default ../../pocketjs
# relative to this repo) for the CLI and @pocketjs/framework, plus Pillow
# and the deck fonts for the asset bake (PYTHON, HOLO_FONTS_DIR and
# HOLO_SUB_FONT override the interpreter and the font locations).
#
# Any arguments are forwarded to make_pocket_assets.py, so a timed deck
# survives the rebuild instead of being silently replaced by the default
# phrase grid:
#
#   tools/build_pocket_bundle.sh --lrc music/track.lrc --duration "$(cat dur.txt)"
#
# Without --lrc this bakes DEFAULT_CARDS, which is an even grid over the
# track and cannot follow a real vocal. Pair it with the same arguments
# to tools/make_lyric_data.py so the native fallback deck agrees.
set -e
cd "$(dirname "$0")/../pocket"
POCKETJS_DIR="${POCKETJS_DIR:-../../pocketjs}"
PYTHON="${PYTHON:-python3}"
"$PYTHON" ../tools/make_pocket_assets.py "$@"
bun install
bun "$POCKETJS_DIR/tools/pocket.ts" compile \
  --config pocket.host.config.ts --project-root . --output lyric.pkb
bun "$POCKETJS_DIR/tools/pocket.ts" host export \
  --config pocket.host.config.ts --out profile-export
