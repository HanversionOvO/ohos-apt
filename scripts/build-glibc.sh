#!/usr/bin/env bash
set -euo pipefail

# Build apt-ohos patched glibc 2.39 locally on HarmonyOS PC using the
# bootstrapped aarch64-unknown-linux-gnu GCC 12.5 + binutils 2.47 toolchain.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

BREW_PREFIX="${HOMEBREW_PREFIX:-/storage/Users/currentUser/.harmonybrew}"
BREW_GLIBC="$BREW_PREFIX/opt/glibc"
BREW_HEADERS="$BREW_PREFIX/opt/linux-headers@6.8"
TOOLCHAIN_DIR="/tmp/homebrew"
CACHE_DIR="${APT_OHOS_CACHE_DIR:-/tmp/apt-ohos-cache}"
BUILD_ROOT="${APT_OHOS_BUILD_DIR:-/tmp/apt-ohos-build}"
SRC_DIR="$BUILD_ROOT/glibc-2.39"
OBJ_DIR="$BUILD_ROOT/glibc-obj"
OUT_DIR="$BUILD_ROOT/glibc-out"

if [[ ! -x "$TOOLCHAIN_DIR/bin/gcc" ]]; then
    "$SCRIPT_DIR/bootstrap-toolchain.sh"
fi

if [[ ! -f "$CACHE_DIR/glibc-2.39.tar.xz" ]]; then
    mkdir -p "$CACHE_DIR"
    curl -fL --retry 3 "https://ftpmirror.gnu.org/glibc/glibc-2.39.tar.xz" \
        -o "$CACHE_DIR/glibc-2.39.tar.xz.part"
    mv "$CACHE_DIR/glibc-2.39.tar.xz.part" "$CACHE_DIR/glibc-2.39.tar.xz"
fi

rm -rf "$SRC_DIR" "$OBJ_DIR" "$OUT_DIR"
mkdir -p "$BUILD_ROOT" "$OBJ_DIR" "$OUT_DIR"

echo "==> Extracting glibc-2.39..."
tar -xJf "$CACHE_DIR/glibc-2.39.tar.xz" -C "$BUILD_ROOT"

echo "==> Applying apt-ohos patches..."
python3 "$PROJECT_DIR/glibc/apply_patches.py" "$SRC_DIR"

# Create a compiler wrapper: during configure (APT_OHOS_LD_RAW != 1) feed
# brew glibc sysroot so conftest compiles & runs; during make (APT_OHOS_LD_RAW=1)
# invoke raw bootstrap gcc so brew headers never pollute glibc's self-build.
CC_WRAP="$BUILD_ROOT/glibc-gcc-wrap.sh"
CXX_WRAP="$BUILD_ROOT/glibc-gxx-wrap.sh"
cat > "$CC_WRAP" <<EOF
#!/usr/bin/env bash
if [ "\${APT_OHOS_LD_RAW:-0}" = "1" ]; then
    exec "$TOOLCHAIN_DIR/bin/gcc" "\$@"
fi
exec "$TOOLCHAIN_DIR/bin/gcc" \\
    -B"$BREW_GLIBC/lib/" \\
    -isystem "$BREW_GLIBC/include" \\
    -isystem "$BREW_HEADERS/include" \\
    -L"$BREW_GLIBC/lib" \\
    "\$@"
EOF
cat > "$CXX_WRAP" <<EOF
#!/usr/bin/env bash
if [ "\${APT_OHOS_LD_RAW:-0}" = "1" ]; then
    exec "$TOOLCHAIN_DIR/bin/g++" "\$@"
fi
exec "$TOOLCHAIN_DIR/bin/g++" \\
    -B"$BREW_GLIBC/lib/" \\
    -isystem "$BREW_GLIBC/include" \\
    -isystem "$BREW_HEADERS/include" \\
    -L"$BREW_GLIBC/lib" \\
    "\$@"
EOF
chmod +x "$CC_WRAP" "$CXX_WRAP"

export TMPDIR=/tmp
export PATH="$TOOLCHAIN_DIR/bin:$BREW_PREFIX/opt/make/libexec/gnubin:$BREW_PREFIX/opt/bison/bin:$BREW_PREFIX/opt/gawk/bin:$BREW_PREFIX/bin:$PATH"
NPROC="$(nproc 2>/dev/null || echo 8)"

cd "$OBJ_DIR"
echo "==> Configuring glibc-2.39..."
# During configure, allow ld wrapper to rewrite conftest PT_INTERP & sign it
CC="$CC_WRAP" CXX="$CXX_WRAP" \
    "$SRC_DIR/configure" \
    --prefix=/usr \
    --libdir=/usr/lib \
    --sysconfdir=/etc \
    --localedir=/usr/lib/locale \
    --host=aarch64-unknown-linux-gnu \
    --build=aarch64-unknown-linux-gnu \
    --with-binutils="$TOOLCHAIN_DIR/bin" \
    --with-headers="$BREW_HEADERS/include" \
    --disable-werror \
    --disable-crypt \
    --disable-debug \
    --without-gd \
    --without-selinux \
    --enable-bind-now \
    --enable-stack-protector=strong \
    --with-pkgversion="apt-ohos glibc 2.39" \
    CFLAGS="-O2 -g0"

echo "==> Building glibc-2.39 with -j$NPROC..."
# During make, tell ld wrapper NOT to rewrite glibc's own linker invocations!
APT_OHOS_LD_RAW=1 make -j"$NPROC" all

echo "==> Installing glibc-2.39 into $OUT_DIR..."
APT_OHOS_LD_RAW=1 make install DESTDIR="$OUT_DIR"

echo "==> Verifying embedded placeholder in built libc.so.6, ld-linux-aarch64.so.1, and ldconfig (Rust engine)..."
ENGINE_BIN="$PROJECT_DIR/rust-tools/target/release/apt-ohos-engine"
if [[ ! -x "$ENGINE_BIN" ]]; then
    (cd "$PROJECT_DIR/rust-tools" && cargo build --release && selfsign --force "$ENGINE_BIN" >/dev/null 2>&1 || true)
fi
"$ENGINE_BIN" verify-glibc "$OUT_DIR"

echo "==> glibc-2.39 build complete: $OUT_DIR"
