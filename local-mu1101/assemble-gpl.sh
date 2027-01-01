#!/usr/bin/env bash
# Assemble GPL component trees (hook-tree, daemon-tree, si-tree) offline using cached upstream repo.
set -euo pipefail
source "$(cd "$(dirname "$0")" && pwd)/env.sh"

mkdir -p "$GPL_WORKDIR"
if [ ! -d "$GPL_WORKDIR/upstream/.git" ] && [ -d "$TOOLS_CACHE_DIR/mib2q-carplay-rgi/.git" ]; then
  git clone --quiet "$TOOLS_CACHE_DIR/mib2q-carplay-rgi" "$GPL_WORKDIR/upstream"
fi
# Preserve cached Opus/pairing build artifacts across re-assembly
SAVED_BUILD=""
if [ -d "$GPL_WORKDIR/hook-tree/build" ]; then
  SAVED_BUILD="$GPL_WORKDIR/.saved-hook-build"
  rm -rf "$SAVED_BUILD"
  mv "$GPL_WORKDIR/hook-tree/build" "$SAVED_BUILD"
fi
sh "$REPO_ROOT/gpl-source/assemble.sh" "$GPL_WORKDIR"
if [ -n "$SAVED_BUILD" ] && [ -d "$SAVED_BUILD" ]; then
  mv "$SAVED_BUILD" "$GPL_WORKDIR/hook-tree/build"
fi
