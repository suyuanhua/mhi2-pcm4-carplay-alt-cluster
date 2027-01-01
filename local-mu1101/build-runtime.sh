#!/usr/bin/env bash
# Rebuild QNX 6.5 ARMv7 wireless_runtime from gpl-source/wireless-runtime/wireless_runtime.c.
set -euo pipefail
source "$(cd "$(dirname "$0")" && pwd)/env.sh"

SRC="$REPO_ROOT/gpl-source/wireless-runtime/wireless_runtime.c"
OUT_DIR="$REPO_ROOT/private/releases/pcm4-wireless-v0.8.3/components"
mkdir -p "$OUT_DIR"

docker run --rm --platform=linux/amd64 \
  -v "$REPO_ROOT/gpl-source/wireless-runtime":/src:ro \
  -v "$OUT_DIR":/out \
  "$QNX_CC_IMAGE" \
  arm-unknown-nto-qnx6.5.0eabi-gcc -std=c11 -Os \
    -Wall -Wextra -Werror \
    -o /out/wireless_runtime /src/wireless_runtime.c -lsocket

ls -lh "$OUT_DIR/wireless_runtime"
file "$OUT_DIR/wireless_runtime"
shasum -a 256 "$OUT_DIR/wireless_runtime"
