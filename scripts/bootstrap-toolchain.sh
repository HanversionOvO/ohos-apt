#!/usr/bin/env bash
set -euo pipefail

# Bootstrap a working aarch64-unknown-linux-gnu GCC + binutils toolchain
# locally on HarmonyOS PC using Harmonybrew's glibc@2.39 runtime + Homebrew's
# glibc-bootstrap tarballs unpacked into /tmp/homebrew.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
CLI="$PROJECT_DIR/cli/apt-ohos"

BREW_PREFIX="${HOMEBREW_PREFIX:-/storage/Users/currentUser/.harmonybrew}"
BREW_GLIBC="$BREW_PREFIX/opt/glibc"
BREW_HEADERS="$BREW_PREFIX/opt/linux-headers@6.8"
TOOLCHAIN_DIR="/tmp/homebrew"
CACHE_DIR="${APT_OHOS_CACHE_DIR:-/tmp/apt-ohos-cache}"

BINUTILS_URL="https://github.com/Homebrew/glibc-bootstrap/releases/download/1.3.1/bootstrap-aarch64-binutils-2.47.tar.gz"
GCC_URL="https://github.com/Homebrew/glibc-bootstrap/releases/download/1.3.1/bootstrap-aarch64-gcc-12.5.0.tar.gz"

if [[ ! -x "$CLI" ]]; then
    echo "Building apt-ohos CLI first..."
    make -C "$PROJECT_DIR/cli"
fi

if [[ ! -d "$BREW_GLIBC/lib" ]]; then
    echo "ERROR: Harmonybrew glibc not found at $BREW_GLIBC. Run: brew install glibc" >&2
    exit 1
fi

mkdir -p "$CACHE_DIR" "$TOOLCHAIN_DIR"

download() {
    local url="$1"
    local dst="$2"
    if [[ ! -f "$dst" ]]; then
        echo "==> Downloading $(basename "$dst")..."
        curl -fL --retry 3 -o "${dst}.part" "$url"
        mv "${dst}.part" "$dst"
    else
        echo "==> Using cached $(basename "$dst")"
    fi
}

download "$BINUTILS_URL" "$CACHE_DIR/bootstrap-aarch64-binutils-2.47.tar.gz"
download "$GCC_URL"      "$CACHE_DIR/bootstrap-aarch64-gcc-12.5.0.tar.gz"

if [[ ! -x "$TOOLCHAIN_DIR/bin/gcc" ]]; then
    echo "==> Extracting bootstrap binutils & gcc into $TOOLCHAIN_DIR..."
    tar -xzf "$CACHE_DIR/bootstrap-aarch64-binutils-2.47.tar.gz" -C "$TOOLCHAIN_DIR"
    tar -xzf "$CACHE_DIR/bootstrap-aarch64-gcc-12.5.0.tar.gz"      -C "$TOOLCHAIN_DIR"
fi

# Create a symlinked rt/lib inside $TOOLCHAIN_DIR pointing to Harmonybrew glibc
# so our clean-room `apt-ohos relocate --root $TOOLCHAIN_DIR` sets PT_INTERP to
# /tmp/homebrew/rt/lib/ld-linux-aarch64.so.1 (42 bytes, well under 254B limit).
mkdir -p "$TOOLCHAIN_DIR/rt"
ln -sfn "$BREW_GLIBC/lib" "$TOOLCHAIN_DIR/rt/lib"

if [[ ! -f "$TOOLCHAIN_DIR/.relocated_v2" ]]; then
    echo "==> Relocating & self-signing bootstrap toolchain ELFs..."
    # Give bootstrap gcc/binutils binaries RPATH to /tmp/homebrew/lib64 and brew glibc
    # Note: signed ELFs are immutable on HarmonyOS once verified, so use --output + mv.
    for dir in "$TOOLCHAIN_DIR/bin" "$TOOLCHAIN_DIR/libexec/gcc" "$TOOLCHAIN_DIR/aarch64-unknown-linux-gnu/bin" "$TOOLCHAIN_DIR/lib64"; do
        if [[ -d "$dir" ]]; then
            while IFS= read -r f; do
                if patchelf --print-needed "$f" >/dev/null 2>&1; then
                    "$CLI" sign --strip "$f" >/dev/null 2>&1 || true
                    if patchelf --set-rpath "$TOOLCHAIN_DIR/lib64:$BREW_GLIBC/lib" --output "${f}.rpath.tmp" "$f" 2>/dev/null; then
                        chmod --reference="$f" "${f}.rpath.tmp" 2>/dev/null || chmod 0755 "${f}.rpath.tmp"
                        mv -f "${f}.rpath.tmp" "$f"
                    else
                        rm -f "${f}.rpath.tmp"
                    fi
                fi
            done < <(find "$dir" -type f)
        fi
    done
    "$CLI" relocate --root "$TOOLCHAIN_DIR" --force-sign \
        "$TOOLCHAIN_DIR/bin" \
        "$TOOLCHAIN_DIR/libexec" \
        "$TOOLCHAIN_DIR/lib" \
        "$TOOLCHAIN_DIR/lib64" \
        "$TOOLCHAIN_DIR/aarch64-unknown-linux-gnu" 2>&1 || true
    touch "$TOOLCHAIN_DIR/.relocated_v2"
fi

# Ensure ld.bfd wrapper exists so configure's conftest binaries get a valid
# HarmonyOS-executable PT_INTERP, rpath to brew glibc, and selfsign automatically.
install_ld_wrapper() {
    local ld_path="$1"
    if [[ -L "$ld_path" ]]; then
        return 0
    fi
    if [[ -x "$ld_path" && ! -x "${ld_path}.real" ]]; then
        mv "$ld_path" "${ld_path}.real"
    fi
    if [[ ! -x "${ld_path}.real" ]]; then
        return 0
    fi
    cat > "$ld_path" <<WRAPPER
#!/usr/bin/env bash
real="${ld_path}.real"
out="a.out"
is_reloc=0
is_shared=0
is_static=0
override_interp=0
args=()
prev=""
for a in "\$@"; do
    if [ "\$prev" = "-o" ]; then
        out="\$a"
        args+=("\$a")
        prev=""
        continue
    fi
    if [ "\$prev" = "-dynamic-linker" ]; then
        if [ "\${APT_OHOS_LD_RAW:-0}" != "1" ] && { [ "\$a" = "/lib/ld-linux-aarch64.so.1" ] || [ "\$a" = "/lib64/ld-linux-aarch64.so.1" ]; }; then
            args+=("${TOOLCHAIN_DIR}/rt/lib/ld-linux-aarch64.so.1")
            override_interp=1
        else
            args+=("\$a")
        fi
        prev=""
        continue
    fi
    case "\$a" in
        -o) prev="-o"; args+=("\$a") ;;
        -o*) out="\${a#-o}"; args+=("\$a") ;;
        -r|--relocatable) is_reloc=1; args+=("\$a") ;;
        -shared|-Bshareable) is_shared=1; args+=("\$a") ;;
        -static|-Bstatic|-dn|-non_shared) is_static=1; args+=("\$a") ;;
        -dynamic-linker|--dynamic-linker|-I) prev="-dynamic-linker"; args+=("\$a") ;;
        -dynamic-linker=/lib/ld-linux-aarch64.so.1|--dynamic-linker=/lib/ld-linux-aarch64.so.1)
            if [ "\${APT_OHOS_LD_RAW:-0}" != "1" ]; then
                args+=("--dynamic-linker=${TOOLCHAIN_DIR}/rt/lib/ld-linux-aarch64.so.1")
                override_interp=1
            else
                args+=("\$a")
            fi
            ;;
        *) args+=("\$a") ;;
    esac
done

if [ "\${APT_OHOS_LD_RAW:-0}" = "1" ] || [ "\$is_reloc" = "1" ]; then
    exec "\$real" "\${args[@]}"
fi

if [ "\$override_interp" = "1" ] && [ "\$is_shared" = "0" ] && [ "\$is_static" = "0" ]; then
    "\$real" -rpath "${BREW_GLIBC}/lib" "\${args[@]}"
    rc=\$?
else
    "\$real" "\${args[@]}"
    rc=\$?
fi

if [ "\$rc" = "0" ] && [ -f "\$out" ]; then
    "${CLI}" sign --force "\$out" >/dev/null 2>&1 || true
fi
exit "\$rc"
WRAPPER
    chmod 0755 "$ld_path"
}

install_ld_wrapper "$TOOLCHAIN_DIR/bin/ld.bfd"
install_ld_wrapper "$TOOLCHAIN_DIR/aarch64-unknown-linux-gnu/bin/ld.bfd"
if [[ -x "$TOOLCHAIN_DIR/bin/ld" && ! -L "$TOOLCHAIN_DIR/bin/ld" ]]; then
    install_ld_wrapper "$TOOLCHAIN_DIR/bin/ld"
fi
if [[ -x "$TOOLCHAIN_DIR/aarch64-unknown-linux-gnu/bin/ld" && ! -L "$TOOLCHAIN_DIR/aarch64-unknown-linux-gnu/bin/ld" ]]; then
    install_ld_wrapper "$TOOLCHAIN_DIR/aarch64-unknown-linux-gnu/bin/ld"
fi

# Verify GCC + ld + brew glibc actually compile and execute a Linux arm64 binary!
echo "==> Smoke-testing bootstrap aarch64-linux-gnu GCC on HongMeng Kernel..."
TEST_DIR="$(mktemp -d /tmp/gcc_smoke.XXXXXX)"
trap 'rm -rf "$TEST_DIR"' EXIT
cat > "$TEST_DIR/smoke.c" <<'EOF'
#include <stdio.h>
#include <gnu/libc-version.h>
int main(void) {
    printf("GCC_SMOKE_OK glibc=%s\n", gnu_get_libc_version());
    return 0;
}
EOF

"$TOOLCHAIN_DIR/bin/gcc" \
    -B"$BREW_GLIBC/lib/" \
    -isystem "$BREW_GLIBC/include" \
    -isystem "$BREW_HEADERS/include" \
    -L"$BREW_GLIBC/lib" \
    "$TEST_DIR/smoke.c" -o "$TEST_DIR/smoke"

"$TEST_DIR/smoke"
echo "==> Bootstrap toolchain ready at $TOOLCHAIN_DIR!"
