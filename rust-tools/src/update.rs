//! In-place self-update for `apt-ohos` CLI/TUI, Rust engine, Runtime overlay,
//! and optional HarmonyOS GUI container HAP (preserving all user-installed APT packages).

use crate::crypto::sha256_file_hex;
use crate::deploy::{
    atomic_copy_dir_recursive, atomic_copy_file, chmod_mode, control_service, download_file,
    is_service_active, run_streamed, select_release_bases_for_version, GLIBC_CORE_LIBS,
    RUNTIME_TAR_NAME, UNSIGNED_HAP_NAME,
};
use crate::hap::{
    check_auth_status, ensure_hdc_target, find_host_tool, home_dir, host_path_env,
    is_hap_installed_on_target, query_installed_hap_version_on_target, sign_and_install_hap,
};
use crate::json::{json_opt_str, json_str, EventEmitter};
use crate::shell::{
    configure_host_rc, had_legacy_env_sh_block, init_linux_home, is_activated,
    is_host_rc_configured,
};
use std::env;
use std::fs;
use std::os::unix::fs::symlink;
use std::path::{Path, PathBuf};
use std::process::Command;

pub const ENGINE_VERSION: &str = "v1.0.0";
const ENGINE_ASSET: &str = "apt-ohos-engine-ohos-arm64";
const TUI_ASSET: &str = "apt-ohos-tui-ohos-arm64.tar.gz";

const VERSION_JSON_URLS: &[&str] = &[
    "https://apt.ohos.wiki/version.json",
    "https://raw.githubusercontent.com/HanversionOvO/ohos-apt/main/website/version.json",
];

#[derive(Default, Clone, Debug)]
pub struct RemoteManifest {
    pub version: String,
    pub hap_version: String,
    pub hap_version_code: u64,
    pub engine_sha256: String,
    pub tui_sha256: String,
    pub runtime_sha256: String,
    pub hap_sha256: String,
}

#[derive(Default, Clone, Debug)]
pub struct LocalMeta {
    pub version: String,
    pub engine_sha256: String,
    pub tui_sha256: String,
    pub runtime_sha256: String,
    pub hap_sha256: String,
}

pub struct UpdateConfig {
    pub root: PathBuf,
    pub bin_dir: PathBuf,
    pub cache_dir: PathBuf,
    pub dist_dir: Option<PathBuf>,
    pub release_base: Option<String>,
    pub force: bool,
    pub skip_hap: bool,
    pub only_hap: bool,
    pub force_hap_sign: bool,
}

fn extract_json_str(text: &str, key: &str) -> Option<String> {
    let needle = format!("\"{}\"", key);
    let pos = text.find(&needle)?;
    let rest = &text[pos + needle.len()..];
    let colon = rest.find(':')?;
    let after = rest[colon + 1..].trim_start();
    if !after.starts_with('"') {
        return None;
    }
    let inner = &after[1..];
    let end = inner.find('"')?;
    Some(inner[..end].to_string())
}

fn extract_json_u64(text: &str, key: &str) -> Option<u64> {
    let needle = format!("\"{}\"", key);
    let pos = text.find(&needle)?;
    let rest = &text[pos + needle.len()..];
    let colon = rest.find(':')?;
    let digits: String = rest[colon + 1..]
        .trim_start()
        .chars()
        .take_while(|c| c.is_ascii_digit())
        .collect();
    digits.parse::<u64>().ok()
}

fn parse_manifest_json(text: &str) -> Result<RemoteManifest, String> {
    let version = extract_json_str(text, "version")
        .filter(|s| !s.is_empty())
        .ok_or_else(|| "version.json 缺少 version 字段".to_string())?;
    Ok(RemoteManifest {
        version,
        hap_version: extract_json_str(text, "hap_version").unwrap_or_else(|| "1.0.0".to_string()),
        hap_version_code: extract_json_u64(text, "hap_version_code").unwrap_or(1000000),
        engine_sha256: extract_json_str(text, ENGINE_ASSET).unwrap_or_default(),
        tui_sha256: extract_json_str(text, TUI_ASSET).unwrap_or_default(),
        runtime_sha256: extract_json_str(text, RUNTIME_TAR_NAME).unwrap_or_default(),
        hap_sha256: extract_json_str(text, UNSIGNED_HAP_NAME).unwrap_or_default(),
    })
}

pub fn fetch_remote_manifest(dist_dir: &Option<PathBuf>) -> Result<RemoteManifest, String> {
    // Allow local dist/version.json for offline / developer testing
    if let Some(dir) = dist_dir {
        let local = dir.join("version.json");
        if local.is_file() {
            let txt = fs::read_to_string(&local)
                .map_err(|e| format!("读取 {} 失败: {}", local.display(), e))?;
            return parse_manifest_json(&txt);
        }
    }
    if let Ok(local_dist) = env::var("APT_OHOS_LOCAL_DIST") {
        let local = PathBuf::from(local_dist).join("version.json");
        if local.is_file() {
            if let Ok(txt) = fs::read_to_string(&local) {
                if let Ok(m) = parse_manifest_json(&txt) {
                    return Ok(m);
                }
            }
        }
    }

    let curl = find_host_tool("curl").unwrap_or_else(|| PathBuf::from("curl"));
    let mut last_err = "无法获取远程版本清单 (version.json)".to_string();
    let mut urls: Vec<String> = Vec::new();
    if let Ok(custom) = env::var("APT_OHOS_MANIFEST_URL") {
        if !custom.is_empty() {
            urls.push(custom);
        }
    }
    for u in VERSION_JSON_URLS {
        urls.push((*u).to_string());
    }
    // Also fallback to GitCode / GitHub release version.json
    urls.push(format!(
        "https://gitcode.com/MikannQAQ/ohos-apt/releases/download/{}/version.json",
        ENGINE_VERSION
    ));
    urls.push(format!(
        "https://github.com/HanversionOvO/ohos-apt/releases/latest/download/version.json"
    ));

    for url in urls {
        let out = Command::new(&curl)
            .args([
                "-fsSL",
                "--connect-timeout",
                "4",
                "--max-time",
                "8",
                "-H",
                "Cache-Control: no-cache",
                &url,
            ])
            .env("PATH", host_path_env())
            .output();
        if let Ok(o) = out {
            if o.status.success() {
                let txt = String::from_utf8_lossy(&o.stdout);
                if let Ok(m) = parse_manifest_json(&txt) {
                    return Ok(m);
                }
            } else {
                last_err = format!("请求 {} 失败: {}", url, String::from_utf8_lossy(&o.stderr).trim());
            }
        }
    }
    Err(last_err)
}

fn meta_paths(root: &Path) -> (PathBuf, PathBuf) {
    (
        root.join(".apt-ohos-meta.json"),
        home_dir().join(".apt-ohos-meta.json"),
    )
}

pub fn read_local_meta(root: &Path) -> LocalMeta {
    let (p1, p2) = meta_paths(root);
    for p in [&p1, &p2] {
        if let Ok(txt) = fs::read_to_string(p) {
            return LocalMeta {
                version: extract_json_str(&txt, "version").unwrap_or_else(|| ENGINE_VERSION.to_string()),
                engine_sha256: extract_json_str(&txt, "engine_sha256").unwrap_or_default(),
                tui_sha256: extract_json_str(&txt, "tui_sha256").unwrap_or_default(),
                runtime_sha256: extract_json_str(&txt, "runtime_sha256").unwrap_or_default(),
                hap_sha256: extract_json_str(&txt, "hap_sha256").unwrap_or_default(),
            };
        }
    }
    LocalMeta {
        version: ENGINE_VERSION.to_string(),
        ..Default::default()
    }
}

pub fn write_local_meta(root: &Path, meta: &LocalMeta) {
    let content = format!(
        "{{\n  \"version\": {},\n  \"engine_sha256\": {},\n  \"tui_sha256\": {},\n  \"runtime_sha256\": {},\n  \"hap_sha256\": {}\n}}\n",
        json_str(&meta.version),
        json_str(&meta.engine_sha256),
        json_str(&meta.tui_sha256),
        json_str(&meta.runtime_sha256),
        json_str(&meta.hap_sha256),
    );
    let (p1, p2) = meta_paths(root);
    if root.is_dir() {
        let _ = fs::write(&p1, &content);
    }
    let _ = fs::write(&p2, &content);
}

pub fn record_installed_runtime_meta(root: &Path, bin_dir: &Path, runtime_tar: &Path) {
    let mut meta = read_local_meta(root);
    meta.version = ENGINE_VERSION.to_string();
    if let Ok(h) = sha256_file_hex(runtime_tar) {
        meta.runtime_sha256 = h;
    }
    let eng = bin_dir.join("apt-ohos-engine");
    if eng.is_file() {
        if let Ok(h) = sha256_file_hex(&eng) {
            meta.engine_sha256 = h;
        }
    }
    write_local_meta(root, &meta);
}

pub fn record_installed_hap_hash(root: &Path, unsigned_hap: &Path) {
    let mut meta = read_local_meta(root);
    if let Ok(h) = sha256_file_hex(unsigned_hap) {
        meta.hap_sha256 = h;
    }
    write_local_meta(root, &meta);
}

fn normalize_ver(v: &str) -> Vec<u64> {
    v.trim()
        .trim_start_matches('v')
        .split('.')
        .map(|part| {
            part.chars()
                .take_while(|c| c.is_ascii_digit())
                .collect::<String>()
                .parse::<u64>()
                .unwrap_or(0)
        })
        .collect()
}

fn is_newer_version(remote: &str, local: &str) -> bool {
    let r = normalize_ver(remote);
    let l = normalize_ver(local);
    let n = r.len().max(l.len());
    for i in 0..n {
        let rv = *r.get(i).unwrap_or(&0);
        let lv = *l.get(i).unwrap_or(&0);
        if rv > lv {
            return true;
        }
        if rv < lv {
            return false;
        }
    }
    false
}

pub struct UpdateCheckResult {
    pub current_version: String,
    pub latest_version: String,
    pub root_installed: bool,
    pub cli_needs_update: bool,
    pub runtime_needs_update: bool,
    pub hap_installed: bool,
    pub installed_hap_version: Option<String>,
    pub installed_hap_version_code: u64,
    pub latest_hap_version: String,
    pub latest_hap_version_code: u64,
    pub hap_needs_update: bool,
    pub has_update: bool,
    pub manifest: RemoteManifest,
}

pub fn check_update(
    root: &Path,
    bin_dir: &Path,
    dist_dir: &Option<PathBuf>,
) -> Result<UpdateCheckResult, String> {
    let manifest = fetch_remote_manifest(dist_dir)?;
    let meta = read_local_meta(root);
    let root_installed = root.join("usr/bin/apt").is_file() && root.join("rt/lib/libc.so.6").is_file();

    let engine_ref_sha = if !meta.engine_sha256.is_empty() {
        meta.engine_sha256.clone()
    } else {
        sha256_file_hex(&bin_dir.join("apt-ohos-engine")).unwrap_or_default()
    };
    let ver_newer = is_newer_version(&manifest.version, &meta.version)
        || is_newer_version(&manifest.version, ENGINE_VERSION);

    let engine_diff = !manifest.engine_sha256.is_empty()
        && !engine_ref_sha.is_empty()
        && engine_ref_sha != manifest.engine_sha256;
    let tui_diff = !manifest.tui_sha256.is_empty()
        && !meta.tui_sha256.is_empty()
        && meta.tui_sha256 != manifest.tui_sha256;
    let cli_needs_update = ver_newer || engine_diff || tui_diff;

    let runtime_diff = !manifest.runtime_sha256.is_empty()
        && !meta.runtime_sha256.is_empty()
        && meta.runtime_sha256 != manifest.runtime_sha256;
    let runtime_needs_update = root_installed && (ver_newer || runtime_diff);

    let hdc_target = ensure_hdc_target().ok();
    let hap_ver_info = hdc_target
        .as_deref()
        .and_then(query_installed_hap_version_on_target);
    let hap_installed = hap_ver_info.is_some()
        || hdc_target
            .as_deref()
            .map(is_hap_installed_on_target)
            .unwrap_or(false);
    let (installed_hap_version, installed_hap_version_code) = match hap_ver_info {
        Some((v, c)) => (Some(v), c),
        None => (None, 0),
    };
    let hap_code_newer = hap_installed
        && manifest.hap_version_code > 0
        && installed_hap_version_code > 0
        && manifest.hap_version_code > installed_hap_version_code;
    let hap_ver_newer = hap_installed
        && installed_hap_version
            .as_deref()
            .map(|v| is_newer_version(&manifest.hap_version, v))
            .unwrap_or(false);
    let hap_hash_diff = hap_installed
        && !manifest.hap_sha256.is_empty()
        && !meta.hap_sha256.is_empty()
        && meta.hap_sha256 != manifest.hap_sha256;
    let hap_needs_update = hap_installed && (hap_code_newer || hap_ver_newer || hap_hash_diff || ver_newer);

    let has_update = cli_needs_update || runtime_needs_update || hap_needs_update;

    Ok(UpdateCheckResult {
        current_version: meta.version,
        latest_version: manifest.version.clone(),
        root_installed,
        cli_needs_update,
        runtime_needs_update,
        hap_installed,
        installed_hap_version,
        installed_hap_version_code,
        latest_hap_version: manifest.hap_version.clone(),
        latest_hap_version_code: manifest.hap_version_code,
        hap_needs_update,
        has_update,
        manifest,
    })
}

pub fn print_check_update_json(root: &Path, bin_dir: &Path, dist_dir: &Option<PathBuf>) {
    match check_update(root, bin_dir, dist_dir) {
        Ok(res) => {
            println!(
                "{{\"ok\":true,\"currentVersion\":{},\"latestVersion\":{},\"hasUpdate\":{},\"rootInstalled\":{},\"cliNeedsUpdate\":{},\"runtimeNeedsUpdate\":{},\"hapInstalled\":{},\"installedHapVersion\":{},\"installedHapVersionCode\":{},\"latestHapVersion\":{},\"latestHapVersionCode\":{},\"hapNeedsUpdate\":{},\"error\":null}}",
                json_str(&res.current_version),
                json_str(&res.latest_version),
                res.has_update,
                res.root_installed,
                res.cli_needs_update,
                res.runtime_needs_update,
                res.hap_installed,
                json_opt_str(&res.installed_hap_version),
                res.installed_hap_version_code,
                json_str(&res.latest_hap_version),
                res.latest_hap_version_code,
                res.hap_needs_update,
            );
        }
        Err(e) => {
            println!(
                "{{\"ok\":false,\"currentVersion\":{},\"latestVersion\":null,\"hasUpdate\":false,\"rootInstalled\":false,\"cliNeedsUpdate\":false,\"runtimeNeedsUpdate\":false,\"hapInstalled\":false,\"installedHapVersion\":null,\"installedHapVersionCode\":0,\"latestHapVersion\":null,\"latestHapVersionCode\":0,\"hapNeedsUpdate\":false,\"error\":{}}}",
                json_str(ENGINE_VERSION),
                json_str(&e),
            );
        }
    }
}

fn fetch_verified_asset(
    filename: &str,
    expected_sha256: &str,
    dist_dir: &Option<PathBuf>,
    bases: &[String],
    dest_dir: &Path,
    emitter: &EventEmitter,
) -> Result<(PathBuf, String), String> {
    if let Some(dir) = dist_dir {
        let local = dir.join(filename);
        if local.is_file() {
            let actual = sha256_file_hex(&local)?;
            if !expected_sha256.is_empty() && actual != expected_sha256 {
                emitter.log(&format!("提示: 本地 {} SHA256 与清单不同，仍使用本地制品", filename));
            }
            emitter.log(&format!("使用本地制品: {}", local.display()));
            return Ok((local, actual));
        }
    }

    fs::create_dir_all(dest_dir).map_err(|e| e.to_string())?;
    let dest = dest_dir.join(filename);
    if dest.is_file() && !expected_sha256.is_empty() {
        if let Ok(actual) = sha256_file_hex(&dest) {
            if actual == expected_sha256 {
                emitter.log(&format!("复用已校验缓存: {} ({})", filename, &actual[..12]));
                return Ok((dest, actual));
            }
        }
        let _ = fs::remove_file(&dest);
    }

    let mut last_err = format!("所有线路均无法下载 {}", filename);
    for base in bases {
        let url = format!("{}/{}", base.trim_end_matches('/'), filename);
        match download_file(&url, &dest, emitter) {
            Ok(()) => {
                let actual = sha256_file_hex(&dest)?;
                if !expected_sha256.is_empty() && actual != expected_sha256 {
                    let _ = fs::remove_file(&dest);
                    last_err = format!(
                        "{} SHA-256 校验失败 (期望 {}, 实际 {})",
                        filename,
                        &expected_sha256[..12.min(expected_sha256.len())],
                        &actual[..12.min(actual.len())]
                    );
                    emitter.log(&format!("! {}，切换备选线路重试...", last_err));
                    continue;
                }
                emitter.log(&format!("SHA-256 校验通过: {} ({})", filename, &actual[..12]));
                return Ok((dest, actual));
            }
            Err(e) => {
                emitter.log(&format!("下载失败 ({}): {}", url, e));
                last_err = e;
            }
        }
    }
    Err(last_err)
}

fn install_selfsigned_bin(src: &Path, dst: &Path, emitter: &EventEmitter) -> Result<(), String> {
    if let Some(parent) = dst.parent() {
        fs::create_dir_all(parent).map_err(|e| e.to_string())?;
    }
    let tmp = PathBuf::from(format!("{}.new.{}", dst.display(), std::process::id()));
    let _ = fs::remove_file(&tmp);
    fs::copy(src, &tmp).map_err(|e| format!("复制 {} 失败: {}", dst.display(), e))?;
    chmod_mode(&tmp, 0o755);
    let already_runs = Command::new(&tmp)
        .arg("--help")
        .env("PATH", host_path_env())
        .output()
        .map(|o| o.status.success())
        .unwrap_or(false);
    if !already_runs {
        if let Some(selfsign) = find_host_tool("selfsign") {
            let _ = Command::new(selfsign)
                .args(["--force", &tmp.to_string_lossy()])
                .env("PATH", host_path_env())
                .output();
        }
    }
    fs::rename(&tmp, dst).map_err(|e| {
        let _ = fs::remove_file(&tmp);
        format!("原子替换 {} 失败: {}", dst.display(), e)
    })?;
    emitter.log(&format!("已原子更新: {}", dst.display()));
    Ok(())
}

/// Non-destructive in-place upgrade of managed runtime components inside `<root>`.
/// NEVER deletes user-installed APT packages, `/root`, `/home`, or user configs.
fn upgrade_runtime_inplace(
    root: &Path,
    bin_dir: &Path,
    runtime_tar: &Path,
    emitter: &EventEmitter,
) -> Result<(), String> {
    let was_gpu = is_service_active(root, "apt-ohos-gpu");
    let was_gui = is_service_active(root, "apt-ohos-gui");
    if was_gpu || was_gui {
        emitter.log("暂停后台 GPU / GUI 服务以安全替换运行时...");
        let _ = control_service(root, "stop", "all", emitter);
    }

    let tar_bin = find_host_tool("tar").unwrap_or_else(|| PathBuf::from("tar"));
    let stage = PathBuf::from(format!("/tmp/apt-ohos-rt-upgrade-{}", std::process::id()));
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

    // 1. Atomically upgrade glibc 2.39 & static interpreter
    atomic_copy_dir_recursive(&stage.join("glibc/lib64"), &root.join("rt/lib"))?;
    atomic_copy_file(
        &stage.join("glibc/lib/ld-linux-aarch64.so.1"),
        &root.join("rt/lib/ld-linux-aarch64.so.1"),
        0o755,
    )?;
    atomic_copy_file(
        &stage.join("static-rt/ld-static-apt-ohos.so"),
        &root.join("rt/lib/ld-static-apt-ohos.so"),
        0o755,
    )?;
    for dst in [
        root.join("rt/sbin/ldconfig"),
        root.join("usr/sbin/ldconfig"),
        root.join("usr/sbin/ldconfig.real"),
    ] {
        atomic_copy_file(&stage.join("glibc/sbin/ldconfig"), &dst, 0o755)?;
    }
    if stage.join("glibc/usr/lib/gconv").is_dir() {
        atomic_copy_dir_recursive(&stage.join("glibc/usr/lib/gconv"), &root.join("usr/lib/gconv"))?;
    }

    // Ensure multiarch symlinks remain intact
    let multiarch = root.join("usr/lib/aarch64-linux-gnu");
    fs::create_dir_all(&multiarch).map_err(|e| e.to_string())?;
    for lib in GLIBC_CORE_LIBS {
        if root.join("rt/lib").join(lib).exists() {
            let link_path = multiarch.join(lib);
            let tmp = PathBuf::from(format!("{}.new.{}", link_path.display(), std::process::id()));
            let _ = fs::remove_file(&tmp);
            symlink(format!("../../../rt/lib/{}", lib), &tmp).map_err(|e| e.to_string())?;
            let _ = fs::rename(&tmp, &link_path);
        }
    }

    // 2. Atomically upgrade hooked dpkg, native C core, virgl & wm-bridge
    atomic_copy_file(&stage.join("dpkg/dpkg"), &root.join("usr/bin/dpkg"), 0o755)?;
    let core_dst = root.join("usr/libexec/apt-ohos");
    atomic_copy_file(&stage.join("bin/apt-ohos-core"), &core_dst, 0o755)?;
    if stage.join("bin/virgl_test_server").is_file() {
        atomic_copy_file(
            &stage.join("bin/virgl_test_server"),
            &root.join("rt/bin/virgl_test_server"),
            0o755,
        )?;
    }
    if stage.join("bin/apt-ohos-wm-bridge").is_file() {
        atomic_copy_file(
            &stage.join("bin/apt-ohos-wm-bridge"),
            &root.join("usr/libexec/apt-ohos-wm-bridge"),
            0o755,
        )?;
    }

    // 3. Atomically upgrade managed rootfs-overlay scripts (without touching user configs)
    atomic_copy_dir_recursive(&stage.join("rootfs-overlay"), root)?;
    if root.join("usr/bin/systemctl").is_file() {
        let _ = atomic_copy_file(
            &root.join("usr/bin/systemctl"),
            &root.join("usr/libexec/apt-ohos-systemctl"),
            0o755,
        );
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

    let _ = fs::remove_dir_all(&stage);

    // 4. Relocate & self-sign ONLY the newly replaced runtime paths (super fast!)
    let root_str = root.to_string_lossy().to_string();
    emitter.log("正在对更新后的核心运行时执行重定位与自签名...");
    let mut rel_cmd = Command::new(&core_dst);
    rel_cmd.args([
        "relocate",
        "--root",
        &root_str,
        &format!("{}/rt", root_str),
        &format!("{}/usr/bin/dpkg", root_str),
        &format!("{}/usr/sbin/ldconfig", root_str),
        &format!("{}/usr/sbin/ldconfig.real", root_str),
        &format!("{}/usr/libexec/apt-ohos-wm-bridge", root_str),
        &format!("{}/usr/local/bin", root_str),
        &format!("{}/usr/libexec", root_str),
    ]);
    run_streamed(&mut rel_cmd, emitter, "relocate")?;

    // 5. Refresh ldconfig, isolated Linux HOME (/home/harmonyos) & host RC takeover state
    let mut ld_cmd = Command::new(root.join("rt/sbin/ldconfig"));
    ld_cmd.env("APT_OHOS_UID", "0").env("APT_OHOS_GID", "0");
    run_streamed(&mut ld_cmd, emitter, "ldconfig")?;
    init_linux_home(root)?;
    let keep_active = is_activated() || had_legacy_env_sh_block() || !is_host_rc_configured();
    configure_host_rc(root, bin_dir, keep_active, emitter)?;

    // 6. Restore services if they were running before update
    if was_gpu || was_gui {
        emitter.log("恢复后台 GPU / GUI 服务...");
        let target = if was_gpu && was_gui {
            "all"
        } else if was_gpu {
            "gpu"
        } else {
            "gui"
        };
        let _ = control_service(root, "restart", target, emitter);
    }

    Ok(())
}

pub fn self_update(cfg: &UpdateConfig, emitter: &EventEmitter) -> Result<(), String> {
    let total_steps = 5;

    // Step 1: Check remote version manifest & probe fastest origin
    emitter.step(1, total_steps, "check", "检查最新版本并优选下载线路", "running");
    emitter.progress(8, "获取远程版本清单 (version.json)...");
    let chk = check_update(&cfg.root, &cfg.bin_dir, &cfg.dist_dir)?;
    let manifest = chk.manifest.clone();

    let do_cli = !cfg.only_hap && (cfg.force || chk.cli_needs_update);
    let do_runtime = !cfg.only_hap && chk.root_installed && (cfg.force || chk.runtime_needs_update);
    let do_hap = !cfg.skip_hap && (cfg.only_hap || (chk.hap_installed && (cfg.force || chk.hap_needs_update)));

    emitter.log(&format!(
        "当前版本: {} | 最新版本: {} (HAP {} / code {})",
        chk.current_version, manifest.version, manifest.hap_version, manifest.hap_version_code
    ));

    if !do_cli && !do_runtime && !do_hap {
        emitter.step(1, total_steps, "check", "检查最新版本并优选下载线路", "done");
        emitter.progress(100, "所有组件均为最新版本");
        emitter.done(
            true,
            &format!("apt-ohos 已是最新版本 ({})，无需更新", manifest.version),
        );
        return Ok(());
    }

    let mut bases: Vec<String> = Vec::new();
    if let Some(ref b) = cfg.release_base {
        if !b.is_empty() {
            bases.push(b.trim_end_matches('/').to_string());
        }
    }
    for b in select_release_bases_for_version(&manifest.version, emitter) {
        if !bases.contains(&b) {
            bases.push(b);
        }
    }
    let ver_cache = cfg.cache_dir.join(&manifest.version);
    emitter.step(1, total_steps, "check", "检查最新版本并优选下载线路", "done");

    let mut meta = read_local_meta(&cfg.root);
    let mut updated_parts: Vec<&str> = Vec::new();
    let mut warnings: Vec<String> = Vec::new();

    // Step 2: Update CLI/TUI & Rust engine atomically
    if do_cli {
        emitter.step(2, total_steps, "cli", "更新 apt-ohos 命令行与交互式 TUI", "running");
        emitter.progress(26, "下载并校验 apt-ohos-engine 与 TUI...");
        let (eng_path, eng_sha) = fetch_verified_asset(
            ENGINE_ASSET,
            &manifest.engine_sha256,
            &cfg.dist_dir,
            &bases,
            &ver_cache,
            emitter,
        )?;
        let (tui_tar, tui_sha) = fetch_verified_asset(
            TUI_ASSET,
            &manifest.tui_sha256,
            &cfg.dist_dir,
            &bases,
            &ver_cache,
            emitter,
        )?;

        let tmp_tui = PathBuf::from(format!("/tmp/apt-ohos-tui-upd-{}", std::process::id()));
        let _ = fs::remove_dir_all(&tmp_tui);
        fs::create_dir_all(&tmp_tui).map_err(|e| e.to_string())?;
        let tar_bin = find_host_tool("tar").unwrap_or_else(|| PathBuf::from("tar"));
        let mut tar_cmd = Command::new(&tar_bin);
        tar_cmd
            .args([
                "-xzf",
                &tui_tar.to_string_lossy(),
                "-C",
                &tmp_tui.to_string_lossy(),
            ])
            .env("PATH", host_path_env());
        run_streamed(&mut tar_cmd, emitter, "tar")?;
        let tui_bin = tmp_tui.join("apt-ohos");
        if !tui_bin.is_file() {
            let _ = fs::remove_dir_all(&tmp_tui);
            return Err("更新包内未找到 apt-ohos 可执行文件".to_string());
        }

        install_selfsigned_bin(&eng_path, &cfg.bin_dir.join("apt-ohos-engine"), emitter)?;
        install_selfsigned_bin(&tui_bin, &cfg.bin_dir.join("apt-ohos"), emitter)?;
        let _ = fs::remove_dir_all(&tmp_tui);

        meta.engine_sha256 = eng_sha;
        meta.tui_sha256 = tui_sha;
        updated_parts.push("CLI/TUI");
        emitter.step(2, total_steps, "cli", "更新 apt-ohos 命令行与交互式 TUI", "done");
    } else {
        emitter.step(2, total_steps, "cli", "CLI / TUI 已是最新，跳过", "skip");
    }

    // Step 3: Non-destructive Runtime overlay upgrade (preserves user APT packages!)
    if do_runtime {
        emitter.step(3, total_steps, "runtime", "无损热更新核心运行时（保留已装 APT 包）", "running");
        emitter.progress(56, "下载并校验 apt-ohos-runtime-arm64.tar.gz...");
        let (rt_tar, rt_sha) = fetch_verified_asset(
            RUNTIME_TAR_NAME,
            &manifest.runtime_sha256,
            &cfg.dist_dir,
            &bases,
            &ver_cache,
            emitter,
        )?;
        upgrade_runtime_inplace(&cfg.root, &cfg.bin_dir, &rt_tar, emitter)?;
        meta.runtime_sha256 = rt_sha;
        updated_parts.push("核心运行时");
        emitter.step(3, total_steps, "runtime", "无损热更新核心运行时（保留已装 APT 包）", "done");
    } else {
        emitter.step(3, total_steps, "runtime", "核心运行时无需更新，跳过", "skip");
    }

    // Step 4: In-place GUI HAP upgrade (re-sign & `hdc install -r`)
    if do_hap {
        emitter.step(4, total_steps, "hap", "自动签名并原地升级鸿蒙图形容器 HAP", "running");
        emitter.progress(80, "下载并校验最新未签名 HAP...");
        let auth = check_auth_status();
        if !auth.logged_in {
            let msg = "尚未登录华为开发者账号，已跳过 HAP 更新（请先运行 `devecocli auth login` 后执行 `apt-ohos update --only-hap`）".to_string();
            emitter.log(&msg);
            warnings.push(msg);
            emitter.step(4, total_steps, "hap", "等待华为账号登录后更新 HAP", "skip");
        } else {
            let (hap_path, hap_sha) = fetch_verified_asset(
                UNSIGNED_HAP_NAME,
                &manifest.hap_sha256,
                &cfg.dist_dir,
                &bases,
                &ver_cache,
                emitter,
            )?;
            sign_and_install_hap(&hap_path, cfg.force_hap_sign, emitter)?;
            meta.hap_sha256 = hap_sha;
            updated_parts.push("图形容器 HAP");
            emitter.step(4, total_steps, "hap", "自动签名并原地升级鸿蒙图形容器 HAP", "done");
        }
    } else {
        emitter.step(4, total_steps, "hap", "图形容器 HAP 未安装或已是最新，跳过", "skip");
    }

    // Step 5: Persist version metadata & fastest route
    emitter.step(5, total_steps, "meta", "记录版本元数据并完成收尾", "running");
    emitter.progress(96, "写入本地版本元数据...");
    meta.version = manifest.version.clone();
    write_local_meta(&cfg.root, &meta);
    if let Some(primary) = bases.first() {
        let fb: Vec<&str> = bases.iter().skip(1).map(|s| s.as_str()).collect();
        let src_text = format!(
            "APT_OHOS_RELEASE_BASE={}\nAPT_OHOS_FALLBACK_BASES={}\n",
            primary,
            fb.join(",")
        );
        let _ = fs::write(home_dir().join(".apt-ohos-source"), src_text);
    }
    emitter.step(5, total_steps, "meta", "记录版本元数据并完成收尾", "done");
    emitter.progress(100, "更新完成");

    let summary = if updated_parts.is_empty() && !warnings.is_empty() {
        warnings.join("；")
    } else if warnings.is_empty() {
        format!(
            "已成功更新至 {}（已更新: {}，已装 APT 软件与数据均完整保留）",
            manifest.version,
            updated_parts.join("、")
        )
    } else {
        format!(
            "已更新 {} 至 {}；提示: {}",
            updated_parts.join("、"),
            manifest.version,
            warnings.join("；")
        )
    };
    emitter.done(true, &summary);
    Ok(())
}
