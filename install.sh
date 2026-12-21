#!/usr/bin/env bash
# ============================================================================
# apt-ohos One-Line Installer for HarmonyOS PC (Homebrew-style)
#
# Usage:
#   curl -fsSL https://apt.ohos.wiki/install.sh | bash
#   # or via GitHub direct:
#   curl -fsSL https://raw.githubusercontent.com/HanversionOvO/ohos-apt/main/install.sh | bash
#
# Environment overrides:
#   APT_OHOS_REPO         GitHub owner/repo (default: HanversionOvO/ohos-apt)
#   APT_OHOS_SITE_BASE    Website / CDN proxy base (default: https://apt.ohos.wiki)
#   APT_OHOS_VERSION      Release tag or "latest" (default: latest)
#   APT_OHOS_RELEASE_BASE Direct base URL for release assets
#   APT_OHOS_LOCAL_DIST   Local dist/ directory (offline/dev install)
#   APT_OHOS_BIN_DIR      Directory to install `apt-ohos` CLI/TUI
#   APT_OHOS_NO_TUI=1     Only install the CLI/TUI binary without launching TUI
# ============================================================================
set -euo pipefail

BOLD="\033[1m"
CYAN="\033[38;2;34;211;238m"
BLUE="\033[38;2;56;189;248m"
GREEN="\033[38;2;52;211;153m"
YELLOW="\033[38;2;251;191;36m"
RED="\033[38;2;251;113;133m"
DIM="\033[2m"
RESET="\033[0m"

info()  { printf "${BLUE}${BOLD}==>${RESET} ${BOLD}%s${RESET}\n" "$*"; }
ok()    { printf "${GREEN}${BOLD}  ✓${RESET} %s\n" "$*"; }
warn()  { printf "${YELLOW}${BOLD}  !${RESET} %s\n" "$*"; }
die()   { printf "${RED}${BOLD}ERROR:${RESET} %s\n" "$*" >&2; exit 1; }

printf "\n"
printf "${CYAN}${BOLD}  ╭──────────────────────────────────────────────────────────╮${RESET}\n"
printf "${CYAN}${BOLD}  │${RESET}  ${BOLD}◆ apt-ohos${RESET} — HarmonyOS PC Native Ubuntu 24.04 ARM64     ${CYAN}${BOLD}│${RESET}\n"
printf "${CYAN}${BOLD}  │${RESET}  ${DIM}Homebrew-style Installer · Bun Fullscreen TUI + Rust${RESET}    ${CYAN}${BOLD}│${RESET}\n"
printf "${CYAN}${BOLD}  ╰──────────────────────────────────────────────────────────╯${RESET}\n\n"

ARCH="$(uname -m)"
if [[ "$ARCH" != "aarch64" && "$ARCH" != "arm64" ]]; then
    die "仅支持 ARM64 (aarch64) 架构的 HarmonyOS PC，当前架构: $ARCH"
fi

HOME_DIR="${HOME:-/storage/Users/currentUser}"
if [[ -n "${APT_OHOS_BIN_DIR:-}" ]]; then
    BIN_DIR="$APT_OHOS_BIN_DIR"
elif [[ -d "$HOME_DIR/.harmonybrew/bin" ]]; then
    BIN_DIR="$HOME_DIR/.harmonybrew/bin"
else
    BIN_DIR="$HOME_DIR/.local/bin"
fi
mkdir -p "$BIN_DIR"

REPO="${APT_OHOS_REPO:-HanversionOvO/ohos-apt}"
SITE_BASE="${APT_OHOS_SITE_BASE:-https://apt.ohos.wiki}"
SITE_BASE="${SITE_BASE%/}"
VERSION="${APT_OHOS_VERSION:-latest}"
FALLBACK_RELEASE_BASE=""
if [[ -n "${APT_OHOS_RELEASE_BASE:-}" ]]; then
    RELEASE_BASE="${APT_OHOS_RELEASE_BASE%/}"
elif [[ "$VERSION" == "latest" ]]; then
    RELEASE_BASE="${SITE_BASE}/releases/latest/download"
    FALLBACK_RELEASE_BASE="https://github.com/${REPO}/releases/latest/download"
else
    RELEASE_BASE="${SITE_BASE}/releases/download/${VERSION}"
    FALLBACK_RELEASE_BASE="https://github.com/${REPO}/releases/download/${VERSION}"
fi

# Auto-detect local ./dist when running install.sh directly from a cloned repo
LOCAL_DIST="${APT_OHOS_LOCAL_DIST:-}"
if [[ -z "$LOCAL_DIST" && -n "${BASH_SOURCE[0]:-}" && -f "${BASH_SOURCE[0]}" ]]; then
    SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
    if [[ -f "$SCRIPT_DIR/dist/apt-ohos-engine-ohos-arm64" && -f "$SCRIPT_DIR/dist/apt-ohos-tui-ohos-arm64.tar.gz" ]]; then
        LOCAL_DIST="$SCRIPT_DIR/dist"
    fi
fi

TMP_DIR="$(mktemp -d /tmp/apt-ohos-install-XXXXXX)"
trap 'rm -rf "$TMP_DIR"' EXIT

fetch_asset() {
    local name="$1"
    local dst="$2"
    if [[ -n "$LOCAL_DIST" && -f "$LOCAL_DIST/$name" ]]; then
        cp -f "$LOCAL_DIST/$name" "$dst"
        ok "使用本地制品: $LOCAL_DIST/$name"
        return 0
    fi
    local url="${RELEASE_BASE}/${name}"
    info "下载 ${name} (${url})..."
    if curl -fL --retry 3 --connect-timeout 15 --progress-bar "$url" -o "$dst"; then
        return 0
    fi
    if [[ -n "$FALLBACK_RELEASE_BASE" ]]; then
        local fb="${FALLBACK_RELEASE_BASE}/${name}"
        warn "主源下载失败，尝试回退源: ${fb}"
        if curl -fL --retry 3 --connect-timeout 15 --progress-bar "$fb" -o "$dst"; then
            RELEASE_BASE="$FALLBACK_RELEASE_BASE"
            return 0
        fi
    fi
    die "下载失败: $url（可设置 APT_OHOS_RELEASE_BASE 或 APT_OHOS_LOCAL_DIST）"
}

info "正在获取 apt-ohos 交互式 TUI 与 Rust 核心引擎..."
fetch_asset "apt-ohos-engine-ohos-arm64" "$TMP_DIR/apt-ohos-engine"
fetch_asset "apt-ohos-tui-ohos-arm64.tar.gz" "$TMP_DIR/apt-ohos-tui.tar.gz"

info "正在安装命令到 ${BIN_DIR} ..."
tar -xzf "$TMP_DIR/apt-ohos-tui.tar.gz" -C "$TMP_DIR"
[[ -f "$TMP_DIR/apt-ohos" ]] || die "压缩包内未找到 apt-ohos 可执行文件"

install_bin() {
    local src="$1"
    local dst="$2"
    cp -f "$src" "${dst}.new"
    chmod 0755 "${dst}.new"
    if command -v selfsign >/dev/null 2>&1; then
        selfsign --force "${dst}.new" >/dev/null 2>&1 || true
    fi
    mv -f "${dst}.new" "$dst"
}

install_bin "$TMP_DIR/apt-ohos-engine" "$BIN_DIR/apt-ohos-engine"
install_bin "$TMP_DIR/apt-ohos" "$BIN_DIR/apt-ohos"
ok "已安装: $BIN_DIR/apt-ohos"
ok "已安装: $BIN_DIR/apt-ohos-engine"

# Ensure BIN_DIR is in ~/.zshrc so `apt-ohos` is globally available right away
ZSHRC="$HOME_DIR/.zshrc"
if [[ ! -f "$ZSHRC" ]] || ! grep -Fq "$BIN_DIR" "$ZSHRC" 2>/dev/null; then
    {
        printf '\n# apt-ohos CLI PATH\n'
        printf 'case ":$PATH:" in *":%s:"*) ;; *) export PATH="%s:$PATH" ;; esac\n' "$BIN_DIR" "$BIN_DIR"
    } >> "$ZSHRC"
    ok "已将 ${BIN_DIR} 写入 ${ZSHRC}"
fi

export PATH="$BIN_DIR:$PATH"
export APT_OHOS_RELEASE_BASE="$RELEASE_BASE"
{
    printf 'APT_OHOS_RELEASE_BASE=%s\n' "$RELEASE_BASE"
    if [[ -n "$LOCAL_DIST" ]]; then
        printf 'APT_OHOS_LOCAL_DIST=%s\n' "$LOCAL_DIST"
    fi
} > "$HOME_DIR/.apt-ohos-source"
if [[ -n "$LOCAL_DIST" ]]; then
    export APT_OHOS_LOCAL_DIST="$LOCAL_DIST"
fi

printf "\n"
ok "apt-ohos 引导程序准备完成！"

if [[ "${APT_OHOS_NO_TUI:-0}" == "1" ]]; then
    info "已设置 APT_OHOS_NO_TUI=1，请随时运行 \`apt-ohos\` 启动交互式界面。"
    exit 0
fi

# Launch interactive fullscreen TUI (attach /dev/tty cleanly when piped via curl | bash)
if [[ -t 0 && -t 1 ]]; then
    exec "$BIN_DIR/apt-ohos" "$@"
elif [[ -r /dev/tty && -w /dev/tty ]]; then
    exec "$BIN_DIR/apt-ohos" "$@" </dev/tty >/dev/tty 2>/dev/tty
else
    warn "当前会话未检测到交互式 TTY，已跳过自动打开 TUI。"
    info "请在终端中运行: apt-ohos"
    info "或使用非交互安装: apt-ohos install --yes"
fi
