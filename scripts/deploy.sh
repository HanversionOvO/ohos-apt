#!/usr/bin/env bash
set -euo pipefail

# Deploy a complete Ubuntu 24.04 (noble, arm64) apt-ohos instance into ROOT
# (default: /opt/apt-ohos).

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

ROOT="${1:-/opt/apt-ohos}"
MIRROR="${APT_OHOS_MIRROR:-https://mirrors.tuna.tsinghua.edu.cn/ubuntu-ports}"

CACHE_DIR="${APT_OHOS_CACHE_DIR:-/tmp/apt-ohos-cache}"
BUILD_ROOT="${APT_OHOS_BUILD_DIR:-/tmp/apt-ohos-build}"
GLIBC_OUT="$BUILD_ROOT/glibc-out"
DPKG_BIN="$BUILD_ROOT/dpkg-out/dpkg"
CLI_BIN="$PROJECT_DIR/cli/apt-ohos"
STATIC_RT="$PROJECT_DIR/static-rt/ld-static-apt-ohos.so"
UBUNTU_TAR="$CACHE_DIR/ubuntu-base-24.04.5-base-arm64.tar.gz"

# Strip trailing slash
ROOT="${ROOT%/}"
if [[ -z "$ROOT" || "$ROOT" != /* ]]; then
    echo "ERROR: ROOT must be an absolute non-root path (got: '$ROOT')" >&2
    exit 1
fi

for req in "$CLI_BIN" "$STATIC_RT" "$GLIBC_OUT/lib64/libc.so.6" "$GLIBC_OUT/lib/ld-linux-aarch64.so.1" "$GLIBC_OUT/sbin/ldconfig" "$DPKG_BIN"; do
    if [[ ! -e "$req" ]]; then
        echo "ERROR: Missing build artifact: $req" >&2
        exit 1
    fi
done

if [[ ! -f "$UBUNTU_TAR" ]]; then
    mkdir -p "$CACHE_DIR"
    echo "==> Downloading ubuntu-base-24.04.5-base-arm64.tar.gz..."
    curl -fL --retry 3 \
        "https://cdimage.ubuntu.com/ubuntu-base/releases/24.04/release/ubuntu-base-24.04.5-base-arm64.tar.gz" \
        -o "${UBUNTU_TAR}.part"
    mv "${UBUNTU_TAR}.part" "$UBUNTU_TAR"
fi

echo "==> Deploying Ubuntu 24.04 arm64 rootfs to $ROOT..."
if [[ -d "$ROOT" ]]; then
    echo "    Cleaning existing $ROOT..."
    rm -rf "$ROOT"
fi
mkdir -p "$ROOT"

tar --no-same-owner --no-same-permissions -xzf "$UBUNTU_TAR" -C "$ROOT"
mkdir -p "$ROOT/tmp" "$ROOT/dev/shm" "$ROOT/run/empty-pci" "$ROOT/root/.config" "$ROOT/root/.cache" "$ROOT/root/.local/share/applications" "$ROOT/home" "$ROOT/opt" "$ROOT/rt/lib" "$ROOT/rt/sbin" "$ROOT/rt/bin" "$ROOT/usr/libexec"
chmod 1777 "$ROOT/tmp" "$ROOT/dev/shm" 2>/dev/null || chmod 0777 "$ROOT/tmp" "$ROOT/dev/shm"
chmod 0555 "$ROOT/run/empty-pci"

echo "==> Installing apt-ohos patched glibc 2.39 runtime into $ROOT/rt/..."
cp -a "$GLIBC_OUT/lib64/"* "$ROOT/rt/lib/"
cp -a "$GLIBC_OUT/lib/ld-linux-aarch64.so.1" "$ROOT/rt/lib/ld-linux-aarch64.so.1"
cp -f "$STATIC_RT" "$ROOT/rt/lib/ld-static-apt-ohos.so"
chmod 0755 "$ROOT/rt/lib/ld-static-apt-ohos.so"
cp -f "$GLIBC_OUT/sbin/ldconfig" "$ROOT/rt/sbin/ldconfig"
chmod 0755 "$ROOT/rt/sbin/ldconfig"

# Replace Ubuntu's unpatched ldconfig & glibc core libs so no binary ever binds
# against unpatched upstream glibc (which triggers SIGSYS/mmap failures on OHOS).
cp -f "$GLIBC_OUT/sbin/ldconfig" "$ROOT/usr/sbin/ldconfig"
cp -f "$GLIBC_OUT/sbin/ldconfig" "$ROOT/usr/sbin/ldconfig.real"
chmod 0755 "$ROOT/usr/sbin/ldconfig" "$ROOT/usr/sbin/ldconfig.real"

# Also copy gconv modules from our glibc build so iconv works cleanly
if [[ -d "$GLIBC_OUT/usr/lib/gconv" ]]; then
    mkdir -p "$ROOT/usr/lib/gconv"
    cp -a "$GLIBC_OUT/usr/lib/gconv/"* "$ROOT/usr/lib/gconv/"
fi

MULTIARCH_LIB="$ROOT/usr/lib/aarch64-linux-gnu"
mkdir -p "$MULTIARCH_LIB"
for lib in \
    ld-linux-aarch64.so.1 \
    libc.so.6 \
    libm.so.6 \
    libdl.so.2 \
    libpthread.so.0 \
    librt.so.1 \
    libresolv.so.2 \
    libanl.so.1 \
    libBrokenLocale.so.1 \
    libnsl.so.1 \
    libutil.so.1 \
    libmvec.so.1 \
    libnss_compat.so.2 \
    libnss_dns.so.2 \
    libnss_files.so.2 \
    libnss_hesiod.so.2; do
    if [[ -e "$ROOT/rt/lib/$lib" ]]; then
        rm -f "$MULTIARCH_LIB/$lib"
        ln -s "../../../rt/lib/$lib" "$MULTIARCH_LIB/$lib"
    fi
done

# Ensure /lib/ld-linux-aarch64.so.1 inside rootfs points to rt/lib
if [[ -d "$ROOT/usr/lib" ]]; then
    rm -f "$ROOT/usr/lib/ld-linux-aarch64.so.1"
    ln -s "../../rt/lib/ld-linux-aarch64.so.1" "$ROOT/usr/lib/ld-linux-aarch64.so.1"
fi

# Prioritize rt/lib in ld.so.conf.d
mkdir -p "$ROOT/etc/ld.so.conf.d"
cat > "$ROOT/etc/ld.so.conf.d/00-apt-ohos-rt.conf" <<EOF
$ROOT/rt/lib
EOF

echo "==> Installing hooked dpkg & native apt-ohos CLI..."
rm -f "$ROOT/usr/bin/dpkg"
cp -f "$DPKG_BIN" "$ROOT/usr/bin/dpkg"
chmod 0755 "$ROOT/usr/bin/dpkg"

cp -f "$CLI_BIN" "$ROOT/usr/libexec/apt-ohos"
chmod 0755 "$ROOT/usr/libexec/apt-ohos"
ln -sfn "../../usr/libexec/apt-ohos" "$ROOT/rt/bin/apt-ohos-core"

echo "==> Installing rootfs overlays (policy-rc.d, systemctl stub, apt config, DNS, mirror)..."
cp -f "$PROJECT_DIR/rootfs-overlay/usr/sbin/policy-rc.d" "$ROOT/usr/sbin/policy-rc.d"
chmod 0755 "$ROOT/usr/sbin/policy-rc.d"
cp -f "$PROJECT_DIR/rootfs-overlay/usr/bin/systemctl" "$ROOT/usr/bin/systemctl"
chmod 0755 "$ROOT/usr/bin/systemctl"
cp -f "$PROJECT_DIR/rootfs-overlay/usr/bin/systemctl" "$ROOT/usr/libexec/apt-ohos-systemctl"
chmod 0755 "$ROOT/usr/libexec/apt-ohos-systemctl"
mkdir -p "$ROOT/usr/local/bin"
cp -f "$PROJECT_DIR/rootfs-overlay/usr/local/bin/sudo" "$ROOT/usr/local/bin/sudo"
chmod 0755 "$ROOT/usr/local/bin/sudo"
cp -f "$PROJECT_DIR/rootfs-overlay/usr/local/bin/apt-ohos-shell" "$ROOT/usr/local/bin/apt-ohos-shell"
chmod 0755 "$ROOT/usr/local/bin/apt-ohos-shell"
cp -f "$PROJECT_DIR/rootfs-overlay/usr/libexec/apt-ohos-post-dpkg" \
    "$ROOT/usr/libexec/apt-ohos-post-dpkg"
chmod 0755 "$ROOT/usr/libexec/apt-ohos-post-dpkg"
cp -f "$PROJECT_DIR/rootfs-overlay/usr/libexec/apt-ohos-gui-start" \
    "$ROOT/usr/libexec/apt-ohos-gui-start"
chmod 0755 "$ROOT/usr/libexec/apt-ohos-gui-start"
cp -f "$PROJECT_DIR/rootfs-overlay/usr/libexec/apt-ohos-gpu-start" \
    "$ROOT/usr/libexec/apt-ohos-gpu-start"
chmod 0755 "$ROOT/usr/libexec/apt-ohos-gpu-start"
mkdir -p "$ROOT/etc/systemd/system"
cp -f "$PROJECT_DIR/rootfs-overlay/etc/systemd/system/apt-ohos-gui.service" \
    "$ROOT/etc/systemd/system/apt-ohos-gui.service"
chmod 0644 "$ROOT/etc/systemd/system/apt-ohos-gui.service"
cp -f "$PROJECT_DIR/rootfs-overlay/etc/systemd/system/apt-ohos-gpu.service" \
    "$ROOT/etc/systemd/system/apt-ohos-gpu.service"
chmod 0644 "$ROOT/etc/systemd/system/apt-ohos-gpu.service"
if [[ -x "$BUILD_ROOT/virgl-out/virgl_test_server" ]]; then
    cp -f "$BUILD_ROOT/virgl-out/virgl_test_server" "$ROOT/rt/bin/virgl_test_server"
    chmod 0755 "$ROOT/rt/bin/virgl_test_server"
fi
if [[ -x "$PROJECT_DIR/wm-bridge/apt-ohos-wm-bridge" ]]; then
    cp -f "$PROJECT_DIR/wm-bridge/apt-ohos-wm-bridge" "$ROOT/usr/libexec/apt-ohos-wm-bridge"
    chmod 0755 "$ROOT/usr/libexec/apt-ohos-wm-bridge"
fi
mkdir -p "$ROOT/etc/apt/apt.conf.d"
cp -f "$PROJECT_DIR/rootfs-overlay/etc/apt/apt.conf.d/99apt-ohos.conf" \
    "$ROOT/etc/apt/apt.conf.d/99apt-ohos.conf"
chmod 0644 "$ROOT/etc/apt/apt.conf.d/99apt-ohos.conf"

# Live DNS passthrough to HarmonyOS /system/etc/resolv.conf
rm -f "$ROOT/etc/resolv.conf"
ln -s "/system/etc/resolv.conf" "$ROOT/etc/resolv.conf"
cat > "$ROOT/etc/hosts" <<'EOF'
127.0.0.1 localhost
::1       localhost ip6-localhost ip6-loopback
EOF

# Ensure valid 32-hex-char /etc/machine-id (required by D-Bus, Chrome/Chromium, fontconfig/systemd libs)
if [[ ! -s "$ROOT/etc/machine-id" ]]; then
    od -An -tx1 -N16 /dev/urandom | tr -d ' \n' > "$ROOT/etc/machine-id"
    printf '\n' >> "$ROOT/etc/machine-id"
    chmod 0644 "$ROOT/etc/machine-id"
fi

# Bootstrap TLS root CA certificates from HarmonyOS host so HTTPS APT mirrors
# work out of the box before Ubuntu's ca-certificates package is installed.
# (ca-certificates regenerates this file in postinst with no dpkg file conflict.)
if [[ ! -s "$ROOT/etc/ssl/certs/ca-certificates.crt" && -r "/system/etc/ssl/certs/cacert.pem" ]]; then
    mkdir -p "$ROOT/etc/ssl/certs"
    cp -f "/system/etc/ssl/certs/cacert.pem" "$ROOT/etc/ssl/certs/ca-certificates.crt"
    chmod 0644 "$ROOT/etc/ssl/certs/ca-certificates.crt"
fi

# Configure Ubuntu 24.04 noble arm64 mirror (HTTPS enabled via bootstrapped CA bundle)
mkdir -p "$ROOT/etc/apt/sources.list.d"
rm -f "$ROOT/etc/apt/sources.list"
cat > "$ROOT/etc/apt/sources.list.d/ubuntu.sources" <<EOF
Types: deb
URIs: $MIRROR
Suites: noble noble-updates noble-backports noble-security
Components: main universe restricted multiverse
Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg
EOF

echo "==> Relocating & self-signing entire rootfs tree (ELFs, shebangs, symlinks, glibc root slot)..."
# Relocate rt/ first (stamps root placeholder into libc.so.6, ld.so, ldconfig + signs them),
# then usr/, etc/, var/ (usr-merged /bin, /sbin, /lib are relative symlinks to usr/*).
"$CLI_BIN" relocate --root "$ROOT" "$ROOT/rt" "$ROOT/usr" "$ROOT/etc" "$ROOT/var"

echo "==> Generating initial /etc/ld.so.cache inside $ROOT..."
"$ROOT/rt/sbin/ldconfig"

echo "==> Holding core patched packages (libc-bin, dpkg)..."
# Note: libc6 is intentionally NOT held so libc6-dev/gcc/build-essential can
# upgrade across Ubuntu 24.04 point releases; patched glibc lives in $ROOT/rt/lib
# and is protected by 00-apt-ohos-rt.conf + /usr/libexec/apt-ohos-post-dpkg.
printf "libc-bin hold\ndpkg hold\n" | "$ROOT/usr/bin/dpkg" --set-selections

# Copy alacritty terminfo from Harmonybrew if available (ubuntu-base only ships ncurses-base)
BREW_PREFIX="${HOMEBREW_PREFIX:-/storage/Users/currentUser/.harmonybrew}"
if [[ -d "$BREW_PREFIX/share/terminfo/a" ]]; then
    mkdir -p "$ROOT/usr/share/terminfo/a"
    cp -f "$BREW_PREFIX/share/terminfo/a/alacritty"* "$ROOT/usr/share/terminfo/a/" 2>/dev/null || true
fi

echo "==> Writing $ROOT/env.sh..."
cat > "$ROOT/env.sh" <<EOF
# Source this file to activate the apt-ohos Ubuntu 24.04 arm64 environment:
#   source $ROOT/env.sh
# Or run \`$ROOT/usr/local/bin/apt-ohos-shell\` to enter a full Ubuntu bash session
# with a unified /tmp view and bash-completion.
export APT_OHOS_ROOT="$ROOT"
case ":\$PATH:" in
    *":$ROOT/usr/local/bin:"*) ;;
    *) export PATH="$ROOT/usr/local/sbin:$ROOT/usr/local/bin:$ROOT/usr/sbin:$ROOT/usr/bin:$ROOT/sbin:$ROOT/bin:$ROOT/rt/bin:\$PATH" ;;
esac
# Unified hmfs TMPDIR (prevents GNU make jobserver mkfifo EPERM on hmdfs \$HOME
# and keeps host + Ubuntu tools sharing the same temp directory).
export TMPDIR="$ROOT/tmp"
# Export TLS CA paths so dynamic Go/Python/Node/curl tools always find Ubuntu CA certs.
export SSL_CERT_FILE="$ROOT/etc/ssl/certs/ca-certificates.crt"
export SSL_CERT_DIR="$ROOT/etc/ssl/certs"
export REQUESTS_CA_BUNDLE="$ROOT/etc/ssl/certs/ca-certificates.crt"
export CURL_CA_BUNDLE="$ROOT/etc/ssl/certs/ca-certificates.crt"
export NODE_EXTRA_CA_CERTS="$ROOT/etc/ssl/certs/ca-certificates.crt"
# Use C.UTF-8 unless the requested locale is actually installed inside Ubuntu
# (prevents perl locale warnings and CJK/UTF-8 terminal width corruption).
if [ -z "\${LANG:-}" ] || ! "$ROOT/usr/bin/locale" -a 2>/dev/null | grep -iq "^\${LANG%%.*}\.utf8\$"; then
    export LANG="C.UTF-8"
fi
export TERMINFO_DIRS="$ROOT/usr/share/terminfo:$BREW_PREFIX/share/terminfo"
# Default X11 display (started via `systemctl start apt-ohos-gui`) & native HiDPI env
export DISPLAY="\${DISPLAY:-:1}"
# Keep XDG dirs on native hmfs (/root -> $ROOT/root, supports Unix sockets/symlinks/flock)
# instead of HarmonyOS terminal sandbox (/data/storage/el2/base/haps/*) or hmdfs (/storage/Users/*).
case "\${XDG_CONFIG_HOME:-}" in
    ""|/data/storage/el2/base/haps/*|/storage/Users/*) export XDG_CONFIG_HOME="/root/.config" ;;
esac
case "\${XDG_CACHE_HOME:-}" in
    ""|/data/storage/el2/base/haps/*|/storage/Users/*) export XDG_CACHE_HOME="/root/.cache" ;;
esac
case "\${XDG_DATA_HOME:-}" in
    ""|/data/storage/el2/base/haps/*|/storage/Users/*) export XDG_DATA_HOME="/root/.local/share" ;;
esac
export XDG_RUNTIME_DIR="\${XDG_RUNTIME_DIR:-/run/apt-ohos-xdg}"
mkdir -p "\$XDG_RUNTIME_DIR" /root/.config /root/.cache /root/.local/share/applications 2>/dev/null || true
export DBUS_SESSION_BUS_ADDRESS="\${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/apt-ohos-xdg/bus}"
export QTWEBENGINE_DISABLE_SANDBOX="1"
export WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS="\${WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS:-1}"
# Enable FUSE-less AppImage extraction (HarmonyOS has no /dev/fuse or UserNS mount)
export APPIMAGE_EXTRACT_AND_RUN="\${APPIMAGE_EXTRACT_AND_RUN:-1}"
export XCURSOR_THEME="\${XCURSOR_THEME:-Adwaita}"
export XCURSOR_SIZE="\${XCURSOR_SIZE:-36}"
# Single source of truth for 2x HiDPI: Xtigervnc -dpi 192 + Xft.dpi: 192.
# Do NOT stack GDK_SCALE=2 or QT_SCALE_FACTOR=2 on top of 192 DPI (causes 4x double-scaling!).
unset GDK_SCALE GDK_DPI_SCALE QT_SCALE_FACTOR 2>/dev/null || true
export QT_AUTO_SCREEN_SCALE_FACTOR="\${QT_AUTO_SCREEN_SCALE_FACTOR:-1}"
# Auto-enable Maleoon 916 hardware GPU bridge (virpipe) whenever virgl_test_server is installed
if [ -z "\${GALLIUM_DRIVER:-}" ] && [ -x "$ROOT/rt/bin/virgl_test_server" ]; then
    export GALLIUM_DRIVER="virpipe"
fi
# In HarmonyOS native zsh, auto-prepare external Linux ELFs & Type 2 AppImages before execve
if [ -n "\${ZSH_VERSION:-}" ]; then
    eval '
    _apt_ohos_zsh_preexec() {
        local _ao_w _ao_cmd=""
        for _ao_w in \${(z)1}; do
            case "\$_ao_w" in
                [A-Za-z_][A-Za-z0-9_]*=*) continue ;;
                *) _ao_cmd="\${(Q)_ao_w}"; break ;;
            esac
        done
        case "\$_ao_cmd" in
            */*)
                case "\$_ao_cmd" in
                    "~"/*) _ao_cmd="\${HOME}\${_ao_cmd#\\~}" ;;
                esac
                if [ -f "\$_ao_cmd" ] && [ -x "$ROOT/usr/libexec/apt-ohos" ]; then
                    "$ROOT/usr/libexec/apt-ohos" prepare --virtual --follow "\$_ao_cmd" 2>/dev/null || true
                fi
                ;;
        esac
    }
    (( \${preexec_functions[(I)_apt_ohos_zsh_preexec]} )) || preexec_functions+=(_apt_ohos_zsh_preexec)
    '
fi
EOF

echo "==> Deployment complete!"
echo "    Activate with: source $ROOT/env.sh"
echo "    Then run:      apt update && apt install -y tree"
