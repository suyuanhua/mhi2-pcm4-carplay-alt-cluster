#!/usr/bin/env bash
# Rebuild Rust wireless-daemon from private/gpl-work/daemon-tree using Docker QNX 6.5 Rust toolchain.
set -euo pipefail
source "$(cd "$(dirname "$0")" && pwd)/env.sh"

[ -d "$GPL_WORKDIR/daemon-tree" ] || bash "$REPO_ROOT/local-mu1101/assemble-gpl.sh"
cd "$GPL_WORKDIR/daemon-tree"
docker run --rm --platform=linux/amd64 \
  -v "$PWD":/src \
  -w /src \
  "$QNX_RUST_IMAGE" \
  /opt/rust/qnx-cargo build --locked \
    --manifest-path wireless/daemon/Cargo.toml \
    --bin wireless-daemon \
    --features local-only-without-uplink
OUT="$PWD/wireless/daemon/target/armv7-unknown-nto-qnx650/release/wireless-daemon"
ls -lh "$OUT"
shasum -a 256 "$OUT"
