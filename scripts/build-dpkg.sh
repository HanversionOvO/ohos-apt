#!/usr/bin/env bash
set -euo pipefail

# Build patched dpkg (1.22.22) targeting Ubuntu 24.04 arm64 glibc using our
# local bootstrap aarch64-unknown-linux-gnu GCC toolchain + Ubuntu's libmd.so.0.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

BREW_PREFIX="${HOMEBREW_PREFIX:-/storage/Users/currentUser/.harmonybrew}"
BREW_GLIBC="$BREW_PREFIX/opt/glibc"
BREW_HEADERS="$BREW_PREFIX/opt/linux-headers@6.8"
TOOLCHAIN_DIR="/tmp/homebrew"
CACHE_DIR="${APT_OHOS_CACHE_DIR:-/tmp/apt-ohos-cache}"
BUILD_ROOT="${APT_OHOS_BUILD_DIR:-/tmp/apt-ohos-build}"
DPKG_VER="1.22.22"
DPKG_TAR="$CACHE_DIR/dpkg_${DPKG_VER}.tar.xz"
SRC_DIR="$BUILD_ROOT/dpkg-${DPKG_VER}"
OBJ_DIR="$BUILD_ROOT/dpkg-obj"
OUT_BIN="$BUILD_ROOT/dpkg-out/dpkg"
STAGE_DEPS="$BUILD_ROOT/dpkg-deps"

if [[ ! -x "$TOOLCHAIN_DIR/bin/gcc" ]]; then
    "$SCRIPT_DIR/bootstrap-toolchain.sh"
fi

if [[ ! -f "$DPKG_TAR" ]]; then
    mkdir -p "$CACHE_DIR"
    curl -fL --retry 3 "https://mirrors.tuna.tsinghua.edu.cn/debian/pool/main/d/dpkg/dpkg_${DPKG_VER}.tar.xz" \
        -o "${DPKG_TAR}.part"
    mv "${DPKG_TAR}.part" "$DPKG_TAR"
fi

# Extract Ubuntu's libmd.so.0 + provide compatible <md5.h> header so our dpkg
# links directly against Ubuntu 24.04's existing libmd.so.0 (zero extra runtime deps!).
rm -rf "$STAGE_DEPS"
mkdir -p "$STAGE_DEPS/include" "$STAGE_DEPS/lib"
tar -xzf "$CACHE_DIR/ubuntu-base-24.04.5-base-arm64.tar.gz" \
    -C "$STAGE_DEPS/lib" --strip-components=3 \
    usr/lib/aarch64-linux-gnu/libmd.so.0 \
    usr/lib/aarch64-linux-gnu/libmd.so.0.1.0 2>/dev/null || \
tar -xzf "$CACHE_DIR/ubuntu-base-24.04.5-base-arm64.tar.gz" \
    -C "$STAGE_DEPS/lib" --wildcards --strip-components=3 \
    'usr/lib/aarch64-linux-gnu/libmd.so*'
ln -sfn libmd.so.0 "$STAGE_DEPS/lib/libmd.so"
"$PROJECT_DIR/cli/apt-ohos" sign --force "$STAGE_DEPS/lib/libmd.so.0" >/dev/null 2>&1 || true

cat > "$STAGE_DEPS/include/md5.h" <<'EOF'
#ifndef _MD5_H_
#define _MD5_H_
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#define MD5_BLOCK_LENGTH 64
#define MD5_DIGEST_LENGTH 16
#define MD5_DIGEST_STRING_LENGTH (MD5_DIGEST_LENGTH * 2 + 1)
typedef struct MD5Context {
    uint32_t state[4];
    uint64_t count;
    uint8_t buffer[MD5_BLOCK_LENGTH];
} MD5_CTX;
void MD5Init(MD5_CTX *);
void MD5Update(MD5_CTX *, const uint8_t *, size_t);
void MD5Pad(MD5_CTX *);
void MD5Final(uint8_t [MD5_DIGEST_LENGTH], MD5_CTX *);
void MD5Transform(uint32_t [4], const uint8_t [MD5_BLOCK_LENGTH]);
#endif
EOF

rm -rf "$SRC_DIR" "$OBJ_DIR" "$(dirname "$OUT_BIN")"
mkdir -p "$OBJ_DIR" "$(dirname "$OUT_BIN")"

echo "==> Extracting dpkg ${DPKG_VER}..."
tar -xJf "$DPKG_TAR" -C "$BUILD_ROOT"

echo "==> Applying apt-ohos dpkg patches (Rust engine)..."
ENGINE_BIN="$PROJECT_DIR/rust-tools/target/release/apt-ohos-engine"
if [[ ! -x "$ENGINE_BIN" ]]; then
    (cd "$PROJECT_DIR/rust-tools" && cargo build --release && selfsign --force "$ENGINE_BIN" >/dev/null 2>&1 || true)
fi
"$ENGINE_BIN" patch-dpkg "$SRC_DIR"

export TMPDIR=/tmp
export PATH="$TOOLCHAIN_DIR/bin:$BREW_PREFIX/opt/make/libexec/gnubin:$BREW_PREFIX/bin:$PATH"
NPROC="$(nproc 2>/dev/null || echo 8)"

CC_WRAP="$BUILD_ROOT/dpkg-gcc-wrap.sh"
CXX_WRAP="$BUILD_ROOT/dpkg-gxx-wrap.sh"
cat > "$CC_WRAP" <<EOF
#!/usr/bin/env bash
exec "$TOOLCHAIN_DIR/bin/gcc" \\
    -B"$BREW_GLIBC/lib/" \\
    -isystem "$STAGE_DEPS/include" \\
    -isystem "$BREW_GLIBC/include" \\
    -isystem "$BREW_HEADERS/include" \\
    -L"$STAGE_DEPS/lib" \\
    -L"$BREW_GLIBC/lib" \\
    -Wl,-rpath-link,"$STAGE_DEPS/lib:$BREW_GLIBC/lib" \\
    "\$@"
EOF
cat > "$CXX_WRAP" <<EOF
#!/usr/bin/env bash
exec "$TOOLCHAIN_DIR/bin/g++" \\
    -B"$BREW_GLIBC/lib/" \\
    -isystem "$STAGE_DEPS/include" \\
    -isystem "$BREW_GLIBC/include" \\
    -isystem "$BREW_HEADERS/include" \\
    -L"$STAGE_DEPS/lib" \\
    -L"$BREW_GLIBC/lib" \\
    -Wl,-rpath-link,"$STAGE_DEPS/lib:$BREW_GLIBC/lib" \\
    "\$@"
EOF
chmod +x "$CC_WRAP" "$CXX_WRAP"

# Provide tiny configure-only stubs for GNU patch/tar version checks so dpkg
# compiles with #define PATCH "patch" and #define TAR "tar" (resolved at runtime
# inside the Ubuntu rootfs where GNU tar/patch live).
SHIM_BIN="$BUILD_ROOT/dpkg-cfg-shims"
mkdir -p "$SHIM_BIN"
cat > "$SHIM_BIN/patch" <<'EOF'
#!/bin/sh
if [ "$1" = "--version" ]; then echo "GNU patch 2.7.6"; exit 0; fi
exec /usr/bin/patch "$@"
EOF
cat > "$SHIM_BIN/tar" <<'EOF'
#!/bin/sh
if [ "$1" = "--version" ]; then echo "tar (GNU tar) 1.35"; exit 0; fi
exec /usr/bin/tar "$@"
EOF
chmod +x "$SHIM_BIN/patch" "$SHIM_BIN/tar"

cd "$OBJ_DIR"
echo "==> Configuring dpkg ${DPKG_VER}..."
PATH="$SHIM_BIN:$PATH" \
TMPDIR=/tmp \
CC="$CC_WRAP" \
CXX="$CXX_WRAP" \
PATCH=patch \
TAR=tar \
LD_LIBRARY_PATH="$STAGE_DEPS/lib:$BREW_GLIBC/lib" \
PERL="$BREW_PREFIX/bin/perl" \
    "$SRC_DIR/configure" \
    --build=aarch64-unknown-linux-gnu \
    --host=aarch64-unknown-linux-gnu \
    --prefix=/usr \
    --sysconfdir=/etc \
    --localstatedir=/var \
    --with-admindir=/var/lib/dpkg \
    --without-libz \
    --without-libz-ng \
    --without-libbz2 \
    --without-liblzma \
    --without-libzstd \
    --without-libselinux \
    --disable-dselect \
    --disable-start-stop-daemon \
    --disable-update-alternatives \
    --disable-nls \
    --disable-devel-docs \
    --disable-compiler-warnings \
    CFLAGS="-O2"

echo "==> Building lib/compat, lib/dpkg, and src/dpkg with -j$NPROC..."
# Strip RPATH injection from bootstrap ld wrapper when building final dpkg binary
APT_OHOS_LD_RAW=1 make -j"$NPROC" -C lib/compat
APT_OHOS_LD_RAW=1 make -j"$NPROC" -C lib/dpkg
APT_OHOS_LD_RAW=1 make -j"$NPROC" -C src dpkg

cp "$OBJ_DIR/src/dpkg" "$OUT_BIN"
chmod 0755 "$OUT_BIN"
echo "==> Built patched dpkg: $OUT_BIN"
patchelf --print-needed "$OUT_BIN"
