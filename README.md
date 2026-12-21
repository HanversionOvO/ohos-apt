# apt-ohos

官网：[https://apt.ohos.wiki](https://apt.ohos.wiki) · GitHub：[HanversionOvO/ohos-apt](https://github.com/HanversionOvO/ohos-apt) · GitCode：[MikannQAQ/ohos-apt](https://gitcode.com/MikannQAQ/ohos-apt)

面向 **鸿蒙 PC（HarmonyOS, AArch64）** 的原生 **APT 包管理器**。无需 Root、无需虚拟机与容器，在鸿蒙终端中直接使用标准 `apt` 命令安装并原生运行 Linux ARM64 软件包与命令行工具。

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
- 未安装 HarmonyBrew 时自动安装至 `~/.local/bin` 并写入 `~/.zshrc` 环境变量；
- 核心 APT 与命令行环境零外部前置依赖；仅在勾选可选图形显示容器（默认不勾选）时按需使用鸿蒙签名工具链，若本机尚未安装，可在 TUI 中一键自动补齐（或运行 `apt-ohos setup-signing-tools`）；
- 安装完成后，随时运行 `apt-ohos` 可管理当前环境、检查更新、控制服务或一键完整卸载。

## 常用命令

```bash
# 新开终端已自动生效；当前终端可手动加载一次
source /opt/apt-ohos/env.sh

# 更新索引并安装常用软件与开发工具链
apt update
apt install -y git curl tree htop jq ripgrep python3 nodejs npm golang rustc build-essential

# 搜索、查看、升级与卸载软件包
apt search <关键词>
apt show <包名>
apt upgrade
apt remove <包名> && apt autoremove

# 安装本地 ARM64 .deb 离线包（自动处理依赖与自签名）
apt install -y ./package-arm64.deb

# 打开交互式管理界面 / 检查更新 / 进入独立 Bash 会话
apt-ohos
apt-ohos update          # 无损原地升级 CLI/TUI、核心运行时与已安装的图形容器 HAP（保留所有已装软件）
apt-ohos update --check  # 仅检查当前与远程版本差异
apt-ohos-shell

# 直接运行外部 ARM64 ELF 或 AppImage（自动赋权、重定位与自签名）
"/storage/Users/currentUser/Download/your-app-arm64.AppImage"
```

## 核心特性

- **标准 APT 生态**：保留原版 `apt` 与完整依赖解析，配合带落盘 Hook 的 `dpkg` 自动完成 ELF 重定位、动态库缓存刷新与代码自签名，默认支持 HTTPS 镜像源。
- **原生执行，零虚拟化**：通过用户态 FHS 路径映射与定制 glibc 2.39 直接在鸿蒙内核上运行 Linux ARM64 ELF，与鸿蒙宿主机文件系统无缝共享读写。
- **鸿蒙内核兼容与 `SIGSYS` 护盾**：系统性兼容鸿蒙沙箱中受限的系统调用，支持动态链接程序、静态链接 Go / Rust 程序（`ld-static-apt-ohos.so` 零重定位 `svc #0` 虚拟化）以及无 FUSE 模式的 Type 2 AppImage。
- **透明自签名与跨边界隔离**：首次执行外部未签名 ELF 或加载第三方 `.so`/`.node` 原生扩展时自动补签；从 Linux 程序调用鸿蒙原生工具时自动隔离库路径，不影响宿主机环境。
- **原生链接器包装**：内置 `ld` / `strip` 包装层，支持直接使用 `gcc` / `clang` / `cargo` / `go build` 在本机编译并直接运行产物。

## 目录结构

```text
ohos-apt/
├── install.sh          # 一键安装脚本
├── rust-tools/         # 纯 Rust 核心引擎（apt-ohos-engine：部署、环境与服务管理）
├── tui/                # Bun 全屏交互式 TUI（apt-ohos）
├── cli/                # 原生 C 工具（ELF64 / AppImage 重定位、自签名与链接器包装）
├── static-rt/          # 零重定位 AArch64 静态 ELF 解释器（SIGSYS 护盾 + svc #0 虚拟化）
├── glibc/              # glibc 2.39 鸿蒙内核兼容补丁与 FHS 路径映射
├── dpkg/               # dpkg 落盘自动重定位与 ldconfig 钩子补丁
├── wm-bridge/          # 图形窗口桥接守护进程
├── rootfs-overlay/     # apt 配置、post-dpkg 钩子、policy-rc.d 与辅助脚本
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
