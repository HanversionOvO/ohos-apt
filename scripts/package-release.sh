#!/usr/bin/env bash
# Package GitHub Release artifacts for apt-ohos into ./dist/:
#   - apt-ohos-tui-ohos-arm64.tar.gz   (Compiled Bun fullscreen interactive TUI)
#   - apt-ohos-engine-ohos-arm64       (Compiled pure-Rust HarmonyOS toolchain engine)
#   - apt-ohos-runtime-arm64.tar.gz    (Patched glibc 2.39, hooked dpkg, apt-ohos-core,
#                                       ld-static-apt-ohos.so, virgl_test_server,
#                                       apt-ohos-wm-bridge, rootfs-overlay)
#   - apt-ohos-display-unsigned.hap    (Unsigned HarmonyOS GUI display container HAP)
#   - SHA256SUMS
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
DIST_DIR="${1:-$PROJECT_DIR/dist}"
BUILD_ROOT="${APT_OHOS_BUILD_DIR:-/tmp/apt-ohos-build}"

GLIBC_OUT="$BUILD_ROOT/glibc-out"
DPKG_BIN="$BUILD_ROOT/dpkg-out/dpkg"
VIRGL_BIN="$BUILD_ROOT/virgl-out/virgl_test_server"
CLI_BIN="$PROJECT_DIR/cli/apt-ohos"
STATIC_RT="$PROJECT_DIR/static-rt/ld-static-apt-ohos.so"
WM_BRIDGE="$PROJECT_DIR/wm-bridge/apt-ohos-wm-bridge"
UNSIGNED_HAP="$PROJECT_DIR/gui-hap/entry/build/default/outputs/default/entry-default-unsigned.hap"

mkdir -p "$DIST_DIR"

echo "==> [1/5] Building native Rust engine (apt-ohos-engine)..."
(
    cd "$PROJECT_DIR/rust-tools"
    cargo build --release
)
ENGINE_BIN="$PROJECT_DIR/rust-tools/target/release/apt-ohos-engine"
if command -v selfsign >/dev/null 2>&1; then
    selfsign --force "$ENGINE_BIN" >/dev/null 2>&1 || true
fi
cp -f "$ENGINE_BIN" "$DIST_DIR/apt-ohos-engine-ohos-arm64"
chmod 0755 "$DIST_DIR/apt-ohos-engine-ohos-arm64"

echo "==> [2/5] Building Bun fullscreen interactive TUI (apt-ohos)..."
(
    cd "$PROJECT_DIR/tui"
    mkdir -p dist
    bun build --compile src/index.ts --outfile dist/apt-ohos
)
TUI_BIN="$PROJECT_DIR/tui/dist/apt-ohos"
if command -v selfsign >/dev/null 2>&1; then
    selfsign --force "$TUI_BIN" >/dev/null 2>&1 || true
fi
tar -C "$PROJECT_DIR/tui/dist" -czf "$DIST_DIR/apt-ohos-tui-ohos-arm64.tar.gz" apt-ohos

echo "==> [3/5] Verifying native core & runtime build artifacts..."
for req in \
    "$CLI_BIN" \
    "$STATIC_RT" \
    "$GLIBC_OUT/lib64/libc.so.6" \
    "$GLIBC_OUT/lib/ld-linux-aarch64.so.1" \
    "$GLIBC_OUT/sbin/ldconfig" \
    "$DPKG_BIN" \
    "$VIRGL_BIN" \
    "$WM_BRIDGE" \
    "$UNSIGNED_HAP"; do
    if [[ ! -e "$req" ]]; then
        echo "ERROR: Missing required artifact: $req" >&2
        exit 1
    fi
done

echo "==> [4/5] Packaging apt-ohos-runtime-arm64.tar.gz & unsigned HAP..."
STAGE="$(mktemp -d /tmp/apt-ohos-pkg-XXXXXX)"
trap 'rm -rf "$STAGE"' EXIT

mkdir -p "$STAGE/glibc/lib64" "$STAGE/glibc/lib" "$STAGE/glibc/sbin" \
         "$STAGE/static-rt" "$STAGE/dpkg" "$STAGE/bin" "$STAGE/rootfs-overlay"

cp -a "$GLIBC_OUT/lib64/"* "$STAGE/glibc/lib64/"
cp -a "$GLIBC_OUT/lib/ld-linux-aarch64.so.1" "$STAGE/glibc/lib/ld-linux-aarch64.so.1"
cp -f "$GLIBC_OUT/sbin/ldconfig" "$STAGE/glibc/sbin/ldconfig"
if [[ -d "$GLIBC_OUT/usr/lib/gconv" ]]; then
    mkdir -p "$STAGE/glibc/usr/lib/gconv"
    cp -a "$GLIBC_OUT/usr/lib/gconv/"* "$STAGE/glibc/usr/lib/gconv/"
fi
cp -f "$STATIC_RT" "$STAGE/static-rt/ld-static-apt-ohos.so"
cp -f "$DPKG_BIN" "$STAGE/dpkg/dpkg"
cp -f "$CLI_BIN" "$STAGE/bin/apt-ohos-core"
cp -f "$VIRGL_BIN" "$STAGE/bin/virgl_test_server"
cp -f "$WM_BRIDGE" "$STAGE/bin/apt-ohos-wm-bridge"
cp -a "$PROJECT_DIR/rootfs-overlay/." "$STAGE/rootfs-overlay/"

tar -C "$STAGE" -czf "$DIST_DIR/apt-ohos-runtime-arm64.tar.gz" .

cp -f "$UNSIGNED_HAP" "$DIST_DIR/apt-ohos-display-unsigned.hap"
chmod 0644 "$DIST_DIR/apt-ohos-display-unsigned.hap"

# Keep website/install.sh and dist/install.sh synced with root install.sh
if [[ -f "$PROJECT_DIR/install.sh" ]]; then
    cp -f "$PROJECT_DIR/install.sh" "$DIST_DIR/install.sh"
    chmod 0755 "$DIST_DIR/install.sh"
    if [[ -d "$PROJECT_DIR/website" ]]; then
        cp -f "$PROJECT_DIR/install.sh" "$PROJECT_DIR/website/install.sh"
    fi
fi

echo "==> [5/5] Generating SHA256SUMS..."
(
    cd "$DIST_DIR"
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum \
            apt-ohos-engine-ohos-arm64 \
            apt-ohos-tui-ohos-arm64.tar.gz \
            apt-ohos-runtime-arm64.tar.gz \
            apt-ohos-display-unsigned.hap > SHA256SUMS
    fi
)

echo ""
echo "==> GitHub Release assets packaged in: $DIST_DIR"
ls -lh "$DIST_DIR"
