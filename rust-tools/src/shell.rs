//! Pure Linux ARM64 environment activation, default host shell takeover,
//! Plan-A isolated Linux HOME (/root with host directory symlinks),
//! `enter` / `run` pure-env execve, and `host-exec` (`ohos-host`) escape hatch.

use crate::hap::{find_host_tool, home_dir, host_path_env};
use crate::json::EventEmitter;
use std::env;
use std::fs;
use std::os::unix::fs::{symlink, PermissionsExt};
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::Command;

pub const RC_BEGIN: &str = "# >>> apt-ohos >>>";
pub const RC_END: &str = "# <<< apt-ohos <<<";
const LEGACY_CLI_MARKER: &str = "# apt-ohos CLI PATH";
const DEFAULT_SHELL_REL: &str = "etc/apt-ohos-default-shell";
const MANAGED_RC_MARKER: &str = "# apt-ohos managed default";

pub const LINUX_HOME: &str = "/root";
pub const LINUX_PURE_PATH: &str =
    "/root/.local/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";

const SAFE_PASSTHROUGH_VARS: &[&str] = &[
    "TERM",
    "COLORTERM",
    "TERM_PROGRAM",
    "TERM_PROGRAM_VERSION",
    "COLUMNS",
    "LINES",
    "ALACRITTY_WINDOW_ID",
    "WINDOWID",
    "TZ",
    "http_proxy",
    "https_proxy",
    "HTTP_PROXY",
    "HTTPS_PROXY",
    "no_proxy",
    "NO_PROXY",
    "all_proxy",
    "ALL_PROXY",
];

extern "C" {
    fn isatty(fd: i32) -> i32;
}

pub fn is_interactive_tty() -> bool {
    unsafe { isatty(0) != 0 && isatty(1) != 0 }
}

pub fn in_linux_env() -> bool {
    env::var("APT_OHOS_ACTIVE")
        .map(|v| v == "1" || v.eq_ignore_ascii_case("true"))
        .unwrap_or(false)
}

fn chmod_mode(p: &Path, mode: u32) {
    let _ = fs::set_permissions(p, fs::Permissions::from_mode(mode));
}

fn host_rc_targets() -> Vec<PathBuf> {
    let home = home_dir();
    let mut targets = vec![home.join(".zshrc")];
    for extra in [".bashrc", ".profile", ".bash_profile"] {
        let p = home.join(extra);
        if p.is_file() {
            targets.push(p);
        }
    }
    targets
}

pub fn strip_rc_block(text: &str) -> String {
    let mut out: Vec<&str> = Vec::new();
    let mut skipping_block = false;
    let mut skip_next_legacy = false;

    for line in text.lines() {
        let t = line.trim();
        if t == RC_BEGIN {
            skipping_block = true;
            continue;
        }
        if skipping_block {
            if t == RC_END {
                skipping_block = false;
            }
            continue;
        }
        if t == LEGACY_CLI_MARKER {
            skip_next_legacy = true;
            continue;
        }
        if skip_next_legacy {
            skip_next_legacy = false;
            if t.starts_with("case \":$PATH:\"") {
                continue;
            }
        }
        out.push(line);
    }

    let mut joined = out.join("\n");
    while joined.ends_with("\n\n") {
        joined.pop();
    }
    if !joined.is_empty() && !joined.ends_with('\n') {
        joined.push('\n');
    }
    joined
}

pub fn is_host_rc_configured() -> bool {
    let p = home_dir().join(".zshrc");
    fs::read_to_string(p)
        .map(|s| s.contains(RC_BEGIN))
        .unwrap_or(false)
}

pub fn is_activated() -> bool {
    let p = home_dir().join(".zshrc");
    let Ok(text) = fs::read_to_string(p) else {
        return false;
    };
    let mut inside = false;
    for line in text.lines() {
        let t = line.trim();
        if t == RC_BEGIN {
            inside = true;
            continue;
        }
        if t == RC_END {
            inside = false;
            continue;
        }
        if inside && t.contains("apt-ohos-engine") && t.contains(" enter ") {
            return true;
        }
    }
    false
}

/// Detect whether an older installation was using the legacy `env.sh` fusion block.
pub fn had_legacy_env_sh_block() -> bool {
    let p = home_dir().join(".zshrc");
    fs::read_to_string(p)
        .map(|s| s.contains(RC_BEGIN) && s.contains("env.sh"))
        .unwrap_or(false)
}

/// Write clean host RC block:
/// - NEVER injects `/opt/apt-ohos/usr/bin`, `TMPDIR`, `XDG_*`, or `env.sh` into host shells.
/// - Only adds `bin_dir` (for `apt-ohos` CLI) to host PATH.
/// - When `activated == true`, replaces interactive TTY host shells (`zsh`/`bash`/`sh`)
///   with a 100% pure Linux ARM64 shell via `exec apt-ohos-engine enter`.
pub fn configure_host_rc(
    root: &Path,
    bin_dir: &Path,
    activated: bool,
    emitter: &EventEmitter,
) -> Result<Vec<PathBuf>, String> {
    let r = root.display();
    let b = bin_dir.display();

    let block = if activated {
        format!(
            "\n{begin}\nexport APT_OHOS_ROOT=\"{r}\"\ncase \":$PATH:\" in\n    *\":{b}:\"*) ;;\n    *) export PATH=\"{b}:$PATH\" ;;\nesac\nif [ -z \"${{APT_OHOS_ACTIVE:-}}\" ] && [ -z \"${{APT_OHOS_HOST_SHELL:-}}\" ] && [ -t 0 ] && [ -t 1 ] && [ -x \"{b}/apt-ohos-engine\" ] && [ -x \"{r}/bin/bash\" ]; then\n    case \"$-\" in\n        *i*)\n            \"{b}/apt-ohos-engine\" enter --root \"{r}\"\n            _ao_rc=$?\n            trap - EXIT 2>/dev/null || true\n            exit \"$_ao_rc\"\n            ;;\n    esac\nfi\n{end}\n",
            begin = RC_BEGIN,
            end = RC_END,
        )
    } else {
        format!(
            "\n{begin}\nexport APT_OHOS_ROOT=\"{r}\"\ncase \":$PATH:\" in\n    *\":{b}:\"*) ;;\n    *) export PATH=\"{b}:$PATH\" ;;\nesac\n{end}\n",
            begin = RC_BEGIN,
            end = RC_END,
        )
    };

    let mut updated = Vec::new();
    for rc in host_rc_targets() {
        let existing = fs::read_to_string(&rc).unwrap_or_default();
        let cleaned = strip_rc_block(&existing);
        let final_content = format!("{}{}", cleaned, block);
        fs::write(&rc, final_content)
            .map_err(|e| format!("更新 {} 失败: {}", rc.display(), e))?;
        emitter.log(&format!(
            "已更新宿主机 Shell 配置 ({}): {}",
            if activated { "默认激活 Linux 接管" } else { "已停用自动接管" },
            rc.display()
        ));
        updated.push(rc);
    }
    Ok(updated)
}

pub fn clean_host_rc(emitter: &EventEmitter) -> Result<(), String> {
    for rc in host_rc_targets() {
        if rc.is_file() {
            let existing = fs::read_to_string(&rc).unwrap_or_default();
            if existing.contains(RC_BEGIN) || existing.contains(LEGACY_CLI_MARKER) {
                let cleaned = strip_rc_block(&existing);
                fs::write(&rc, cleaned)
                    .map_err(|e| format!("清理 {} 失败: {}", rc.display(), e))?;
                emitter.log(&format!("已清理宿主机 Shell 配置: {}", rc.display()));
            }
        }
    }
    Ok(())
}

fn ensure_host_symlink(link_path: &Path, target: &Path) {
    if !target.exists() {
        return;
    }
    match fs::symlink_metadata(link_path) {
        Ok(meta) => {
            if meta.file_type().is_symlink() {
                if fs::read_link(link_path).ok().as_deref() == Some(target) {
                    return;
                }
                let _ = fs::remove_file(link_path);
            } else {
                // Never overwrite a user's real file or directory
                return;
            }
        }
        Err(_) => {}
    }
    let _ = symlink(target, link_path);
}

fn write_if_absent_or_managed(path: &Path, content: &str, mode: u32) -> Result<(), String> {
    if path.is_file() {
        if let Ok(existing) = fs::read_to_string(path) {
            if !existing.contains(MANAGED_RC_MARKER) {
                return Ok(());
            }
        }
    }
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).map_err(|e| e.to_string())?;
    }
    fs::write(path, content).map_err(|e| format!("写入 {} 失败: {}", path.display(), e))?;
    chmod_mode(path, mode);
    Ok(())
}

/// Plan A: Initialize isolated Linux HOME (`/root` -> `<root>/root`) on native hmfs,
/// wire symlinks to HarmonyOS host folders (`~/host`, `~/Documents`, `~/Download`, etc.),
/// install clean Linux shell dotfiles (`.bashrc`, `.profile`, `.zshrc`),
/// and remove obsolete fusion-mode `env.sh` / `apt-ohos-shell`.
pub fn init_linux_home(root: &Path) -> Result<(), String> {
    let linux_home = root.join("root");
    for sub in [
        "root/.config",
        "root/.cache",
        "root/.local/bin",
        "root/.local/share/applications",
        "root/.local/state",
        "run/apt-ohos-xdg",
        "etc/profile.d",
        "tmp",
    ] {
        fs::create_dir_all(root.join(sub)).map_err(|e| e.to_string())?;
    }

    // Remove obsolete fusion-mode artifacts
    let _ = fs::remove_file(root.join("env.sh"));
    let _ = fs::remove_file(root.join("usr/local/bin/apt-ohos-shell"));

    // Wire convenient symlinks to HarmonyOS host user directories
    let host_home = home_dir();
    ensure_host_symlink(&linux_home.join("host"), &host_home);
    for folder in ["Desktop", "Documents", "Download", "Pictures"] {
        let target = host_home.join(folder);
        if target.is_dir() {
            ensure_host_symlink(&linux_home.join(folder), &target);
        }
    }

    // /etc/profile.d/apt-ohos.sh ensures even login shells (`bash -l`, `zsh -l`, `sh -l`)
    // preserve pure Linux FHS paths and essential HarmonyOS-compatible runtime defaults.
    let profile_d = format!(
        r#"# apt-ohos pure Linux ARM64 login environment
export APT_OHOS_ACTIVE=1
export HOME="/root"
export TMPDIR="/tmp"
export LANG="${{LANG:-C.UTF-8}}"
export TERMINFO_DIRS="/usr/share/terminfo:/etc/terminfo"
export SSL_CERT_FILE="/etc/ssl/certs/ca-certificates.crt"
export SSL_CERT_DIR="/etc/ssl/certs"
export REQUESTS_CA_BUNDLE="/etc/ssl/certs/ca-certificates.crt"
export CURL_CA_BUNDLE="/etc/ssl/certs/ca-certificates.crt"
export NODE_EXTRA_CA_CERTS="/etc/ssl/certs/ca-certificates.crt"
export XDG_CONFIG_HOME="/root/.config"
export XDG_CACHE_HOME="/root/.cache"
export XDG_DATA_HOME="/root/.local/share"
export XDG_STATE_HOME="/root/.local/state"
export XDG_RUNTIME_DIR="/run/apt-ohos-xdg"
export DBUS_SESSION_BUS_ADDRESS="unix:path=/run/apt-ohos-xdg/bus"
export DISPLAY="${{DISPLAY:-:1}}"
export APPIMAGE_EXTRACT_AND_RUN="${{APPIMAGE_EXTRACT_AND_RUN:-1}}"
export QTWEBENGINE_DISABLE_SANDBOX="1"
export WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS="${{WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS:-1}}"
export XCURSOR_THEME="${{XCURSOR_THEME:-Adwaita}}"
export XCURSOR_SIZE="${{XCURSOR_SIZE:-36}}"
unset GDK_SCALE GDK_DPI_SCALE QT_SCALE_FACTOR 2>/dev/null || true
export QT_AUTO_SCREEN_SCALE_FACTOR="${{QT_AUTO_SCREEN_SCALE_FACTOR:-1}}"
case ":$PATH:" in
    *":/root/.local/bin:"*) ;;
    *) export PATH="/root/.local/bin:$PATH" ;;
esac
for _ao_d in /root/.cargo/bin /root/go/bin /usr/local/go/bin /root/.npm-global/bin; do
    if [ -d "$_ao_d" ]; then
        case ":$PATH:" in
            *":$_ao_d:"*) ;;
            *) export PATH="$_ao_d:$PATH" ;;
        esac
    fi
done
unset _ao_d
"#
    );
    fs::write(root.join("etc/profile.d/apt-ohos.sh"), profile_d)
        .map_err(|e| format!("写入 /etc/profile.d/apt-ohos.sh 失败: {}", e))?;
    chmod_mode(&root.join("etc/profile.d/apt-ohos.sh"), 0o644);

    // Default /root/.profile (only written if absent or still managed)
    let dot_profile = format!(
        r#"{marker}
if [ -n "${{BASH_VERSION:-}}" ] && [ -f "$HOME/.bashrc" ]; then
    . "$HOME/.bashrc"
fi
"# ,
        marker = MANAGED_RC_MARKER
    );
    write_if_absent_or_managed(&linux_home.join(".profile"), &dot_profile, 0o644)?;

    // Append/refresh managed apt-ohos block inside /root/.bashrc (works cleanly with stock Ubuntu .bashrc
    // while preserving any user customizations outside the markers)
    let bashrc_path = linux_home.join(".bashrc");
    let bashrc_existing = fs::read_to_string(&bashrc_path).unwrap_or_default();
    let bashrc_cleaned = strip_rc_block(&bashrc_existing);
    let bashrc_block = format!(
        "\n{begin}\nif [ -f /etc/profile.d/apt-ohos.sh ]; then\n    . /etc/profile.d/apt-ohos.sh\nfi\ncase $- in\n    *i*)\n        PS1='\\[\\033[1;36m\\](apt-ohos)\\[\\033[0m\\] \\[\\033[1;32m\\]\\u@linux\\[\\033[0m\\]:\\[\\033[1;34m\\]\\w\\[\\033[0m\\]\\$ '\n        alias ls='ls --color=auto'\n        alias ll='ls -alF --color=auto'\n        alias la='ls -A --color=auto'\n        alias grep='grep --color=auto'\n        ;;\nesac\n{end}\n",
        begin = RC_BEGIN,
        end = RC_END,
    );
    fs::write(&bashrc_path, format!("{}{}", bashrc_cleaned, bashrc_block))
        .map_err(|e| format!("更新 {} 失败: {}", bashrc_path.display(), e))?;
    chmod_mode(&bashrc_path, 0o644);

    // Default /root/.zshrc (isolated from HarmonyOS ~/.zshrc; active when user installs Linux zsh)
    let dot_zshrc = format!(
        r#"{marker}
if [ -f /etc/profile.d/apt-ohos.sh ]; then
    emulate sh -c '. /etc/profile.d/apt-ohos.sh'
fi

HISTFILE="$HOME/.zsh_history"
HISTSIZE=5000
SAVEHIST=10000
setopt APPEND_HISTORY SHARE_HISTORY HIST_IGNORE_DUPS AUTO_CD

PROMPT='%F{{cyan}}%B(apt-ohos)%b%f %F{{green}}%B%n@linux%b%f:%F{{blue}}%B%~%b%f%# '

alias ls='ls --color=auto'
alias ll='ls -alF --color=auto'
alias la='ls -A --color=auto'
alias grep='grep --color=auto'

autoload -Uz compinit
mkdir -p "$HOME/.cache"
compinit -d "$HOME/.cache/zcompdump" 2>/dev/null || true
"#,
        marker = MANAGED_RC_MARKER
    );
    write_if_absent_or_managed(&linux_home.join(".zshrc"), &dot_zshrc, 0o644)?;

    Ok(())
}

fn find_shell_in_root(root: &Path, canonical: &str) -> Option<PathBuf> {
    let rel = canonical.trim_start_matches('/');
    let direct = root.join(rel);
    if direct.is_file() {
        return Some(direct);
    }
    if let Some(after_bin) = rel.strip_prefix("bin/") {
        let usr_p = root.join("usr/bin").join(after_bin);
        if usr_p.is_file() {
            return Some(usr_p);
        }
    } else if let Some(after_usr_bin) = rel.strip_prefix("usr/bin/") {
        let bin_p = root.join("bin").join(after_usr_bin);
        if bin_p.is_file() {
            return Some(bin_p);
        }
    }
    None
}

fn normalize_shell_spec(spec: &str) -> Option<String> {
    let t = spec.trim();
    if t.is_empty() {
        return None;
    }
    match t {
        "bash" | "/bin/bash" | "/usr/bin/bash" => Some("/bin/bash".to_string()),
        "zsh" | "/bin/zsh" | "/usr/bin/zsh" => Some("/usr/bin/zsh".to_string()),
        "sh" | "/bin/sh" | "/usr/bin/sh" => Some("/bin/sh".to_string()),
        "dash" | "/bin/dash" | "/usr/bin/dash" => Some("/bin/dash".to_string()),
        "fish" | "/usr/bin/fish" => Some("/usr/bin/fish".to_string()),
        other if other.starts_with('/') => Some(other.to_string()),
        other => Some(format!("/usr/bin/{}", other)),
    }
}

pub fn list_installed_shells(root: &Path) -> Vec<String> {
    let mut out = Vec::new();
    for cand in ["/bin/bash", "/usr/bin/zsh", "/usr/bin/fish", "/bin/sh"] {
        if find_shell_in_root(root, cand).is_some() {
            out.push(cand.to_string());
        }
    }
    out
}

pub fn get_default_shell(root: &Path) -> String {
    if let Ok(saved) = fs::read_to_string(root.join(DEFAULT_SHELL_REL)) {
        if let Some(canon) = normalize_shell_spec(&saved) {
            if find_shell_in_root(root, &canon).is_some() {
                return canon;
            }
        }
    }
    if find_shell_in_root(root, "/bin/bash").is_some() {
        "/bin/bash".to_string()
    } else {
        "/bin/sh".to_string()
    }
}

pub fn set_default_shell(root: &Path, spec: &str) -> Result<String, String> {
    let canon = normalize_shell_spec(spec)
        .ok_or_else(|| format!("无效的 Shell 名称: '{}'", spec))?;
    if find_shell_in_root(root, &canon).is_none() {
        let pkg = canon.rsplit('/').next().unwrap_or("zsh");
        return Err(format!(
            "Linux 环境中尚未安装 {}（请先执行 `apt update && apt install -y {}`）",
            canon, pkg
        ));
    }
    let cfg = root.join(DEFAULT_SHELL_REL);
    if let Some(parent) = cfg.parent() {
        fs::create_dir_all(parent).map_err(|e| e.to_string())?;
    }
    fs::write(&cfg, format!("{}\n", canon))
        .map_err(|e| format!("保存默认 Shell 配置失败: {}", e))?;
    Ok(canon)
}

pub fn resolve_linux_shell(
    root: &Path,
    requested: Option<&str>,
) -> Result<(String, PathBuf), String> {
    if let Some(req) = requested {
        let canon = normalize_shell_spec(req)
            .ok_or_else(|| format!("无效的 Shell 名称: '{}'", req))?;
        let exe = find_shell_in_root(root, &canon).ok_or_else(|| {
            let pkg = canon.rsplit('/').next().unwrap_or("zsh");
            format!(
                "Linux 环境中尚未安装 {}（请先执行 `apt update && apt install -y {}`）",
                canon, pkg
            )
        })?;
        return Ok((canon, exe));
    }
    let def = get_default_shell(root);
    let exe = find_shell_in_root(root, &def)
        .or_else(|| find_shell_in_root(root, "/bin/bash"))
        .or_else(|| find_shell_in_root(root, "/bin/sh"))
        .ok_or_else(|| format!("在 {} 中未找到可用的 Linux Shell", root.display()))?;
    Ok((def, exe))
}

/// Scrub HarmonyOS host env via `env_clear()` and populate a 100% pure Linux ARM64 env.
/// Original host paths/XDG are saved only in `APT_OHOS_HOST_*` for `ohos-host` & `apt-ohos` bridge.
pub fn configure_linux_command(
    cmd: &mut Command,
    root: &Path,
    bin_dir: &Path,
    shell_path: &str,
) {
    let host_home = home_dir();
    let host_path = env::var("APT_OHOS_HOST_PATH")
        .ok()
        .filter(|v| !v.is_empty())
        .unwrap_or_else(host_path_env);
    let host_xdg_cfg = env::var("APT_OHOS_HOST_XDG_CONFIG_HOME")
        .ok()
        .or_else(|| env::var("XDG_CONFIG_HOME").ok());
    let host_xdg_cache = env::var("APT_OHOS_HOST_XDG_CACHE_HOME")
        .ok()
        .or_else(|| env::var("XDG_CACHE_HOME").ok());
    let host_tmpdir = env::var("APT_OHOS_HOST_TMPDIR")
        .ok()
        .or_else(|| env::var("TMPDIR").ok());
    let host_user = env::var("APT_OHOS_HOST_USER")
        .ok()
        .or_else(|| env::var("USER").ok());

    let mut preserved: Vec<(String, String)> = Vec::new();
    for key in SAFE_PASSTHROUGH_VARS {
        if let Ok(val) = env::var(key) {
            if !val.is_empty() {
                preserved.push(((*key).to_string(), val));
            }
        }
    }
    let has_term = preserved.iter().any(|(k, _)| k == "TERM");

    cmd.env_clear();

    for (k, v) in preserved {
        cmd.env(k, v);
    }
    if !has_term {
        cmd.env("TERM", "xterm-256color");
    }

    // Bridge metadata for `apt-ohos` & `ohos-host`
    cmd.env("APT_OHOS_ACTIVE", "1")
        .env("APT_OHOS_ROOT", root)
        .env("APT_OHOS_BIN_DIR", bin_dir)
        .env("APT_OHOS_HOST_HOME", &host_home)
        .env("APT_OHOS_HOST_PATH", &host_path);
    if let Some(v) = host_xdg_cfg {
        cmd.env("APT_OHOS_HOST_XDG_CONFIG_HOME", v);
    }
    if let Some(v) = host_xdg_cache {
        cmd.env("APT_OHOS_HOST_XDG_CACHE_HOME", v);
    }
    if let Some(v) = host_tmpdir {
        cmd.env("APT_OHOS_HOST_TMPDIR", v);
    }
    if let Some(v) = host_user {
        cmd.env("APT_OHOS_HOST_USER", v);
    }

    // Canonical pure Linux ARM64 environment
    cmd.env("PATH", LINUX_PURE_PATH)
        .env("HOME", LINUX_HOME)
        .env("USER", "root")
        .env("LOGNAME", "root")
        .env("SHELL", shell_path)
        .env("TMPDIR", "/tmp")
        .env("LANG", "C.UTF-8")
        .env("TERMINFO_DIRS", "/usr/share/terminfo:/etc/terminfo")
        .env("SSL_CERT_FILE", "/etc/ssl/certs/ca-certificates.crt")
        .env("SSL_CERT_DIR", "/etc/ssl/certs")
        .env("REQUESTS_CA_BUNDLE", "/etc/ssl/certs/ca-certificates.crt")
        .env("CURL_CA_BUNDLE", "/etc/ssl/certs/ca-certificates.crt")
        .env("NODE_EXTRA_CA_CERTS", "/etc/ssl/certs/ca-certificates.crt")
        .env("XDG_CONFIG_HOME", "/root/.config")
        .env("XDG_CACHE_HOME", "/root/.cache")
        .env("XDG_DATA_HOME", "/root/.local/share")
        .env("XDG_STATE_HOME", "/root/.local/state")
        .env("XDG_RUNTIME_DIR", "/run/apt-ohos-xdg")
        .env("DBUS_SESSION_BUS_ADDRESS", "unix:path=/run/apt-ohos-xdg/bus")
        .env("DISPLAY", ":1")
        .env("APPIMAGE_EXTRACT_AND_RUN", "1")
        .env("QTWEBENGINE_DISABLE_SANDBOX", "1")
        .env("WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS", "1")
        .env("XCURSOR_THEME", "Adwaita")
        .env("XCURSOR_SIZE", "36")
        .env("QT_AUTO_SCREEN_SCALE_FACTOR", "1")
        .env("SHLVL", "1");

    if root.join("rt/bin/virgl_test_server").is_file() {
        cmd.env("GALLIUM_DRIVER", "virpipe");
    }
}

/// Replace current process with a 100% pure Linux ARM64 shell (bash / zsh / sh).
pub fn enter_linux_shell(
    root: &Path,
    bin_dir: &Path,
    requested_shell: Option<&str>,
    extra_args: &[String],
) -> Result<(), String> {
    if !root.join("rt/lib/libc.so.6").is_file() {
        return Err(format!(
            "apt-ohos 尚未安装于 {}，请先运行 `apt-ohos` 完成安装。",
            root.display()
        ));
    }
    init_linux_home(root)?;
    let (canonical_shell, real_exe) = resolve_linux_shell(root, requested_shell)?;

    let mut cmd = Command::new(&real_exe);
    configure_linux_command(&mut cmd, root, bin_dir, &canonical_shell);

    // If invoked interactively from the HarmonyOS host home directory (fresh Terminal),
    // land cleanly in Linux HOME (/root, which has ~/Documents ~/Download ~/host symlinks).
    // From any other directory (e.g. a project folder), preserve exact PWD!
    if extra_args.is_empty() {
        let host_home = home_dir();
        if let Ok(cwd) = env::current_dir() {
            if cwd == host_home {
                let linux_home_real = root.join("root");
                let _ = env::set_current_dir(&linux_home_real);
                cmd.current_dir(&linux_home_real);
                cmd.env("PWD", LINUX_HOME);
            }
        }
        if canonical_shell.ends_with("/bash") || canonical_shell.ends_with("/zsh") || canonical_shell.ends_with("/fish") {
            cmd.arg("-l");
        } else {
            cmd.arg("-i");
        }
    } else {
        cmd.args(extra_args);
    }

    let err = cmd.exec();
    Err(format!("启动 Linux Shell ({}) 失败: {}", real_exe.display(), err))
}

/// Execute a single command inside the pure Linux ARM64 environment, preserving exact PWD and argv.
pub fn run_in_linux(
    root: &Path,
    bin_dir: &Path,
    cmd_args: &[String],
) -> Result<(), String> {
    if cmd_args.is_empty() {
        return Err("用法: apt-ohos run <命令> [参数...]".to_string());
    }
    if !root.join("rt/lib/libc.so.6").is_file() {
        return Err(format!(
            "apt-ohos 尚未安装于 {}，请先运行 `apt-ohos` 完成安装。",
            root.display()
        ));
    }
    init_linux_home(root)?;
    let shell_path = get_default_shell(root);
    let sh_exe = find_shell_in_root(root, "/bin/sh")
        .or_else(|| find_shell_in_root(root, "/bin/bash"))
        .ok_or_else(|| format!("在 {} 中未找到 /bin/sh", root.display()))?;

    let mut cmd = Command::new(&sh_exe);
    configure_linux_command(&mut cmd, root, bin_dir, &shell_path);
    cmd.args(["-c", "exec \"$@\"", "apt-ohos-run"])
        .args(cmd_args);

    let err = cmd.exec();
    Err(format!("在 Linux 环境中执行命令失败: {}", err))
}

/// Escape hatch (`ohos-host`): drop into a 100% pristine native HarmonyOS host shell
/// or execute a single HarmonyOS native command (e.g. `ohos-host brew list`, `ohos-host hdc ...`).
pub fn host_exec(cmd_args: &[String]) -> Result<(), String> {
    let host_home = home_dir();
    let host_path = env::var("APT_OHOS_HOST_PATH")
        .ok()
        .filter(|v| !v.is_empty())
        .unwrap_or_else(host_path_env);
    let host_xdg_cfg = env::var("APT_OHOS_HOST_XDG_CONFIG_HOME")
        .ok()
        .filter(|v| !v.is_empty())
        .unwrap_or_else(|| "/data/storage/el2/base/haps/entry/files".to_string());
    let host_xdg_cache = env::var("APT_OHOS_HOST_XDG_CACHE_HOME")
        .ok()
        .filter(|v| !v.is_empty())
        .unwrap_or_else(|| "/data/storage/el2/base/haps/entry/files".to_string());
    let host_tmpdir = env::var("APT_OHOS_HOST_TMPDIR")
        .ok()
        .filter(|v| !v.is_empty());
    let host_user = env::var("APT_OHOS_HOST_USER")
        .ok()
        .filter(|v| !v.is_empty());

    let mut preserved: Vec<(String, String)> = Vec::new();
    for key in SAFE_PASSTHROUGH_VARS {
        if let Ok(val) = env::var(key) {
            if !val.is_empty() {
                preserved.push(((*key).to_string(), val));
            }
        }
    }

    let (exe, args): (PathBuf, Vec<String>) = if cmd_args.is_empty() {
        let host_sh = find_host_tool("zsh")
            .or_else(|| {
                if Path::new("/usr/bin/zsh").is_file() {
                    Some(PathBuf::from("/usr/bin/zsh"))
                } else if Path::new("/bin/zsh").is_file() {
                    Some(PathBuf::from("/bin/zsh"))
                } else {
                    Some(PathBuf::from("/bin/sh"))
                }
            })
            .unwrap_or_else(|| PathBuf::from("/bin/sh"));
        eprintln!("==> 已进入纯净鸿蒙原生 Shell (ohos-host)，输入 exit 返回 Linux 环境");
        (host_sh, vec!["-i".to_string()])
    } else {
        let prog = &cmd_args[0];
        let resolved = if prog.contains('/') {
            PathBuf::from(prog)
        } else {
            find_host_tool(prog).unwrap_or_else(|| PathBuf::from(prog))
        };
        (resolved, cmd_args[1..].to_vec())
    };

    let mut cmd = Command::new(&exe);
    cmd.env_clear();
    for (k, v) in preserved {
        cmd.env(k, v);
    }
    cmd.env("APT_OHOS_HOST_SHELL", "1")
        .env("HOME", &host_home)
        .env("PATH", &host_path)
        .env("XDG_CONFIG_HOME", &host_xdg_cfg)
        .env("XDG_CACHE_HOME", &host_xdg_cache)
        .env("LANG", "en_US.UTF-8");
    if let Some(v) = host_tmpdir {
        cmd.env("TMPDIR", v);
    }
    if let Some(v) = host_user {
        cmd.env("USER", v);
    }
    cmd.args(&args);

    let err = cmd.exec();
    Err(format!("执行宿主机命令 ({}) 失败: {}", exe.display(), err))
}

pub fn activate_env(
    root: &Path,
    bin_dir: &Path,
    requested_shell: Option<&str>,
    no_enter: bool,
    emitter: &EventEmitter,
) -> Result<(), String> {
    if !root.join("rt/lib/libc.so.6").is_file() {
        return Err(format!(
            "apt-ohos 尚未安装于 {}，请先运行 `apt-ohos` 完成安装。",
            root.display()
        ));
    }
    if let Some(sh) = requested_shell {
        let canon = set_default_shell(root, sh)?;
        emitter.log(&format!("默认 Linux Shell 已设为: {}", canon));
    }
    init_linux_home(root)?;
    configure_host_rc(root, bin_dir, true, emitter)?;

    if no_enter || emitter.json_mode || in_linux_env() || !is_interactive_tty() {
        let msg = if in_linux_env() {
            "已启用默认 Linux 终端接管（当前已在纯净 Linux 环境中）"
        } else {
            "已激活默认 Linux 终端接管（新开终端将自动进入纯净 Linux ARM64 环境）"
        };
        emitter.done(true, msg);
        return Ok(());
    }

    eprintln!("==> 已激活默认 Linux 终端接管，正在进入纯净 Linux ARM64 环境...");
    enter_linux_shell(root, bin_dir, requested_shell, &[])
}

pub fn deactivate_env(
    root: &Path,
    bin_dir: &Path,
    emitter: &EventEmitter,
) -> Result<(), String> {
    configure_host_rc(root, bin_dir, false, emitter)?;
    let msg = if in_linux_env() {
        "已停用默认 Linux 终端接管（输入 exit 或新开终端将恢复纯净鸿蒙原生环境）"
    } else {
        "已停用默认 Linux 终端接管（新开终端将恢复纯净鸿蒙原生环境；随时可运行 `apt-ohos activate` 重新激活）"
    };
    emitter.done(true, msg);
    Ok(())
}
