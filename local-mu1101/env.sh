#!/usr/bin/env bash
# Common environment for local MU1101 builds on macOS Apple Silicon (Docker + Rosetta).
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORKSPACE_ROOT="$(cd "$REPO_ROOT/.." && pwd)"

export PATH="/opt/homebrew/opt/python@3.12/libexec/bin:/opt/homebrew/opt/binutils/bin:/opt/homebrew/bin:/usr/local/bin:/Applications/Docker.app/Contents/Resources/bin:$PATH"
export PYTHON3="${PYTHON3:-/opt/homebrew/opt/python@3.12/libexec/bin/python3}"
export QNX_CC_IMAGE="${QNX_CC_IMAGE:-pcm4-qnx65-armv7:8.5-baa45224f18a}"
export QNX_RUST_IMAGE="${QNX_RUST_IMAGE:-qnx65-armv7-toolchain:8.5-rust}"
export JDK8_IMAGE="${JDK8_IMAGE:-eclipse-temurin:8-jdk-jammy}"
export JDK17_IMAGE="${JDK17_IMAGE:-eclipse-temurin:17-jdk}"

export STOCK_MU1101_DIR="${STOCK_MU1101_DIR:-$WORKSPACE_ROOT/private/stock-mu1101}"
export TOOLS_CACHE_DIR="${TOOLS_CACHE_DIR:-$WORKSPACE_ROOT/tools-cache}"
export GPL_WORKDIR="${GPL_WORKDIR:-$REPO_ROOT/private/gpl-work}"
export DIST_DIR="${DIST_DIR:-$REPO_ROOT/private/dist}"
