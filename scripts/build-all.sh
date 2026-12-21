#!/usr/bin/env bash
set -euo pipefail

# One-command full build & deploy pipeline on HarmonyOS PC:
#   1. Build native musl apt-ohos CLI (ELF relocator + ohos-selfsign)
#   2. Bootstrap local aarch64-unknown-linux-gnu GCC toolchain
#   3. Patch & build glibc 2.39 (OHOS kernel compat + FHS path redirection + fake UID)
#   4. Patch & build dpkg 1.22.22 (unpack-time relocate & selfsign hook + ldconfig)
#   5. Deploy Ubuntu 24.04 (noble, arm64) rootfs into ROOT (default: /opt/apt-ohos)

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="${1:-/opt/apt-ohos}"

echo "=== [1/5] Building apt-ohos native CLI & static ELF runtime ==="
make -C "$PROJECT_DIR/cli"
make -C "$PROJECT_DIR/static-rt"

echo "=== [2/5] Bootstrapping Linux aarch64 GCC toolchain ==="
"$SCRIPT_DIR/bootstrap-toolchain.sh"

echo "=== [3/5] Building patched glibc 2.39 ==="
"$SCRIPT_DIR/build-glibc.sh"

echo "=== [4/5] Building hooked dpkg 1.22.22 ==="
"$SCRIPT_DIR/build-dpkg.sh"

echo "=== [5/5] Deploying Ubuntu 24.04 arm64 rootfs to $ROOT ==="
"$SCRIPT_DIR/deploy.sh" "$ROOT"
