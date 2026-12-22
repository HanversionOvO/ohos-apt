# apt-ohos

官网：[https://apt.ohos.wiki](https://apt.ohos.wiki) · GitHub：[HanversionOvO/ohos-apt](https://github.com/HanversionOvO/ohos-apt) · GitCode：[MikannQAQ/ohos-apt](https://gitcode.com/MikannQAQ/ohos-apt)

面向 **鸿蒙 PC（HarmonyOS, AArch64）** 的原生 **APT 包管理器**。无需 Root、无需虚拟机与容器，通过共享内核与独立纯净 Linux ARM64 Shell 接管，在鸿蒙终端中直接使用标准 `apt` 与完整 Linux 工具链，同时对宿主机 HarmonyBrew 等原生环境保持零污染。

## 一键安装

打开鸿蒙 PC「终端」，直接运行：

```bash
curl -fsSL https://apt.ohos.wiki/install.sh | sh
```

或按网络线路直连 GitCode（国内推荐）/ GitHub：

```bash
# GitCode 国内直连
curl -fsSL https://gitcode.com/MikannQAQ/ohos-apt/releases/download/v1.0.0/install.sh | sh

# GitHub 直连
curl -fsSL https://raw.githubusercontent.com/HanversionOvO/ohos-apt/main/install.sh | sh
```

安装脚本采用纯 POSIX `sh` 编写，**无需预先安装 `bash`、HarmonyBrew 或 `devecocli`**，会自动并行测速并在 **GitCode** 与 **GitHub** 之间优选最快线路（也可通过 `APT_OHOS_SOURCE=gitcode` 或 `APT_OHOS_SOURCE=github` 手动指定），随后拉起交互式全屏 TUI（`apt-ohos`）与纯 Rust 部署引擎（`apt-ohos-engine`）：
- 未安装 HarmonyBrew 时自动安装至 `~/.local/bin` 并写入最小路径配置；
- 核心 APT 与命令行环境零外部前置依赖；仅在勾选可选图形显示容器（默认不勾选）时按需使用鸿蒙签名工具链，若本机尚未安装，可在 TUI 中一键自动补齐（或运行 `apt-ohos setup-signing-tools`）；
- 安装完成后**默认激活终端接管**：新开终端自动以标准 Linux 普通用户 `harmonyos`（`uid=1000`，独立家目录 `/home/harmonyos`，自动软链 `~/Documents`、`~/Download`、`~/Desktop`、`~/host` 共享宿主机文件，支持 `sudo` / `su` 虚拟提权）进入纯净 Linux ARM64 Shell，且绝不向鸿蒙宿主机非交互环境注入 Linux PATH，避免破坏 HarmonyBrew 或原生工具。

## 常用命令

```bash
# 激活 / 停用默认终端接管（新开终端自动进入纯净 Linux 或恢复原生鸿蒙 Shell）
apt-ohos activate
apt-ohos deactivate

# 临时单次进入纯净 Linux 终端 / 单条命令执行 / 切换默认 Shell (bash / zsh / sh)
apt-ohos enter
apt-ohos run sudo apt update
apt-ohos default-shell zsh

# 在 Linux 环境内随时临时切回纯净鸿蒙原生环境（运行 brew / hdc / devecocli 等）
ohos-host
ohos-host brew list

# 在激活后的 Linux 终端中以普通用户 harmonyos 日常使用，通过 sudo 使用标准 APT 安装软件
sudo apt update
sudo apt install -y git curl tree htop jq ripgrep zsh python3 nodejs npm golang rustc build-essential

# 搜索、查看、升级与卸载软件包
apt search <关键词>
apt show <包名>
sudo apt upgrade
sudo apt remove <包名> && sudo apt autoremove

# 安装本地 ARM64 .deb 离线包（自动处理依赖与自签名）
sudo apt install -y ./package-arm64.deb

# 打开交互式管理界面 / 检查更新
apt-ohos
apt-ohos update          # 无损原地升级 CLI/TUI、核心运行时与已安装的图形容器 HAP（保留所有已装软件）
apt-ohos update --check  # 仅检查当前与远程版本差异

# 直接运行外部 ARM64 ELF 或 AppImage（自动赋权、重定位与自签名）
~/Download/your-app-arm64.AppImage
```

## 核心特性

- **标准普通用户模式 + `sudo` 提权**：默认以普通用户 `harmonyos`（`uid=1000`，独立 `/home/harmonyos` 家目录与 `XDG_*`）运行，日常开发工具（如 PostgreSQL、npm、pip、Claude Code 等）不再触发 root 拒绝或告警；系统目录具备标准非 root 写保护，使用 `sudo` / `su` 即可按需虚拟提权。
- **纯净隔离 + 共享内核**：激活后使用 `env_clear` 构造 100% 纯净 Linux ARM64 环境（标准 FHS `PATH` 与隔离的宿主机系统分区，宿主机用户目录通过软链与共享内核零拷贝直通），彻底避免与 HarmonyBrew、DevEco CLI 等宿主机环境冲突。
- **全 Shell 接管与逃生舱**：支持 `bash`、`zsh`、`sh`、`fish` 等原生 Linux Shell，会话内所有子进程与脚本（`#!/bin/sh`、`#!/usr/bin/env ...`）均路由至 Linux ARM64 工具链；随时可通过 `ohos-host` 临时执行宿主机原生命令或 `apt-ohos deactivate` 一键恢复原生终端。
- **标准 APT 生态**：保留原版 `apt` 与完整依赖解析，配合带落盘 Hook 的 `dpkg` 自动完成 ELF 重定位、动态库缓存刷新与代码自签名，默认支持 HTTPS 镜像源。
- **鸿蒙内核兼容与 `SIGSYS` 护盾**：系统性兼容鸿蒙沙箱中受限的系统调用，支持动态链接程序、静态链接 Go / Rust 程序（`ld-static-apt-ohos.so` 零重定位 `svc #0` 虚拟化）以及无 FUSE 模式的 Type 2 AppImage。
- **原生链接器包装**：内置 `ld` / `strip` 包装层，支持直接使用 `gcc` / `clang` / `cargo` / `go build` 在本机编译并直接运行产物。

## 目录结构

```text
ohos-apt/
├── install.sh          # 一键安装脚本
├── rust-tools/         # 纯 Rust 核心引擎（apt-ohos-engine：部署、纯净 Shell 接管与服务管理）
├── tui/                # Bun 全屏交互式 TUI（apt-ohos）
├── cli/                # 原生 C 工具（ELF64 / AppImage 重定位、自签名与链接器包装）
├── static-rt/          # 零重定位 AArch64 静态 ELF 解释器（SIGSYS 护盾 + svc #0 虚拟化）
├── glibc/              # glibc 2.39 鸿蒙内核兼容补丁与 FHS 路径映射
├── dpkg/               # dpkg 落盘自动重定位与 ldconfig 钩子补丁
├── wm-bridge/          # 图形窗口桥接守护进程
├── rootfs-overlay/     # apt 配置、post-dpkg 钩子、ohos-host 桥接与辅助脚本
├── website/            # apt.ohos.wiki 官网与下载路由
└── scripts/            # 工具链自举、源码构建、部署与测试脚本
```

## 从源码构建

前置依赖（通过 HarmonyBrew 安装）：

```bash
brew install glibc make bison gawk linux-headers@6.8 perl patchelf ohos-selfsign rust bun
```

全量构建并部署到 `/opt/apt-ohos`：

```bash
./scripts/build-all.sh /opt/apt-ohos
```

## 注意事项

- **特权与内核能力类软件包**：Docker、真实 systemd daemon、iptables、内核模块及 setuid 程序受鸿蒙安全沙箱限制不可用（AppImage 已通过无 FUSE 模式自动兼容）。
- **切勿解除核心包锁定**：请勿执行 `apt-mark unhold libc-bin dpkg`，避免上游包覆盖鸿蒙适配组件。
- **安装目录不可直接移动**：安装前缀已写入运行库与 ELF `PT_INTERP`，如需更换目录请通过 `apt-ohos` 重新安装。
