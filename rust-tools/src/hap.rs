//! Huawei Developer account auth check, HarmonyOS device discovery,
//! automatic signing certificate provisioning (`devecocli signature generate`),
//! pure-Rust password decryption, `hap-sign-tool sign-app`, and `hdc install`.

use crate::crypto::decrypt_ohos_password;
use crate::deploy::run_streamed;
use crate::json::{extract_json_string, json_opt_str, json_str, EventEmitter};
use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

pub const BUNDLE_NAME: &str = "com.aptohos.display";
const HARMONYBREW_INSTALL_URL: &str = "https://harmonybrew.atomgit.com/install.sh";
const HDC_CACHE_FILENAME: &str = ".apt-ohos-hdc-target";

pub struct AuthStatus {
    pub has_devecocli: bool,
    pub logged_in: bool,
    pub user: Option<String>,
}

pub fn home_dir() -> PathBuf {
    env::var("APT_OHOS_HOST_HOME")
        .ok()
        .filter(|s| !s.is_empty())
        .or_else(|| env::var("HOME").ok().filter(|s| !s.is_empty()))
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("/storage/Users/currentUser"))
}

fn is_apt_ohos_dir(dir: &str) -> bool {
    let root = env::var("APT_OHOS_ROOT").unwrap_or_else(|_| "/opt/apt-ohos".to_string());
    let root_trim = root.trim_end_matches('/');
    dir == root_trim
        || dir.starts_with(&format!("{}/", root_trim))
        || dir == "/opt/apt-ohos"
        || dir.starts_with("/opt/apt-ohos/")
}

fn host_search_dirs() -> Vec<PathBuf> {
    let home = home_dir();
    let mut dirs: Vec<PathBuf> = Vec::new();
    let mut push = |p: PathBuf| {
        if !dirs.contains(&p) {
            dirs.push(p);
        }
    };

    // 1. User-configured Huawei Command Line Tools / DevEco SDK env vars (no HarmonyBrew needed)
    for var in ["COMMAND_LINE_TOOL_PATH", "DEVECO_SDK_HOME", "OHOS_SDK_HOME"] {
        if let Ok(val) = env::var(var) {
            let trimmed = val.trim();
            if !trimmed.is_empty() {
                let base = PathBuf::from(trimmed);
                push(base.join("bin"));
                push(base.join("node/bin"));
                push(base.join("toolchains"));
                push(base.join("toolchains/lib"));
                push(base.join("sdk/default/openharmony/toolchains"));
                push(base.join("sdk/default/openharmony/toolchains/lib"));
            }
        }
    }

    // 2. HarmonyBrew (if installed) & lightweight ohos-sdk-toolchains bottle
    push(home.join(".harmonybrew/bin"));
    push(home.join(".harmonybrew/opt/ohos-sdk-toolchains"));
    push(home.join(".harmonybrew/opt/ohos-sdk-toolchains/lib"));

    // 3. Standalone user tool prefixes (npm global, ~/.local/bin, ~/command-line-tools)
    push(home.join(".local/bin"));
    push(home.join("npm/bin"));
    push(home.join(".npm-global/bin"));
    push(home.join("command-line-tools/bin"));
    push(home.join("command-line-tools/node/bin"));
    push(home.join("command-line-tools/sdk/default/openharmony/toolchains"));
    push(home.join("command-line-tools/sdk/default/openharmony/toolchains/lib"));

    // 4. Native HarmonyOS system directories & Huawei Command Line Tools HNP (no HarmonyBrew needed)
    push(PathBuf::from("/usr/local/bin"));
    push(PathBuf::from("/data/app/bin"));
    push(PathBuf::from("/data/service/hnp/bin"));
    if let Ok(entries) = fs::read_dir("/data/service/hnp/hmos-clt.org") {
        for entry in entries.flatten() {
            let base = entry.path();
            if base.is_dir() {
                push(base.join("node/bin"));
                push(base.join("sdk/default/openharmony/toolchains"));
                push(base.join("sdk/default/openharmony/toolchains/lib"));
            }
        }
    }
    push(PathBuf::from("/usr/bin"));
    push(PathBuf::from("/bin"));
    push(PathBuf::from("/system/bin"));
    push(PathBuf::from("/vendor/bin"));

    // 5. Existing host PATH entries (excluding /opt/apt-ohos so Linux glibc node never hijacks devecocli)
    if let Ok(path_var) = env::var("PATH") {
        for dir in path_var.split(':') {
            if !dir.is_empty() && !is_apt_ohos_dir(dir) {
                push(PathBuf::from(dir));
            }
        }
    }
    dirs
}

pub fn find_host_tool(name: &str) -> Option<PathBuf> {
    for dir in host_search_dirs() {
        let c = dir.join(name);
        if c.is_file() {
            return Some(c);
        }
    }
    None
}

pub fn host_path_env() -> String {
    host_search_dirs()
        .into_iter()
        .filter(|d| d.is_dir())
        .map(|d| d.to_string_lossy().to_string())
        .collect::<Vec<_>>()
        .join(":")
}

pub fn signing_tools_ready() -> bool {
    find_host_tool("devecocli").is_some()
        && find_host_tool("hdc").is_some()
        && find_host_tool("hap-sign-tool").is_some()
}

pub fn setup_signing_tools(emitter: &EventEmitter) -> Result<(), String> {
    let total = 4;
    emitter.step(1, total, "check-tools", "检测本机签名与调试工具链", "running");
    emitter.progress(10, "检测 devecocli / hdc / hap-sign-tool...");

    let need_hdc = find_host_tool("hdc").is_none();
    let need_sign = find_host_tool("hap-sign-tool").is_none();
    let need_deveco = find_host_tool("devecocli").is_none();

    if !need_hdc && !need_sign && !need_deveco {
        emitter.log("✓ devecocli、hdc、hap-sign-tool 均已就绪，无需重复安装。");
        emitter.step(1, total, "check-tools", "检测本机签名与调试工具链", "done");
        emitter.progress(100, "签名工具链已就绪");
        emitter.done(true, "签名工具链 (devecocli / hdc / hap-sign-tool) 已就绪");
        return Ok(());
    }

    emitter.log(&format!(
        "待补齐工具: {}{}{}",
        if need_hdc { "hdc " } else { "" },
        if need_sign { "hap-sign-tool " } else { "" },
        if need_deveco { "devecocli" } else { "" }
    ));
    emitter.step(1, total, "check-tools", "检测本机签名与调试工具链", "done");

    // Step 2: Ensure HarmonyBrew (only when tools are missing and no standalone npm/clt satisfies them)
    let has_brew = find_host_tool("brew").is_some();
    let need_brew = !has_brew && (need_hdc || need_sign || (need_deveco && find_host_tool("npm").is_none()));
    if need_brew {
        emitter.step(2, total, "harmonybrew", "安装 HarmonyBrew（用于获取鸿蒙原生签名工具）", "running");
        emitter.progress(28, "下载并安装 HarmonyBrew...");
        let curl = find_host_tool("curl").unwrap_or_else(|| PathBuf::from("curl"));
        let zsh = find_host_tool("zsh").unwrap_or_else(|| PathBuf::from("/bin/zsh"));
        let script_path = PathBuf::from(format!("/tmp/harmonybrew-install-{}.sh", std::process::id()));
        let _ = fs::remove_file(&script_path);

        let mut dl = Command::new(&curl);
        dl.args([
            "-fsSL",
            "--retry",
            "3",
            "--connect-timeout",
            "15",
            HARMONYBREW_INSTALL_URL,
            "-o",
            &script_path.to_string_lossy(),
        ])
        .env("PATH", host_path_env());
        run_streamed(&mut dl, emitter, "curl")?;

        let mut inst = Command::new(&zsh);
        inst.arg(&script_path)
            .env("NONINTERACTIVE", "1")
            .env("PATH", host_path_env());
        let res = run_streamed(&mut inst, emitter, "harmonybrew");
        let _ = fs::remove_file(&script_path);
        res?;

        let brew_bin = home_dir().join(".harmonybrew/bin/brew");
        if brew_bin.is_file() {
            let zshrc = home_dir().join(".zshrc");
            let cur = fs::read_to_string(&zshrc).unwrap_or_default();
            if !cur.contains(".harmonybrew/bin/brew") {
                let mut next = cur;
                if !next.is_empty() && !next.ends_with('\n') {
                    next.push('\n');
                }
                next.push_str(&format!(
                    "\n# HarmonyBrew\neval \"$({} shellenv)\"\n",
                    brew_bin.display()
                ));
                let _ = fs::write(&zshrc, next);
            }
        }
        emitter.step(2, total, "harmonybrew", "安装 HarmonyBrew（用于获取鸿蒙原生签名工具）", "done");
    } else {
        emitter.step(2, total, "harmonybrew", "HarmonyBrew / 本机包环境已就绪，跳过", "skip");
    }

    // Step 3: Install lightweight ohos-sdk-toolchains (hdc + hap-sign-tool) & native node if needed
    let still_need_hdc = find_host_tool("hdc").is_none();
    let still_need_sign = find_host_tool("hap-sign-tool").is_none();
    let still_need_npm = find_host_tool("devecocli").is_none() && find_host_tool("npm").is_none();
    if still_need_hdc || still_need_sign || still_need_npm {
        emitter.step(3, total, "toolchains", "安装鸿蒙工具链 (hdc / hap-sign-tool / node)", "running");
        emitter.progress(56, "通过 HarmonyBrew 安装轻量签名工具包...");
        let brew = find_host_tool("brew")
            .ok_or_else(|| "未找到 brew，无法自动安装 ohos-sdk-toolchains。请手动安装华为 Command Line Tools 或 HarmonyBrew。".to_string())?;
        let mut pkgs: Vec<&str> = Vec::new();
        if still_need_hdc || still_need_sign {
            pkgs.push("ohos-sdk-toolchains");
        }
        if still_need_npm {
            pkgs.push("node");
        }
        let mut cmd = Command::new(&brew);
        cmd.arg("install").args(&pkgs).env("PATH", host_path_env());
        run_streamed(&mut cmd, emitter, "brew")?;
        emitter.step(3, total, "toolchains", "安装鸿蒙工具链 (hdc / hap-sign-tool / node)", "done");
    } else {
        emitter.step(3, total, "toolchains", "hdc / hap-sign-tool / node 已就绪，跳过", "skip");
    }

    // Step 4: Install @deveco/deveco-cli via npm (prefer China npmmirror with npmjs fallback)
    if find_host_tool("devecocli").is_none() {
        emitter.step(4, total, "devecocli", "安装 DevEco CLI (devecocli)", "running");
        emitter.progress(80, "通过 npm 安装 @deveco/deveco-cli...");
        let npm = find_host_tool("npm")
            .ok_or_else(|| "未找到鸿蒙原生 npm，无法安装 devecocli。".to_string())?;

        let mut npm_env_prefix: Option<PathBuf> = None;
        if !home_dir().join(".harmonybrew/bin").is_dir() {
            let local_prefix = home_dir().join(".local");
            let _ = fs::create_dir_all(local_prefix.join("bin"));
            npm_env_prefix = Some(local_prefix);
        }

        let mut ok = false;
        for registry in ["https://registry.npmmirror.com", "https://registry.npmjs.org"] {
            emitter.log(&format!("尝试从 {} 安装 @deveco/deveco-cli ...", registry));
            let mut cmd = Command::new(&npm);
            cmd.args([
                "install",
                "-g",
                "@deveco/deveco-cli",
                &format!("--registry={}", registry),
            ])
            .env("PATH", host_path_env());
            if let Some(ref pfx) = npm_env_prefix {
                cmd.env("NPM_CONFIG_PREFIX", pfx);
            }
            if run_streamed(&mut cmd, emitter, "npm").is_ok() {
                ok = true;
                break;
            }
        }
        if !ok {
            return Err("安装 @deveco/deveco-cli 失败，请检查网络或手动执行: npm install -g @deveco/deveco-cli".to_string());
        }
        emitter.step(4, total, "devecocli", "安装 DevEco CLI (devecocli)", "done");
    } else {
        emitter.step(4, total, "devecocli", "devecocli 已就绪，跳过", "skip");
    }

    if !signing_tools_ready() {
        return Err(format!(
            "签名工具链仍不完整 (devecocli={}, hdc={}, hap-sign-tool={})，请检查 PATH 后重试。",
            find_host_tool("devecocli").is_some(),
            find_host_tool("hdc").is_some(),
            find_host_tool("hap-sign-tool").is_some()
        ));
    }

    emitter.progress(100, "签名工具链安装完成");
    emitter.done(true, "HarmonyOS 签名工具链 (devecocli / hdc / hap-sign-tool) 已就绪");
    Ok(())
}

pub fn check_auth_status() -> AuthStatus {
    let Some(deveco) = find_host_tool("devecocli") else {
        return AuthStatus {
            has_devecocli: false,
            logged_in: false,
            user: None,
        };
    };

    let output = Command::new(deveco)
        .arg("auth")
        .arg("status")
        .env("PATH", host_path_env())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .output();

    let Ok(out) = output else {
        return AuthStatus {
            has_devecocli: true,
            logged_in: false,
            user: None,
        };
    };

    let text = format!(
        "{}\n{}",
        String::from_utf8_lossy(&out.stdout),
        String::from_utf8_lossy(&out.stderr)
    );
    for line in text.lines() {
        let trimmed = line.trim();
        if let Some(rest) = trimmed.strip_prefix("Current user:") {
            let user = rest.trim();
            if !user.is_empty() && !user.eq_ignore_ascii_case("none") {
                return AuthStatus {
                    has_devecocli: true,
                    logged_in: true,
                    user: Some(user.to_string()),
                };
            }
        }
    }

    AuthStatus {
        has_devecocli: true,
        logged_in: false,
        user: None,
    }
}

pub fn normalize_hdc_addr(raw: &str) -> Option<String> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return None;
    }
    // Reject any line containing whitespace or status markers like "\tUnauthorized"
    if trimmed.chars().any(|c| c.is_whitespace()) {
        return None;
    }
    if trimmed.starts_with('[')
        || trimmed.eq_ignore_ascii_case("Unauthorized")
        || trimmed.eq_ignore_ascii_case("Offline")
        || trimmed.eq_ignore_ascii_case("Unknown")
    {
        return None;
    }
    if trimmed.chars().all(|c| c.is_ascii_digit()) {
        let port = trimmed.parse::<u16>().ok()?;
        if port == 0 {
            return None;
        }
        return Some(format!("127.0.0.1:{}", port));
    }
    if let Some(rest) = trimmed.strip_prefix(':') {
        let port = rest.parse::<u16>().ok()?;
        if port == 0 {
            return None;
        }
        return Some(format!("127.0.0.1:{}", port));
    }
    Some(trimmed.to_string())
}

fn hdc_cache_path() -> PathBuf {
    home_dir().join(HDC_CACHE_FILENAME)
}

pub fn read_cached_hdc_target() -> Option<String> {
    let text = fs::read_to_string(hdc_cache_path()).ok()?;
    let line = text.lines().next().unwrap_or("").trim();
    normalize_hdc_addr(line)
}

pub fn write_cached_hdc_target(target: &str) {
    if let Some(clean) = normalize_hdc_addr(target) {
        if clean.contains(':') {
            let _ = fs::write(hdc_cache_path(), format!("{}\n", clean));
        }
    }
}

/// Query HarmonyOS dynamic wireless/TCP debugging port via native `param get persist.hdc.port`.
pub fn detect_system_hdc_port() -> Option<u16> {
    let param = find_host_tool("param").unwrap_or_else(|| PathBuf::from("param"));
    let out = Command::new(param)
        .args(["get", "persist.hdc.port"])
        .env("PATH", host_path_env())
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .output()
        .ok()?;
    if !out.status.success() {
        return None;
    }
    let raw = String::from_utf8_lossy(&out.stdout);
    let trimmed = raw.trim();
    let port = trimmed.parse::<u16>().ok()?;
    if port > 0 {
        Some(port)
    } else {
        None
    }
}

fn detect_local_ipv4_addrs() -> Vec<String> {
    let mut lan: Vec<String> = Vec::new();
    let mut other: Vec<String> = Vec::new();

    let mut collect_ip = |ip: &str| {
        let clean = ip.trim();
        let parts: Vec<&str> = clean.split('.').collect();
        if parts.len() != 4 || !parts.iter().all(|p| p.parse::<u8>().is_ok()) {
            return;
        }
        if clean.starts_with("127.")
            || clean.starts_with("0.")
            || clean.starts_with("169.254.")
            || clean.starts_with("198.18.")
            || clean.starts_with("198.19.")
        {
            return;
        }
        let s = clean.to_string();
        if clean.starts_with("192.168.") || clean.starts_with("10.") {
            if !lan.contains(&s) {
                lan.push(s);
            }
        } else if !other.contains(&s) && !lan.contains(&s) {
            other.push(s);
        }
    };

    if let Some(ifconfig) = find_host_tool("ifconfig") {
        if let Ok(out) = Command::new(ifconfig)
            .env("PATH", host_path_env())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .output()
        {
            let text = String::from_utf8_lossy(&out.stdout);
            for line in text.lines() {
                if let Some(pos) = line.find("inet addr:") {
                    let rest = &line[pos + "inet addr:".len()..];
                    let ip = rest.split_whitespace().next().unwrap_or("");
                    collect_ip(ip);
                } else if let Some(pos) = line.find("inet ") {
                    let rest = &line[pos + "inet ".len()..];
                    let token = rest.split_whitespace().next().unwrap_or("");
                    let ip = token.split('/').next().unwrap_or("");
                    collect_ip(ip);
                }
            }
        }
    }

    lan.extend(other);
    lan.truncate(2);
    lan
}

#[derive(Default, Clone, Debug)]
pub struct HdcTargetList {
    pub connected: Vec<String>,
    pub unauthorized: Vec<String>,
}

fn parse_hdc_target_line(line: &str, connected: &mut Vec<String>, unauthorized: &mut Vec<String>) {
    let trimmed = line.trim();
    if trimmed.is_empty() || trimmed.starts_with("[Empty]") || trimmed.starts_with("[Fail]") {
        return;
    }
    let cols: Vec<&str> = trimmed.split_whitespace().collect();
    if cols.is_empty() {
        return;
    }
    let Some(key) = normalize_hdc_addr(cols[0]) else {
        return;
    };

    // Handle both `hdc list targets -v` (`key TCP Connected/Unauthorized/Offline host hdc`)
    // and `hdc list targets` (`key` or `key Unauthorized` / `key Offline`)
    let mut is_unauthorized = false;
    let mut is_offline = false;
    for col in cols.iter().skip(1) {
        if col.eq_ignore_ascii_case("Unauthorized") {
            is_unauthorized = true;
        } else if col.eq_ignore_ascii_case("Offline") || col.eq_ignore_ascii_case("Unknown") {
            is_offline = true;
        }
    }

    if is_unauthorized {
        if !unauthorized.iter().any(|x| x == &key) {
            unauthorized.push(key);
        }
        return;
    }
    if is_offline {
        return;
    }
    if !connected.iter().any(|x| x == &key) {
        connected.push(key);
    }
}

pub fn list_hdc_targets_detailed() -> HdcTargetList {
    let Some(hdc) = find_host_tool("hdc") else {
        return HdcTargetList::default();
    };
    let mut list = HdcTargetList::default();

    // Always prefer `hdc list targets -v` which explicitly includes Connected/Unauthorized/Offline state.
    if let Ok(out) = Command::new(&hdc)
        .args(["list", "targets", "-v"])
        .env("PATH", host_path_env())
        .output()
    {
        if out.status.success() {
            for line in String::from_utf8_lossy(&out.stdout).lines() {
                parse_hdc_target_line(line, &mut list.connected, &mut list.unauthorized);
            }
            list.connected
                .sort_by_key(|k| if k.starts_with("127.0.0.1:") { 0 } else { 1 });
            list.unauthorized
                .sort_by_key(|k| if k.starts_with("127.0.0.1:") { 0 } else { 1 });
            return list;
        }
    }

    if let Ok(out) = Command::new(&hdc)
        .args(["list", "targets"])
        .env("PATH", host_path_env())
        .output()
    {
        for line in String::from_utf8_lossy(&out.stdout).lines() {
            parse_hdc_target_line(line, &mut list.connected, &mut list.unauthorized);
        }
        list.connected
            .sort_by_key(|k| if k.starts_with("127.0.0.1:") { 0 } else { 1 });
        list.unauthorized
            .sort_by_key(|k| if k.starts_with("127.0.0.1:") { 0 } else { 1 });
    }
    list
}

#[allow(dead_code)]
pub fn list_hdc_targets() -> Vec<String> {
    list_hdc_targets_detailed().connected
}

/// Detect HarmonyOS `hdc_credential` HUKS key desync (`DecryptPwd: Invalid pwd len`) in ~/.hdc/hdc.log tail.
pub fn detect_hdc_key_desync() -> bool {
    let log_path = home_dir().join(".hdc/hdc.log");
    let Ok(bytes) = fs::read(&log_path) else {
        return false;
    };
    let tail_start = bytes.len().saturating_sub(16 * 1024);
    let tail = String::from_utf8_lossy(&bytes[tail_start..]);
    let last_ok = tail.rfind("load prikey success");
    let last_bad = tail
        .rfind("Invalid pwd len")
        .or_else(|| tail.rfind("load prikey from file"));
    match (last_bad, last_ok) {
        (Some(b), Some(o)) => b > o,
        (Some(_), None) => true,
        _ => false,
    }
}

enum TconnOutcome {
    Connected(String),
    Unauthorized(String),
    KeyDesync(String),
    Failed(String),
}

fn try_hdc_tconn(hdc: &Path, addr: &str) -> TconnOutcome {
    let out = match Command::new(hdc)
        .args(["tconn", addr])
        .env("PATH", host_path_env())
        .output()
    {
        Ok(o) => o,
        Err(e) => return TconnOutcome::Failed(format!("执行 hdc tconn {} 失败: {}", addr, e)),
    };

    let combined = format!(
        "{} {}",
        String::from_utf8_lossy(&out.stdout).trim(),
        String::from_utf8_lossy(&out.stderr).trim()
    );
    let msg = combined.trim().to_string();

    let detailed = list_hdc_targets_detailed();
    if detailed.connected.iter().any(|t| t == addr) {
        write_cached_hdc_target(addr);
        return TconnOutcome::Connected(addr.to_string());
    }
    if (msg.contains("Connect OK") || msg.contains("already connected"))
        && !detailed.connected.is_empty()
    {
        let chosen = detailed.connected[0].clone();
        write_cached_hdc_target(&chosen);
        return TconnOutcome::Connected(chosen);
    }
    if let Some(unauth) = detailed
        .unauthorized
        .iter()
        .find(|t| t.as_str() == addr)
        .or_else(|| detailed.unauthorized.first())
    {
        return TconnOutcome::Unauthorized(unauth.clone());
    }
    if detect_hdc_key_desync() {
        return TconnOutcome::KeyDesync(addr.to_string());
    }

    TconnOutcome::Failed(if msg.is_empty() {
        format!("hdc tconn {} 连接失败", addr)
    } else {
        format!("hdc tconn {}: {}", addr, msg)
    })
}

fn format_unauthorized_err(addr: &str) -> String {
    format!(
        "已连接本机 HDC ({})，当前处于等待授权状态 (Unauthorized)。请在系统弹出的「允许无线调试」对话框中点击「允许」，完成后按 R 刷新（或重试命令）。",
        addr
    )
}

fn format_key_desync_err(addr: &str) -> String {
    format!(
        "连接 {} 时本机 HDC 私钥 (~/.harmony/hdckey) 与系统密钥服务不同步 (DecryptPwd 失败)。请运行 `apt-ohos hdc-reset-key`（或在 TUI 按 K）备份并重建本地 HDC 密钥后重新授权。",
        addr
    )
}

pub fn reset_hdc_key(emitter: &EventEmitter) -> Result<String, String> {
    let hdc = find_host_tool("hdc")
        .ok_or_else(|| "未找到 hdc 工具，请先安装签名工具链（apt-ohos setup-signing-tools）。".to_string())?;
    let harmony_dir = home_dir().join(".harmony");
    let backup_dir = harmony_dir.join(format!("backup-{}", std::process::id()));

    let mut backed_up = false;
    for name in ["hdckey", "hdckey.key", "hdckey.pub"] {
        let src = harmony_dir.join(name);
        if src.is_file() {
            fs::create_dir_all(&backup_dir)
                .map_err(|e| format!("创建备份目录 {} 失败: {}", backup_dir.display(), e))?;
            let dst = backup_dir.join(name);
            fs::copy(&src, &dst)
                .map_err(|e| format!("备份 {} 失败: {}", src.display(), e))?;
            fs::remove_file(&src)
                .map_err(|e| format!("清理旧密钥 {} 失败: {}", src.display(), e))?;
            backed_up = true;
        }
    }
    let _ = fs::remove_file(hdc_cache_path());

    if backed_up {
        emitter.log(&format!("已备份旧 HDC 密钥至: {}", backup_dir.display()));
    } else {
        emitter.log("未发现旧 HDC 密钥，将直接初始化新密钥。");
    }

    emitter.log("正在重启本地 hdc 服务进程...");
    let _ = Command::new(&hdc)
        .arg("kill")
        .env("PATH", host_path_env())
        .output();
    std::thread::sleep(std::time::Duration::from_millis(600));

    if let Some(port) = detect_system_hdc_port() {
        let addr = format!("127.0.0.1:{}", port);
        emitter.log(&format!("正在触发新密钥生成并连接本机动态端口 {} ...", addr));
        match try_hdc_tconn(&hdc, &addr) {
            TconnOutcome::Connected(t) => {
                emitter.log(&format!("✓ 新密钥已生效并连接设备: {}", t));
                return Ok(format!("HDC 密钥已重建并连接设备: {}", t));
            }
            TconnOutcome::Unauthorized(t) => {
                emitter.log(&format!("✓ 新密钥已生成并连通 {}，请在系统弹窗点击「允许」完成授权。", t));
                return Ok(format!(
                    "HDC 密钥已重建并连通 {}，请在系统弹出的「允许无线调试」窗口中点击「允许」后按 R 刷新。",
                    t
                ));
            }
            TconnOutcome::KeyDesync(_) | TconnOutcome::Failed( _ ) => {
                return Ok(format!(
                    "旧 HDC 密钥已备份并清理，请确认无线调试已开启后手动连接 {}。",
                    addr
                ));
            }
        }
    }

    Ok("旧 HDC 密钥已备份并清理。请开启无线调试后按 T 连接（或运行 apt-ohos hdc-connect）。".to_string())
}

pub fn connect_hdc_target(raw_addr: &str, emitter: &EventEmitter) -> Result<String, String> {
    let trimmed = raw_addr.trim();
    if trimmed.is_empty() || trimmed.eq_ignore_ascii_case("auto") {
        let target = ensure_hdc_target()?;
        emitter.log(&format!("已自动发现并连接 HarmonyOS 设备: {}", target));
        return Ok(target);
    }

    let addr = normalize_hdc_addr(trimmed)
        .ok_or_else(|| format!("无效的 HDC 地址或端口号: {}（示例: 127.0.0.1:34713 或 34713）", trimmed))?;
    let hdc = find_host_tool("hdc")
        .ok_or_else(|| "未找到 hdc 工具，请先安装签名工具链（apt-ohos setup-signing-tools）。".to_string())?;

    let existing = list_hdc_targets_detailed();
    if existing.connected.iter().any(|t| t == &addr) {
        write_cached_hdc_target(&addr);
        emitter.log(&format!("HarmonyOS 设备已处于连接状态: {}", addr));
        return Ok(addr);
    }
    if existing.unauthorized.iter().any(|t| t == &addr) {
        return Err(format_unauthorized_err(&addr));
    }

    emitter.log(&format!("正在连接 HarmonyOS 设备: {} ...", addr));
    match try_hdc_tconn(&hdc, &addr) {
        TconnOutcome::Connected(target) => {
            emitter.log(&format!("✓ 已成功连接 HarmonyOS 设备: {}", target));
            Ok(target)
        }
        TconnOutcome::Unauthorized(target) => Err(format_unauthorized_err(&target)),
        TconnOutcome::KeyDesync(target) => Err(format_key_desync_err(&target)),
        TconnOutcome::Failed(e) => Err(format!(
            "连接 {} 失败（{}）。请确认已在「设置 → 系统 → 开发者选项 → 无线调试」中开启无线调试、核对当前动态端口号，并在弹出的调试授权框中点击允许。",
            addr, e
        )),
    }
}

pub fn ensure_hdc_target() -> Result<String, String> {
    let hdc = find_host_tool("hdc").ok_or_else(|| "未找到 hdc 工具，请确认鸿蒙工具链已安装".to_string())?;

    // 1. Explicit override via CLI (--hdc-target) or APT_OHOS_HDC_TARGET env var
    if let Ok(raw_override) = env::var("APT_OHOS_HDC_TARGET") {
        if let Some(override_addr) = normalize_hdc_addr(&raw_override) {
            let existing = list_hdc_targets_detailed();
            if existing.connected.iter().any(|t| t == &override_addr) {
                write_cached_hdc_target(&override_addr);
                return Ok(override_addr);
            }
            if existing.unauthorized.iter().any(|t| t == &override_addr) {
                return Err(format_unauthorized_err(&override_addr));
            }
            return match try_hdc_tconn(&hdc, &override_addr) {
                TconnOutcome::Connected(t) => Ok(t),
                TconnOutcome::Unauthorized(t) => Err(format_unauthorized_err(&t)),
                TconnOutcome::KeyDesync(t) => Err(format_key_desync_err(&t)),
                TconnOutcome::Failed(e) => Err(format!(
                    "无法连接到指定的 HDC 地址 {}（{}）。请确认无线调试已开启、端口无误且本机已完成授权。",
                    override_addr, e
                )),
            };
        }
    }

    // 2. Already connected or awaiting-authorization target (avoid spamming tconn over Unauthorized!)
    let existing = list_hdc_targets_detailed();
    if let Some(first) = existing.connected.into_iter().next() {
        write_cached_hdc_target(&first);
        return Ok(first);
    }
    if let Some(unauth) = existing.unauthorized.into_iter().next() {
        return Err(format_unauthorized_err(&unauth));
    }

    // 3. Dynamic discovery: native HarmonyOS `param get persist.hdc.port` + cached last working target
    let mut candidates: Vec<String> = Vec::new();
    let mut push_cand = |c: String| {
        if !c.is_empty() && !candidates.contains(&c) {
            candidates.push(c);
        }
    };

    let detected_port = detect_system_hdc_port();
    if let Some(port) = detected_port {
        push_cand(format!("127.0.0.1:{}", port));
        if let Some(lan_ip) = detect_local_ipv4_addrs().into_iter().next() {
            push_cand(format!("{}:{}", lan_ip, port));
        }
    }
    if let Some(cached) = read_cached_hdc_target() {
        push_cand(cached);
    }

    for cand in &candidates {
        match try_hdc_tconn(&hdc, cand) {
            TconnOutcome::Connected(target) => return Ok(target),
            TconnOutcome::Unauthorized(target) => return Err(format_unauthorized_err(&target)),
            TconnOutcome::KeyDesync(target) => return Err(format_key_desync_err(&target)),
            TconnOutcome::Failed(_) => continue,
        }
    }

    if candidates.is_empty() {
        Err(
            "未检测到已连接的 HarmonyOS 设备，且系统未返回动态调试端口 (persist.hdc.port 为空)。请在「设置 → 系统 → 开发者选项 → 无线调试」开启无线调试，然后通过 `apt-ohos hdc-connect <IP:端口>` 或 `--hdc-target <IP:端口>` 指定本机调试地址。"
                .to_string(),
        )
    } else {
        Err(format!(
            "未检测到已连接的 HarmonyOS 设备（已动态探测并尝试: {}）。请确认「设置 → 系统 → 开发者选项 → 无线调试」已开启且允许调试授权，或运行 `apt-ohos hdc-connect <IP:端口>` 手动连接。",
            candidates.join(", ")
        ))
    }
}

pub fn is_hap_installed_on_target(target: &str) -> bool {
    let Some(hdc) = find_host_tool("hdc") else {
        return false;
    };
    let Ok(out) = Command::new(&hdc)
        .args(["-t", target, "shell", "bm dump -a"])
        .env("PATH", host_path_env())
        .output()
    else {
        return false;
    };
    let stdout = String::from_utf8_lossy(&out.stdout);
    stdout.lines().any(|l| l.trim() == BUNDLE_NAME)
}

#[allow(dead_code)]
pub fn is_hap_installed() -> bool {
    let Ok(target) = ensure_hdc_target() else {
        return false;
    };
    is_hap_installed_on_target(&target)
}

pub fn query_installed_hap_version_on_target(target: &str) -> Option<(String, u64)> {
    let hdc = find_host_tool("hdc")?;
    let out = Command::new(&hdc)
        .args(["-t", target, "shell", &format!("bm dump -n {}", BUNDLE_NAME)])
        .env("PATH", host_path_env())
        .output()
        .ok()?;
    let stdout = String::from_utf8_lossy(&out.stdout);
    if !stdout.contains(BUNDLE_NAME) || stdout.contains("error:") {
        return None;
    }
    let mut best_code: u64 = 0;
    let mut best_name = String::new();
    for line in stdout.lines() {
        let t = line.trim();
        if let Some(rest) = t.strip_prefix("\"versionCode\"") {
            if let Some(colon) = rest.find(':') {
                let num_str: String = rest[colon + 1..]
                    .trim()
                    .chars()
                    .take_while(|c| c.is_ascii_digit())
                    .collect();
                if let Ok(v) = num_str.parse::<u64>() {
                    if v > best_code {
                        best_code = v;
                    }
                }
            }
        } else if let Some(rest) = t.strip_prefix("\"versionName\"") {
            if let Some(colon) = rest.find(':') {
                let after = rest[colon + 1..].trim();
                if let Some(q1) = after.find('"') {
                    let s = &after[q1 + 1..];
                    if let Some(q2) = s.find('"') {
                        let candidate = &s[..q2];
                        if !candidate.is_empty() {
                            best_name = candidate.to_string();
                        }
                    }
                }
            }
        }
    }
    Some((
        if best_name.is_empty() {
            "1.0.0".to_string()
        } else {
            best_name
        },
        best_code,
    ))
}

#[allow(dead_code)]
pub fn query_installed_hap_version() -> Option<(String, u64)> {
    let target = ensure_hdc_target().ok()?;
    query_installed_hap_version_on_target(&target)
}

pub fn uninstall_hap(emitter: &EventEmitter) -> Result<(), String> {
    let hdc = find_host_tool("hdc").ok_or_else(|| "未找到 hdc 工具".to_string())?;
    let target = ensure_hdc_target()?;
    emitter.log(&format!("正在卸载 {} (设备: {})...", BUNDLE_NAME, target));
    let out = Command::new(&hdc)
        .args(["-t", &target, "uninstall", BUNDLE_NAME])
        .env("PATH", host_path_env())
        .output()
        .map_err(|e| format!("执行 hdc uninstall 失败: {}", e))?;
    let msg = format!(
        "{} {}",
        String::from_utf8_lossy(&out.stdout).trim(),
        String::from_utf8_lossy(&out.stderr).trim()
    );
    emitter.log(&format!("hdc uninstall: {}", msg.trim()));
    Ok(())
}

fn create_signing_stub_project(dir: &Path) -> Result<(), String> {
    fs::create_dir_all(dir.join("AppScope")).map_err(|e| e.to_string())?;
    fs::create_dir_all(dir.join("entry/src/main/resources/base/profile")).map_err(|e| e.to_string())?;

    let app_json5 = r#"{
  "app": {
    "bundleName": "com.aptohos.display",
    "vendor": "aptohos",
    "versionCode": 1000000,
    "versionName": "1.0.0",
    "icon": "$media:layered_image",
    "label": "$string:app_name"
  }
}
"#;
    let build_profile = r#"{
  "app": {
    "signingConfigs": [],
    "products": [
      {
        "name": "default",
        "signingConfig": "default",
        "targetSdkVersion": "26.0.0",
        "compatibleSdkVersion": "26.0.0",
        "runtimeOS": "HarmonyOS"
      }
    ],
    "buildModeSet": [
      { "name": "debug" },
      { "name": "release" }
    ]
  },
  "modules": [
    {
      "name": "entry",
      "srcPath": "./entry",
      "targets": [
        {
          "name": "default",
          "applyToProducts": ["default"]
        }
      ]
    }
  ]
}
"#;
    let module_json5 = r#"{
  "module": {
    "name": "entry",
    "type": "entry",
    "description": "$string:module_desc",
    "mainElement": "EntryAbility",
    "deviceTypes": ["2in1", "tablet", "phone"],
    "requestPermissions": [
      { "name": "ohos.permission.INTERNET" },
      { "name": "ohos.permission.SET_ABILITY_INSTANCE_INFO" }
    ],
    "deliveryWithInstall": true,
    "installationFree": false,
    "pages": "$profile:main_pages",
    "abilities": [
      {
        "name": "EntryAbility",
        "srcEntry": "./ets/entryability/EntryAbility.ets",
        "launchType": "multiton",
        "exported": true
      }
    ]
  }
}
"#;
    let oh_pkg = r#"{
  "modelVersion": "6.0.0",
  "name": "apt-ohos-display-sign",
  "version": "1.0.0"
}
"#;
    let entry_build_profile = r#"{
  "apiType": "stageMode",
  "targets": [{ "name": "default" }]
}
"#;

    fs::write(dir.join("AppScope/app.json5"), app_json5).map_err(|e| e.to_string())?;
    fs::write(dir.join("build-profile.json5"), build_profile).map_err(|e| e.to_string())?;
    fs::write(dir.join("entry/src/main/module.json5"), module_json5).map_err(|e| e.to_string())?;
    fs::write(dir.join("oh-package.json5"), oh_pkg).map_err(|e| e.to_string())?;
    fs::write(dir.join("entry/build-profile.json5"), entry_build_profile).map_err(|e| e.to_string())?;
    Ok(())
}

struct SigningMaterial {
    certpath: String,
    profile: String,
    store_file: String,
    key_alias: String,
    sign_alg: String,
    store_password_enc: String,
    key_password_enc: String,
}

fn parse_signing_material(profile_path: &Path) -> Result<SigningMaterial, String> {
    let text = fs::read_to_string(profile_path)
        .map_err(|e| format!("读取 {} 失败: {}", profile_path.display(), e))?;
    let certpath = extract_json_string(&text, "certpath")
        .ok_or_else(|| "build-profile.json5 中缺少 certpath".to_string())?;
    let profile = extract_json_string(&text, "profile")
        .ok_or_else(|| "build-profile.json5 中缺少 profile".to_string())?;
    let store_file = extract_json_string(&text, "storeFile")
        .ok_or_else(|| "build-profile.json5 中缺少 storeFile".to_string())?;
    let key_alias = extract_json_string(&text, "keyAlias").unwrap_or_else(|| "debugKey".to_string());
    let sign_alg = extract_json_string(&text, "signAlg").unwrap_or_else(|| "SHA256withECDSA".to_string());
    let store_password_enc = extract_json_string(&text, "storePassword")
        .ok_or_else(|| "build-profile.json5 中缺少 storePassword".to_string())?;
    let key_password_enc = extract_json_string(&text, "keyPassword")
        .ok_or_else(|| "build-profile.json5 中缺少 keyPassword".to_string())?;
    Ok(SigningMaterial {
        certpath,
        profile,
        store_file,
        key_alias,
        sign_alg,
        store_password_enc,
        key_password_enc,
    })
}

/// Automatically provision debug signing certs via logged-in Huawei Account,
/// decrypt the keystore credentials in pure Rust, sign `unsigned_hap` via `hap-sign-tool`,
/// and install onto the connected HarmonyOS PC via `hdc install -r`.
pub fn sign_and_install_hap(
    unsigned_hap: &Path,
    force_regen: bool,
    emitter: &EventEmitter,
) -> Result<(), String> {
    if !unsigned_hap.is_file() {
        return Err(format!("未找到未签名 HAP 包: {}", unsigned_hap.display()));
    }

    let deveco = find_host_tool("devecocli")
        .ok_or_else(|| "未找到 devecocli。可运行 `apt-ohos setup-signing-tools` 一键自动安装签名工具链，或加 `--skip-hap` 跳过图形容器安装。".to_string())?;
    let sign_tool = find_host_tool("hap-sign-tool")
        .ok_or_else(|| "未找到 hap-sign-tool。可运行 `apt-ohos setup-signing-tools` 一键自动安装签名工具链，或安装华为 Command Line Tools。".to_string())?;
    let hdc = find_host_tool("hdc")
        .ok_or_else(|| "未找到 hdc。可运行 `apt-ohos setup-signing-tools` 一键自动安装签名工具链，或安装华为 Command Line Tools。".to_string())?;

    // 1. Verify Huawei account login
    let auth = check_auth_status();
    if !auth.logged_in {
        return Err("尚未登录华为开发者账号，请先运行 `devecocli auth login` 登录。".to_string());
    }
    emitter.log(&format!(
        "华为开发者账号已登录: {}",
        auth.user.as_deref().unwrap_or("unknown")
    ));

    // 2. Verify connected HarmonyOS target
    let target = ensure_hdc_target()?;
    emitter.log(&format!("检测到 HarmonyOS 设备: {}", target));

    // 3. Provision signing certificate & profile via temporary minimal stub project
    let pid = std::process::id();
    let stub_dir = PathBuf::from(format!("/tmp/apt-ohos-sign-stub-{}", pid));
    let _ = fs::remove_dir_all(&stub_dir);
    create_signing_stub_project(&stub_dir)?;

    emitter.log("正在通过华为账号自动申请/同步调试签名证书与 Profile...");
    let mut gen_cmd = Command::new(&deveco);
    gen_cmd
        .args(["signature", "generate"])
        .current_dir(&stub_dir)
        .env("PATH", host_path_env());
    if force_regen {
        gen_cmd.arg("--force");
    }
    let gen_out = gen_cmd
        .output()
        .map_err(|e| format!("执行 devecocli signature generate 失败: {}", e))?;
    let gen_stdout = String::from_utf8_lossy(&gen_out.stdout);
    let gen_stderr = String::from_utf8_lossy(&gen_out.stderr);
    for line in gen_stdout.lines().chain(gen_stderr.lines()) {
        let t = line.trim();
        if !t.is_empty() {
            emitter.log(&format!("[devecocli] {}", t));
        }
    }
    if !gen_out.status.success() {
        let _ = fs::remove_dir_all(&stub_dir);
        return Err(format!(
            "自动申请签名证书失败 (exit {:?}): {}",
            gen_out.status.code(),
            gen_stderr.trim()
        ));
    }

    // 4. Parse signingConfigs & decrypt passwords natively in Rust
    let mat = match parse_signing_material(&stub_dir.join("build-profile.json5")) {
        Ok(m) => m,
        Err(e) => {
            let _ = fs::remove_dir_all(&stub_dir);
            return Err(e);
        }
    };
    let config_dir = Path::new(&mat.store_file)
        .parent()
        .ok_or_else(|| format!("无效的 storeFile 路径: {}", mat.store_file))?;

    emitter.log("正在使用 Rust 原生引擎解密本地签名凭据...");
    let store_pwd = decrypt_ohos_password(config_dir, &mat.store_password_enc)
        .map_err(|e| format!("解密 storePassword 失败: {}", e))?;
    let key_pwd = decrypt_ohos_password(config_dir, &mat.key_password_enc)
        .map_err(|e| format!("解密 keyPassword 失败: {}", e))?;

    // 5. Sign unsigned HAP via hap-sign-tool sign-app
    let signed_hap = PathBuf::from(format!("/tmp/apt-ohos-display-signed-{}.hap", pid));
    let _ = fs::remove_file(&signed_hap);
    emitter.log(&format!(
        "正在对未签名 HAP 执行签名: {} -> {}",
        unsigned_hap.display(),
        signed_hap.display()
    ));

    let sign_out = Command::new(&sign_tool)
        .args([
            "sign-app",
            "-mode", "localSign",
            "-keyAlias", &mat.key_alias,
            "-keyPwd", &key_pwd,
            "-appCertFile", &mat.certpath,
            "-profileFile", &mat.profile,
            "-inFile", &unsigned_hap.to_string_lossy(),
            "-signAlg", &mat.sign_alg,
            "-keystoreFile", &mat.store_file,
            "-keystorePwd", &store_pwd,
            "-outFile", &signed_hap.to_string_lossy(),
            "-compatibleVersion", "9",
        ])
        .env("PATH", host_path_env())
        .output()
        .map_err(|e| format!("执行 hap-sign-tool 失败: {}", e))?;

    let sign_stdout = String::from_utf8_lossy(&sign_out.stdout);
    let sign_stderr = String::from_utf8_lossy(&sign_out.stderr);
    for line in sign_stdout.lines().chain(sign_stderr.lines()) {
        let t = line.trim();
        if !t.is_empty() && !t.contains("Pwd") {
            emitter.log(&format!("[hap-sign-tool] {}", t));
        }
    }
    let _ = fs::remove_dir_all(&stub_dir);

    if !sign_out.status.success() || !signed_hap.is_file() {
        let _ = fs::remove_file(&signed_hap);
        return Err(format!(
            "HAP 签名失败 (exit {:?}): {}",
            sign_out.status.code(),
            sign_stderr.trim()
        ));
    }

    // 6. Install signed HAP via hdc install -r
    emitter.log(&format!("正在将已签名 HAP 安装到本机 ({})...", target));
    let inst_out = Command::new(&hdc)
        .args([
            "-t",
            &target,
            "install",
            "-r",
            &signed_hap.to_string_lossy(),
        ])
        .env("PATH", host_path_env())
        .output()
        .map_err(|e| format!("执行 hdc install 失败: {}", e))?;

    let inst_text = format!(
        "{}\n{}",
        String::from_utf8_lossy(&inst_out.stdout),
        String::from_utf8_lossy(&inst_out.stderr)
    );
    for line in inst_text.lines() {
        let t = line.trim();
        if !t.is_empty() {
            emitter.log(&format!("[hdc] {}", t));
        }
    }
    let _ = fs::remove_file(&signed_hap);

    if !inst_out.status.success() || inst_text.contains("error:") || inst_text.contains("fail") && !inst_text.contains("successfully") {
        return Err(format!("hdc 安装 HAP 失败: {}", inst_text.trim()));
    }

    emitter.log("GUI 显示容器 HAP (com.aptohos.display) 自动签名并安装成功！");
    Ok(())
}

pub fn print_auth_json() {
    let auth = check_auth_status();
    let detected_port = detect_system_hdc_port().map(|p| p.to_string());
    let target = ensure_hdc_target().ok();
    let unauthorized = if target.is_none() {
        list_hdc_targets_detailed().unauthorized.into_iter().next()
    } else {
        None
    };
    let key_desync = target.is_none() && unauthorized.is_none() && detect_hdc_key_desync();
    let hap = target
        .as_deref()
        .map(is_hap_installed_on_target)
        .unwrap_or(false);
    let has_brew = find_host_tool("brew").is_some();
    let has_hdc = find_host_tool("hdc").is_some();
    let has_sign = find_host_tool("hap-sign-tool").is_some();
    let ready = auth.has_devecocli && has_hdc && has_sign;
    println!(
        "{{\"hasBrew\":{},\"hasDevecocli\":{},\"hasHdc\":{},\"hasHapSignTool\":{},\"signingToolsReady\":{},\"loggedIn\":{},\"user\":{},\"hdcTarget\":{},\"hdcDetectedPort\":{},\"hdcUnauthorizedTarget\":{},\"hdcKeyDesync\":{},\"hapInstalled\":{}}}",
        has_brew,
        auth.has_devecocli,
        has_hdc,
        has_sign,
        ready,
        auth.logged_in,
        json_opt_str(&auth.user),
        json_opt_str(&target),
        json_opt_str(&detected_port),
        json_opt_str(&unauthorized),
        key_desync,
        hap,
    );
}

pub fn print_decrypt_test(profile_path: &Path) -> Result<(), String> {
    let mat = parse_signing_material(profile_path)?;
    let config_dir = Path::new(&mat.store_file)
        .parent()
        .ok_or_else(|| "bad storeFile path".to_string())?;
    let p1 = decrypt_ohos_password(config_dir, &mat.store_password_enc)?;
    let p2 = decrypt_ohos_password(config_dir, &mat.key_password_enc)?;
    println!(
        "{{\"ok\":true,\"keyAlias\":{},\"signAlg\":{},\"storePwdLen\":{},\"keyPwdLen\":{}}}",
        json_str(&mat.key_alias),
        json_str(&mat.sign_alg),
        p1.len(),
        p2.len()
    );
    Ok(())
}
