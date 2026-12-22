mod crypto;
mod deploy;
mod hap;
mod json;
mod patcher;
mod shell;
mod update;

use deploy::{
    control_service, install_full, install_gui_stack, print_status_json, repair_install,
    uninstall_all, write_ubuntu_sources, InstallConfig, DEFAULT_MIRROR, DEFAULT_ROOT,
};
use hap::{
    connect_hdc_target, home_dir, print_auth_json, print_decrypt_test, reset_hdc_key,
    setup_signing_tools, sign_and_install_hap, uninstall_hap,
};
use json::EventEmitter;
use shell::{
    activate_env, configure_host_rc, deactivate_env, enter_linux_shell, get_default_shell,
    host_exec, init_linux_home, is_activated, run_in_linux, set_default_shell,
};
use update::{print_check_update_json, self_update, UpdateConfig};
use std::env;
use std::path::PathBuf;
use std::process;

fn default_root() -> PathBuf {
    env::var("APT_OHOS_ROOT")
        .ok()
        .filter(|s| !s.is_empty())
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(DEFAULT_ROOT))
}

fn default_bin_dir() -> PathBuf {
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

fn default_cache_dir() -> PathBuf {
    env::var("APT_OHOS_CACHE_DIR")
        .ok()
        .filter(|s| !s.is_empty())
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("/tmp/apt-ohos-cache"))
}

fn usage() {
    eprintln!(
        "apt-ohos-engine (Rust native HarmonyOS toolchain)\n\n\
         Subcommands:\n\
           status [--root <dir>]\n\
           auth-status\n\
           activate [--root <dir>] [--bin-dir <dir>] [--shell <bash|zsh|sh>] [--no-enter] [--json]\n\
           deactivate [--root <dir>] [--bin-dir <dir>] [--json]\n\
           enter [--root <dir>] [--bin-dir <dir>] [--shell <bash|zsh|sh>] [-- <shell-args...>]\n\
           run [--root <dir>] [--bin-dir <dir>] [--] <cmd...>\n\
           default-shell [<bash|zsh|sh>] [--root <dir>] [--json]\n\
           host-exec [--] [cmd...]\n\
           install [--root <dir>] [--mirror <url>] [--dist-dir <dir>] [--release-base <url>]\n\
                   [--cache-dir <dir>] [--bin-dir <dir>] [--with-gui] [--skip-hap] [--force-hap-sign] [--json]\n\
           gui-install [--root <dir>] [--hap <path>] [--dist-dir <dir>] [--release-base <url>]\n\
                       [--cache-dir <dir>] [--skip-hap] [--force-hap-sign] [--json]\n\
           hap-sign-install --hap <unsigned.hap> [--force-sign] [--hdc-target <ip:port|port>] [--json]\n\
           hap-uninstall [--hdc-target <ip:port|port>] [--json]\n\
           hdc-connect [<ip:port|port|auto>] [--addr <ip:port|port>] [--json]\n\
           hdc-reset-key [--json]\n\
           setup-signing-tools [--json]\n\
           set-mirror --mirror <url> [--root <dir>]\n\
           configure-env [--root <dir>] [--bin-dir <dir>] [--json]\n\
           service <start|stop|restart> <gpu|gui|all> [--root <dir>] [--json]\n\
           repair [--root <dir>] [--bin-dir <dir>] [--json]\n\
           uninstall [--root <dir>] [--remove-hap] [--hdc-target <ip:port|port>] [--json]\n\
           check-update [--root <dir>] [--bin-dir <dir>] [--dist-dir <dir>] [--hdc-target <ip:port|port>]\n\
           self-update [--root <dir>] [--bin-dir <dir>] [--cache-dir <dir>] [--dist-dir <dir>]\n\
                       [--release-base <url>] [--hdc-target <ip:port|port>] [--force] [--skip-hap] [--only-hap] [--force-hap-sign] [--json]\n\
           patch-dpkg <dpkg-src-dir>\n\
           verify-glibc <glibc-out-dir>\n\
           test-decrypt <build-profile.json5>\n\n\
         Global options:\n\
           --hdc-target <ip:port|port>   Override dynamic HDC discovery (or set APT_OHOS_HDC_TARGET)"
    );
}

fn main() {
    let raw_args: Vec<String> = env::args().skip(1).collect();
    let mut args: Vec<String> = Vec::with_capacity(raw_args.len());
    let mut arg_i = 0;
    while arg_i < raw_args.len() {
        if raw_args[arg_i] == "--hdc-target" && arg_i + 1 < raw_args.len() {
            env::set_var("APT_OHOS_HDC_TARGET", &raw_args[arg_i + 1]);
            arg_i += 2;
        } else {
            args.push(raw_args[arg_i].clone());
            arg_i += 1;
        }
    }
    if args.is_empty() || args[0] == "-h" || args[0] == "--help" {
        usage();
        process::exit(if args.is_empty() { 2 } else { 0 });
    }

    let sub = args[0].as_str();
    let rest = &args[1..];
    let json_mode = rest.iter().any(|a| a == "--json");
    let emitter = EventEmitter { json_mode };

    let res: Result<(), String> = match sub {
        "status" => {
            let mut root = default_root();
            let mut i = 0;
            while i < rest.len() {
                if rest[i] == "--root" && i + 1 < rest.len() {
                    root = PathBuf::from(&rest[i + 1]);
                    i += 2;
                } else {
                    i += 1;
                }
            }
            print_status_json(&root);
            Ok(())
        }
        "auth-status" => {
            print_auth_json();
            Ok(())
        }
        "activate" => {
            let mut root = default_root();
            let mut bin_dir = default_bin_dir();
            let mut req_shell: Option<String> = None;
            let mut no_enter = false;
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--root" if i + 1 < rest.len() => { root = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--bin-dir" if i + 1 < rest.len() => { bin_dir = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--shell" if i + 1 < rest.len() => { req_shell = Some(rest[i + 1].clone()); i += 2; }
                    "--no-enter" => { no_enter = true; i += 1; }
                    "--json" => { i += 1; }
                    other => { return fail_and_exit(&emitter, &format!("未知参数: {}", other)); }
                }
            }
            activate_env(&root, &bin_dir, req_shell.as_deref(), no_enter, &emitter)
        }
        "deactivate" => {
            let mut root = default_root();
            let mut bin_dir = default_bin_dir();
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--root" if i + 1 < rest.len() => { root = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--bin-dir" if i + 1 < rest.len() => { bin_dir = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--json" => { i += 1; }
                    other => { return fail_and_exit(&emitter, &format!("未知参数: {}", other)); }
                }
            }
            deactivate_env(&root, &bin_dir, &emitter)
        }
        "enter" => {
            let mut root = default_root();
            let mut bin_dir = default_bin_dir();
            let mut req_shell: Option<String> = None;
            let mut extra: Vec<String> = Vec::new();
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--" => {
                        extra.extend_from_slice(&rest[i + 1..]);
                        break;
                    }
                    "--root" if i + 1 < rest.len() => { root = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--bin-dir" if i + 1 < rest.len() => { bin_dir = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--shell" if i + 1 < rest.len() => { req_shell = Some(rest[i + 1].clone()); i += 2; }
                    _ => {
                        extra.extend_from_slice(&rest[i..]);
                        break;
                    }
                }
            }
            enter_linux_shell(&root, &bin_dir, req_shell.as_deref(), &extra)
        }
        "run" => {
            let mut root = default_root();
            let mut bin_dir = default_bin_dir();
            let mut cmd_args: Vec<String> = Vec::new();
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--" => {
                        cmd_args.extend_from_slice(&rest[i + 1..]);
                        break;
                    }
                    "--root" if i + 1 < rest.len() => { root = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--bin-dir" if i + 1 < rest.len() => { bin_dir = PathBuf::from(&rest[i + 1]); i += 2; }
                    _ => {
                        cmd_args.extend_from_slice(&rest[i..]);
                        break;
                    }
                }
            }
            run_in_linux(&root, &bin_dir, &cmd_args)
        }
        "default-shell" => {
            let mut root = default_root();
            let mut target_sh: Option<String> = None;
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--root" if i + 1 < rest.len() => { root = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--json" => { i += 1; }
                    s if !s.starts_with('-') && target_sh.is_none() => {
                        target_sh = Some(s.to_string());
                        i += 1;
                    }
                    _ => { i += 1; }
                }
            }
            match target_sh {
                Some(sh) => set_default_shell(&root, &sh)
                    .map(|canon| emitter.done(true, &format!("默认 Linux Shell 已切换为 {}", canon))),
                None => {
                    let cur = get_default_shell(&root);
                    if json_mode {
                        emitter.done(true, &cur);
                    } else {
                        println!("{}", cur);
                    }
                    Ok(())
                }
            }
        }
        "host-exec" => {
            let cmd_args: Vec<String> = if rest.first().map(|s| s.as_str()) == Some("--") {
                rest[1..].to_vec()
            } else {
                rest.to_vec()
            };
            host_exec(&cmd_args)
        }
        "install" => {
            let mut cfg = InstallConfig {
                root: default_root(),
                mirror: env::var("APT_OHOS_MIRROR").unwrap_or_else(|_| DEFAULT_MIRROR.to_string()),
                dist_dir: env::var("APT_OHOS_LOCAL_DIST").ok().filter(|s| !s.is_empty()).map(PathBuf::from),
                release_base: env::var("APT_OHOS_RELEASE_BASE").ok().filter(|s| !s.is_empty()),
                cache_dir: default_cache_dir(),
                bin_dir: default_bin_dir(),
                with_gui: false,
                skip_hap: false,
                force_hap_sign: false,
            };
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--root" if i + 1 < rest.len() => { cfg.root = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--mirror" if i + 1 < rest.len() => { cfg.mirror = rest[i + 1].clone(); i += 2; }
                    "--dist-dir" if i + 1 < rest.len() => { cfg.dist_dir = Some(PathBuf::from(&rest[i + 1])); i += 2; }
                    "--release-base" if i + 1 < rest.len() => { cfg.release_base = Some(rest[i + 1].clone()); i += 2; }
                    "--cache-dir" if i + 1 < rest.len() => { cfg.cache_dir = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--bin-dir" if i + 1 < rest.len() => { cfg.bin_dir = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--with-gui" => { cfg.with_gui = true; i += 1; }
                    "--skip-hap" => { cfg.skip_hap = true; i += 1; }
                    "--force-hap-sign" => { cfg.force_hap_sign = true; i += 1; }
                    "--json" => { i += 1; }
                    other => { return fail_and_exit(&emitter, &format!("未知参数: {}", other)); }
                }
            }
            install_full(&cfg, &emitter)
        }
        "gui-install" => {
            let mut root = default_root();
            let mut hap: Option<PathBuf> = None;
            let mut dist_dir = env::var("APT_OHOS_LOCAL_DIST").ok().filter(|s| !s.is_empty()).map(PathBuf::from);
            let mut release_base = env::var("APT_OHOS_RELEASE_BASE").ok().filter(|s| !s.is_empty());
            let mut cache_dir = default_cache_dir();
            let mut skip_hap = false;
            let mut force_hap_sign = false;
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--root" if i + 1 < rest.len() => { root = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--hap" if i + 1 < rest.len() => { hap = Some(PathBuf::from(&rest[i + 1])); i += 2; }
                    "--dist-dir" if i + 1 < rest.len() => { dist_dir = Some(PathBuf::from(&rest[i + 1])); i += 2; }
                    "--release-base" if i + 1 < rest.len() => { release_base = Some(rest[i + 1].clone()); i += 2; }
                    "--cache-dir" if i + 1 < rest.len() => { cache_dir = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--skip-hap" => { skip_hap = true; i += 1; }
                    "--force-hap-sign" => { force_hap_sign = true; i += 1; }
                    "--json" => { i += 1; }
                    other => { return fail_and_exit(&emitter, &format!("未知参数: {}", other)); }
                }
            }
            install_gui_stack(
                &root,
                hap.as_deref(),
                &dist_dir,
                &release_base,
                &cache_dir,
                skip_hap,
                force_hap_sign,
                &emitter,
            )
            .map(|_| emitter.done(true, "GUI 组件与 HAP 已安装并启动"))
        }
        "hap-sign-install" => {
            let mut hap_path: Option<PathBuf> = None;
            let mut force_sign = false;
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--hap" if i + 1 < rest.len() => { hap_path = Some(PathBuf::from(&rest[i + 1])); i += 2; }
                    "--force-sign" => { force_sign = true; i += 1; }
                    "--json" => { i += 1; }
                    other => { return fail_and_exit(&emitter, &format!("未知参数: {}", other)); }
                }
            }
            match hap_path {
                Some(p) => sign_and_install_hap(&p, force_sign, &emitter)
                    .map(|_| emitter.done(true, "HAP 签名并安装完成")),
                None => Err("缺少 --hap <unsigned.hap> 参数".to_string()),
            }
        }
        "hap-uninstall" => uninstall_hap(&emitter).map(|_| emitter.done(true, "HAP 已卸载")),
        "hdc-connect" => {
            let mut addr = String::from("auto");
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--addr" if i + 1 < rest.len() => {
                        addr = rest[i + 1].clone();
                        i += 2;
                    }
                    "--json" => {
                        i += 1;
                    }
                    s if !s.starts_with('-') && addr == "auto" => {
                        addr = s.to_string();
                        i += 1;
                    }
                    _ => {
                        i += 1;
                    }
                }
            }
            connect_hdc_target(&addr, &emitter)
                .map(|target| emitter.done(true, &format!("已连接 HarmonyOS 设备: {}", target)))
        }
        "hdc-reset-key" => reset_hdc_key(&emitter).map(|msg| emitter.done(true, &msg)),
        "setup-signing-tools" => setup_signing_tools(&emitter),
        "set-mirror" => {
            let mut root = default_root();
            let mut mirror: Option<String> = None;
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--root" if i + 1 < rest.len() => { root = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--mirror" if i + 1 < rest.len() => { mirror = Some(rest[i + 1].clone()); i += 2; }
                    "--json" => { i += 1; }
                    _ => { i += 1; }
                }
            }
            match mirror {
                Some(m) => write_ubuntu_sources(&root, &m)
                    .map(|_| emitter.done(true, &format!("APT 镜像源已切换为 {}", m))),
                None => Err("缺少 --mirror <url>".to_string()),
            }
        }
        "configure-env" => {
            let mut root = default_root();
            let mut bin_dir = default_bin_dir();
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--root" if i + 1 < rest.len() => { root = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--bin-dir" if i + 1 < rest.len() => { bin_dir = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--json" => { i += 1; }
                    _ => { i += 1; }
                }
            }
            init_linux_home(&root).and_then(|_| {
                let keep_active = is_activated() || !shell::is_host_rc_configured();
                configure_host_rc(&root, &bin_dir, keep_active, &emitter)
                    .map(|_| emitter.done(true, "宿主机 Shell 接管配置与独立 Linux 家目录已刷新"))
            })
        }
        "service" => {
            if rest.len() < 2 {
                Err("用法: service <start|stop|restart> <gpu|gui|all> [--root <dir>]".to_string())
            } else {
                let action = rest[0].as_str();
                let target = rest[1].as_str();
                let mut root = default_root();
                let mut i = 2;
                while i < rest.len() {
                    if rest[i] == "--root" && i + 1 < rest.len() {
                        root = PathBuf::from(&rest[i + 1]);
                        i += 2;
                    } else {
                        i += 1;
                    }
                }
                control_service(&root, action, target, &emitter)
                    .map(|_| emitter.done(true, &format!("服务 {} {} 执行完成", target, action)))
            }
        }
        "repair" => {
            let mut root = default_root();
            let mut bin_dir = default_bin_dir();
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--root" if i + 1 < rest.len() => { root = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--bin-dir" if i + 1 < rest.len() => { bin_dir = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--json" => { i += 1; }
                    _ => { i += 1; }
                }
            }
            repair_install(&root, &bin_dir, &emitter)
        }
        "uninstall" => {
            let mut root = default_root();
            let mut remove_hap = false;
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--root" if i + 1 < rest.len() => { root = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--remove-hap" => { remove_hap = true; i += 1; }
                    "--json" => { i += 1; }
                    _ => { i += 1; }
                }
            }
            uninstall_all(&root, remove_hap, &emitter)
        }
        "check-update" => {
            let mut root = default_root();
            let mut bin_dir = default_bin_dir();
            let mut dist_dir = env::var("APT_OHOS_LOCAL_DIST").ok().filter(|s| !s.is_empty()).map(PathBuf::from);
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--root" if i + 1 < rest.len() => { root = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--bin-dir" if i + 1 < rest.len() => { bin_dir = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--dist-dir" if i + 1 < rest.len() => { dist_dir = Some(PathBuf::from(&rest[i + 1])); i += 2; }
                    "--json" => { i += 1; }
                    _ => { i += 1; }
                }
            }
            print_check_update_json(&root, &bin_dir, &dist_dir);
            Ok(())
        }
        "self-update" => {
            let mut cfg = UpdateConfig {
                root: default_root(),
                bin_dir: default_bin_dir(),
                cache_dir: default_cache_dir(),
                dist_dir: env::var("APT_OHOS_LOCAL_DIST").ok().filter(|s| !s.is_empty()).map(PathBuf::from),
                release_base: env::var("APT_OHOS_RELEASE_BASE").ok().filter(|s| !s.is_empty()),
                force: false,
                skip_hap: false,
                only_hap: false,
                force_hap_sign: false,
            };
            let mut i = 0;
            while i < rest.len() {
                match rest[i].as_str() {
                    "--root" if i + 1 < rest.len() => { cfg.root = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--bin-dir" if i + 1 < rest.len() => { cfg.bin_dir = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--cache-dir" if i + 1 < rest.len() => { cfg.cache_dir = PathBuf::from(&rest[i + 1]); i += 2; }
                    "--dist-dir" if i + 1 < rest.len() => { cfg.dist_dir = Some(PathBuf::from(&rest[i + 1])); i += 2; }
                    "--release-base" if i + 1 < rest.len() => { cfg.release_base = Some(rest[i + 1].clone()); i += 2; }
                    "--force" => { cfg.force = true; i += 1; }
                    "--skip-hap" => { cfg.skip_hap = true; i += 1; }
                    "--only-hap" => { cfg.only_hap = true; i += 1; }
                    "--force-hap-sign" => { cfg.force_hap_sign = true; i += 1; }
                    "--json" => { i += 1; }
                    other => { return fail_and_exit(&emitter, &format!("未知参数: {}", other)); }
                }
            }
            self_update(&cfg, &emitter)
        }
        "patch-dpkg" => {
            if rest.is_empty() {
                Err("用法: patch-dpkg <dpkg-src-dir>".to_string())
            } else {
                patcher::patch_dpkg(&PathBuf::from(&rest[0]))
            }
        }
        "verify-glibc" => {
            if rest.is_empty() {
                Err("用法: verify-glibc <glibc-out-dir>".to_string())
            } else {
                patcher::verify_glibc_placeholders(&PathBuf::from(&rest[0]))
            }
        }
        "test-decrypt" => {
            if rest.is_empty() {
                Err("用法: test-decrypt <build-profile.json5>".to_string())
            } else {
                print_decrypt_test(&PathBuf::from(&rest[0]))
            }
        }
        other => Err(format!("未知子命令: {}", other)),
    };

    if let Err(e) = res {
        fail_and_exit(&emitter, &e);
    }
}

fn fail_and_exit(emitter: &EventEmitter, msg: &str) {
    emitter.done(false, msg);
    process::exit(1);
}
