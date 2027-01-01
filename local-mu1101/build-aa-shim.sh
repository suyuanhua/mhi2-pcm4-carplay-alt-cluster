#!/usr/bin/env bash
# Build and host-test libgal_wifi_shim.so for QNX 6.5 ARMv7.
set -euo pipefail
source "$(cd "$(dirname "$0")" && pwd)/env.sh"

SRC="$REPO_ROOT/wireless-us/aa-shim"
OUT="$GPL_WORKDIR/aa-shim-out"
mkdir -p "$OUT"

docker run --rm --platform=linux/amd64 \
  -v "$SRC":/src:ro \
  -v "$OUT":/out \
  "$QNX_RUST_IMAGE" sh -c '
set -e
# 1. Host unit test (x86_64 linux)
PATH=/usr/bin:/bin gcc -O2 -Wall -Wextra -Werror -pthread -o /tmp/test_gal_wifi_shim /src/libgal_wifi_shim.c /src/test_gal_wifi_shim.c
timeout 15 /tmp/test_gal_wifi_shim

# 2. Cross-compile QNX 6.5 ARMv7 shared library
CC=/opt/qnx650/host/linux/x86/usr/bin/arm-unknown-nto-qnx6.5.0eabi-gcc
NM=/opt/qnx650/host/linux/x86/usr/bin/arm-unknown-nto-qnx6.5.0eabi-nm
$CC -O2 -fPIC -fvisibility=hidden -std=gnu99 -Wall -Wextra -Werror -mfpu=neon -mfloat-abi=softfp \
    -shared -Wl,-soname,libgal_wifi_shim.so \
    -o /out/libgal_wifi_shim.so /src/libgal_wifi_shim.c
echo "=== Exported symbols ==="
$NM -D --defined-only /out/libgal_wifi_shim.so | awk "{print \$3}" | sort
'
ls -lh "$OUT/libgal_wifi_shim.so"
shasum -a 256 "$OUT/libgal_wifi_shim.so"
