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
HAVE_RUNTIME_BUILD=1
for req in \
    "$CLI_BIN" \
    "$STATIC_RT" \
    "$GLIBC_OUT/lib64/libc.so.6" \
    "$GLIBC_OUT/lib/ld-linux-aarch64.so.1" \
    "$GLIBC_OUT/sbin/ldconfig" \
    "$DPKG_BIN" \
    "$VIRGL_BIN" \
    "$WM_BRIDGE"; do
    if [[ ! -e "$req" ]]; then
        HAVE_RUNTIME_BUILD=0
        MISSING_RT_REQ="$req"
        break
    fi
done

echo "==> [4/5] Packaging apt-ohos-runtime-arm64.tar.gz & unsigned HAP..."
if [[ "$HAVE_RUNTIME_BUILD" -eq 1 ]]; then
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
elif [[ -f "$DIST_DIR/apt-ohos-runtime-arm64.tar.gz" ]]; then
    echo "    (Refreshing rootfs-overlay & available native binaries inside existing $DIST_DIR/apt-ohos-runtime-arm64.tar.gz)"
    STAGE="$(mktemp -d /tmp/apt-ohos-pkg-XXXXXX)"
    trap 'rm -rf "$STAGE"' EXIT
    tar -xzf "$DIST_DIR/apt-ohos-runtime-arm64.tar.gz" -C "$STAGE"
    rm -rf "$STAGE/rootfs-overlay"
    mkdir -p "$STAGE/rootfs-overlay"
    cp -a "$PROJECT_DIR/rootfs-overlay/." "$STAGE/rootfs-overlay/"
    if [[ -f "$GLIBC_OUT/lib64/libc.so.6" && -f "$GLIBC_OUT/lib/ld-linux-aarch64.so.1" && -f "$GLIBC_OUT/sbin/ldconfig" ]]; then
        echo "    (Refreshing patched glibc from $GLIBC_OUT)"
        rm -rf "$STAGE/glibc"
        mkdir -p "$STAGE/glibc/lib64" "$STAGE/glibc/lib" "$STAGE/glibc/sbin"
        cp -a "$GLIBC_OUT/lib64/"* "$STAGE/glibc/lib64/"
        cp -a "$GLIBC_OUT/lib/ld-linux-aarch64.so.1" "$STAGE/glibc/lib/ld-linux-aarch64.so.1"
        cp -f "$GLIBC_OUT/sbin/ldconfig" "$STAGE/glibc/sbin/ldconfig"
        if [[ -d "$GLIBC_OUT/usr/lib/gconv" ]]; then
            mkdir -p "$STAGE/glibc/usr/lib/gconv"
            cp -a "$GLIBC_OUT/usr/lib/gconv/"* "$STAGE/glibc/usr/lib/gconv/"
        fi
    fi
    [[ -f "$CLI_BIN" ]] && cp -f "$CLI_BIN" "$STAGE/bin/apt-ohos-core"
    [[ -f "$STATIC_RT" ]] && cp -f "$STATIC_RT" "$STAGE/static-rt/ld-static-apt-ohos.so"
    [[ -f "$WM_BRIDGE" ]] && cp -f "$WM_BRIDGE" "$STAGE/bin/apt-ohos-wm-bridge"
    tar -C "$STAGE" -czf "$DIST_DIR/apt-ohos-runtime-arm64.tar.gz" .
else
    echo "ERROR: Missing required artifact: $MISSING_RT_REQ (and no existing $DIST_DIR/apt-ohos-runtime-arm64.tar.gz)" >&2
    exit 1
fi

if [[ -f "$UNSIGNED_HAP" ]]; then
    cp -f "$UNSIGNED_HAP" "$DIST_DIR/apt-ohos-display-unsigned.hap"
    chmod 0644 "$DIST_DIR/apt-ohos-display-unsigned.hap"
elif [[ -f "$DIST_DIR/apt-ohos-display-unsigned.hap" ]]; then
    echo "    (Reusing existing $DIST_DIR/apt-ohos-display-unsigned.hap)"
else
    echo "ERROR: Missing required artifact: $UNSIGNED_HAP" >&2
    exit 1
fi

# Keep website/install.sh and dist/install.sh synced with root install.sh
if [[ -f "$PROJECT_DIR/install.sh" ]]; then
    cp -f "$PROJECT_DIR/install.sh" "$DIST_DIR/install.sh"
    chmod 0755 "$DIST_DIR/install.sh"
    if [[ -d "$PROJECT_DIR/website" ]]; then
        cp -f "$PROJECT_DIR/install.sh" "$PROJECT_DIR/website/install.sh"
    fi
fi

echo "==> [5/5] Generating SHA256SUMS & version.json..."
REL_VERSION="${APT_OHOS_RELEASE_VERSION:-}"
if [[ -z "$REL_VERSION" && -f "$PROJECT_DIR/VERSION" ]]; then
    REL_VERSION="$(tr -d ' \t\r\n' < "$PROJECT_DIR/VERSION")"
fi
REL_VERSION="${REL_VERSION:-v1.0.0}"

HAP_VER_NAME="1.0.0"
HAP_VER_CODE="1000000"
if [[ -f "$PROJECT_DIR/gui-hap/AppScope/app.json5" ]]; then
    _vn="$(sed -n 's/.*"versionName"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$PROJECT_DIR/gui-hap/AppScope/app.json5" | head -n 1)"
    _vc="$(sed -n 's/.*"versionCode"[[:space:]]*:[[:space:]]*\([0-9][0-9]*\).*/\1/p' "$PROJECT_DIR/gui-hap/AppScope/app.json5" | head -n 1)"
    [[ -n "$_vn" ]] && HAP_VER_NAME="$_vn"
    [[ -n "$_vc" ]] && HAP_VER_CODE="$_vc"
fi

(
    cd "$DIST_DIR"
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum \
            apt-ohos-engine-ohos-arm64 \
            apt-ohos-tui-ohos-arm64.tar.gz \
            apt-ohos-runtime-arm64.tar.gz \
            apt-ohos-display-unsigned.hap > SHA256SUMS

        S_ENG="$(awk '$2=="apt-ohos-engine-ohos-arm64"{print $1}' SHA256SUMS)"
        S_TUI="$(awk '$2=="apt-ohos-tui-ohos-arm64.tar.gz"{print $1}' SHA256SUMS)"
        S_RT="$(awk '$2=="apt-ohos-runtime-arm64.tar.gz"{print $1}' SHA256SUMS)"
        S_HAP="$(awk '$2=="apt-ohos-display-unsigned.hap"{print $1}' SHA256SUMS)"
        cat > version.json <<EOF
{
  "version": "${REL_VERSION}",
  "hap_version": "${HAP_VER_NAME}",
  "hap_version_code": ${HAP_VER_CODE},
  "github_repo": "HanversionOvO/ohos-apt",
  "gitcode_repo": "MikannQAQ/ohos-apt",
  "assets": {
    "apt-ohos-engine-ohos-arm64": "${S_ENG}",
    "apt-ohos-tui-ohos-arm64.tar.gz": "${S_TUI}",
    "apt-ohos-runtime-arm64.tar.gz": "${S_RT}",
    "apt-ohos-display-unsigned.hap": "${S_HAP}"
  }
}
EOF
        if [[ -d "$PROJECT_DIR/website" ]]; then
            cp -f version.json "$PROJECT_DIR/website/version.json"
        fi
    fi
)

echo ""
echo "==> Release ${REL_VERSION} assets packaged in: $DIST_DIR"
ls -lh "$DIST_DIR"
