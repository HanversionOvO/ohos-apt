//! Huawei Developer account auth check, HarmonyOS device discovery,
//! automatic signing certificate provisioning (`devecocli signature generate`),
//! pure-Rust password decryption, `hap-sign-tool sign-app`, and `hdc install`.

use crate::crypto::decrypt_ohos_password;
use crate::json::{extract_json_string, json_opt_str, json_str, EventEmitter};
use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

pub const BUNDLE_NAME: &str = "com.aptohos.display";
pub const DEFAULT_HDC_ADDR: &str = "127.0.0.1:40665";

pub struct AuthStatus {
    pub has_devecocli: bool,
    pub logged_in: bool,
    pub user: Option<String>,
}

pub fn home_dir() -> PathBuf {
    env::var("HOME")
        .map(PathBuf::from)
        .unwrap_or_else(|_| PathBuf::from("/storage/Users/currentUser"))
}

pub fn find_host_tool(name: &str) -> Option<PathBuf> {
    let home = home_dir();
    let mut candidates: Vec<PathBuf> = Vec::new();
    if let Ok(path_var) = env::var("PATH") {
        for dir in path_var.split(':') {
            if !dir.is_empty() {
                candidates.push(PathBuf::from(dir).join(name));
            }
        }
    }
    candidates.push(home.join(".harmonybrew/bin").join(name));
    candidates.push(home.join(".local/bin").join(name));
    candidates.push(PathBuf::from("/usr/local/bin").join(name));
    candidates.push(PathBuf::from("/data/app/bin").join(name));
    candidates.push(PathBuf::from("/data/service/hnp/bin").join(name));
    candidates.push(
        PathBuf::from("/data/service/hnp/hmos-clt.org/hmos-clt_1.0.0/sdk/default/openharmony/toolchains/lib")
            .join(name),
    );
    candidates.push(PathBuf::from("/usr/bin").join(name));

    for c in candidates {
        if c.is_file() {
            return Some(c);
        }
    }
    None
}

pub fn host_path_env() -> String {
    let home = home_dir();
    let extra = format!(
        "{}/.harmonybrew/bin:{}/.local/bin:/usr/local/bin:/data/app/bin:/data/service/hnp/bin:/usr/bin:/vendor/bin",
        home.display(),
        home.display()
    );
    match env::var("PATH") {
        Ok(cur) if !cur.is_empty() => format!("{}:{}", extra, cur),
        _ => extra,
    }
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

pub fn list_hdc_targets() -> Vec<String> {
    let Some(hdc) = find_host_tool("hdc") else {
        return Vec::new();
    };
    let Ok(out) = Command::new(&hdc)
        .args(["list", "targets"])
        .env("PATH", host_path_env())
        .output()
    else {
        return Vec::new();
    };
    String::from_utf8_lossy(&out.stdout)
        .lines()
        .map(|l| l.trim().to_string())
        .filter(|l| !l.is_empty() && l != "[Empty]" && !l.starts_with("[Fail]"))
        .collect()
}

pub fn ensure_hdc_target() -> Result<String, String> {
    let hdc = find_host_tool("hdc").ok_or_else(|| "未找到 hdc 工具，请确认鸿蒙工具链已安装".to_string())?;
    let targets = list_hdc_targets();
    if let Some(first) = targets.into_iter().next() {
        return Ok(first);
    }

    let addr = env::var("APT_OHOS_HDC_TARGET").unwrap_or_else(|_| DEFAULT_HDC_ADDR.to_string());
    let _ = Command::new(&hdc)
        .args(["tconn", &addr])
        .env("PATH", host_path_env())
        .output();

    let targets = list_hdc_targets();
    if let Some(first) = targets.into_iter().next() {
        return Ok(first);
    }
    Err(format!(
        "未检测到已连接的 HarmonyOS 设备（已尝试 hdc tconn {}）。请确认已开启开发者模式及无线/本地调试。",
        addr
    ))
}

pub fn is_hap_installed() -> bool {
    let Some(hdc) = find_host_tool("hdc") else {
        return false;
    };
    let Ok(target) = ensure_hdc_target() else {
        return false;
    };
    let Ok(out) = Command::new(&hdc)
        .args(["-t", &target, "shell", "bm dump -a"])
        .env("PATH", host_path_env())
        .output()
    else {
        return false;
    };
    let stdout = String::from_utf8_lossy(&out.stdout);
    stdout.lines().any(|l| l.trim() == BUNDLE_NAME)
}

pub fn query_installed_hap_version() -> Option<(String, u64)> {
    let hdc = find_host_tool("hdc")?;
    let target = ensure_hdc_target().ok()?;
    let out = Command::new(&hdc)
        .args(["-t", &target, "shell", &format!("bm dump -n {}", BUNDLE_NAME)])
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
        .ok_or_else(|| "未找到 devecocli，请先安装 DevEco CLI (devecocli)".to_string())?;
    let sign_tool = find_host_tool("hap-sign-tool")
        .ok_or_else(|| "未找到 hap-sign-tool，请先安装 ohos-sdk 工具链".to_string())?;
    let hdc = find_host_tool("hdc")
        .ok_or_else(|| "未找到 hdc，请先安装鸿蒙调试工具链".to_string())?;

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
    let target = ensure_hdc_target().ok();
    let hap = is_hap_installed();
    println!(
        "{{\"hasDevecocli\":{},\"loggedIn\":{},\"user\":{},\"hdcTarget\":{},\"hapInstalled\":{},\"hasHapSignTool\":{}}}",
        auth.has_devecocli,
        auth.logged_in,
        json_opt_str(&auth.user),
        json_opt_str(&target),
        hap,
        find_host_tool("hap-sign-tool").is_some(),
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
