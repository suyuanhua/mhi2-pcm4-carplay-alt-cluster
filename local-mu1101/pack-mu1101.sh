#!/usr/bin/env bash
# Package a verified standalone MU1101 wireless CarPlay SD card zip.
set -euo pipefail
source "$(cd "$(dirname "$0")" && pwd)/env.sh"

mkdir -p "$DIST_DIR"
VER="$(awk -F= '$1=="version"{print $2}' "$REPO_ROOT/wireless-us/regions/shared.conf")"
OUT="${1:-$DIST_DIR/pcm4-mu1101-wireless-carplay-v${VER}-sd.zip}"
rm -f "$OUT"

"$PYTHON3" "$REPO_ROOT/wireless-us/package_region.py" --region mu1101 "$OUT"
echo "=== Packaged MU1101 SD Card ==="
ls -lh "$OUT"
shasum -a 256 "$OUT"
