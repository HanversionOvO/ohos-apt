//! Native Rust deployment, environment configuration, mirror switching,
//! GUI package installation, service control, repair, and uninstallation.

use crate::crypto::sha256_file_hex;
use crate::hap::{
    check_auth_status, detect_hdc_key_desync, detect_system_hdc_port, ensure_hdc_target,
    find_host_tool, home_dir, host_path_env, is_hap_installed_on_target,
    list_hdc_targets_detailed, sign_and_install_hap, uninstall_hap,
};
use crate::json::{json_opt_str, json_str, EventEmitter};
use crate::shell::{
    clean_host_rc, configure_host_rc, configure_linux_command, configure_linux_root_command,
    get_default_shell, in_linux_env, init_linux_home, is_activated, is_host_rc_configured,
    list_installed_shells, LINUX_HOME, LINUX_USER,
};
use crate::update::fetch_remote_manifest;
use std::env;
use std::fs;
use std::io::{BufRead, BufReader};
use std::os::unix::fs::{symlink, PermissionsExt};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::OnceLock;
use std::time::{Duration, Instant};

extern "C" {
    fn kill(pid: i32, sig: i32) -> i32;
}

pub const DEFAULT_ROOT: &str = "/opt/apt-ohos";
pub const DEFAULT_MIRROR: &str = "https://mirrors.tuna.tsinghua.edu.cn/ubuntu-ports";
pub const UBUNTU_TAR_NAME: &str = "ubuntu-base-24.04.5-base-arm64.tar.gz";
pub const RUNTIME_TAR_NAME: &str = "apt-ohos-runtime-arm64.tar.gz";
pub const UNSIGNED_HAP_NAME: &str = "apt-ohos-display-unsigned.hap";

const DEFAULT_RELEASE_VERSION: &str = "v1.0.0";

static PROBED_RELEASE_BASES: OnceLock<Vec<String>> = OnceLock::new();

pub(crate) const GLIBC_CORE_LIBS: &[&str] = &[
    "ld-linux-aarch64.so.1",
    "libc.so.6",
    "libm.so.6",
    "libdl.so.2",
    "libpthread.so.0",
    "librt.so.1",
    "libresolv.so.2",
    "libanl.so.1",
    "libBrokenLocale.so.1",
    "libnsl.so.1",
    "libutil.so.1",
    "libmvec.so.1",
    "libnss_compat.so.2",
    "libnss_dns.so.2",
    "libnss_files.so.2",
    "libnss_hesiod.so.2",
];

const GUI_APT_PACKAGES: &[&str] = &[
    "ca-certificates",
    "curl",
    "tigervnc-standalone-server",
    "openbox",
    "dbus-x11",
    "x11-xserver-utils",
    "x11-utils",
    "x11-apps",
    "libxdamage1",
    "libxcomposite1",
    "libxfixes3",
    "libxtst6",
    "libxext6",
    "mesa-utils",
    "libgl1-mesa-dri",
    "libegl-mesa0",
    "libgles2",
    "libglx-mesa0",
    "fonts-dejavu-core",
    "fonts-noto-cjk",
    "adwaita-icon-theme",
    "xterm",
];

pub struct InstallConfig {
    pub root: PathBuf,
    pub mirror: String,
    pub dist_dir: Option<PathBuf>,
    pub release_base: Option<String>,
    pub cache_dir: PathBuf,
    pub bin_dir: PathBuf,
    pub with_gui: bool,
    pub skip_hap: bool,
    pub force_hap_sign: bool,
}

pub(crate) fn run_streamed(cmd: &mut Command, emitter: &EventEmitter, prefix: &str) -> Result<(), String> {
    cmd.stdout(Stdio::piped()).stderr(Stdio::piped());
    let mut child = cmd
        .spawn()
        .map_err(|e| format!("启动命令失败 ({}): {}", prefix, e))?;

    let stdout = child.stdout.take();
    let stderr = child.stderr.take();

    let mut err_lines = Vec::new();
    let t_err = stderr.map(|se| {
        let pfx = prefix.to_string();
        let json_mode = emitter.json_mode;
        std::thread::spawn(move || {
            let em = EventEmitter { json_mode };
            let mut lines = Vec::new();
            let reader = BufReader::new(se);
            for line in reader.lines().flatten() {
                let t = line.trim().to_string();
                if !t.is_empty() {
                    em.log(&format!("[{}] {}", pfx, t));
                    lines.push(t);
                }
            }
            lines
        })
    });

    if let Some(so) = stdout {
        let reader = BufReader::new(so);
        for line in reader.lines().flatten() {
            let t = line.trim();
            if !t.is_empty() {
                emitter.log(&format!("[{}] {}", prefix, t));
            }
        }
    }

    if let Some(h) = t_err {
        if let Ok(v) = h.join() {
            err_lines = v;
        }
    }

    let status = child.wait().map_err(|e| format!("等待命令失败 ({}): {}", prefix, e))?;
    if !status.success() {
        let tail = err_lines.into_iter().rev().take(5).collect::<Vec<_>>().into_iter().rev().collect::<Vec<_>>().join(" | ");
        return Err(format!("{} 执行失败 (exit {:?}): {}", prefix, status.code(), tail));
    }
    Ok(())
}

pub(crate) fn chmod_mode(p: &Path, mode: u32) {
    let _ = fs::set_permissions(p, fs::Permissions::from_mode(mode));
}

pub(crate) fn atomic_copy_file(src: &Path, dst: &Path, mode: u32) -> Result<(), String> {
    if let Some(parent) = dst.parent() {
        fs::create_dir_all(parent).map_err(|e| format!("mkdir {}: {}", parent.display(), e))?;
    }
    let tmp = PathBuf::from(format!("{}.new.{}", dst.display(), std::process::id()));
    let _ = fs::remove_file(&tmp);
    fs::copy(src, &tmp).map_err(|e| format!("copy {} -> {}: {}", src.display(), tmp.display(), e))?;
    chmod_mode(&tmp, mode);
    fs::rename(&tmp, dst).map_err(|e| {
        let _ = fs::remove_file(&tmp);
        format!("rename {} -> {}: {}", tmp.display(), dst.display(), e)
    })?;
    Ok(())
}

pub(crate) fn atomic_copy_dir_recursive(src: &Path, dst: &Path) -> Result<(), String> {
    fs::create_dir_all(dst).map_err(|e| format!("mkdir {}: {}", dst.display(), e))?;
    for entry in fs::read_dir(src).map_err(|e| format!("readdir {}: {}", src.display(), e))? {
        let entry = entry.map_err(|e| e.to_string())?;
        let sp = entry.path();
        let dp = dst.join(entry.file_name());
        let meta = fs::symlink_metadata(&sp).map_err(|e| e.to_string())?;
        if meta.file_type().is_symlink() {
            let target = fs::read_link(&sp).map_err(|e| e.to_string())?;
            let tmp = PathBuf::from(format!("{}.new.{}", dp.display(), std::process::id()));
            let _ = fs::remove_file(&tmp);
            symlink(&target, &tmp).map_err(|e| format!("symlink {}: {}", tmp.display(), e))?;
            fs::rename(&tmp, &dp).map_err(|e| {
                let _ = fs::remove_file(&tmp);
                format!("rename symlink {}: {}", dp.display(), e)
            })?;
        } else if meta.is_dir() {
            atomic_copy_dir_recursive(&sp, &dp)?;
        } else {
            let mode = meta.permissions().mode() & 0o7777;
            atomic_copy_file(&sp, &dp, if mode == 0 { 0o644 } else { mode })?;
        }
    }
    Ok(())
}

fn copy_dir_recursive(src: &Path, dst: &Path) -> Result<(), String> {
    fs::create_dir_all(dst).map_err(|e| format!("mkdir {}: {}", dst.display(), e))?;
    for entry in fs::read_dir(src).map_err(|e| format!("readdir {}: {}", src.display(), e))? {
        let entry = entry.map_err(|e| e.to_string())?;
        let sp = entry.path();
        let dp = dst.join(entry.file_name());
        let meta = fs::symlink_metadata(&sp).map_err(|e| e.to_string())?;
        if meta.file_type().is_symlink() {
            let target = fs::read_link(&sp).map_err(|e| e.to_string())?;
            let _ = fs::remove_file(&dp);
            symlink(&target, &dp).map_err(|e| format!("symlink {}: {}", dp.display(), e))?;
        } else if meta.is_dir() {
            copy_dir_recursive(&sp, &dp)?;
        } else {
            fs::copy(&sp, &dp).map_err(|e| format!("copy {} -> {}: {}", sp.display(), dp.display(), e))?;
            chmod_mode(&dp, meta.permissions().mode() & 0o7777);
        }
    }
    Ok(())
}

pub(crate) fn download_file(url: &str, dest: &Path, emitter: &EventEmitter) -> Result<(), String> {
    if let Some(parent) = dest.parent() {
        fs::create_dir_all(parent).map_err(|e| e.to_string())?;
    }
    let part = PathBuf::from(format!("{}.part", dest.display()));
    let _ = fs::remove_file(&part);
    emitter.log(&format!("正在下载 {} ...", url));
    let curl = find_host_tool("curl").unwrap_or_else(|| PathBuf::from("curl"));
    let mut cmd = Command::new(curl);
    cmd.args([
        "-fL",
        "--retry",
        "3",
        "--connect-timeout",
        "15",
        "-sS",
        url,
        "-o",
        &part.to_string_lossy(),
    ])
    .env("PATH", host_path_env());
    run_streamed(&mut cmd, emitter, "curl")?;
    fs::rename(&part, dest).map_err(|e| format!("保存下载文件失败: {}", e))?;
    Ok(())
}

fn probe_release_origin(base: &str) -> Option<u128> {
    let url = format!("{}/SHA256SUMS", base.trim_end_matches('/'));
    let curl = find_host_tool("curl").unwrap_or_else(|| PathBuf::from("curl"));
    let started = Instant::now();
    let out = Command::new(curl)
        .args(["-fsSL", "--connect-timeout", "3", "--max-time", "5", &url])
        .env("PATH", host_path_env())
        .output()
        .ok()?;
    if !out.status.success() {
        return None;
    }
    let body = String::from_utf8_lossy(&out.stdout);
    if body.contains("apt-ohos-engine-ohos-arm64") {
        Some(started.elapsed().as_millis())
    } else {
        None
    }
}

pub(crate) fn select_release_bases_for_version(ver: &str, emitter: &EventEmitter) -> Vec<String> {
    let pref = env::var("APT_OHOS_SOURCE").unwrap_or_else(|_| "auto".to_string());
    let gc_base = format!("https://gitcode.com/MikannQAQ/ohos-apt/releases/download/{}", ver);
    let gh_base = format!("https://github.com/HanversionOvO/ohos-apt/releases/download/{}", ver);
    let site_base = format!("https://apt.ohos.wiki/releases/download/{}", ver);

    if pref.eq_ignore_ascii_case("gitcode") {
        return vec![gc_base, gh_base, site_base];
    }
    if pref.eq_ignore_ascii_case("github") {
        return vec![gh_base, gc_base, site_base];
    }

    emitter.log(&format!("正在并行检测 GitCode / GitHub 线路延迟 ({})...", ver));
    let gc_clone = gc_base.clone();
    let gh_clone = gh_base.clone();
    let t_gc = std::thread::spawn(move || probe_release_origin(&gc_clone));
    let t_gh = std::thread::spawn(move || probe_release_origin(&gh_clone));
    let gc_ms = t_gc.join().ok().flatten();
    let gh_ms = t_gh.join().ok().flatten();
    match (gc_ms, gh_ms) {
        (Some(g), Some(h)) if g <= h => {
            emitter.log(&format!("自动选路: GitCode ({}ms) 优先于 GitHub ({}ms)", g, h));
            vec![gc_base, gh_base, site_base]
        }
        (Some(g), Some(h)) => {
            emitter.log(&format!("自动选路: GitHub ({}ms) 优先于 GitCode ({}ms)", h, g));
            vec![gh_base, gc_base, site_base]
        }
        (Some(g), None) => {
            emitter.log(&format!("自动选路: GitCode ({}ms) [GitHub 不可达]", g));
            vec![gc_base, gh_base, site_base]
        }
        (None, Some(h)) => {
            emitter.log(&format!("自动选路: GitHub ({}ms) [GitCode 不可达]", h));
            vec![gh_base, gc_base, site_base]
        }
        (None, None) => {
            emitter.log("直连测速超时，使用 apt.ohos.wiki -> GitCode -> GitHub 回退顺序");
            vec![site_base, gc_base, gh_base]
        }
    }
}

fn select_auto_release_bases(emitter: &EventEmitter) -> Vec<String> {
    let ver = env::var("APT_OHOS_VERSION")
        .ok()
        .filter(|v| !v.is_empty() && v != "latest")
        .unwrap_or_else(|| DEFAULT_RELEASE_VERSION.to_string());
    PROBED_RELEASE_BASES
        .get_or_init(|| select_release_bases_for_version(&ver, emitter))
        .clone()
}

fn default_release_urls(filename: &str, emitter: &EventEmitter) -> Vec<String> {
    select_auto_release_bases(emitter)
        .into_iter()
        .map(|b| format!("{}/{}", b.trim_end_matches('/'), filename))
        .collect()
}

fn resolve_artifact(
    filename: &str,
    expected_sha256: Option<&str>,
    dist_dir: &Option<PathBuf>,
    release_base: &Option<String>,
    cache_dir: &Path,
    extra_urls: &[String],
    emitter: &EventEmitter,
) -> Result<PathBuf, String> {
    if let Some(dir) = dist_dir {
        let local = dir.join(filename);
        if local.is_file() {
            emitter.log(&format!("使用本地制品: {}", local.display()));
            return Ok(local);
        }
    }
    if let Ok(local_dist) = env::var("APT_OHOS_LOCAL_DIST") {
        let p = PathBuf::from(local_dist).join(filename);
        if p.is_file() {
            emitter.log(&format!("使用本地制品 (APT_OHOS_LOCAL_DIST): {}", p.display()));
            return Ok(p);
        }
    }
    let exp = expected_sha256.filter(|s| !s.is_empty());
    let cached = cache_dir.join(filename);
    if cached.is_file() && fs::metadata(&cached).map(|m| m.len() > 1024).unwrap_or(false) {
        if let Some(expected) = exp {
            if let Ok(actual) = sha256_file_hex(&cached) {
                if actual == expected {
                    emitter.log(&format!(
                        "复用已校验缓存: {} ({})",
                        cached.display(),
                        &actual[..12.min(actual.len())]
                    ));
                    return Ok(cached);
                }
                emitter.log(&format!(
                    "本地缓存已过期 ({} != {})，清理并重新下载最新 {}...",
                    &actual[..12.min(actual.len())],
                    &expected[..12.min(expected.len())],
                    filename
                ));
                let _ = fs::remove_file(&cached);
            } else {
                let _ = fs::remove_file(&cached);
            }
        } else {
            emitter.log(&format!("复用本地缓存: {}", cached.display()));
            return Ok(cached);
        }
    }

    let mut urls: Vec<String> = Vec::new();
    let mut push_unique = |u: String| {
        if !u.is_empty() && !urls.contains(&u) {
            urls.push(u);
        }
    };
    if let Some(base) = release_base {
        push_unique(format!("{}/{}", base.trim_end_matches('/'), filename));
    }
    if let Ok(base) = env::var("APT_OHOS_RELEASE_BASE") {
        if !base.is_empty() {
            push_unique(format!("{}/{}", base.trim_end_matches('/'), filename));
        }
    }
    if let Ok(fbs) = env::var("APT_OHOS_FALLBACK_BASES") {
        for b in fbs.split(',') {
            let b = b.trim();
            if !b.is_empty() {
                push_unique(format!("{}/{}", b.trim_end_matches('/'), filename));
            }
        }
    }
    // Check saved installer source config (~/.apt-ohos-source) for subsequent TUI runs
    if let Ok(saved) = fs::read_to_string(home_dir().join(".apt-ohos-source")) {
        for line in saved.lines() {
            if let Some(d) = line.strip_prefix("APT_OHOS_LOCAL_DIST=") {
                let p = PathBuf::from(d.trim()).join(filename);
                if p.is_file() {
                    emitter.log(&format!("使用已记录的本地制品: {}", p.display()));
                    return Ok(p);
                }
            }
            if let Some(b) = line.strip_prefix("APT_OHOS_RELEASE_BASE=") {
                let b = b.trim();
                if !b.is_empty() {
                    push_unique(format!("{}/{}", b.trim_end_matches('/'), filename));
                }
            }
            if let Some(fbs) = line.strip_prefix("APT_OHOS_FALLBACK_BASES=") {
                for b in fbs.split(',') {
                    let b = b.trim();
                    if !b.is_empty() {
                        push_unique(format!("{}/{}", b.trim_end_matches('/'), filename));
                    }
                }
            }
        }
    }
    for u in extra_urls {
        push_unique(u.clone());
    }

    let mut last_err = format!("未找到 {}，且未配置下载地址", filename);
    for url in urls {
        match download_file(&url, &cached, emitter) {
            Ok(()) => {
                if let Some(expected) = exp {
                    match sha256_file_hex(&cached) {
                        Ok(actual) if actual == expected => {
                            emitter.log(&format!(
                                "SHA-256 校验通过: {} ({})",
                                filename,
                                &actual[..12.min(actual.len())]
                            ));
                            return Ok(cached);
                        }
                        Ok(actual) => {
                            let _ = fs::remove_file(&cached);
                            last_err = format!(
                                "{} SHA-256 不匹配 (期望 {}, 实际 {})",
                                filename,
                                &expected[..12.min(expected.len())],
                                &actual[..12.min(actual.len())]
                            );
                            emitter.log(&format!("! {}，切换备选线路重试...", last_err));
                            continue;
                        }
                        Err(e) => {
                            let _ = fs::remove_file(&cached);
                            last_err = e;
                            continue;
                        }
                    }
                }
                return Ok(cached);
            }
            Err(e) => {
                emitter.log(&format!("下载失败 ({}): {}", url, e));
                last_err = e;
            }
        }
    }
    Err(last_err)
}

pub fn write_ubuntu_sources(root: &Path, mirror: &str) -> Result<(), String> {
    let dir = root.join("etc/apt/sources.list.d");
    fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    let _ = fs::remove_file(root.join("etc/apt/sources.list"));
    let content = format!(
        "Types: deb\nURIs: {}\nSuites: noble noble-updates noble-backports noble-security\nComponents: main universe restricted multiverse\nSigned-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg\n",
        mirror.trim()
    );
    fs::write(dir.join("ubuntu.sources"), content).map_err(|e| e.to_string())
}

fn default_engine_bin_dir() -> PathBuf {
    if let Ok(exe) = env::current_exe() {
        if let Some(parent) = exe.parent() {
            if parent.file_name().and_then(|n| n.to_str()) == Some("bin")
                && !parent.to_string_lossy().contains("target/release")
            {
                return parent.to_path_buf();
            }
        }
    }
    let hb = home_dir().join(".harmonybrew/bin");
    if hb.is_dir() {
        hb
    } else {
        home_dir().join(".local/bin")
    }
}

fn run_systemctl(root: &Path, action: &str, unit: &str, emitter: &EventEmitter) -> Result<(), String> {
    let sctl = root.join("usr/bin/systemctl");
    if !sctl.is_file() {
        return Err(format!("未找到 {}", sctl.display()));
    }
    let bin_dir = default_engine_bin_dir();
    let shell_path = get_default_shell(root);
    let mut cmd = Command::new(&sctl);
    configure_linux_root_command(&mut cmd, root, &bin_dir, &shell_path);
    cmd.args([action, unit]);
    run_streamed(&mut cmd, emitter, "systemctl")
}

fn ancestor_pids() -> Vec<i32> {
    let mut set = Vec::new();
    let mut cur = std::process::id() as i32;
    for _ in 0..32 {
        if cur <= 1 || set.contains(&cur) {
            break;
        }
        set.push(cur);
        let Ok(stat) = fs::read_to_string(format!("/proc/{}/stat", cur)) else {
            break;
        };
        // Format: pid (comm) state ppid ...
        let Some(rparen) = stat.rfind(')') else { break };
        let rest = stat[rparen + 1..].trim_start();
        let mut parts = rest.split_whitespace();
        let _state = parts.next();
        let Some(ppid_str) = parts.next() else { break };
        let Ok(ppid) = ppid_str.parse::<i32>() else { break };
        cur = ppid;
    }
    set
}

fn cmd_basename(arg: &str) -> &str {
    arg.rsplit('/').next().unwrap_or(arg)
}

/// Scan /proc/<pid>/cmdline (exact NUL-delimited argv matching, never matching
/// self/ancestors or `bash -c` scripts) and terminate any orphaned apt-ohos
/// GPU/GUI daemon processes even when PID files were deleted or stale.
pub fn cleanup_orphan_daemons(root: &Path, target: &str, emitter: &EventEmitter) {
    let skip_pids = ancestor_pids();
    let virgl_sock = format!("{}/tmp/.virgl_test", root.display());
    let match_gpu = target == "gpu" || target == "all";
    let match_gui = target == "gui" || target == "all";

    let find_targets = || -> Vec<(i32, String)> {
        let mut found = Vec::new();
        let Ok(entries) = fs::read_dir("/proc") else {
            return found;
        };
        for ent in entries.flatten() {
            let name = ent.file_name();
            let Some(pid_str) = name.to_str() else { continue };
            let Ok(pid) = pid_str.parse::<i32>() else { continue };
            if pid <= 1 || skip_pids.contains(&pid) {
                continue;
            }
            let Ok(raw) = fs::read(ent.path().join("cmdline")) else { continue };
            if raw.is_empty() {
                continue;
            }
            let argv: Vec<String> = raw
                .split(|&b| b == 0)
                .filter(|s| !s.is_empty())
                .map(|s| String::from_utf8_lossy(s).into_owned())
                .collect();
            if argv.is_empty() {
                continue;
            }
            let a0 = cmd_basename(&argv[0]);
            let a1 = argv.get(1).map(|s| s.as_str()).unwrap_or("");
            let a1_base = cmd_basename(a1);

            let is_gui = a0 == "apt-ohos-gui-start"
                || ((a0 == "bash" || a0 == "sh") && a1_base == "apt-ohos-gui-start")
                || (a0 == "Xtigervnc" && argv.iter().skip(1).any(|a| a == ":1"))
                || a0 == "apt-ohos-wm-bridge"
                || a0 == "openbox"
                || (a0 == "dbus-daemon"
                    && argv
                        .iter()
                        .skip(1)
                        .any(|a| a == "--address=unix:path=/run/apt-ohos-xdg/bus"));

            let is_gpu = a0 == "apt-ohos-gpu-start"
                || ((a0 == "bash" || a0 == "sh") && a1_base == "apt-ohos-gpu-start")
                || (a0 == "virgl_test_server"
                    && argv
                        .iter()
                        .skip(1)
                        .any(|a| a == &virgl_sock || a.ends_with("/tmp/.virgl_test")));

            if (match_gui && is_gui) || (match_gpu && is_gpu) {
                found.push((pid, argv.join(" ")));
            }
        }
        found
    };

    let targets = find_targets();
    if targets.is_empty() {
        return;
    }
    emitter.log(&format!("清理残留后台服务进程 ({} 个)...", targets.len()));
    for (pid, _) in &targets {
        unsafe {
            kill(*pid, 15 /* SIGTERM */);
        }
    }
    for _ in 0..10 {
        std::thread::sleep(Duration::from_millis(80));
        if find_targets().is_empty() {
            return;
        }
    }
    for (pid, _) in find_targets() {
        unsafe {
            kill(pid, 9 /* SIGKILL */);
        }
    }
    std::thread::sleep(Duration::from_millis(120));
}

pub fn control_service(root: &Path, action: &str, target: &str, emitter: &EventEmitter) -> Result<(), String> {
    match target {
        "gpu" => {
            if action == "stop" {
                let _ = run_systemctl(root, "stop", "apt-ohos-gpu", emitter);
                cleanup_orphan_daemons(root, "gpu", emitter);
                Ok(())
            } else if action == "restart" {
                let _ = run_systemctl(root, "stop", "apt-ohos-gpu", emitter);
                cleanup_orphan_daemons(root, "gpu", emitter);
                run_systemctl(root, "start", "apt-ohos-gpu", emitter)
            } else {
                run_systemctl(root, action, "apt-ohos-gpu", emitter)
            }
        }
        "gui" => {
            if action == "stop" {
                let _ = run_systemctl(root, "stop", "apt-ohos-gui", emitter);
                cleanup_orphan_daemons(root, "gui", emitter);
                Ok(())
            } else if action == "restart" {
                let _ = run_systemctl(root, "stop", "apt-ohos-gui", emitter);
                cleanup_orphan_daemons(root, "gui", emitter);
                run_systemctl(root, "start", "apt-ohos-gui", emitter)
            } else {
                run_systemctl(root, action, "apt-ohos-gui", emitter)
            }
        }
        "all" => {
            if action == "stop" {
                let _ = run_systemctl(root, "stop", "apt-ohos-gui", emitter);
                let _ = run_systemctl(root, "stop", "apt-ohos-gpu", emitter);
                cleanup_orphan_daemons(root, "all", emitter);
                Ok(())
            } else if action == "restart" {
                let _ = run_systemctl(root, "stop", "apt-ohos-gui", emitter);
                let _ = run_systemctl(root, "stop", "apt-ohos-gpu", emitter);
                cleanup_orphan_daemons(root, "all", emitter);
                run_systemctl(root, "start", "apt-ohos-gpu", emitter)?;
                run_systemctl(root, "start", "apt-ohos-gui", emitter)
            } else {
                run_systemctl(root, action, "apt-ohos-gpu", emitter)?;
                run_systemctl(root, action, "apt-ohos-gui", emitter)
            }
        }
        _ => Err(format!("未知服务目标: {} (可选: gpu, gui, all)", target)),
    }
}

pub fn is_service_active(root: &Path, unit: &str) -> bool {
    let pfile = root.join("run/apt-ohos-svc").join(format!("{}.pid", unit));
    let Ok(raw) = fs::read_to_string(pfile) else {
        return false;
    };
    let pid_str: String = raw.chars().filter(|c| c.is_ascii_digit()).collect();
    let Ok(pid) = pid_str.parse::<u32>() else {
        return false;
    };
    PathBuf::from(format!("/proc/{}", pid)).exists()
}

pub fn install_gui_stack(
    root: &Path,
    hap_path: Option<&Path>,
    dist_dir: &Option<PathBuf>,
    release_base: &Option<String>,
    cache_dir: &Path,
    skip_hap: bool,
    force_hap_sign: bool,
    emitter: &EventEmitter,
) -> Result<(), String> {
    let apt_get = root.join("usr/bin/apt-get");
    if !apt_get.is_file() {
        return Err(format!("apt-ohos 尚未安装于 {}", root.display()));
    }

    let bin_dir = default_engine_bin_dir();
    let shell_path = get_default_shell(root);

    emitter.log("正在更新 APT 软件源索引 (apt-get update)...");
    let mut upd = Command::new(&apt_get);
    configure_linux_root_command(&mut upd, root, &bin_dir, &shell_path);
    upd.arg("update").env("DEBIAN_FRONTEND", "noninteractive");
    run_streamed(&mut upd, emitter, "apt-get")?;

    emitter.log("正在安装 X11 / Openbox / Mesa virgl GPU / 中文字体组件...");
    let mut inst = Command::new(&apt_get);
    configure_linux_root_command(&mut inst, root, &bin_dir, &shell_path);
    inst.args(["install", "-y", "--no-install-recommends"])
        .args(GUI_APT_PACKAGES)
        .env("DEBIAN_FRONTEND", "noninteractive");
    run_streamed(&mut inst, emitter, "apt-get")?;

    // Run post-dpkg hook & ldconfig
    let post_dpkg = root.join("usr/libexec/apt-ohos-post-dpkg");
    if post_dpkg.is_file() {
        let mut pd = Command::new(&post_dpkg);
        configure_linux_root_command(&mut pd, root, &bin_dir, &shell_path);
        let _ = run_streamed(&mut pd, emitter, "post-dpkg");
    }

    // Sign & install HarmonyOS GUI display HAP
    if !skip_hap {
        let resolved_hap = match hap_path {
            Some(p) => p.to_path_buf(),
            None => {
                let manifest = fetch_remote_manifest(dist_dir).ok();
                let hap_sha = manifest.as_ref().map(|m| m.hap_sha256.as_str());
                let hap_fallback_urls = default_release_urls(UNSIGNED_HAP_NAME, emitter);
                resolve_artifact(
                    UNSIGNED_HAP_NAME,
                    hap_sha,
                    dist_dir,
                    release_base,
                    cache_dir,
                    &hap_fallback_urls,
                    emitter,
                )?
            }
        };
        sign_and_install_hap(&resolved_hap, force_hap_sign, emitter)?;
        crate::update::record_installed_hap_hash(root, &resolved_hap);
    }

    // Start GPU + GUI services
    emitter.log("正在启动 Maleoon 916 GPU 桥接服务与无缝 X11 桌面服务...");
    let _ = control_service(root, "restart", "all", emitter)?;
    Ok(())
}

pub fn install_full(cfg: &InstallConfig, emitter: &EventEmitter) -> Result<(), String> {
    let root_str = cfg.root.to_string_lossy().trim_end_matches('/').to_string();
    if root_str.is_empty() || !root_str.starts_with('/') {
        return Err(format!("安装路径必须是绝对路径: '{}'", root_str));
    }
    let root = PathBuf::from(&root_str);
    let total_steps: usize = if cfg.with_gui { 9 } else { 7 };

    // Step 1: Preflight & resolve artifacts
    emitter.step(1, total_steps, "preflight", "检查运行环境并获取安装包", "running");
    emitter.progress(5, "检查目标目录与制品...");
    fs::create_dir_all(&cfg.cache_dir).map_err(|e| e.to_string())?;

    let manifest = fetch_remote_manifest(&cfg.dist_dir).ok();
    let rt_expected_sha = manifest.as_ref().map(|m| m.runtime_sha256.as_str());
    let hap_expected_sha = manifest.as_ref().map(|m| m.hap_sha256.as_str());

    let ubuntu_urls: Vec<String> = vec![
        "https://mirrors.tuna.tsinghua.edu.cn/ubuntu-cdimage/ubuntu-base/releases/24.04/release/ubuntu-base-24.04.5-base-arm64.tar.gz".to_string(),
        "https://cdimage.ubuntu.com/ubuntu-base/releases/24.04/release/ubuntu-base-24.04.5-base-arm64.tar.gz".to_string(),
    ];
    let runtime_fallback_urls = default_release_urls(RUNTIME_TAR_NAME, emitter);
    let runtime_tar = resolve_artifact(
        RUNTIME_TAR_NAME,
        rt_expected_sha,
        &cfg.dist_dir,
        &cfg.release_base,
        &cfg.cache_dir,
        &runtime_fallback_urls,
        emitter,
    )?;
    emitter.progress(12, "准备基础根文件系统镜像...");
    let ubuntu_tar = resolve_artifact(
        UBUNTU_TAR_NAME,
        None,
        &cfg.dist_dir,
        &cfg.release_base,
        &cfg.cache_dir,
        &ubuntu_urls,
        emitter,
    )?;
    let hap_file = if cfg.with_gui && !cfg.skip_hap {
        let hap_urls = default_release_urls(UNSIGNED_HAP_NAME, emitter);
        Some(resolve_artifact(
            UNSIGNED_HAP_NAME,
            hap_expected_sha,
            &cfg.dist_dir,
            &cfg.release_base,
            &cfg.cache_dir,
            &hap_urls,
            emitter,
        )?)
    } else {
        None
    };
    emitter.step(1, total_steps, "preflight", "检查运行环境并获取安装包", "done");

    // Step 2: Extract Ubuntu 24.04 rootfs
    emitter.step(2, total_steps, "rootfs", "解压 Ubuntu 24.04 ARM64 Rootfs", "running");
    emitter.progress(22, &format!("解压到 {} ...", root.display()));
    if root.exists() {
        let _ = control_service(&root, "stop", "all", emitter);
        emitter.log(&format!("清理旧目录 {} ...", root.display()));
        fs::remove_dir_all(&root).map_err(|e| format!("清理 {} 失败: {}", root.display(), e))?;
    } else {
        cleanup_orphan_daemons(&root, "all", emitter);
    }
    fs::create_dir_all(&root).map_err(|e| format!("创建 {} 失败: {}", root.display(), e))?;

    let tar_bin = find_host_tool("tar").unwrap_or_else(|| PathBuf::from("tar"));
    let mut tar_cmd = Command::new(&tar_bin);
    tar_cmd
        .args([
            "--no-same-owner",
            "--no-same-permissions",
            "-xzf",
            &ubuntu_tar.to_string_lossy(),
            "-C",
            &root.to_string_lossy(),
        ])
        .env("PATH", host_path_env());
    run_streamed(&mut tar_cmd, emitter, "tar")?;

    for sub in [
        "tmp",
        "dev/shm",
        "run/empty-pci",
        "root/.config",
        "root/.cache",
        "root/.local/share/applications",
        "home",
        "opt",
        "rt/lib",
        "rt/sbin",
        "rt/bin",
        "usr/libexec",
        "usr/local/bin",
        "etc/ld.so.conf.d",
        "etc/systemd/system",
        "etc/apt/apt.conf.d",
        "etc/apt/sources.list.d",
    ] {
        fs::create_dir_all(root.join(sub)).map_err(|e| e.to_string())?;
    }
    chmod_mode(&root.join("tmp"), 0o1777);
    chmod_mode(&root.join("dev/shm"), 0o1777);
    chmod_mode(&root.join("run/empty-pci"), 0o555);
    emitter.step(2, total_steps, "rootfs", "解压 Ubuntu 24.04 ARM64 Rootfs", "done");

    // Step 3: Install patched glibc 2.39, hooked dpkg, virgl GPU bridge, wm-bridge, overlays
    emitter.step(3, total_steps, "runtime", "部署鸿蒙补丁 glibc / dpkg / GPU 与 Overlay", "running");
    emitter.progress(40, "解压 apt-ohos 运行时组件...");
    let stage = PathBuf::from(format!("/tmp/apt-ohos-rt-stage-{}", std::process::id()));
    let _ = fs::remove_dir_all(&stage);
    fs::create_dir_all(&stage).map_err(|e| e.to_string())?;
    let mut rt_cmd = Command::new(&tar_bin);
    rt_cmd
        .args([
            "--no-same-owner",
            "-xzf",
            &runtime_tar.to_string_lossy(),
            "-C",
            &stage.to_string_lossy(),
        ])
        .env("PATH", host_path_env());
    run_streamed(&mut rt_cmd, emitter, "runtime")?;

    // Copy glibc libs
    copy_dir_recursive(&stage.join("glibc/lib64"), &root.join("rt/lib"))?;
    fs::copy(
        stage.join("glibc/lib/ld-linux-aarch64.so.1"),
        root.join("rt/lib/ld-linux-aarch64.so.1"),
    )
    .map_err(|e| format!("复制 ld-linux-aarch64.so.1 失败: {}", e))?;
    chmod_mode(&root.join("rt/lib/ld-linux-aarch64.so.1"), 0o755);

    fs::copy(
        stage.join("static-rt/ld-static-apt-ohos.so"),
        root.join("rt/lib/ld-static-apt-ohos.so"),
    )
    .map_err(|e| format!("复制 ld-static-apt-ohos.so 失败: {}", e))?;
    chmod_mode(&root.join("rt/lib/ld-static-apt-ohos.so"), 0o755);

    for dst in [
        root.join("rt/sbin/ldconfig"),
        root.join("usr/sbin/ldconfig"),
        root.join("usr/sbin/ldconfig.real"),
    ] {
        fs::copy(stage.join("glibc/sbin/ldconfig"), &dst)
            .map_err(|e| format!("复制 ldconfig 到 {} 失败: {}", dst.display(), e))?;
        chmod_mode(&dst, 0o755);
    }

    if stage.join("glibc/usr/lib/gconv").is_dir() {
        copy_dir_recursive(&stage.join("glibc/usr/lib/gconv"), &root.join("usr/lib/gconv"))?;
    }

    // Wire multiarch glibc symlinks
    let multiarch = root.join("usr/lib/aarch64-linux-gnu");
    fs::create_dir_all(&multiarch).map_err(|e| e.to_string())?;
    for lib in GLIBC_CORE_LIBS {
        if root.join("rt/lib").join(lib).exists() {
            let link_path = multiarch.join(lib);
            let _ = fs::remove_file(&link_path);
            symlink(format!("../../../rt/lib/{}", lib), &link_path).map_err(|e| e.to_string())?;
        }
    }
    let usr_ld = root.join("usr/lib/ld-linux-aarch64.so.1");
    let _ = fs::remove_file(&usr_ld);
    symlink("../../rt/lib/ld-linux-aarch64.so.1", &usr_ld).map_err(|e| e.to_string())?;

    fs::write(
        root.join("etc/ld.so.conf.d/00-apt-ohos-rt.conf"),
        format!("{}/rt/lib\n", root.display()),
    )
    .map_err(|e| e.to_string())?;

    // Hooked dpkg & native C core
    let dpkg_dst = root.join("usr/bin/dpkg");
    let _ = fs::remove_file(&dpkg_dst);
    fs::copy(stage.join("dpkg/dpkg"), &dpkg_dst).map_err(|e| format!("复制 dpkg 失败: {}", e))?;
    chmod_mode(&dpkg_dst, 0o755);

    let core_dst = root.join("usr/libexec/apt-ohos");
    fs::copy(stage.join("bin/apt-ohos-core"), &core_dst)
        .map_err(|e| format!("复制 apt-ohos-core 失败: {}", e))?;
    chmod_mode(&core_dst, 0o755);
    let _ = fs::remove_file(root.join("rt/bin/apt-ohos-core"));
    symlink("../../usr/libexec/apt-ohos", root.join("rt/bin/apt-ohos-core"))
        .map_err(|e| e.to_string())?;

    // virgl_test_server & wm-bridge
    if stage.join("bin/virgl_test_server").is_file() {
        let dst = root.join("rt/bin/virgl_test_server");
        fs::copy(stage.join("bin/virgl_test_server"), &dst).map_err(|e| e.to_string())?;
        chmod_mode(&dst, 0o755);
    }
    if stage.join("bin/apt-ohos-wm-bridge").is_file() {
        let dst = root.join("usr/libexec/apt-ohos-wm-bridge");
        fs::copy(stage.join("bin/apt-ohos-wm-bridge"), &dst).map_err(|e| e.to_string())?;
        chmod_mode(&dst, 0o755);
    }

    // Rootfs overlay
    copy_dir_recursive(&stage.join("rootfs-overlay"), &root)?;
    // Keep a protected master copy of our user-space systemctl at /usr/libexec/apt-ohos-systemctl
    if root.join("usr/bin/systemctl").is_file() {
        let _ = fs::copy(
            root.join("usr/bin/systemctl"),
            root.join("usr/libexec/apt-ohos-systemctl"),
        );
        chmod_mode(&root.join("usr/libexec/apt-ohos-systemctl"), 0o755);
    }
    for exe in [
        "usr/sbin/policy-rc.d",
        "usr/bin/systemctl",
        "usr/local/bin/sudo",
        "usr/local/bin/su",
        "usr/local/bin/apt-ohos",
        "usr/local/bin/ohos-host",
        "usr/libexec/apt-ohos-post-dpkg",
        "usr/libexec/apt-ohos-gui-start",
        "usr/libexec/apt-ohos-gpu-start",
    ] {
        let p = root.join(exe);
        if p.is_file() {
            chmod_mode(&p, 0o755);
        }
    }

    // DNS, hosts, machine-id, TLS CA bootstrap, APT mirror, terminfo
    let _ = fs::remove_file(root.join("etc/resolv.conf"));
    symlink("/system/etc/resolv.conf", root.join("etc/resolv.conf")).map_err(|e| e.to_string())?;
    fs::write(
        root.join("etc/hosts"),
        "127.0.0.1 localhost\n::1       localhost ip6-localhost ip6-loopback\n",
    )
    .map_err(|e| e.to_string())?;

    let machine_id_path = root.join("etc/machine-id");
    if !machine_id_path.is_file() || fs::metadata(&machine_id_path).map(|m| m.len() == 0).unwrap_or(true) {
        let mut hex = String::with_capacity(33);
        if let Ok(mut f) = fs::File::open("/dev/urandom") {
            use std::io::Read;
            let mut buf = [0u8; 16];
            if f.read_exact(&mut buf).is_ok() {
                for b in buf {
                    hex.push_str(&format!("{:02x}", b));
                }
            }
        }
        if hex.len() != 32 {
            hex = "a1b2c3d4e5f60718293a4b5c6d7e8f90".to_string();
        }
        hex.push('\n');
        fs::write(&machine_id_path, hex).map_err(|e| e.to_string())?;
        chmod_mode(&machine_id_path, 0o644);
    }

    let ca_dst = root.join("etc/ssl/certs/ca-certificates.crt");
    let host_ca = Path::new("/system/etc/ssl/certs/cacert.pem");
    if host_ca.is_file() {
        fs::create_dir_all(root.join("etc/ssl/certs")).map_err(|e| e.to_string())?;
        fs::copy(host_ca, &ca_dst).map_err(|e| e.to_string())?;
        chmod_mode(&ca_dst, 0o644);
    }

    write_ubuntu_sources(&root, &cfg.mirror)?;

    let brew_prefix = env::var("HOMEBREW_PREFIX")
        .unwrap_or_else(|_| format!("{}/.harmonybrew", home_dir().display()));
    let term_src = PathBuf::from(&brew_prefix).join("share/terminfo/a");
    if term_src.is_dir() {
        let term_dst = root.join("usr/share/terminfo/a");
        let _ = fs::create_dir_all(&term_dst);
        if let Ok(rd) = fs::read_dir(&term_src) {
            for e in rd.flatten() {
                if e.file_name().to_string_lossy().starts_with("alacritty") {
                    let _ = fs::copy(e.path(), term_dst.join(e.file_name()));
                }
            }
        }
    }

    let _ = fs::remove_dir_all(&stage);
    emitter.step(3, total_steps, "runtime", "部署鸿蒙补丁 glibc / dpkg / GPU 与 Overlay", "done");

    // Step 4: Relocate & self-sign rootfs ELFs, shebangs, symlinks, glibc root slot
    emitter.step(4, total_steps, "relocate", "重定位并自签名全部 ELF 与 glibc 路径槽", "running");
    emitter.progress(56, "正在扫描并签名 Rootfs...");
    let mut rel_cmd = Command::new(&core_dst);
    rel_cmd.args([
        "relocate",
        "--root",
        &root_str,
        &format!("{}/rt", root_str),
        &format!("{}/usr", root_str),
        &format!("{}/etc", root_str),
        &format!("{}/var", root_str),
    ]);
    run_streamed(&mut rel_cmd, emitter, "relocate")?;
    emitter.step(4, total_steps, "relocate", "重定位并自签名全部 ELF 与 glibc 路径槽", "done");

    // Step 5: ldconfig + dpkg hold
    emitter.step(5, total_steps, "ldconfig", "生成 ld.so.cache 并锁定核心补丁包", "running");
    emitter.progress(66, "运行 ldconfig & dpkg --set-selections...");
    let mut ld_cmd = Command::new(root.join("rt/sbin/ldconfig"));
    ld_cmd.env("APT_OHOS_UID", "0").env("APT_OHOS_GID", "0");
    run_streamed(&mut ld_cmd, emitter, "ldconfig")?;

    let mut hold_child = Command::new(&dpkg_dst)
        .arg("--set-selections")
        .env("APT_OHOS_ROOT", &root)
        .env("APT_OHOS_UID", "0")
        .env("APT_OHOS_GID", "0")
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .map_err(|e| format!("启动 dpkg --set-selections 失败: {}", e))?;
    if let Some(mut stdin) = hold_child.stdin.take() {
        use std::io::Write;
        let _ = stdin.write_all(b"libc-bin hold\ndpkg hold\n");
    }
    let hold_st = hold_child.wait().map_err(|e| e.to_string())?;
    if !hold_st.success() {
        return Err("dpkg --set-selections 失败".to_string());
    }
    emitter.step(5, total_steps, "ldconfig", "生成 ld.so.cache 并锁定核心补丁包", "done");

    // Step 6: Initialize Linux user `harmonyos` (/home/harmonyos) & enable default terminal takeover
    emitter.step(6, total_steps, "env", "初始化 Linux 普通用户并激活默认终端接管", "running");
    emitter.progress(74, "配置普通用户 harmonyos (/home/harmonyos)、宿主机软链与 ~/.zshrc 接管...");
    init_linux_home(&root)?;
    configure_host_rc(&root, &cfg.bin_dir, true, emitter)?;
    emitter.step(6, total_steps, "env", "初始化 Linux 普通用户并激活默认终端接管", "done");

    // Step 7: Optional GUI + HAP auto-sign/install
    if cfg.with_gui {
        emitter.step(7, total_steps, "gui-pkgs", "安装 Linux X11 / Mesa GPU / 中文字体", "running");
        emitter.progress(80, "正在通过 APT 安装 GUI 依赖包...");
        install_gui_stack(
            &root,
            hap_file.as_deref(),
            &cfg.dist_dir,
            &cfg.release_base,
            &cfg.cache_dir,
            true, // handle HAP in step 8 so progress is crystal clear
            cfg.force_hap_sign,
            emitter,
        )?;
        emitter.step(7, total_steps, "gui-pkgs", "安装 Linux X11 / Mesa GPU / 中文字体", "done");

        emitter.step(8, total_steps, "gui-hap", "自动签名并安装鸿蒙 GUI 显示容器 HAP", "running");
        emitter.progress(92, "自动签装 com.aptohos.display HAP...");
        if !cfg.skip_hap {
            let hap = hap_file.ok_or_else(|| "缺少未签名 HAP 文件".to_string())?;
            sign_and_install_hap(&hap, cfg.force_hap_sign, emitter)?;
            crate::update::record_installed_hap_hash(&root, &hap);
        } else {
            emitter.log("已跳过 HAP 签装 (--skip-hap)");
        }
        let _ = control_service(&root, "restart", "all", emitter);
        emitter.step(8, total_steps, "gui-hap", "自动签名并安装鸿蒙 GUI 显示容器 HAP", "done");
    }

    // Final verification step
    let final_step = total_steps;
    emitter.step(final_step, total_steps, "verify", "校验安装完整性", "running");
    emitter.progress(98, "在纯净 Linux 环境下校验 apt / dpkg...");
    let shell_path = get_default_shell(&root);
    let mut ver_cmd = Command::new(root.join("usr/bin/apt"));
    configure_linux_command(&mut ver_cmd, &root, &cfg.bin_dir, &shell_path);
    ver_cmd.arg("--version");
    let ver_out = ver_cmd
        .output()
        .map_err(|e| format!("运行 apt --version 校验失败: {}", e))?;
    if !ver_out.status.success() {
        return Err(format!(
            "apt --version 校验失败: {}",
            String::from_utf8_lossy(&ver_out.stderr)
        ));
    }
    emitter.log(&format!(
        "校验通过: {}",
        String::from_utf8_lossy(&ver_out.stdout).trim()
    ));
    crate::update::record_installed_runtime_meta(&root, &cfg.bin_dir, &runtime_tar);
    emitter.progress(100, "安装完成");
    emitter.step(final_step, total_steps, "verify", "校验安装完整性", "done");
    emitter.done(true, &format!("apt-ohos 已成功安装到 {}", root.display()));
    Ok(())
}

pub fn repair_install(root: &Path, bin_dir: &Path, emitter: &EventEmitter) -> Result<(), String> {
    let core = root.join("usr/libexec/apt-ohos");
    if !core.is_file() {
        return Err(format!("{} 未安装 apt-ohos", root.display()));
    }
    let root_str = root.to_string_lossy().to_string();
    emitter.step(1, 4, "relocate", "重新扫描并自签名 Rootfs", "running");
    let mut cmd = Command::new(&core);
    cmd.args([
        "relocate",
        "--root",
        &root_str,
        &format!("{}/rt", root_str),
        &format!("{}/usr", root_str),
        &format!("{}/etc", root_str),
    ]);
    run_streamed(&mut cmd, emitter, "relocate")?;
    emitter.step(1, 4, "relocate", "重新扫描并自签名 Rootfs", "done");

    emitter.step(2, 4, "ldconfig", "刷新 ld.so.cache", "running");
    let mut ld = Command::new(root.join("rt/sbin/ldconfig"));
    ld.env("APT_OHOS_UID", "0").env("APT_OHOS_GID", "0");
    run_streamed(&mut ld, emitter, "ldconfig")?;
    emitter.step(2, 4, "ldconfig", "刷新 ld.so.cache", "done");

    emitter.step(3, 4, "post-dpkg", "检查 glibc 软链与编译器包装", "running");
    let post = root.join("usr/libexec/apt-ohos-post-dpkg");
    if post.is_file() {
        let shell_path = get_default_shell(root);
        let mut pd = Command::new(&post);
        configure_linux_root_command(&mut pd, root, bin_dir, &shell_path);
        run_streamed(&mut pd, emitter, "post-dpkg")?;
    }
    emitter.step(3, 4, "post-dpkg", "检查 glibc 软链与编译器包装", "done");

    emitter.step(4, 4, "env", "刷新独立 Linux 家目录与宿主机接管配置", "running");
    init_linux_home(root)?;
    let keep_active = is_activated() || crate::shell::had_legacy_env_sh_block() || !is_host_rc_configured();
    configure_host_rc(root, bin_dir, keep_active, emitter)?;
    emitter.step(4, 4, "env", "刷新独立 Linux 家目录与宿主机接管配置", "done");

    emitter.done(true, "apt-ohos 修复完成");
    Ok(())
}

pub fn uninstall_all(
    root: &Path,
    remove_hap: bool,
    emitter: &EventEmitter,
) -> Result<(), String> {
    let total = if remove_hap { 4 } else { 3 };
    emitter.step(1, total, "stop", "停止后台 GPU / GUI 服务", "running");
    if root.exists() {
        let _ = control_service(root, "stop", "all", emitter);
    } else {
        cleanup_orphan_daemons(root, "all", emitter);
    }
    emitter.step(1, total, "stop", "停止后台 GPU / GUI 服务", "done");

    emitter.step(2, total, "env", "清理宿主机 Shell 接管配置", "running");
    clean_host_rc(emitter)?;
    emitter.step(2, total, "env", "清理宿主机 Shell 接管配置", "done");

    if remove_hap {
        emitter.step(3, total, "hap", "卸载鸿蒙 GUI 显示容器 HAP", "running");
        let _ = uninstall_hap(emitter);
        emitter.step(3, total, "hap", "卸载鸿蒙 GUI 显示容器 HAP", "done");
    }

    let rm_step = total;
    emitter.step(rm_step, total, "remove", &format!("删除 {}", root.display()), "running");
    if root.exists() {
        fs::remove_dir_all(root).map_err(|e| format!("删除 {} 失败: {}", root.display(), e))?;
        emitter.log(&format!("已删除 {}", root.display()));
    } else {
        emitter.log("目录已不存在，跳过。");
    }
    // Remove stale metadata & cached release artifacts (preserve immutable Ubuntu base tarball)
    let _ = fs::remove_file(home_dir().join(".apt-ohos-meta.json"));
    let cache_root = env::var("APT_OHOS_CACHE_DIR")
        .map(PathBuf::from)
        .unwrap_or_else(|_| PathBuf::from("/tmp/apt-ohos-cache"));
    let _ = fs::remove_file(cache_root.join(RUNTIME_TAR_NAME));
    let _ = fs::remove_file(cache_root.join(UNSIGNED_HAP_NAME));
    emitter.step(rm_step, total, "remove", &format!("删除 {}", root.display()), "done");
    emitter.done(true, "apt-ohos 已彻底卸载");
    Ok(())
}

fn dir_size_mb(root: &Path) -> u64 {
    let Ok(out) = Command::new("du")
        .args(["-sm", &root.to_string_lossy()])
        .env("PATH", host_path_env())
        .output()
    else {
        return 0;
    };
    String::from_utf8_lossy(&out.stdout)
        .split_whitespace()
        .next()
        .and_then(|s| s.parse::<u64>().ok())
        .unwrap_or(0)
}

fn count_dpkg_packages(root: &Path) -> usize {
    let status_file = root.join("var/lib/dpkg/status");
    let Ok(content) = fs::read_to_string(status_file) else {
        return 0;
    };
    content
        .lines()
        .filter(|l| *l == "Status: install ok installed")
        .count()
}

fn read_ubuntu_version(root: &Path) -> Option<String> {
    let content = fs::read_to_string(root.join("etc/os-release")).ok()?;
    for line in content.lines() {
        if let Some(rest) = line.strip_prefix("PRETTY_NAME=") {
            return Some(rest.trim_matches('"').to_string());
        }
    }
    None
}

fn read_current_mirror(root: &Path) -> Option<String> {
    let content = fs::read_to_string(root.join("etc/apt/sources.list.d/ubuntu.sources")).ok()?;
    for line in content.lines() {
        if let Some(rest) = line.strip_prefix("URIs:") {
            return Some(rest.trim().to_string());
        }
    }
    None
}

fn opt_writable() -> bool {
    let test = Path::new("/opt/.apt-ohos-write-probe");
    if fs::write(test, b"ok").is_ok() {
        let _ = fs::remove_file(test);
        true
    } else {
        false
    }
}

pub fn print_status_json(root: &Path) {
    let installed = root.join("usr/bin/apt").is_file()
        && root.join("rt/lib/libc.so.6").is_file()
        && root.join("usr/libexec/apt-ohos").is_file();

    let ubuntu_ver = if installed { read_ubuntu_version(root) } else { None };
    let pkg_count = if installed { count_dpkg_packages(root) } else { 0 };
    let disk_mb = if installed { dir_size_mb(root) } else { 0 };
    let mirror = if installed { read_current_mirror(root) } else { None };
    let env_cfg = is_host_rc_configured();
    let activated = is_activated();
    let in_linux = in_linux_env();
    let linux_shell = if installed {
        get_default_shell(root)
    } else {
        "/bin/bash".to_string()
    };
    let installed_shells_json = if installed {
        list_installed_shells(root)
            .iter()
            .map(|s| json_str(s))
            .collect::<Vec<_>>()
            .join(",")
    } else {
        String::new()
    };
    let gui_pkgs = installed
        && root.join("usr/bin/Xtigervnc").is_file()
        && root.join("usr/bin/openbox").is_file();
    let gpu_bin = installed && root.join("rt/bin/virgl_test_server").is_file();
    let gpu_active = installed && is_service_active(root, "apt-ohos-gpu");
    let gui_active = installed && is_service_active(root, "apt-ohos-gui");
    let virgl_sock = root.join("tmp/.virgl_test").exists();
    let x11_sock = root.join("tmp/.X11-unix/X1").exists();
    let auth = check_auth_status();
    let hdc_detected_port = detect_system_hdc_port().map(|p| p.to_string());
    let hdc_target = ensure_hdc_target().ok();
    let hdc_unauthorized = if hdc_target.is_none() {
        list_hdc_targets_detailed().unauthorized.into_iter().next()
    } else {
        None
    };
    let hdc_key_desync =
        hdc_target.is_none() && hdc_unauthorized.is_none() && detect_hdc_key_desync();
    let hap_installed = hdc_target
        .as_deref()
        .map(is_hap_installed_on_target)
        .unwrap_or(false);
    let has_brew = find_host_tool("brew").is_some();
    let has_hdc = find_host_tool("hdc").is_some();
    let has_sign = find_host_tool("hap-sign-tool").is_some();
    let signing_ready = auth.has_devecocli && has_hdc && has_sign;

    println!(
        "{{\"installed\":{},\"root\":{},\"ubuntuVersion\":{},\"packageCount\":{},\"diskUsageMb\":{},\"mirror\":{},\"envConfigured\":{},\"activated\":{},\"inLinuxEnv\":{},\"linuxUser\":{},\"linuxShell\":{},\"linuxHome\":{},\"installedShells\":[{}],\"guiPackagesInstalled\":{},\"gpuBridgeInstalled\":{},\"gpuServiceActive\":{},\"guiServiceActive\":{},\"virglSocketReady\":{},\"x11SocketReady\":{},\"hapInstalled\":{},\"hasBrew\":{},\"hasDevecocli\":{},\"hasHdc\":{},\"hasHapSignTool\":{},\"signingToolsReady\":{},\"huaweiLoggedIn\":{},\"huaweiUser\":{},\"hdcTarget\":{},\"hdcDetectedPort\":{},\"hdcUnauthorizedTarget\":{},\"hdcKeyDesync\":{},\"optWritable\":{}}}",
        installed,
        json_str(&root.to_string_lossy()),
        json_opt_str(&ubuntu_ver),
        pkg_count,
        disk_mb,
        json_opt_str(&mirror),
        env_cfg,
        activated,
        in_linux,
        json_str(LINUX_USER),
        json_str(&linux_shell),
        json_str(LINUX_HOME),
        installed_shells_json,
        gui_pkgs,
        gpu_bin,
        gpu_active,
        gui_active,
        virgl_sock,
        x11_sock,
        hap_installed,
        has_brew,
        auth.has_devecocli,
        has_hdc,
        has_sign,
        signing_ready,
        auth.logged_in,
        json_opt_str(&auth.user),
        json_opt_str(&hdc_target),
        json_opt_str(&hdc_detected_port),
        json_opt_str(&hdc_unauthorized),
        hdc_key_desync,
        opt_writable(),
    );
}
