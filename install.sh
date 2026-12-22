#!/bin/sh
# ============================================================================
# apt-ohos One-Line Installer for HarmonyOS PC (Pure POSIX sh)
#
# Usage:
#   curl -fsSL https://apt.ohos.wiki/install.sh | sh
#   # or direct from GitCode (China) / GitHub:
#   curl -fsSL https://gitcode.com/MikannQAQ/ohos-apt/releases/download/v1.0.0/install.sh | sh
#   curl -fsSL https://raw.githubusercontent.com/HanversionOvO/ohos-apt/main/install.sh | sh
#
# Environment overrides:
#   APT_OHOS_SOURCE        auto | gitcode | github (default: auto latency probe)
#   APT_OHOS_VERSION       Release tag (default: v1.0.0)
#   APT_OHOS_REPO          GitHub owner/repo (default: HanversionOvO/ohos-apt)
#   APT_OHOS_GITCODE_REPO  GitCode owner/repo (default: MikannQAQ/ohos-apt)
#   APT_OHOS_SITE_BASE     Website base (default: https://apt.ohos.wiki)
#   APT_OHOS_RELEASE_BASE  Direct base URL for release assets (skips auto-probe)
#   APT_OHOS_LOCAL_DIST    Local dist/ directory (offline/dev install)
#   APT_OHOS_BIN_DIR       Directory to install `apt-ohos` CLI/TUI
#   APT_OHOS_NO_TUI=1      Only install the CLI/TUI binary without launching TUI
# ============================================================================
set -eu

BOLD='\033[1m'
CYAN='\033[38;2;34;211;238m'
BLUE='\033[38;2;56;189;248m'
GREEN='\033[38;2;52;211;153m'
YELLOW='\033[38;2;251;191;36m'
RED='\033[38;2;251;113;133m'
DIM='\033[2m'
RESET='\033[0m'

info()  { printf "${BLUE}${BOLD}==>${RESET} ${BOLD}%s${RESET}\n" "$*"; }
ok()    { printf "${GREEN}${BOLD}  ✓${RESET} %s\n" "$*"; }
warn()  { printf "${YELLOW}${BOLD}  !${RESET} %s\n" "$*"; }
die()   { printf "${RED}${BOLD}ERROR:${RESET} %s\n" "$*" >&2; exit 1; }

printf "\n"
printf "${CYAN}${BOLD}  ╭──────────────────────────────────────────────────────────╮${RESET}\n"
printf "${CYAN}${BOLD}  │${RESET}  ${BOLD}◆ apt-ohos${RESET} — HarmonyOS PC Native APT Package Manager     ${CYAN}${BOLD}│${RESET}\n"
printf "${CYAN}${BOLD}  │${RESET}  ${DIM}Homebrew-style Installer · Bun Fullscreen TUI + Rust${RESET}    ${CYAN}${BOLD}│${RESET}\n"
printf "${CYAN}${BOLD}  ╰──────────────────────────────────────────────────────────╯${RESET}\n\n"

ARCH="$(uname -m)"
if [ "$ARCH" != "aarch64" ] && [ "$ARCH" != "arm64" ]; then
    die "仅支持 ARM64 (aarch64) 架构的 HarmonyOS PC，当前架构: $ARCH"
fi

HOME_DIR="${HOME:-/storage/Users/currentUser}"
if [ -n "${APT_OHOS_BIN_DIR:-}" ]; then
    BIN_DIR="$APT_OHOS_BIN_DIR"
elif [ -d "$HOME_DIR/.harmonybrew/bin" ]; then
    BIN_DIR="$HOME_DIR/.harmonybrew/bin"
else
    BIN_DIR="$HOME_DIR/.local/bin"
fi
mkdir -p "$BIN_DIR"

GITHUB_REPO="${APT_OHOS_REPO:-HanversionOvO/ohos-apt}"
GITCODE_REPO="${APT_OHOS_GITCODE_REPO:-MikannQAQ/ohos-apt}"
SITE_BASE="${APT_OHOS_SITE_BASE:-https://apt.ohos.wiki}"
SITE_BASE="${SITE_BASE%/}"
DEFAULT_VERSION="v1.0.0"

# Dynamically resolve latest release tag from version.json (pure POSIX sh)
resolve_latest_version() {
    for _v_url in \
        "${SITE_BASE}/version.json" \
        "https://raw.githubusercontent.com/${GITHUB_REPO}/main/website/version.json"; do
        _v_json="$(curl -fsSL --connect-timeout 2 --max-time 4 "$_v_url" 2>/dev/null || true)"
        if [ -n "$_v_json" ]; then
            _v_tag="$(printf '%s\n' "$_v_json" | sed -n 's/.*"version"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' | head -n 1)"
            if [ -n "$_v_tag" ]; then
                printf '%s\n' "$_v_tag"
                return 0
            fi
        fi
    done
    printf '%s\n' "$DEFAULT_VERSION"
}

VERSION="${APT_OHOS_VERSION:-latest}"
if [ "$VERSION" = "latest" ]; then
    VERSION="$(resolve_latest_version)"
fi
SOURCE_PREF="${APT_OHOS_SOURCE:-auto}"

GITCODE_BASE="https://gitcode.com/${GITCODE_REPO}/releases/download/${VERSION}"
GITHUB_BASE="https://github.com/${GITHUB_REPO}/releases/download/${VERSION}"
SITE_REL_BASE="${SITE_BASE}/releases/download/${VERSION}"

# Auto-detect local ./dist when running install.sh directly from a cloned repo
LOCAL_DIST="${APT_OHOS_LOCAL_DIST:-}"
if [ -z "$LOCAL_DIST" ]; then
    case "${0:-}" in
        */install.sh|install.sh)
            if [ -f "$0" ]; then
                SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
                if [ -f "$SCRIPT_DIR/dist/apt-ohos-engine-ohos-arm64" ] && [ -f "$SCRIPT_DIR/dist/apt-ohos-tui-ohos-arm64.tar.gz" ]; then
                    LOCAL_DIST="$SCRIPT_DIR/dist"
                fi
            fi
            ;;
    esac
fi

TMP_DIR="$(mktemp -d /tmp/apt-ohos-install-XXXXXX)"
trap 'rm -rf "$TMP_DIR"' 0

# Convert decimal seconds (e.g. "0.417153" or "1.05") to integer milliseconds in pure POSIX sh
secs_to_ms() {
    _raw="$1"
    _sec="${_raw%%.*}"
    [ -n "$_sec" ] || _sec="0"
    case "$_raw" in
        *.*) _frac="${_raw#*.}000" ;;
        *)   _frac="000" ;;
    esac
    # Extract first 3 digits of fractional part without relying on awk/bc
    _d1="${_frac%"${_frac#?}"}"; _r1="${_frac#?}"
    _d2="${_r1%"${_r1#?}"}";     _r2="${_r1#?}"
    _d3="${_r2%"${_r2#?}"}"
    # Strip leading zeros safely to avoid octal interpretation in $((...))
    _sec="${_sec#0}"; [ -n "$_sec" ] || _sec="0"
    _ms_str="${_d1}${_d2}${_d3}"
    while [ "${#_ms_str}" -gt 1 ] && [ "${_ms_str#0}" != "$_ms_str" ]; do
        _ms_str="${_ms_str#0}"
    done
    printf '%s\n' "$(( _sec * 1000 + _ms_str ))"
}

# Probe a release base by fetching SHA256SUMS and validating real content (reject HTML error pages)
probe_origin() {
    _p_base="$1"
    _p_out="$2"
    _p_body="${_p_out}.body"
    if _p_t="$(curl -fsSL --connect-timeout 3 --max-time 5 -o "$_p_body" -w '%{time_total}' "${_p_base}/SHA256SUMS" 2>/dev/null)" \
       && grep -q "apt-ohos-engine-ohos-arm64" "$_p_body" 2>/dev/null; then
        secs_to_ms "$_p_t" > "$_p_out"
    else
        printf '999999\n' > "$_p_out"
    fi
}

RELEASE_BASE=""
FALLBACK_LIST=""

if [ -n "$LOCAL_DIST" ]; then
    RELEASE_BASE="$GITCODE_BASE"
    FALLBACK_LIST="$GITHUB_BASE $SITE_REL_BASE"
elif [ -n "${APT_OHOS_RELEASE_BASE:-}" ]; then
    RELEASE_BASE="${APT_OHOS_RELEASE_BASE%/}"
    FALLBACK_LIST="$GITCODE_BASE $GITHUB_BASE $SITE_REL_BASE"
elif [ "$SOURCE_PREF" = "gitcode" ]; then
    RELEASE_BASE="$GITCODE_BASE"
    FALLBACK_LIST="$GITHUB_BASE $SITE_REL_BASE"
    info "使用指定线路: GitCode (${GITCODE_REPO})"
elif [ "$SOURCE_PREF" = "github" ]; then
    RELEASE_BASE="$GITHUB_BASE"
    FALLBACK_LIST="$GITCODE_BASE $SITE_REL_BASE"
    info "使用指定线路: GitHub (${GITHUB_REPO})"
else
    info "正在并行检测 GitCode / GitHub 下载线路..."
    probe_origin "$GITCODE_BASE" "$TMP_DIR/probe_gitcode" &
    PID_GC=$!
    probe_origin "$GITHUB_BASE" "$TMP_DIR/probe_github" &
    PID_GH=$!
    wait "$PID_GC" 2>/dev/null || true
    wait "$PID_GH" 2>/dev/null || true

    GC_MS="$(cat "$TMP_DIR/probe_gitcode" 2>/dev/null || echo 999999)"
    GH_MS="$(cat "$TMP_DIR/probe_github" 2>/dev/null || echo 999999)"

    if [ "$GC_MS" -lt 999999 ] && { [ "$GH_MS" -ge 999999 ] || [ "$GC_MS" -le "$GH_MS" ]; }; then
        RELEASE_BASE="$GITCODE_BASE"
        FALLBACK_LIST="$GITHUB_BASE $SITE_REL_BASE"
        if [ "$GH_MS" -lt 999999 ]; then
            ok "优选线路: GitCode (${GC_MS}ms)  [备选 GitHub: ${GH_MS}ms]"
        else
            ok "优选线路: GitCode (${GC_MS}ms)  [GitHub 不可达]"
        fi
    elif [ "$GH_MS" -lt 999999 ]; then
        RELEASE_BASE="$GITHUB_BASE"
        FALLBACK_LIST="$GITCODE_BASE $SITE_REL_BASE"
        if [ "$GC_MS" -lt 999999 ]; then
            ok "优选线路: GitHub (${GH_MS}ms)  [备选 GitCode: ${GC_MS}ms]"
        else
            ok "优选线路: GitHub (${GH_MS}ms)  [GitCode 不可达]"
        fi
    else
        RELEASE_BASE="$SITE_REL_BASE"
        FALLBACK_LIST="$GITCODE_BASE $GITHUB_BASE"
        warn "直连测速均超时，回退至官网线路: ${SITE_REL_BASE}"
    fi
fi

fetch_asset() {
    _f_name="$1"
    _f_dst="$2"
    if [ -n "$LOCAL_DIST" ] && [ -f "$LOCAL_DIST/$_f_name" ]; then
        cp -f "$LOCAL_DIST/$_f_name" "$_f_dst"
        ok "使用本地制品: $LOCAL_DIST/$_f_name"
        return 0
    fi

    _f_tried=0
    for _f_base in $RELEASE_BASE $FALLBACK_LIST; do
        if [ "$_f_tried" -gt 0 ] && [ "$_f_base" = "$RELEASE_BASE" ]; then
            continue
        fi
        _f_url="${_f_base}/${_f_name}"
        if [ "$_f_tried" -eq 0 ]; then
            info "下载 ${_f_name} (${_f_url})..."
        else
            warn "切换备选线路下载: ${_f_url}"
        fi
        if curl -fL --retry 2 --connect-timeout 15 --progress-bar "$_f_url" -o "$_f_dst"; then
            RELEASE_BASE="$_f_base"
            return 0
        fi
        _f_tried=$(( _f_tried + 1 ))
    done
    die "所有线路均下载失败: ${_f_name}（可设置 APT_OHOS_SOURCE=gitcode|github 或 APT_OHOS_LOCAL_DIST）"
}

info "正在获取 apt-ohos 交互式 TUI 与 Rust 核心引擎..."
fetch_asset "apt-ohos-engine-ohos-arm64" "$TMP_DIR/apt-ohos-engine"
fetch_asset "apt-ohos-tui-ohos-arm64.tar.gz" "$TMP_DIR/apt-ohos-tui.tar.gz"

info "正在安装命令到 ${BIN_DIR} ..."
tar -xzf "$TMP_DIR/apt-ohos-tui.tar.gz" -C "$TMP_DIR"
[ -f "$TMP_DIR/apt-ohos" ] || die "压缩包内未找到 apt-ohos 可执行文件"

install_bin() {
    _i_src="$1"
    _i_dst="$2"
    cp -f "$_i_src" "${_i_dst}.new"
    chmod 0755 "${_i_dst}.new"
    # Release binaries are already self-signed before SHA256SUMS/version.json generation.
    # Only re-sign if execution check fails so local SHA-256 matches version.json.
    if ! "${_i_dst}.new" --help >/dev/null 2>&1 && ! "${_i_dst}.new" --version >/dev/null 2>&1; then
        if command -v selfsign >/dev/null 2>&1; then
            selfsign --force "${_i_dst}.new" >/dev/null 2>&1 || true
        fi
    fi
    mv -f "${_i_dst}.new" "$_i_dst"
}

install_bin "$TMP_DIR/apt-ohos-engine" "$BIN_DIR/apt-ohos-engine"
install_bin "$TMP_DIR/apt-ohos" "$BIN_DIR/apt-ohos"
ok "已安装: $BIN_DIR/apt-ohos"
ok "已安装: $BIN_DIR/apt-ohos-engine"

# Ensure BIN_DIR is in ~/.zshrc inside managed markers so `apt-ohos` is available right away
# (never injects Linux PATH or env.sh into host zsh; full takeover is managed by `apt-ohos activate`)
ZSHRC="$HOME_DIR/.zshrc"
if [ ! -f "$ZSHRC" ] || ! grep -Fq "$BIN_DIR" "$ZSHRC" 2>/dev/null; then
    {
        printf '\n# >>> apt-ohos >>>\n'
        printf 'case ":$PATH:" in\n    *":%s:"*) ;;\n    *) export PATH="%s:$PATH" ;;\nesac\n' "$BIN_DIR" "$BIN_DIR"
        printf '# <<< apt-ohos <<<\n'
    } >> "$ZSHRC"
    ok "已将 ${BIN_DIR} 写入 ${ZSHRC}"
fi

FALLBACK_JOINED=""
for _fb in $FALLBACK_LIST; do
    if [ -n "$_fb" ] && [ "$_fb" != "$RELEASE_BASE" ]; then
        if [ -n "$FALLBACK_JOINED" ]; then
            FALLBACK_JOINED="${FALLBACK_JOINED},${_fb}"
        else
            FALLBACK_JOINED="$_fb"
        fi
    fi
done

export PATH="$BIN_DIR:$PATH"
export APT_OHOS_RELEASE_BASE="$RELEASE_BASE"
export APT_OHOS_FALLBACK_BASES="$FALLBACK_JOINED"
{
    printf 'APT_OHOS_RELEASE_BASE=%s\n' "$RELEASE_BASE"
    printf 'APT_OHOS_FALLBACK_BASES=%s\n' "$FALLBACK_JOINED"
    if [ -n "$LOCAL_DIST" ]; then
        printf 'APT_OHOS_LOCAL_DIST=%s\n' "$LOCAL_DIST"
    fi
} > "$HOME_DIR/.apt-ohos-source"
if [ -n "$LOCAL_DIST" ]; then
    export APT_OHOS_LOCAL_DIST="$LOCAL_DIST"
fi

printf "\n"
ok "apt-ohos 引导程序准备完成！"

if [ "${APT_OHOS_NO_TUI:-0}" = "1" ]; then
    info "已设置 APT_OHOS_NO_TUI=1，请随时运行 \`apt-ohos\` 启动交互式界面。"
    exit 0
fi

# Launch interactive fullscreen TUI (attach /dev/tty cleanly when piped via curl | sh)
if [ -t 0 ] && [ -t 1 ]; then
    if [ "$#" -gt 0 ]; then
        exec "$BIN_DIR/apt-ohos" "$@"
    else
        exec "$BIN_DIR/apt-ohos"
    fi
elif [ -r /dev/tty ] && [ -w /dev/tty ]; then
    if [ "$#" -gt 0 ]; then
        exec "$BIN_DIR/apt-ohos" "$@" </dev/tty >/dev/tty 2>/dev/tty
    else
        exec "$BIN_DIR/apt-ohos" </dev/tty >/dev/tty 2>/dev/tty
    fi
else
    warn "当前会话未检测到交互式 TTY，已跳过自动打开 TUI。"
    info "请在终端中运行: apt-ohos"
    info "或使用非交互安装: apt-ohos install --yes"
fi
