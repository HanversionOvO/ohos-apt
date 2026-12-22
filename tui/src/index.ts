#!/usr/bin/env bun
// apt-ohos Fullscreen Interactive TUI & CLI Entrypoint
// Compiled natively for HarmonyOS ARM64 via `bun build --compile` + `selfsign`.

import {
  ANSI,
  C,
  badge,
  box,
  padCenter,
  padRight,
  progressBar,
  renderScreen,
  sideBySide,
  termSize,
  truncate,
} from "./ansi";
import {
  AuthStatus,
  EngineEvent,
  MIRROR_PRESETS,
  SystemStatus,
  UpdateInfo,
  connectHdcTarget,
  defaultBinDir,
  defaultRoot,
  findCoreBinary,
  findEngineBinary,
  hostEnv,
  queryAuth,
  queryStatus,
  queryUpdate,
  resetHdcKey,
  runEngineStream,
} from "./engine";

const VERSION = "1.0.0";
const SPINNER = ["⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"];

const CORE_PASSTHROUGH = new Set([
  "relocate",
  "sign",
  "translate",
  "info",
  "ld-wrap",
  "strip-wrap",
]);

function parseKeyTokens(raw: string): string[] {
  const out: string[] = [];
  let i = 0;
  while (i < raw.length) {
    if (raw[i] === "\x1b") {
      const m = raw.slice(i).match(/^\x1b(?:\[[0-9;?]*[A-Za-z~]|O[A-Za-z])/);
      if (m) {
        out.push(m[0]);
        i += m[0].length;
        continue;
      }
      out.push("\x1b");
      i += 1;
      continue;
    }
    const cp = raw.codePointAt(i)!;
    const ch = String.fromCodePoint(cp);
    out.push(ch);
    i += ch.length;
  }
  return out;
}

// ============================================================================
// Non-interactive CLI & Passthrough Handling
// ============================================================================

function printCliHelp(): void {
  console.log(`apt-ohos v${VERSION} — HarmonyOS PC Native Linux ARM64 APT & Pure Shell Runtime

用法:
  apt-ohos                     启动全屏交互式 TUI（未安装时进入安装向导，已安装时进入管理控制台）
  apt-ohos activate [选项]     启用默认终端接管并立即进入纯净 Linux ARM64 环境
    --shell <bash|zsh|sh>      同时切换默认 Linux Shell
    --no-enter                 仅写入默认接管配置，不立即进入子 Shell
  apt-ohos deactivate          停用默认终端接管（新开终端恢复纯净鸿蒙原生环境）
  apt-ohos enter [选项]        单次进入纯净 Linux ARM64 Shell（不改动默认接管开关）
  apt-ohos run <命令> [参数]   在纯净 Linux ARM64 环境中执行单条命令后退出
  apt-ohos default-shell [sh]  查看或切换默认 Linux Shell（bash / zsh / fish / sh）
  apt-ohos host-shell          进入纯净鸿蒙原生宿主机 Shell（等价于 Linux 内的 ohos-host）
  apt-ohos install [选项]      非交互或交互式安装（安装后默认激活终端接管）
    --yes                      跳过交互界面直接安装
    --root <dir>               安装路径（默认 /opt/apt-ohos）
    --mirror <url>             APT 镜像源
    --with-gui                 同时安装 Linux GUI + GPU 与自动签装 HAP（默认不启用）
    --skip-hap                 安装 GUI 但跳过 HAP 签装
    --hdc-target <IP:端口|端口> 指定本机 HDC 无线调试地址（覆盖动态探测，也可设 APT_OHOS_HDC_TARGET）
    --dist-dir <dir>           本地 Release 制品目录
    --release-base <url>       自定义 Release 下载基址
  apt-ohos gui-install         单独安装 Linux GUI + GPU 与自动签装 HAP
  apt-ohos hdc-connect [地址]  自动动态探测或手动连接本机 HDC 无线调试端口
  apt-ohos hdc-reset-key       备份并重建本机 ~/.harmony/hdckey 密钥（修复 DecryptPwd 鉴权失败）
  apt-ohos setup-signing-tools 一键自动安装缺失的 HAP 签名工具链（HarmonyBrew / hdc / hap-sign-tool / devecocli）
  apt-ohos update [选项]       检查并无损原地更新 apt-ohos、核心运行时与已安装的 HAP
    --check                    仅检查版本差异（不执行更新）
    --force                    强制重新下载并刷新全部组件
    --only-hap                 仅更新并重签安装图形容器 HAP
    --skip-hap                 仅更新 CLI 与运行时，跳过 HAP
  apt-ohos status              输出当前环境 JSON 状态
  apt-ohos repair              重新校验/签名 Rootfs 并刷新接管配置与独立家目录
  apt-ohos uninstall [选项]    卸载 apt-ohos（--yes 跳过确认，--remove-hap 同时卸载 HAP）
  apt-ohos --version           显示版本号

底层工具透传（兼容 dpkg 钩子）:
  apt-ohos relocate|sign|translate|info|ld-wrap|strip-wrap ...`);
}

async function handleNonInteractive(rawArgv: string[]): Promise<boolean> {
  if (rawArgv.length === 0) return false;
  const argv: string[] = [];
  for (let i = 0; i < rawArgv.length; i++) {
    if (rawArgv[i] === "--hdc-target" && i + 1 < rawArgv.length) {
      process.env.APT_OHOS_HDC_TARGET = rawArgv[++i];
    } else {
      argv.push(rawArgv[i]);
    }
  }
  if (argv.length === 0) return false;
  const sub = argv[0];
  const rest = argv.slice(1);

  if (sub === "-h" || sub === "--help" || sub === "help") {
    printCliHelp();
    process.exit(0);
  }
  if (sub === "-v" || sub === "--version" || sub === "version") {
    console.log(`apt-ohos ${VERSION} (Bun ${Bun.version} / HarmonyOS ARM64)`);
    process.exit(0);
  }

  // Transparently forward low-level ELF/relocate/sign commands to native C core
  if (CORE_PASSTHROUGH.has(sub)) {
    const core = findCoreBinary();
    if (!core) {
      console.error("ERROR: 未找到 /opt/apt-ohos/usr/libexec/apt-ohos 核心程序，请先安装 apt-ohos。");
      process.exit(1);
    }
    const proc = Bun.spawn([core, ...argv], {
      stdin: "inherit",
      stdout: "inherit",
      stderr: "inherit",
      env: hostEnv(),
    });
    process.exit(await proc.exited);
  }

  if (sub === "tui" || sub === "manage") {
    return false;
  }

  if (sub === "status") {
    const st = await queryStatus(defaultRoot());
    console.log(JSON.stringify(st, null, 2));
    process.exit(0);
  }

  if (sub === "shell" || sub === "enter") {
    const engine = findEngineBinary();
    const proc = Bun.spawn([engine, "enter", "--bin-dir", defaultBinDir(), ...rest], {
      stdin: "inherit",
      stdout: "inherit",
      stderr: "inherit",
      env: hostEnv(),
    });
    process.exit(await proc.exited);
  }

  if (sub === "activate" || sub === "deactivate" || sub === "run" || sub === "default-shell") {
    const engine = findEngineBinary();
    const extra = (sub === "activate" || sub === "deactivate" || sub === "run")
      ? ["--bin-dir", defaultBinDir()]
      : [];
    const proc = Bun.spawn([engine, sub, ...extra, ...rest], {
      stdin: "inherit",
      stdout: "inherit",
      stderr: "inherit",
      env: hostEnv(),
    });
    process.exit(await proc.exited);
  }

  if (sub === "host-shell" || sub === "host-exec") {
    const engine = findEngineBinary();
    const proc = Bun.spawn([engine, "host-exec", "--", ...rest], {
      stdin: "inherit",
      stdout: "inherit",
      stderr: "inherit",
      env: hostEnv(),
    });
    process.exit(await proc.exited);
  }

  if (sub === "install") {
    if (!rest.includes("--yes") && process.stdin.isTTY && process.stdout.isTTY) {
      return false; // launch TUI wizard
    }
    const engineArgs = ["install", ...rest.filter((a) => a !== "--yes")];
    const engine = findEngineBinary();
    const proc = Bun.spawn([engine, ...engineArgs], {
      stdin: "inherit",
      stdout: "inherit",
      stderr: "inherit",
      env: hostEnv(),
    });
    process.exit(await proc.exited);
  }

  if (sub === "update" || sub === "self-update" || sub === "check-update") {
    const engine = findEngineBinary();
    const isCheck = sub === "check-update" || rest.includes("--check");
    if (isCheck) {
      let checkRoot = defaultRoot();
      let checkDist: string | undefined = process.env.APT_OHOS_LOCAL_DIST || undefined;
      for (let i = 0; i < rest.length; i++) {
        if (rest[i] === "--root" && i + 1 < rest.length) checkRoot = rest[++i];
        else if (rest[i] === "--dist-dir" && i + 1 < rest.length) checkDist = rest[++i];
      }
      const info = await queryUpdate(checkRoot, checkDist);
      if (rest.includes("--json")) {
        console.log(JSON.stringify(info, null, 2));
      } else if (!info.ok) {
        console.error(`检查更新失败: ${info.error || "未知错误"}`);
        process.exit(1);
      } else {
        console.log(`当前版本: ${info.currentVersion}  |  最新版本: ${info.latestVersion}`);
        if (info.hapInstalled) {
          console.log(`显示容器 HAP: ${info.installedHapVersion || "已安装"} (code ${info.installedHapVersionCode}) -> 最新 ${info.latestHapVersion} (code ${info.latestHapVersionCode})`);
        }
        if (info.hasUpdate) {
          const parts: string[] = [];
          if (info.cliNeedsUpdate) parts.push("CLI/TUI");
          if (info.runtimeNeedsUpdate) parts.push("核心运行时");
          if (info.hapNeedsUpdate) parts.push("图形容器 HAP");
          console.log(`发现可用更新: ${parts.join("、")} — 运行 \`apt-ohos update\` 即可无损升级`);
        } else {
          console.log("所有组件均为最新版本。");
        }
      }
      process.exit(0);
    }
    const engineArgs = ["self-update", ...rest.filter((a) => a !== "--yes" && a !== "--check")];
    const proc = Bun.spawn([engine, ...engineArgs], {
      stdin: "inherit",
      stdout: "inherit",
      stderr: "inherit",
      env: hostEnv(),
    });
    process.exit(await proc.exited);
  }

  if (sub === "gui-install" || sub === "hdc-connect" || sub === "hdc-reset-key" || sub === "setup-signing-tools" || sub === "repair" || sub === "hap-sign-install" || sub === "service" || sub === "set-mirror" || sub === "configure-env") {
    const engine = findEngineBinary();
    const proc = Bun.spawn([engine, ...argv], {
      stdin: "inherit",
      stdout: "inherit",
      stderr: "inherit",
      env: hostEnv(),
    });
    process.exit(await proc.exited);
  }

  if (sub === "uninstall") {
    const engine = findEngineBinary();
    const engineArgs = ["uninstall", ...rest.filter((a) => a !== "--yes")];
    const proc = Bun.spawn([engine, ...engineArgs], {
      stdin: "inherit",
      stdout: "inherit",
      stderr: "inherit",
      env: hostEnv(),
    });
    process.exit(await proc.exited);
  }

  console.error(`未知命令: ${sub}`);
  printCliHelp();
  process.exit(2);
}

// ============================================================================
// Fullscreen TUI State Machine
// ============================================================================

type Screen =
  | "loading"
  | "wizard"
  | "huawei-auth"
  | "progress"
  | "done"
  | "dashboard"
  | "gui-panel"
  | "mirror-picker"
  | "shell-picker"
  | "confirm-uninstall";

interface StepItem {
  index: number;
  total: number;
  id: string;
  label: string;
  state: "pending" | "running" | "done" | "error" | "skip";
}

interface AppState {
  screen: Screen;
  status: SystemStatus | null;
  auth: AuthStatus | null;
  // Install wizard fields
  installRoot: string;
  mirrorIdx: number;
  withGui: boolean; // MUST default to false per user requirement!
  wizardCursor: number;
  editingRoot: boolean;
  // Huawei auth & HDC device guide return intent
  authReturnTarget: "wizard-install" | "gui-panel-install" | "dashboard" | "self-update" | "hap-update";
  authNotice: string;
  editingHdc: boolean;
  hdcInput: string;
  updateInfo: UpdateInfo | null;
  // Progress screen
  taskTitle: string;
  steps: StepItem[];
  percent: number;
  detail: string;
  logs: string[];
  logScrollOffset: number; // 0 = follow tail
  spinnerTick: number;
  startedAt: number;
  taskRunning: boolean;
  taskResult: { ok: boolean; message: string } | null;
  // Dashboard & sub-screens
  dashCursor: number;
  guiCursor: number;
  mirrorCursor: number;
  shellCursor: number;
  uninstallRemoveHap: boolean;
  uninstallCursor: number;
  toast: { text: string; tone: "ok" | "warn" | "err" | "info" } | null;
  // Optional overrides from CLI flags
  distDir?: string;
  releaseBase?: string;
}

class FullscreenTui {
  private state: AppState;
  private spinnerTimer: ReturnType<typeof setInterval> | null = null;
  private isSuspended = false;
  private rawKeyListener: ((chunk: Buffer) => void) | null = null;

  constructor(initialOverrides?: { root?: string; distDir?: string; releaseBase?: string; forceWizard?: boolean }) {
    this.state = {
      screen: "loading",
      status: null,
      auth: null,
      installRoot: initialOverrides?.root || defaultRoot(),
      mirrorIdx: 0,
      withGui: false, // 默认不勾选 Linux GUI!
      wizardCursor: 0,
      editingRoot: false,
      authReturnTarget: "wizard-install",
      authNotice: "",
      editingHdc: false,
      hdcInput: "",
      updateInfo: null,
      taskTitle: "",
      steps: [],
      percent: 0,
      detail: "",
      logs: [],
      logScrollOffset: 0,
      spinnerTick: 0,
      startedAt: 0,
      taskRunning: false,
      taskResult: null,
      dashCursor: 0,
      guiCursor: 0,
      mirrorCursor: 0,
      shellCursor: 0,
      uninstallRemoveHap: false,
      uninstallCursor: 1,
      toast: null,
      distDir: initialOverrides?.distDir || process.env.APT_OHOS_LOCAL_DIST,
      releaseBase: initialOverrides?.releaseBase || process.env.APT_OHOS_RELEASE_BASE,
    };
  }

  async start(forceWizard = false): Promise<void> {
    this.enterAltScreen();
    this.startSpinner();

    process.on("SIGWINCH", () => {
      if (!this.isSuspended) this.render();
    });
    process.on("SIGINT", () => this.quit(0));
    process.on("SIGTERM", () => this.quit(0));

    this.render();
    await this.refreshStatus();

    if (forceWizard || !this.state.status?.installed) {
      this.state.screen = "wizard";
    } else {
      this.state.screen = "dashboard";
      // Non-blocking background update check
      void queryUpdate(this.state.status.root, this.state.distDir).then((info) => {
        this.state.updateInfo = info;
        if (info.ok && info.hasUpdate && this.state.screen === "dashboard" && !this.state.toast) {
          this.state.toast = {
            text: `发现新版本 ${info.latestVersion} — 按 [U] 或选择「检查并更新」一键无损升级`,
            tone: "info",
          };
          this.render();
        }
      });
    }
    this.render();
  }

  private enterAltScreen(): void {
    process.stdout.write(ANSI.altScreenOn + ANSI.cursorHide + ANSI.clearScreen);
    if (process.stdin.isTTY) {
      process.stdin.setRawMode(true);
    }
    process.stdin.resume();
    if (!this.rawKeyListener) {
      this.rawKeyListener = (buf: Buffer) => {
        if (!this.isSuspended) {
          for (const tok of parseKeyTokens(buf.toString("utf8"))) {
            if (this.isSuspended) break;
            this.onInput(tok);
          }
        }
      };
      process.stdin.on("data", this.rawKeyListener);
    }
  }

  private leaveAltScreen(): void {
    if (process.stdin.isTTY) {
      try {
        process.stdin.setRawMode(false);
      } catch {}
    }
    process.stdout.write(ANSI.reset + ANSI.cursorShow + ANSI.altScreenOff);
  }

  private startSpinner(): void {
    if (this.spinnerTimer) clearInterval(this.spinnerTimer);
    this.spinnerTimer = setInterval(() => {
      if (this.isSuspended) return;
      if (this.state.screen === "loading" || (this.state.screen === "progress" && this.state.taskRunning)) {
        this.state.spinnerTick = (this.state.spinnerTick + 1) % SPINNER.length;
        this.render();
      }
    }, 90);
  }

  private quit(code = 0): void {
    if (this.spinnerTimer) clearInterval(this.spinnerTimer);
    this.leaveAltScreen();
    process.exit(code);
  }

  private async runInteractiveSubprocess(
    cmd: string[],
    env: Record<string, string>,
    banner?: string,
    pauseOnExit = false
  ): Promise<number> {
    this.isSuspended = true;
    if (this.rawKeyListener) {
      process.stdin.off("data", this.rawKeyListener);
    }
    if (process.stdin.isTTY) {
      try {
        process.stdin.setRawMode(false);
      } catch {}
    }
    process.stdout.write(ANSI.reset + ANSI.cursorShow + ANSI.altScreenOff);
    if (banner) {
      console.log(`\n${C.brand}${C.bold}${banner}${C.reset}\n`);
    }

    const proc = Bun.spawn(cmd, {
      stdin: "inherit",
      stdout: "inherit",
      stderr: "inherit",
      env,
    });
    const code = await proc.exited;

    if (pauseOnExit) {
      console.log(`\n${C.subtext}按 Enter 键返回 apt-ohos 控制台...${C.reset}`);
      await new Promise<void>((resolve) => {
        const onData = () => {
          process.stdin.off("data", onData);
          resolve();
        };
        process.stdin.once("data", onData);
      });
    }

    process.stdout.write(ANSI.altScreenOn + ANSI.cursorHide + ANSI.clearScreen);
    if (process.stdin.isTTY) {
      try {
        process.stdin.setRawMode(true);
      } catch {}
    }
    process.stdin.resume();
    if (this.rawKeyListener) {
      process.stdin.on("data", this.rawKeyListener);
    }
    this.isSuspended = false;
    return code;
  }

  private async refreshStatus(): Promise<void> {
    // Query status once (avoiding concurrent `hdc tconn` races between status & auth-status!)
    const st = await queryStatus(this.state.installRoot);
    this.state.status = st;
    this.state.auth = {
      hasBrew: st.hasBrew,
      hasDevecocli: st.hasDevecocli,
      hasHdc: st.hasHdc,
      hasHapSignTool: st.hasHapSignTool,
      signingToolsReady: st.signingToolsReady,
      loggedIn: st.huaweiLoggedIn,
      user: st.huaweiUser,
      hdcTarget: st.hdcTarget,
      hdcDetectedPort: st.hdcDetectedPort,
      hdcUnauthorizedTarget: st.hdcUnauthorizedTarget,
      hdcKeyDesync: st.hdcKeyDesync,
      hapInstalled: st.hapInstalled,
    };
    if (st.mirror) {
      const idx = MIRROR_PRESETS.findIndex((m) => m.url === st.mirror);
      if (idx >= 0) {
        this.state.mirrorIdx = idx;
        this.state.mirrorCursor = idx;
      }
    }
  }

  // ==========================================================================
  // Input Dispatcher
  // ==========================================================================

  private onInput(seq: string): void {
    // Ctrl-C always exits cleanly
    if (seq === "\x03") {
      this.quit(0);
      return;
    }

    if (this.state.screen === "loading") return;

    // Text editing mode for install root path
    if (this.state.screen === "wizard" && this.state.editingRoot) {
      if (seq === "\r" || seq === "\n" || seq === "\x1b") {
        this.state.editingRoot = false;
        if (!this.state.installRoot.startsWith("/")) {
          this.state.installRoot = defaultRoot();
        }
        this.render();
        return;
      }
      if (seq === "\x7f" || seq === "\b") {
        this.state.installRoot = this.state.installRoot.slice(0, -1);
        this.render();
        return;
      }
      if (seq.length === 1 && seq >= " " && seq <= "~") {
        this.state.installRoot += seq;
        this.render();
      }
      return;
    }

    // Text editing mode for dynamic/manual HDC target (IP:Port or Port)
    if (this.state.screen === "huawei-auth" && this.state.editingHdc) {
      if (seq === "\x1b") {
        this.state.editingHdc = false;
        this.render();
        return;
      }
      if (seq === "\r" || seq === "\n") {
        this.state.editingHdc = false;
        void this.triggerHdcConnect(this.state.hdcInput);
        return;
      }
      if (seq === "\x7f" || seq === "\b") {
        this.state.hdcInput = this.state.hdcInput.slice(0, -1);
        this.render();
        return;
      }
      if (seq.length === 1 && seq >= " " && seq <= "~") {
        this.state.hdcInput += seq;
        this.render();
      }
      return;
    }

    switch (this.state.screen) {
      case "wizard":
        this.handleWizardKey(seq);
        break;
      case "huawei-auth":
        this.handleHuaweiAuthKey(seq);
        break;
      case "progress":
        this.handleProgressKey(seq);
        break;
      case "done":
        this.handleDoneKey(seq);
        break;
      case "dashboard":
        this.handleDashboardKey(seq);
        break;
      case "gui-panel":
        this.handleGuiPanelKey(seq);
        break;
      case "mirror-picker":
        this.handleMirrorPickerKey(seq);
        break;
      case "shell-picker":
        this.handleShellPickerKey(seq);
        break;
      case "confirm-uninstall":
        this.handleUninstallConfirmKey(seq);
        break;
    }
  }

  private handleWizardKey(seq: string): void {
    const items = 4; // 0: root, 1: mirror, 2: withGui, 3: Start Install
    if (seq === "q" || seq === "Q") {
      if (this.state.status?.installed) {
        this.state.screen = "dashboard";
        this.render();
      } else {
        this.quit(0);
      }
      return;
    }
    if (seq === "\x1b[A" || seq === "k") {
      this.state.wizardCursor = (this.state.wizardCursor + items - 1) % items;
      this.render();
      return;
    }
    if (seq === "\x1b[B" || seq === "j" || seq === "\t") {
      this.state.wizardCursor = (this.state.wizardCursor + 1) % items;
      this.render();
      return;
    }
    if (this.state.wizardCursor === 1 && (seq === "\x1b[C" || seq === "l" || seq === " ")) {
      this.state.mirrorIdx = (this.state.mirrorIdx + 1) % MIRROR_PRESETS.length;
      this.render();
      return;
    }
    if (this.state.wizardCursor === 1 && (seq === "\x1b[D" || seq === "h")) {
      this.state.mirrorIdx = (this.state.mirrorIdx + MIRROR_PRESETS.length - 1) % MIRROR_PRESETS.length;
      this.render();
      return;
    }
    if (this.state.wizardCursor === 2 && (seq === " " || seq === "\x1b[C" || seq === "\x1b[D" || seq === "\r" || seq === "\n")) {
      this.state.withGui = !this.state.withGui;
      this.render();
      return;
    }
    if (seq === "\r" || seq === "\n") {
      if (this.state.wizardCursor === 0) {
        this.state.editingRoot = true;
        this.render();
      } else if (this.state.wizardCursor === 1) {
        this.state.mirrorIdx = (this.state.mirrorIdx + 1) % MIRROR_PRESETS.length;
        this.render();
      } else if (this.state.wizardCursor === 3) {
        void this.beginWizardInstall();
      }
    }
  }

  private openHdcEditor(): void {
    const auth = this.state.auth;
    this.state.hdcInput =
      auth?.hdcTarget ||
      (auth?.hdcDetectedPort ? `127.0.0.1:${auth.hdcDetectedPort}` : "127.0.0.1:");
    this.state.editingHdc = true;
    this.render();
  }

  private buildAuthMissingNotice(context: string): string {
    const auth = this.state.auth;
    if (!auth?.signingToolsReady) {
      return `${context}需要签名工具链（devecocli / hdc / hap-sign-tool），按 Enter 一键自动安装，或按 S 跳过 HAP。`;
    }
    if (!auth.loggedIn) {
      return `${context}需要登录华为开发者账号以自动申请调试证书与 Profile，按 Enter 立即登录。`;
    }
    if (!auth.hdcTarget) {
      if (auth.hdcUnauthorizedTarget) {
        return `已连通本机 HDC (${auth.hdcUnauthorizedTarget})，正等待系统调试授权！请在系统弹出的「允许无线调试」窗口中点击「允许」，完成后按 Enter / R 刷新。`;
      }
      if (auth.hdcKeyDesync) {
        return `检测到本机 HDC 密钥 (~/.harmony/hdckey) 与系统密钥服务不同步 (DecryptPwd 失败)。按 K（或 Enter）一键备份并重建密钥，随后在系统弹窗点击「允许」即可连接。`;
      }
      return auth.hdcDetectedPort
        ? `已动态探测到系统调试端口 ${auth.hdcDetectedPort}，但 HDC 尚未完成连接。请确认「无线调试」已开启并允许授权，按 Enter/T 连接或修改端口。`
        : `${context}需要连接本机 HDC 无线调试。请开启「设置 → 系统 → 开发者选项 → 无线调试」，按 Enter/T 输入当前动态端口。`;
    }
    return `工具链、华为账号 (${auth.user}) 与本机 HDC (${auth.hdcTarget}) 均已就绪！按 C 或 Enter 继续。`;
  }

  private continueFromAuth(): void {
    if (this.state.authReturnTarget === "wizard-install") {
      void this.executeInstall(false);
    } else if (this.state.authReturnTarget === "gui-panel-install") {
      void this.executeGuiInstall(false);
    } else if (this.state.authReturnTarget === "self-update") {
      void this.executeSelfUpdate(false, false);
    } else if (this.state.authReturnTarget === "hap-update") {
      void this.executeSelfUpdate(false, true);
    } else {
      this.state.screen = "dashboard";
      this.render();
    }
  }

  private async triggerHdcConnect(rawAddr: string): Promise<void> {
    const addr = rawAddr.trim() || "auto";
    this.state.authNotice = `正在尝试连接本机 HDC (${addr === "auto" ? "自动动态探测" : addr})...`;
    this.render();
    const res = await connectHdcTarget(addr);
    await this.refreshStatus();
    if (res.ok && this.state.auth?.hdcTarget) {
      if (this.state.auth.signingToolsReady && this.state.auth.loggedIn && this.state.authReturnTarget !== "dashboard") {
        this.state.authNotice = `✓ 本机 HDC 已连接 (${this.state.auth.hdcTarget})，所有条件已就绪！按 Enter / C 继续。`;
      } else {
        this.state.authNotice = `✓ 本机 HDC 已连接 (${this.state.auth.hdcTarget})！`;
      }
    } else {
      this.state.authNotice = `✗ ${res.message}`;
    }
    this.render();
  }

  private async triggerHdcResetKey(): Promise<void> {
    this.state.authNotice = "正在备份旧 ~/.harmony/hdckey、重启 hdc 并重新生成密钥...";
    this.render();
    const res = await resetHdcKey();
    await this.refreshStatus();
    if (res.ok) {
      this.state.authNotice = `✓ ${res.message}`;
    } else {
      this.state.authNotice = `✗ ${res.message}`;
    }
    this.render();
  }

  private async beginWizardInstall(): Promise<void> {
    if (this.state.withGui) {
      this.state.auth = await queryAuth();
      if (!this.state.auth.signingToolsReady || !this.state.auth.loggedIn || !this.state.auth.hdcTarget) {
        this.state.authReturnTarget = "wizard-install";
        this.state.authNotice = this.buildAuthMissingNotice("安装并自动签装可选 GUI 显示容器");
        this.state.screen = "huawei-auth";
        this.render();
        return;
      }
    }
    void this.executeInstall(false);
  }

  private handleHuaweiAuthKey(seq: string): void {
    if (seq === "\x1b" || seq === "q" || seq === "Q") {
      this.state.editingHdc = false;
      this.state.screen = this.state.authReturnTarget === "wizard-install"
        ? "wizard"
        : this.state.authReturnTarget === "gui-panel-install" || this.state.authReturnTarget === "hap-update"
          ? "gui-panel"
          : "dashboard";
      this.render();
      return;
    }
    if (seq === "t" || seq === "T") {
      if (!this.state.auth?.hasHdc) {
        this.state.authNotice = "当前尚未安装 hdc 工具，请先按 I 一键安装签名工具链。";
        this.render();
      } else {
        this.openHdcEditor();
      }
      return;
    }
    if (seq === "k" || seq === "K") {
      if (!this.state.auth?.hasHdc) {
        this.state.authNotice = "当前尚未安装 hdc 工具，请先按 I 一键安装签名工具链。";
        this.render();
      } else {
        void this.triggerHdcResetKey();
      }
      return;
    }
    if (seq === "\r" || seq === "\n") {
      if (!this.state.auth?.signingToolsReady) {
        void this.triggerInstallSigningTools();
      } else if (!this.state.auth.loggedIn) {
        void this.triggerHuaweiLogin();
      } else if (!this.state.auth.hdcTarget) {
        if (this.state.auth.hdcKeyDesync) {
          void this.triggerHdcResetKey();
        } else if (this.state.auth.hdcUnauthorizedTarget) {
          void (async () => {
            this.state.authNotice = "正在检测系统无线调试授权状态...";
            this.render();
            await this.refreshStatus();
            if (this.state.auth?.signingToolsReady && this.state.auth?.loggedIn && this.state.auth?.hdcTarget) {
              if (this.state.authReturnTarget !== "dashboard") {
                this.continueFromAuth();
                return;
              }
              this.state.authNotice = `✓ 本机 HDC 已授权连接 (${this.state.auth.hdcTarget})！`;
            } else {
              this.state.authNotice = this.buildAuthMissingNotice("自动签装 HAP ");
            }
            this.render();
          })();
        } else {
          this.openHdcEditor();
        }
      } else if (this.state.authReturnTarget !== "dashboard") {
        this.continueFromAuth();
      } else {
        void this.triggerHuaweiLogin();
      }
      return;
    }
    if (seq === "i" || seq === "I") {
      void this.triggerInstallSigningTools();
      return;
    }
    if (seq === "r" || seq === "R") {
      void (async () => {
        this.state.authNotice = "正在重新检测签名工具、华为账号与动态 HDC 端口...";
        this.render();
        await this.refreshStatus();
        if (this.state.auth?.signingToolsReady && this.state.auth?.loggedIn && this.state.auth?.hdcTarget) {
          this.state.authNotice = `✓ 全部就绪：华为账号 (${this.state.auth.user}) · 本机 HDC (${this.state.auth.hdcTarget})！`;
          if (this.state.authReturnTarget !== "dashboard") {
            this.continueFromAuth();
            return;
          }
        } else {
          this.state.authNotice = this.buildAuthMissingNotice("自动签装 HAP ");
        }
        this.render();
      })();
      return;
    }
    if (seq === "s" || seq === "S") {
      if (this.state.authReturnTarget === "wizard-install") {
        void this.executeInstall(true);
      } else if (this.state.authReturnTarget === "gui-panel-install") {
        void this.executeGuiInstall(true);
      } else if (this.state.authReturnTarget === "self-update") {
        void this.executeSelfUpdate(true, false);
      }
      return;
    }
    if ((seq === "c" || seq === "C") && this.state.auth?.signingToolsReady && this.state.auth?.loggedIn && this.state.auth?.hdcTarget) {
      this.continueFromAuth();
    }
  }

  private async triggerInstallSigningTools(): Promise<void> {
    await this.runStreamedTask("一键安装鸿蒙 HAP 签名工具链 (HarmonyBrew / ohos-sdk-toolchains / devecocli)", [
      "setup-signing-tools",
    ]);
    this.state.auth = await queryAuth();
    if (this.state.auth.signingToolsReady) {
      this.state.authNotice = this.buildAuthMissingNotice("签名工具链已就绪；继续签装 HAP ");
      this.state.screen = "huawei-auth";
      this.render();
    }
  }

  private async triggerHuaweiLogin(): Promise<void> {
    if (!this.state.auth?.hasDevecocli) {
      this.state.authNotice = "当前未安装 devecocli，请先按 I（或 Enter）一键自动安装签名工具链，或按 S 跳过 HAP。";
      this.render();
      return;
    }
    await this.runInteractiveSubprocess(
      ["devecocli", "auth", "login"],
      hostEnv(),
      "==> 正在启动华为开发者账号登录 (devecocli auth login)...\n    请在弹出的浏览器页面完成授权后返回本终端。",
      false
    );
    await this.refreshStatus();
    if (this.state.auth?.loggedIn) {
      if (!this.state.auth.hdcTarget && this.state.authReturnTarget !== "dashboard") {
        this.state.authNotice = this.buildAuthMissingNotice("华为账号已登录；签装 HAP 还");
        this.render();
        return;
      }
      if (this.state.authReturnTarget !== "dashboard") {
        this.continueFromAuth();
        return;
      }
      this.state.toast = { text: `华为账号登录成功: ${this.state.auth.user}`, tone: "ok" };
      this.state.screen = "dashboard";
    } else {
      this.state.authNotice = "登录尚未完成或被取消，可按 Enter 重试，或按 S 跳过 HAP 签装。";
    }
    this.render();
  }

  private handleProgressKey(seq: string): void {
    if (seq === "\x1b[A" || seq === "k") {
      this.state.logScrollOffset = Math.min(Math.max(0, this.state.logs.length - 5), this.state.logScrollOffset + 1);
      this.render();
      return;
    }
    if (seq === "\x1b[B" || seq === "j") {
      this.state.logScrollOffset = Math.max(0, this.state.logScrollOffset - 1);
      this.render();
      return;
    }
    if (!this.state.taskRunning && (seq === "\r" || seq === "\n" || seq === " ")) {
      this.state.screen = "done";
      this.render();
    }
  }

  private handleDoneKey(seq: string): void {
    if (seq === "q" || seq === "Q") {
      this.quit(this.state.taskResult?.ok ? 0 : 1);
      return;
    }
    if (seq === "s" || seq === "S") {
      if (this.state.status?.installed) {
        void this.launchLinuxShell();
      }
      return;
    }
    if (seq === "\r" || seq === "\n" || seq === "\x1b") {
      if (this.state.status?.installed) {
        this.state.screen = "dashboard";
      } else {
        this.state.screen = "wizard";
      }
      this.render();
    }
  }

  private readonly shellPresets = [
    { path: "/bin/bash", pkg: "bash", name: "Bash (/bin/bash)", desc: "标准 Linux Shell，内置补全与彩色提示符（默认）" },
    { path: "/usr/bin/zsh", pkg: "zsh", name: "Zsh (/usr/bin/zsh)", desc: "强大的 Linux Zsh（独立 /home/harmonyos/.zshrc，未装时自动 apt 安装）" },
    { path: "/usr/bin/fish", pkg: "fish", name: "Fish (/usr/bin/fish)", desc: "开箱即用的智能补全 Shell（未装时自动 apt 安装）" },
    { path: "/bin/sh", pkg: "dash", name: "POSIX Sh (/bin/sh)", desc: "轻量标准 POSIX dash" },
  ];

  private getDashItems(): { key: string; icon: string; title: string; desc: string }[] {
    const st = this.state.status;
    const isAct = Boolean(st?.activated);
    return [
      { key: "1", icon: "❯_", title: "立即进入纯净 Linux 终端 (apt-ohos enter)", desc: `以普通用户 ${st?.linuxUser || "harmonyos"} 启动 ${st?.linuxShell || "/bin/bash"}，独立 ${st?.linuxHome || "/home/harmonyos"} 家目录` },
      {
        key: "2",
        icon: isAct ? "⏸ " : "▶ ",
        title: isAct ? "停用默认终端接管 (apt-ohos deactivate)" : "激活默认终端接管 (apt-ohos activate)",
        desc: isAct
          ? "关闭新终端自动进入 Linux，恢复原生鸿蒙终端（零污染 HarmonyBrew）"
          : `开启后新开终端自动接管为纯净 Linux ARM64 环境（用户 ${st?.linuxUser || "harmonyos"}，支持 sudo）`,
      },
      { key: "3", icon: "🐚", title: `切换默认 Linux Shell (当前: ${st?.linuxShell || "/bin/bash"})`, desc: "在 Linux 版 bash / zsh / fish / sh 间切换（未装可一键安装）" },
      { key: "4", icon: "↻ ", title: "更新软件源并升级已安装包 (apt update && upgrade)", desc: "在纯净 Linux 环境中同步仓库索引并升级全部已装 APT 软件" },
      { key: "u", icon: "⬆ ", title: "检查并更新 apt-ohos 与图形容器 HAP (无损热更新)", desc: "自动优选 GitCode/GitHub 线路升级 CLI、运行时与 HAP，保留所有软件" },
      { key: "5", icon: "▣ ", title: "GUI 显示与图形容器 HAP 管理", desc: "安装/启停后台服务、原地更新或重签显示容器 HAP" },
      { key: "6", icon: "⇄ ", title: "切换 APT 镜像源", desc: "在清华 TUNA / 中科大 / 阿里云 / 华为云 / 官方源间切换" },
      { key: "7", icon: "✦ ", title: "系统完整性检查与一键修复", desc: "重新执行 ELF 重定位自签名、ldconfig、独立家目录与接管校验" },
      { key: "8", icon: "★ ", title: "华为开发者账号与本机 HDC 无线调试", desc: "管理 HAP 自动签名所需的华为账号授权与动态 HDC 端口" },
      { key: "9", icon: "✕ ", title: "卸载 apt-ohos", desc: "停止后台服务、清理宿主机接管配置、删除环境目录（可选卸载 HAP）" },
      { key: "q", icon: "⏻ ", title: "退出控制台", desc: "返回当前终端" },
    ];
  }

  private handleDashboardKey(seq: string): void {
    const items = this.getDashItems();
    const n = items.length;
    if (seq === "q" || seq === "Q") {
      this.quit(0);
      return;
    }
    if (seq === "u" || seq === "U") {
      const idx = items.findIndex((it) => it.key === "u");
      if (idx >= 0) {
        this.state.dashCursor = idx;
        void this.triggerDashboardAction(idx);
      }
      return;
    }
    if (seq === "w" || seq === "W") {
      this.state.wizardCursor = 0;
      this.state.screen = "wizard";
      this.render();
      return;
    }
    if (seq === "r" || seq === "R") {
      this.state.toast = { text: "正在刷新系统状态...", tone: "info" };
      this.render();
      void (async () => {
        await this.refreshStatus();
        this.state.toast = { text: "状态已刷新", tone: "ok" };
        this.render();
      })();
      return;
    }
    if (seq === "\x1b[A" || seq === "k") {
      this.state.dashCursor = (this.state.dashCursor + n - 1) % n;
      this.render();
      return;
    }
    if (seq === "\x1b[B" || seq === "j" || seq === "\t") {
      this.state.dashCursor = (this.state.dashCursor + 1) % n;
      this.render();
      return;
    }
    if (seq >= "1" && seq <= "9") {
      const idx = items.findIndex((it) => it.key === seq);
      if (idx >= 0) {
        this.state.dashCursor = idx;
        void this.triggerDashboardAction(idx);
      }
      return;
    }
    if (seq === "\r" || seq === "\n") {
      void this.triggerDashboardAction(this.state.dashCursor);
    }
  }

  private async triggerDashboardAction(idx: number): Promise<void> {
    this.state.toast = null;
    const root = this.state.status?.root || this.state.installRoot;
    switch (idx) {
      case 0:
        await this.launchLinuxShell();
        break;
      case 1: {
        const isAct = Boolean(this.state.status?.activated);
        if (isAct) {
          await this.runStreamedTask("停用默认 Linux 终端接管", [
            "deactivate",
            "--root",
            root,
            "--bin-dir",
            defaultBinDir(),
          ]);
        } else {
          await this.runStreamedTask("激活默认 Linux 终端接管", [
            "activate",
            "--root",
            root,
            "--bin-dir",
            defaultBinDir(),
            "--no-enter",
          ]);
        }
        break;
      }
      case 2: {
        const curShell = this.state.status?.linuxShell || "/bin/bash";
        const found = this.shellPresets.findIndex((s) => s.path === curShell);
        this.state.shellCursor = found >= 0 ? found : 0;
        this.state.screen = "shell-picker";
        this.render();
        break;
      }
      case 3:
        await this.runInteractiveSubprocess(
          [findEngineBinary(), "run", "--root", root, "--bin-dir", defaultBinDir(), "--", "/bin/bash", "-c", "sudo apt update && sudo apt upgrade -y"],
          hostEnv(),
          "==> 正在纯净 Linux 环境中执行 sudo apt update && sudo apt upgrade -y ...",
          true
        );
        await this.refreshStatus();
        this.render();
        break;
      case 4: {
        this.state.toast = { text: "正在检查远程最新版本...", tone: "info" };
        this.render();
        const info = await queryUpdate(root, this.state.distDir);
        this.state.updateInfo = info;
        if (!info.ok) {
          this.state.toast = { text: `检查更新失败: ${info.error || "网络错误"}`, tone: "err" };
          this.render();
          return;
        }
        if (!info.hasUpdate) {
          this.state.toast = { text: `当前已是最新版本 (${info.latestVersion})`, tone: "ok" };
          this.render();
          return;
        }
        if (info.hapNeedsUpdate) {
          this.state.auth = await queryAuth();
          if (!this.state.auth.signingToolsReady || !this.state.auth.loggedIn || !this.state.auth.hdcTarget) {
            this.state.authReturnTarget = "self-update";
            this.state.authNotice = this.buildAuthMissingNotice(`升级图形容器 HAP (${info.latestHapVersion}) `);
            this.state.screen = "huawei-auth";
            this.render();
            return;
          }
        }
        await this.executeSelfUpdate(false, false);
        break;
      }
      case 5:
        await this.refreshStatus();
        this.state.guiCursor = 0;
        this.state.screen = "gui-panel";
        this.render();
        break;
      case 6:
        this.state.screen = "mirror-picker";
        this.render();
        break;
      case 7:
        await this.runStreamedTask("系统自检与一键修复", [
          "repair",
          "--root",
          root,
          "--bin-dir",
          defaultBinDir(),
        ]);
        break;
      case 8:
        await this.refreshStatus();
        this.state.authReturnTarget = "dashboard";
        this.state.authNotice = this.state.auth?.loggedIn && this.state.auth?.hdcTarget
          ? `当前已登录 (${this.state.auth.user}) 且本机 HDC 已连接 (${this.state.auth.hdcTarget})。可按 T 切换 HDC 端口或按 Enter 重新登录。`
          : this.buildAuthMissingNotice("华为账号与本机 HDC 调试配置");
        this.state.screen = "huawei-auth";
        this.render();
        break;
      case 9:
        this.state.uninstallRemoveHap = Boolean(this.state.status?.hapInstalled);
        this.state.uninstallCursor = 2; // default focus on Cancel for safety
        this.state.screen = "confirm-uninstall";
        this.render();
        break;
      case 10:
        this.quit(0);
        break;
    }
  }

  private async launchLinuxShell(): Promise<void> {
    const root = this.state.status?.root || this.state.installRoot;
    const sh = this.state.status?.linuxShell || "/bin/bash";
    const user = this.state.status?.linuxUser || "harmonyos";
    const home = this.state.status?.linuxHome || "/home/harmonyos";
    await this.runInteractiveSubprocess(
      [findEngineBinary(), "enter", "--root", root, "--bin-dir", defaultBinDir()],
      hostEnv(),
      `==> 已进入纯净 Linux ARM64 终端 (${user}@linux · ${sh} · ${home})，输入 exit 返回；sudo 可提权，ohos-host 可调用宿主机`,
      false
    );
    await this.refreshStatus();
    this.render();
  }

  private handleShellPickerKey(seq: string): void {
    const n = this.shellPresets.length;
    if (seq === "\x1b" || seq === "q" || seq === "Q") {
      this.state.screen = "dashboard";
      this.render();
      return;
    }
    if (seq === "\x1b[A" || seq === "k") {
      this.state.shellCursor = (this.state.shellCursor + n - 1) % n;
      this.render();
      return;
    }
    if (seq === "\x1b[B" || seq === "j" || seq === "\t") {
      this.state.shellCursor = (this.state.shellCursor + 1) % n;
      this.render();
      return;
    }
    if (seq === "\r" || seq === "\n") {
      const picked = this.shellPresets[this.state.shellCursor];
      const root = this.state.status?.root || this.state.installRoot;
      const installed = (this.state.status?.installedShells || []).includes(picked.path);
      void (async () => {
        if (!installed) {
          const code = await this.runInteractiveSubprocess(
            [
              findEngineBinary(),
              "run",
              "--root",
              root,
              "--bin-dir",
              defaultBinDir(),
              "--",
              "/bin/bash",
              "-c",
              `sudo apt update && sudo apt install -y ${picked.pkg}`,
            ],
            hostEnv(),
            `==> 正在通过 APT 安装 Linux 版 ${picked.pkg} ...`,
            false
          );
          if (code !== 0) {
            await this.refreshStatus();
            this.state.toast = { text: `安装 ${picked.pkg} 失败 (exit ${code})`, tone: "err" };
            this.state.screen = "dashboard";
            this.render();
            return;
          }
        }
        await this.runStreamedTask(`切换默认 Linux Shell -> ${picked.path}`, [
          "default-shell",
          picked.path,
          "--root",
          root,
        ]);
      })();
    }
  }

  private readonly guiPanelItems = [
    "一键安装 / 补齐图形组件并自动签装 HAP",
    "检查并原地更新显示容器 HAP (com.aptohos.display)",
    "仅重新申请签名证书并签装显示容器 HAP (com.aptohos.display)",
    "连接 / 切换本机 HDC 无线调试端口（动态获取或手动输入）",
    "启动 GPU + GUI 后台服务 (apt-ohos-gpu & apt-ohos-gui)",
    "重启 GPU + GUI 后台服务",
    "停止 GPU + GUI 后台服务",
    "卸载显示容器 HAP (com.aptohos.display)",
    "返回主控制台",
  ];

  private handleGuiPanelKey(seq: string): void {
    const n = this.guiPanelItems.length;
    if (seq === "\x1b" || seq === "q" || seq === "Q") {
      this.state.screen = "dashboard";
      this.render();
      return;
    }
    if (seq === "\x1b[A" || seq === "k") {
      this.state.guiCursor = (this.state.guiCursor + n - 1) % n;
      this.render();
      return;
    }
    if (seq === "\x1b[B" || seq === "j" || seq === "\t") {
      this.state.guiCursor = (this.state.guiCursor + 1) % n;
      this.render();
      return;
    }
    if (seq === "\r" || seq === "\n") {
      void this.triggerGuiAction(this.state.guiCursor);
    }
  }

  private async triggerGuiAction(idx: number): Promise<void> {
    const root = this.state.status?.root || this.state.installRoot;
    switch (idx) {
      case 0: {
        this.state.auth = await queryAuth();
        if (!this.state.auth.signingToolsReady || !this.state.auth.loggedIn || !this.state.auth.hdcTarget) {
          this.state.authReturnTarget = "gui-panel-install";
          this.state.authNotice = this.buildAuthMissingNotice("安装并自动签装显示容器 HAP ");
          this.state.screen = "huawei-auth";
          this.render();
          return;
        }
        await this.executeGuiInstall(false);
        break;
      }
      case 1: {
        this.state.auth = await queryAuth();
        if (!this.state.auth.signingToolsReady || !this.state.auth.loggedIn || !this.state.auth.hdcTarget) {
          this.state.authReturnTarget = "hap-update";
          this.state.authNotice = this.buildAuthMissingNotice("更新并重签显示容器 HAP ");
          this.state.screen = "huawei-auth";
          this.render();
          return;
        }
        await this.executeSelfUpdate(false, true);
        break;
      }
      case 2: {
        this.state.auth = await queryAuth();
        if (!this.state.auth.signingToolsReady || !this.state.auth.loggedIn || !this.state.auth.hdcTarget) {
          this.state.authReturnTarget = "gui-panel-install";
          this.state.authNotice = this.buildAuthMissingNotice("重签并安装显示容器 HAP ");
          this.state.screen = "huawei-auth";
          this.render();
          return;
        }
        const args = ["gui-install", "--root", root, "--force-hap-sign"];
        if (this.state.distDir) args.push("--dist-dir", this.state.distDir);
        if (this.state.releaseBase) args.push("--release-base", this.state.releaseBase);
        await this.runStreamedTask("重新签名并安装 GUI 显示容器 HAP", args);
        break;
      }
      case 3:
        this.state.auth = await queryAuth();
        this.state.authReturnTarget = "gui-panel-install";
        this.state.authNotice = this.state.auth.hdcTarget
          ? `当前已连接本机 HDC: ${this.state.auth.hdcTarget}。可直接输入新的动态端口或按 Esc 返回。`
          : this.buildAuthMissingNotice("连接本机 HDC 无线调试");
        this.state.screen = "huawei-auth";
        if (this.state.auth.hasHdc) {
          this.openHdcEditor();
        } else {
          this.render();
        }
        break;
      case 4:
        await this.runStreamedTask("启动 GPU 与无缝 GUI 服务", ["service", "start", "all", "--root", root]);
        break;
      case 5:
        await this.runStreamedTask("重启 GPU 与无缝 GUI 服务", ["service", "restart", "all", "--root", root]);
        break;
      case 6:
        await this.runStreamedTask("停止 GPU 与无缝 GUI 服务", ["service", "stop", "all", "--root", root]);
        break;
      case 7:
        await this.runStreamedTask("卸载 GUI 显示容器 HAP", ["hap-uninstall"]);
        break;
      case 8:
        this.state.screen = "dashboard";
        this.render();
        break;
    }
  }

  private handleMirrorPickerKey(seq: string): void {
    const n = MIRROR_PRESETS.length;
    if (seq === "\x1b" || seq === "q" || seq === "Q") {
      this.state.screen = "dashboard";
      this.render();
      return;
    }
    if (seq === "\x1b[A" || seq === "k") {
      this.state.mirrorCursor = (this.state.mirrorCursor + n - 1) % n;
      this.render();
      return;
    }
    if (seq === "\x1b[B" || seq === "j") {
      this.state.mirrorCursor = (this.state.mirrorCursor + 1) % n;
      this.render();
      return;
    }
    if (seq === "\r" || seq === "\n") {
      const m = MIRROR_PRESETS[this.state.mirrorCursor];
      const root = this.state.status?.root || this.state.installRoot;
      void this.runStreamedTask(`切换 APT 镜像源 -> ${m.name}`, [
        "set-mirror",
        "--root",
        root,
        "--mirror",
        m.url,
      ]);
    }
  }

  private handleUninstallConfirmKey(seq: string): void {
    // 0: toggle remove HAP, 1: Confirm Uninstall, 2: Cancel
    if (seq === "\x1b" || seq === "q" || seq === "Q") {
      this.state.screen = "dashboard";
      this.render();
      return;
    }
    if (seq === "\x1b[A" || seq === "k") {
      this.state.uninstallCursor = (this.state.uninstallCursor + 2) % 3;
      this.render();
      return;
    }
    if (seq === "\x1b[B" || seq === "j" || seq === "\t") {
      this.state.uninstallCursor = (this.state.uninstallCursor + 1) % 3;
      this.render();
      return;
    }
    if (this.state.uninstallCursor === 0 && (seq === " " || seq === "\r" || seq === "\n")) {
      this.state.uninstallRemoveHap = !this.state.uninstallRemoveHap;
      this.render();
      return;
    }
    if (seq === "\r" || seq === "\n") {
      if (this.state.uninstallCursor === 1) {
        const root = this.state.status?.root || this.state.installRoot;
        const args = ["uninstall", "--root", root];
        if (this.state.uninstallRemoveHap) args.push("--remove-hap");
        void this.runStreamedTask("卸载 apt-ohos", args);
      } else {
        this.state.screen = "dashboard";
        this.render();
      }
    }
  }

  // ==========================================================================
  // Streamed Rust Engine Task Runners
  // ==========================================================================

  private async executeInstall(skipHap: boolean): Promise<void> {
    const mirror = MIRROR_PRESETS[this.state.mirrorIdx].url;
    const args = [
      "install",
      "--root",
      this.state.installRoot,
      "--mirror",
      mirror,
      "--bin-dir",
      defaultBinDir(),
    ];
    if (this.state.withGui) args.push("--with-gui");
    if (skipHap) args.push("--skip-hap");
    if (this.state.distDir) args.push("--dist-dir", this.state.distDir);
    if (this.state.releaseBase) args.push("--release-base", this.state.releaseBase);

    await this.runStreamedTask(
      this.state.withGui ? "安装 apt-ohos + Linux GUI & GPU + 自动签装 HAP" : "安装 apt-ohos (Ubuntu 24.04 ARM64)",
      args
    );
  }

  private async executeGuiInstall(skipHap: boolean): Promise<void> {
    const root = this.state.status?.root || this.state.installRoot;
    const args = ["gui-install", "--root", root];
    if (skipHap) args.push("--skip-hap");
    if (this.state.distDir) args.push("--dist-dir", this.state.distDir);
    if (this.state.releaseBase) args.push("--release-base", this.state.releaseBase);
    await this.runStreamedTask("安装 Linux GUI + Maleoon 916 GPU 与自动签装 HAP", args);
  }

  private async executeSelfUpdate(skipHap: boolean, onlyHap: boolean): Promise<void> {
    const root = this.state.status?.root || this.state.installRoot;
    const args = ["self-update", "--root", root, "--bin-dir", defaultBinDir()];
    if (skipHap) args.push("--skip-hap");
    if (onlyHap) args.push("--only-hap");
    if (this.state.distDir) args.push("--dist-dir", this.state.distDir);
    if (this.state.releaseBase) args.push("--release-base", this.state.releaseBase);
    await this.runStreamedTask(
      onlyHap ? "自动签名并原地更新显示容器 HAP" : "无损热更新 apt-ohos 与图形容器 HAP",
      args
    );
    this.state.updateInfo = await queryUpdate(root, this.state.distDir);
  }

  private async runStreamedTask(title: string, engineArgs: string[]): Promise<void> {
    this.state.screen = "progress";
    this.state.taskTitle = title;
    this.state.steps = [];
    this.state.percent = 0;
    this.state.detail = "正在初始化 Rust 工具链引擎...";
    this.state.logs = [];
    this.state.logScrollOffset = 0;
    this.state.startedAt = Date.now();
    this.state.taskRunning = true;
    this.state.taskResult = null;
    this.render();

    const result = await runEngineStream(engineArgs, (ev: EngineEvent) => {
      if (ev.type === "step") {
        const existing = this.state.steps.find((s) => s.id === ev.id);
        if (existing) {
          existing.state = ev.state;
          existing.label = ev.label;
        } else {
          this.state.steps.push({
            index: ev.index,
            total: ev.total,
            id: ev.id,
            label: ev.label,
            state: ev.state,
          });
        }
        if (ev.total > 0) {
          const doneCount = this.state.steps.filter((s) => s.state === "done").length;
          const computed = Math.round((doneCount / ev.total) * 100);
          if (computed > this.state.percent) this.state.percent = Math.min(99, computed);
        }
      } else if (ev.type === "progress") {
        this.state.percent = Math.max(this.state.percent, ev.percent);
        this.state.detail = ev.detail;
      } else if (ev.type === "log") {
        this.state.logs.push(ev.message);
        if (this.state.logs.length > 500) this.state.logs.shift();
      } else if (ev.type === "done") {
        if (ev.ok) this.state.percent = 100;
        this.state.detail = ev.message;
      }
      this.render();
    });

    this.state.taskRunning = false;
    this.state.taskResult = result;
    if (result.ok) {
      this.state.percent = 100;
    } else {
      for (const s of this.state.steps) {
        if (s.state === "running") s.state = "error";
      }
    }
    await this.refreshStatus();
    this.render();
  }

  // ==========================================================================
  // Renderers
  // ==========================================================================

  private renderHeader(cols: number, subtitle: string): string[] {
    const inner = cols - 2;
    const left = `  ${C.brand}${C.bold}◆ apt-ohos${C.reset} ${C.subtext}v${VERSION}${C.reset}  ${C.dim}│${C.reset}  ${C.text}${subtitle}${C.reset}`;
    const st = this.state.status;
    const rightBadge = st?.installed
      ? badge("已安装", "ok")
      : st === null
        ? badge("检测中", "info")
        : badge("未安装", "warn");
    const bar = `${C.bgHeader}${padRight(`${left}   ${rightBadge}`, cols)}${C.reset}`;
    const rule = `${C.border}${"━".repeat(cols)}${C.reset}`;
    return [bar, rule, ""];
  }

  private renderFooter(cols: number, hints: string): string[] {
    return [
      `${C.border}${"─".repeat(cols)}${C.reset}`,
      `${C.bgHeader}${padRight(`  ${C.subtext}${hints}${C.reset}`, cols)}${C.reset}`,
    ];
  }

  private render(): void {
    const { cols, rows } = termSize();
    let body: string[] = [];
    let subtitle = "";
    let hints = "";

    switch (this.state.screen) {
      case "loading":
        subtitle = "正在探测 HarmonyOS 系统环境";
        hints = "Ctrl+C 退出";
        body = this.renderLoading(cols, rows - 6);
        break;
      case "wizard":
        subtitle = "交互式安装向导 · Ubuntu 24.04 ARM64 + 原生鸿蒙适配";
        hints = this.state.editingRoot
          ? "输入安装路径  │  Enter 完成编辑  │  Esc 取消"
          : "↑/↓ 选择配置项  │  Space / ←/→ 切换开关与镜像  │  Enter 确认/开始安装  │  Q 退出";
        body = this.renderWizard(cols);
        break;
      case "huawei-auth":
        subtitle = "华为开发者账号与本机 HDC 无线调试引导（HAP 自动签名）";
        hints = this.state.editingHdc
          ? "输入 IP:端口 或仅端口号  │  Enter 立即连接  │  Esc 取消输入"
          : "Enter 执行下一步  │  T 输入/连接 HDC 端口  │  R 重新探测  │  S 跳过 HAP  │  Esc 返回";
        body = this.renderHuaweiAuth(cols);
        break;
      case "progress":
        subtitle = this.state.taskTitle;
        hints = this.state.taskRunning
          ? "↑/↓ 滚动实时日志  │  正在执行中，请勿关闭终端..."
          : "↑/↓ 滚动日志  │  Enter 查看结果摘要";
        body = this.renderProgress(cols, rows - 6);
        break;
      case "done":
        subtitle = this.state.taskResult?.ok ? "操作完成" : "操作未完成";
        hints = "Enter 返回主界面  │  S 进入 Ubuntu 终端  │  Q 退出";
        body = this.renderDone(cols);
        break;
      case "dashboard":
        subtitle = "HarmonyOS PC · Ubuntu 24.04 ARM64 管理控制台";
        hints = "↑/↓ 选择功能  │  1-9 快捷执行  │  Enter 确认  │  R 刷新状态  │  Q 退出";
        body = this.renderDashboard(cols);
        break;
      case "gui-panel":
        subtitle = "Linux GUI 桌面 · Maleoon 916 硬件 GPU · HAP 显示容器管理";
        hints = "↑/↓ 选择操作  │  Enter 执行  │  Esc / Q 返回主控制台";
        body = this.renderGuiPanel(cols);
        break;
      case "mirror-picker":
        subtitle = "切换 APT 镜像源";
        hints = "↑/↓ 选择镜像源  │  Enter 立即应用  │  Esc 返回";
        body = this.renderMirrorPicker(cols);
        break;
      case "shell-picker":
        subtitle = "切换默认 Linux Shell (bash / zsh / fish / sh)";
        hints = "↑/↓ 选择 Shell  │  Enter 立即切换（未安装将自动 apt 安装）  │  Esc 返回";
        body = this.renderShellPicker(cols);
        break;
      case "confirm-uninstall":
        subtitle = "卸载确认";
        hints = "↑/↓ 选择  │  Space 切换选项  │  Enter 确认  │  Esc 取消";
        body = this.renderUninstallConfirm(cols);
        break;
    }

    const header = this.renderHeader(cols, subtitle);
    const footer = this.renderFooter(cols, hints);
    const bodyBudget = Math.max(4, rows - header.length - footer.length);
    const trimmedBody = body.slice(0, bodyBudget);
    while (trimmedBody.length < bodyBudget) trimmedBody.push("");

    renderScreen([...header, ...trimmedBody, ...footer]);
  }

  private renderLoading(cols: number, availH: number): string[] {
    const sp = SPINNER[this.state.spinnerTick];
    const lines: string[] = [];
    const padTop = Math.max(2, Math.floor((availH - 5) / 2));
    for (let i = 0; i < padTop; i++) lines.push("");
    lines.push(padCenter(`${C.cyan}${C.bold}${sp} 正在通过 Rust 引擎探测 HarmonyOS 环境与设备状态...${C.reset}`, cols));
    lines.push("");
    lines.push(padCenter(`${C.subtext}检查 /opt/apt-ohos · 华为账号状态 · HDC 设备 · GPU/GUI 服务${C.reset}`, cols));
    return lines;
  }

  private renderWizard(cols: number): string[] {
    const w = Math.min(cols - 4, 104);
    const indent = " ".repeat(Math.max(1, Math.floor((cols - w) / 2)));
    const st = this.state.status;
    const auth = this.state.auth;
    const mirror = MIRROR_PRESETS[this.state.mirrorIdx];

    const preflightLines = [
      `${C.subtext}主机架构:${C.reset} ${C.text}HarmonyOS PC (AArch64)${C.reset}    ` +
        `${C.subtext}/opt 可写:${C.reset} ${st?.optWritable !== false ? `${C.emerald}✓ 正常 (hmfs)${C.reset}` : `${C.coral}✗ 不可写${C.reset}`}    ` +
        `${C.subtext}基础 APT:${C.reset} ${C.emerald}✓ 零依赖（无需 HarmonyBrew / devecocli）${C.reset}`,
      `${C.subtext}可选 GUI 签名工具:${C.reset} ${auth?.hasDevecocli ? `${C.emerald}✓ devecocli${C.reset}` : `${C.dim}○ 未装 devecocli${C.reset}`}  ` +
        `${auth?.hasHdc ? `${C.emerald}✓ hdc${C.reset}` : `${C.dim}○ 未装 hdc${C.reset}`}  ` +
        `${auth?.hasHapSignTool ? `${C.emerald}✓ hap-sign-tool${C.reset}` : `${C.dim}○ 未装 hap-sign-tool${C.reset}`}  ` +
        `${auth?.signingToolsReady ? "" : `${C.cyan}(仅勾选 GUI 时按需自动安装)${C.reset}`}`,
    ];
    const preCard = box("系统预检 (Preflight)", preflightLines, w, { borderColor: C.border });

    const rowStyle = (idx: number, content: string) => {
      const sel = this.state.wizardCursor === idx;
      const ptr = sel ? `${C.cyan}${C.bold}▶ ${C.reset}` : "  ";
      const bgLine = sel ? `${C.bgSelect}${padRight(`${ptr}${content}`, w - 4)}${C.reset}` : `${ptr}${content}`;
      return bgLine;
    };

    const rootDisplay = this.state.editingRoot
      ? `${C.amber}${this.state.installRoot}▌${C.reset} ${C.dim}(编辑中...)${C.reset}`
      : `${C.text}${this.state.installRoot}${C.reset} ${C.dim}(Enter 修改)${C.reset}`;

    const guiCheck = this.state.withGui
      ? `${C.emerald}${C.bold}[✓]${C.reset}`
      : `${C.subtext}[ ]${C.reset}`;

    const cfgLines: string[] = [
      rowStyle(0, `${C.bold}安装目录 (Prefix):${C.reset}   ${rootDisplay}`),
      "",
      rowStyle(1, `${C.bold}Ubuntu 镜像源:${C.reset}       ${C.cyan}◂ ${mirror.name} ▸${C.reset}  ${C.dim}(Space / ←→ 切换)${C.reset}`),
      `      ${C.dim}${mirror.url}${C.reset}`,
      "",
      rowStyle(
        2,
        `${guiCheck} ${C.bold}安装终端 GUI 桌面 + Maleoon 916 硬件 GPU 支持${C.reset} ${C.dim}(可选，默认不勾选)${C.reset}`
      ),
    ];

    if (this.state.withGui) {
      const acct = auth?.loggedIn
        ? `${C.emerald}✓ 华为账号已登录 (${auth.user})${C.reset} — 将全自动申请证书并签装 HAP`
        : `${C.amber}⚠ 尚未登录华为账号${C.reset} — 开始安装时将自动引导您登录并全自动签装 HAP`;
      cfgLines.push(`      ${C.cyan}↳ 包含:${C.reset} ${C.subtext}无缝无边框 Linux 窗口 · OpenGL/GLES GPU 加速 · 中文字体 · 自动签装显示容器 HAP${C.reset}`);
      cfgLines.push(`      ${C.cyan}↳ 账号:${C.reset} ${acct}`);
    } else {
      cfgLines.push(`      ${C.dim}↳ 仅安装 Ubuntu 24.04 ARM64 命令行环境与完整 APT 包管理（安装后也可随时开启 GUI）${C.reset}`);
    }

    cfgLines.push("");
    cfgLines.push(`  ${C.emerald}✓${C.reset} ${C.subtext}纯净隔离接管:${C.reset} ${C.text}安装后默认以普通用户 harmonyos (/home/harmonyos，支持 sudo) 接管新开终端，零污染 HarmonyBrew${C.reset}`);
    cfgLines.push("");

    const startSelected = this.state.wizardCursor === 3;
    const startBtn = startSelected
      ? `${C.bgSelect}${C.emerald}${C.bold}  ▶  开始安装 apt-ohos  ${this.state.withGui ? "(含 GUI & 自动签装 HAP)" : "(标准命令行版)"}  ${C.reset}`
      : `${C.border}  [ 开始安装 apt-ohos ${this.state.withGui ? "(含 GUI & 自动签装 HAP)" : "(标准命令行版)"} ]${C.reset}`;
    cfgLines.push(padCenter(startBtn, w - 4));

    const cfgCard = box("安装选项配置", cfgLines, w, { borderColor: C.borderFocus, titleColor: C.cyan });

    const out: string[] = [];
    for (const l of preCard) out.push(indent + l);
    out.push("");
    for (const l of cfgCard) out.push(indent + l);
    return out;
  }

  private renderHuaweiAuth(cols: number): string[] {
    const w = Math.min(cols - 4, 96);
    const indent = " ".repeat(Math.max(1, Math.floor((cols - w) / 2)));
    const auth = this.state.auth;
    const deviceDesc = auth?.hdcTarget
      ? auth.hdcTarget
      : auth?.hdcDetectedPort
        ? `动态端口 127.0.0.1:${auth.hdcDetectedPort}`
        : "动态获取本机无线调试端口";
    const hdcStatusStr = auth?.hdcTarget
      ? `${C.cyan}${auth.hdcTarget}${C.reset}`
      : auth?.hdcUnauthorizedTarget
        ? `${C.amber}等待系统弹窗授权 (${auth.hdcUnauthorizedTarget})${C.reset}`
        : auth?.hdcKeyDesync
          ? `${C.coral}密钥不同步 (按 K 一键重置)${C.reset}`
          : auth?.hdcDetectedPort
            ? `${C.amber}未连接 (探测到系统端口 ${auth.hdcDetectedPort})${C.reset}`
            : `${C.amber}未连接 (请开启无线调试)${C.reset}`;

    const primaryAction = !auth?.signingToolsReady
      ? `  ${badge("Enter / I", "info")} 一键自动安装缺失的签名工具链（HarmonyBrew + ohos-sdk-toolchains + devecocli）`
      : !auth.loggedIn
        ? `  ${badge("Enter", "info")} 立即登录华为开发者账号 (devecocli auth login)`
        : !auth.hdcTarget
          ? auth.hdcKeyDesync
            ? `  ${badge("Enter / K", "warn")} 备份并一键重建本地 HDC 密钥（修复 DecryptPwd 鉴权失败）`
            : auth.hdcUnauthorizedTarget
              ? `  ${badge("Enter / R", "ok")} 我已在系统弹窗点击「允许」，立即刷新并继续`
              : `  ${badge("Enter / T", "info")} 输入并连接本机 HDC 无线调试端口（动态获取或手动指定）`
          : this.state.authReturnTarget !== "dashboard"
            ? `  ${badge("Enter / C", "ok")} 全部就绪，立即继续自动签装显示容器 HAP`
            : `  ${badge("Enter", "info")} 重新登录华为开发者账号 (devecocli auth login)`;

    const lines = [
      `${C.amber}${C.bold}为什么需要登录华为开发者账号并连接本机 HDC？${C.reset}`,
      "",
      `${C.text}HarmonyOS PC 要求本地安装的显示容器 HAP (${C.cyan}com.aptohos.display${C.text}) 必须使用`,
      `与当前设备 UDID 绑定的个人调试证书签名。就绪后，${C.cyan}apt-ohos${C.text} 的 Rust 签名引擎将：`,
      "",
      `  ${C.emerald}1.${C.reset} 动态识别当前设备 (${deviceDesc}) 并向 AppGallery Connect 申请调试证书与 Profile`,
      `  ${C.emerald}2.${C.reset} 自动解密本地签名凭据并对未签名 HAP 执行 ${C.cyan}hap-sign-tool${C.reset} 签名`,
      `  ${C.emerald}3.${C.reset} 自动调用 ${C.cyan}hdc install -r${C.reset} 将已签名的显示容器安装到本机`,
      "",
      `${C.border}${"─".repeat(w - 6)}${C.reset}`,
      `${C.subtext}签名工具:${C.reset} ` +
        `${auth?.hasDevecocli ? `${C.emerald}✓ devecocli${C.reset}` : `${C.coral}✗ devecocli${C.reset}`}  ` +
        `${auth?.hasHdc ? `${C.emerald}✓ hdc${C.reset}` : `${C.coral}✗ hdc${C.reset}`}  ` +
        `${auth?.hasHapSignTool ? `${C.emerald}✓ hap-sign-tool${C.reset}` : `${C.coral}✗ hap-sign-tool${C.reset}`}  ` +
        `${C.subtext}HarmonyBrew:${C.reset} ${auth?.hasBrew ? `${C.emerald}✓${C.reset}` : `${C.dim}未安装${C.reset}`}`,
      `${C.subtext}华为账号:${C.reset} ${
        auth?.loggedIn
          ? `${C.emerald}${C.bold}✓ 已登录 (${auth.user})${C.reset}`
          : `${C.coral}${C.bold}✗ 未登录${C.reset}`
      }    ${C.subtext}本机 HDC:${C.reset} ${hdcStatusStr}`,
    ];

    if (this.state.editingHdc) {
      lines.push("");
      lines.push(
        `${C.cyan}${C.bold}▶ 输入本机 HDC 地址:${C.reset} ${C.amber}${this.state.hdcInput}▌${C.reset}  ${C.dim}(支持 IP:端口 或 仅端口号，Enter 连接 · Esc 取消)${C.reset}`
      );
      lines.push(
        `  ${C.dim}提示: 在「设置 → 系统 → 开发者选项 → 无线调试」查看本机当前动态端口号${C.reset}`
      );
    }

    lines.push(
      "",
      `${C.amber}${this.state.authNotice}${C.reset}`,
      "",
      primaryAction,
      `  ${badge("  T  ", "info")} 手动输入 / 切换本机 HDC 无线调试端口 (IP:端口 或 仅端口号)`,
      `  ${badge("  K  ", "warn")} 备份并重建本地 HDC 密钥（解决密钥与系统服务不同步问题）`,
      `  ${badge("  R  ", "ok")} 重新探测工具链、账号与动态 HDC 端口`,
      this.state.authReturnTarget !== "dashboard"
        ? `  ${badge("  S  ", "warn")} 跳过 HAP 签装（仅安装/更新核心环境，无需 HarmonyBrew/devecocli）`
        : `  ${badge(" Esc ", "warn")} 返回控制台`
    );

    const card = box("华为开发者账号授权与本机 HDC 调试引导", lines, w, {
      borderColor: C.amber,
      titleColor: C.amber,
    });
    return ["", ...card.map((l) => indent + l)];
  }

  private renderProgress(cols: number, availH: number): string[] {
    const w = Math.min(cols - 4, 108);
    const indent = " ".repeat(Math.max(1, Math.floor((cols - w) / 2)));
    const elapsedSec = Math.max(0, Math.floor((Date.now() - this.state.startedAt) / 1000));
    const mm = String(Math.floor(elapsedSec / 60)).padStart(2, "0");
    const ss = String(elapsedSec % 60).padStart(2, "0");
    const sp = this.state.taskRunning ? `${C.cyan}${SPINNER[this.state.spinnerTick]}${C.reset}` : this.state.taskResult?.ok ? `${C.emerald}✓${C.reset}` : `${C.coral}✗${C.reset}`;

    const progLines = [
      `${sp} ${C.bold}${C.text}${this.state.detail}${C.reset}   ${C.dim}(耗时 ${mm}:${ss})${C.reset}`,
      "",
      progressBar(this.state.percent, Math.max(20, w - 16)),
    ];
    const progCard = box("执行进度", progLines, w, {
      borderColor: this.state.taskResult ? (this.state.taskResult.ok ? C.emerald : C.coral) : C.cyan,
      titleColor: C.cyan,
    });

    const stepLines: string[] = [];
    if (this.state.steps.length === 0) {
      stepLines.push(`${C.subtext}  正在准备任务阶段...${C.reset}`);
    } else {
      for (const s of this.state.steps) {
        let icon = `${C.dim}○${C.reset}`;
        let col = C.subtext;
        if (s.state === "running") {
          icon = `${C.cyan}${SPINNER[this.state.spinnerTick]}${C.reset}`;
          col = `${C.text}${C.bold}`;
        } else if (s.state === "done") {
          icon = `${C.emerald}✓${C.reset}`;
          col = C.emerald;
        } else if (s.state === "error") {
          icon = `${C.coral}✗${C.reset}`;
          col = C.coral;
        }
        stepLines.push(` ${icon}  ${C.dim}[${s.index}/${s.total}]${C.reset} ${col}${s.label}${C.reset}`);
      }
    }
    const stepCard = box("阶段清单", stepLines, w, { borderColor: C.border });

    const usedH = progCard.length + stepCard.length + 4;
    const logH = Math.max(4, availH - usedH);
    const totalLogs = this.state.logs.length;
    const endIdx = Math.max(0, totalLogs - this.state.logScrollOffset);
    const startIdx = Math.max(0, endIdx - logH);
    const slice = this.state.logs.slice(startIdx, endIdx);
    const logLines = slice.length > 0
      ? slice.map((l) => `${C.subtext}${truncate(l, w - 6)}${C.reset}`)
      : [`${C.dim}等待输出日志...${C.reset}`];
    while (logLines.length < logH) logLines.push("");

    const logTitle = this.state.logScrollOffset > 0
      ? `实时日志 (已向上滚动 ${this.state.logScrollOffset} 行 · 共 ${totalLogs} 行)`
      : `实时日志 (共 ${totalLogs} 行)`;
    const logCard = box(logTitle, logLines, w, { borderColor: C.border, titleColor: C.subtext });

    const out = [
      ...progCard.map((l) => indent + l),
      ...stepCard.map((l) => indent + l),
      ...logCard.map((l) => indent + l),
    ];

    if (!this.state.taskRunning && this.state.taskResult) {
      const msg = this.state.taskResult.ok
        ? `${C.emerald}${C.bold}✓ ${this.state.taskResult.message}  —  按 Enter 继续${C.reset}`
        : `${C.coral}${C.bold}✗ 失败: ${this.state.taskResult.message}  —  按 Enter 返回${C.reset}`;
      out.push(indent + "  " + msg);
    }
    return out;
  }

  private renderDone(cols: number): string[] {
    const w = Math.min(cols - 4, 92);
    const indent = " ".repeat(Math.max(1, Math.floor((cols - w) / 2)));
    const ok = Boolean(this.state.taskResult?.ok);
    const st = this.state.status;

    const lines: string[] = [
      ok
        ? `${C.emerald}${C.bold}✓ ${this.state.taskResult?.message || "操作已成功完成！"}${C.reset}`
        : `${C.coral}${C.bold}✗ ${this.state.taskResult?.message || "操作执行失败"}${C.reset}`,
      "",
    ];

    if (st?.installed) {
      lines.push(`${C.subtext}安装路径:${C.reset} ${C.text}${st.root}${C.reset}  │  ${C.subtext}Linux 用户:${C.reset} ${C.text}${st.linuxUser || "harmonyos"} (${st.linuxHome || "/home/harmonyos"})${C.reset}`);
      lines.push(`${C.subtext}运行环境:${C.reset} ${C.text}${st.ubuntuVersion || "Linux ARM64"}${C.reset} (${st.packageCount} 个软件包 · 默认 Shell ${st.linuxShell || "/bin/bash"})`);
      lines.push(`${C.subtext}终端接管:${C.reset} ${st.activated ? `${C.emerald}● 已激活${C.reset} ${C.dim}(新开终端自动进入纯净 Linux，不污染 HarmonyBrew)${C.reset}` : `${C.amber}○ 已停用${C.reset} ${C.dim}(可用 apt-ohos activate 重新启用)${C.reset}`}`);
      lines.push(`${C.subtext}GUI/GPU :${C.reset} ${st.guiPackagesInstalled ? `${C.emerald}✓ 已安装${C.reset}` : `${C.subtext}未安装 (可在管理控制台随时安装)${C.reset}`}  │  HAP: ${st.hapInstalled ? `${C.emerald}✓ com.aptohos.display${C.reset}` : `${C.subtext}未安装${C.reset}`}`);
      lines.push("");
      lines.push(`${C.cyan}快速上手:${C.reset}`);
      lines.push(`  • ${C.text}新开终端 / apt-ohos activate${C.reset}     ${C.dim}# 自动进入纯净 Linux Shell（普通用户 harmonyos）${C.reset}`);
      lines.push(`  • ${C.text}sudo apt update && sudo apt install${C.reset} ${C.dim}# 安装 Linux ARM64 软件包（如 zsh / git / python3）${C.reset}`);
      lines.push(`  • ${C.text}ohos-host [命令]${C.reset}                 ${C.dim}# 在 Linux 内随时临时切回纯净鸿蒙环境 / 运行 brew、hdc${C.reset}`);
      lines.push(`  • ${C.text}apt-ohos deactivate${C.reset}              ${C.dim}# 随时停用默认接管，恢复原生鸿蒙终端${C.reset}`);
    } else if (ok) {
      lines.push(`${C.subtext}apt-ohos 环境已清理完毕。随时运行 ${C.text}apt-ohos${C.subtext} 可重新进入安装向导。${C.reset}`);
    }

    lines.push("");
    lines.push(
      `  ${badge("Enter", "info")} ${st?.installed ? "进入管理控制台" : "返回安装向导"}   ` +
        (st?.installed ? `${badge("  S  ", "ok")} 立即进入纯净 Linux 终端   ` : "") +
        `${badge("  Q  ", "warn")} 退出`
    );

    const card = box(ok ? "执行成功" : "执行失败", lines, w, {
      borderColor: ok ? C.emerald : C.coral,
      titleColor: ok ? C.emerald : C.coral,
    });
    return ["", ...card.map((l) => indent + l)];
  }

  private renderDashboard(cols: number): string[] {
    const w = Math.min(cols - 4, 112);
    const indent = " ".repeat(Math.max(1, Math.floor((cols - w) / 2)));
    const st = this.state.status!;

    const leftW = Math.floor((w - 2) / 2);
    const rightW = w - 2 - leftW;

    const mirrorName =
      MIRROR_PRESETS.find((m) => m.url === st.mirror)?.name || st.mirror || "未配置";

    const actStr = st.activated
      ? `${C.emerald}● 已激活${C.reset} ${C.dim}(默认接管新终端)${C.reset}`
      : `${C.amber}○ 未激活${C.reset} ${C.dim}(仅按需进入)${C.reset}`;
    const envCard = box(
      "纯净 Linux ARM64 环境",
      [
        `${C.subtext}终端接管:${C.reset} ${actStr}`,
        `${C.subtext}默认Shell:${C.reset} ${C.cyan}${st.linuxShell || "/bin/bash"}${C.reset}  ${C.subtext}用户:${C.reset} ${C.text}${st.linuxUser || "harmonyos"} (${st.linuxHome || "/home/harmonyos"})${C.reset}`,
        `${C.subtext}软件包  :${C.reset} ${C.cyan}${st.packageCount}${C.reset} ${C.subtext}已安装  ·  磁盘 ${C.text}${st.diskUsageMb} MB${C.reset}`,
        `${C.subtext}安装路径:${C.reset} ${C.text}${st.root}${C.reset}`,
        `${C.subtext}镜像源  :${C.reset} ${C.text}${mirrorName}${C.reset}`,
      ],
      leftW,
      { borderColor: C.border, titleColor: C.brand }
    );

    const gpuStr = st.gpuServiceActive
      ? `${C.emerald}● 运行中${C.reset} ${st.virglSocketReady ? `${C.dim}(virpipe 就绪)${C.reset}` : ""}`
      : st.gpuBridgeInstalled
        ? `${C.subtext}○ 已停止${C.reset}`
        : `${C.dim}未部署${C.reset}`;
    const guiStr = st.guiServiceActive
      ? `${C.emerald}● 运行中${C.reset} ${st.x11SocketReady ? `${C.dim}(DISPLAY :1)${C.reset}` : ""}`
      : st.guiPackagesInstalled
        ? `${C.subtext}○ 已停止${C.reset}`
        : `${C.dim}未安装${C.reset}`;
    const hapStr = st.hapInstalled
      ? `${C.emerald}✓ 已安装${C.reset} ${C.dim}(com.aptohos.display)${C.reset}`
      : `${C.subtext}○ 未安装${C.reset}`;
    const hwStr = st.huaweiLoggedIn
      ? `${C.emerald}✓ ${st.huaweiUser}${C.reset}`
      : `${C.amber}○ 未登录${C.reset}`;

    const guiCard = box(
      "GUI 桌面与 Maleoon 916 GPU",
      [
        `${C.subtext}GPU 桥接:${C.reset} ${gpuStr}`,
        `${C.subtext}X11 桌面:${C.reset} ${guiStr}`,
        `${C.subtext}显示容器:${C.reset} ${hapStr}`,
        `${C.subtext}华为账号:${C.reset} ${hwStr}`,
        `${C.subtext}本机 HDC:${C.reset} ${
          st.hdcTarget
            ? `${C.cyan}${st.hdcTarget}${C.reset}`
            : st.hdcUnauthorizedTarget
              ? `${C.amber}等待授权 (${st.hdcUnauthorizedTarget})${C.reset}`
              : st.hdcKeyDesync
                ? `${C.coral}密钥异常 (按 8→K 重置)${C.reset}`
                : st.hdcDetectedPort
                  ? `${C.amber}未连接 (动态端口 ${st.hdcDetectedPort})${C.reset}`
                  : `${C.amber}未连接${C.reset}`
        }`,
      ],
      rightW,
      { borderColor: C.border, titleColor: C.cyan }
    );

    const topCards = sideBySide(envCard, guiCard, leftW, 2);

    const dashItems = this.getDashItems();
    const menuLines: string[] = [];
    for (let i = 0; i < dashItems.length; i++) {
      const it = dashItems[i];
      const sel = i === this.state.dashCursor;
      const line = `${sel ? `${C.cyan}${C.bold}▶` : " "} ${C.dim}[${it.key}]${C.reset} ${C.cyan}${it.icon}${C.reset} ${sel ? `${C.text}${C.bold}` : C.text}${it.title}${C.reset}  ${C.dim}— ${it.desc}${C.reset}`;
      menuLines.push(sel ? `${C.bgSelect}${padRight(line, w - 4)}${C.reset}` : line);
    }

    const menuCard = box("交互式操作菜单", menuLines, w, {
      borderColor: C.borderFocus,
      titleColor: C.brand,
    });

    const out = [
      ...topCards.map((l) => indent + l),
      "",
      ...menuCard.map((l) => indent + l),
    ];

    if (this.state.toast) {
      out.push("");
      out.push(indent + "  " + badge(this.state.toast.text, this.state.toast.tone));
    }
    return out;
  }

  private renderGuiPanel(cols: number): string[] {
    const w = Math.min(cols - 4, 98);
    const indent = " ".repeat(Math.max(1, Math.floor((cols - w) / 2)));
    const st = this.state.status!;

    const infoCard = box(
      "GUI / GPU 实时状态",
      [
        `${C.subtext}X11/Mesa 包:${C.reset} ${st.guiPackagesInstalled ? `${C.emerald}✓ 已安装${C.reset}` : `${C.amber}○ 未安装${C.reset}`}    ` +
          `${C.subtext}GPU 服务:${C.reset} ${st.gpuServiceActive ? `${C.emerald}● 运行中${C.reset}` : `${C.subtext}○ 未运行${C.reset}`}    ` +
          `${C.subtext}GUI 服务:${C.reset} ${st.guiServiceActive ? `${C.emerald}● 运行中${C.reset}` : `${C.subtext}○ 未运行${C.reset}`}`,
        `${C.subtext}显示容器 HAP:${C.reset} ${st.hapInstalled ? `${C.emerald}✓ com.aptohos.display${C.reset}` : `${C.amber}○ 未安装${C.reset}`}    ` +
          `${C.subtext}华为账号:${C.reset} ${st.huaweiLoggedIn ? `${C.emerald}✓ ${st.huaweiUser}${C.reset}` : `${C.amber}○ 未登录${C.reset}`}    ` +
          `${C.subtext}HDC:${C.reset} ${
            st.hdcTarget
              ? `${C.cyan}${st.hdcTarget}${C.reset}`
              : st.hdcUnauthorizedTarget
                ? `${C.amber}等待授权 (${st.hdcUnauthorizedTarget})${C.reset}`
                : st.hdcKeyDesync
                  ? `${C.coral}密钥异常 (重置密钥)${C.reset}`
                  : st.hdcDetectedPort
                    ? `${C.amber}未连接 (端口 ${st.hdcDetectedPort})${C.reset}`
                    : `${C.coral}未连接${C.reset}`
          }`,
      ],
      w,
      { borderColor: C.border }
    );

    const menuLines = this.guiPanelItems.map((label, i) => {
      const sel = i === this.state.guiCursor;
      const s = `${sel ? `${C.cyan}${C.bold}▶` : " "}  ${sel ? `${C.text}${C.bold}` : C.text}${label}${C.reset}`;
      return sel ? `${C.bgSelect}${padRight(s, w - 4)}${C.reset}` : s;
    });
    const menuCard = box("GUI 与 HAP 操作", menuLines, w, {
      borderColor: C.borderFocus,
      titleColor: C.cyan,
    });

    return [
      ...infoCard.map((l) => indent + l),
      "",
      ...menuCard.map((l) => indent + l),
    ];
  }

  private renderMirrorPicker(cols: number): string[] {
    const w = Math.min(cols - 4, 92);
    const indent = " ".repeat(Math.max(1, Math.floor((cols - w) / 2)));
    const cur = this.state.status?.mirror || "";
    const lines = MIRROR_PRESETS.map((m, i) => {
      const sel = i === this.state.mirrorCursor;
      const isCur = m.url === cur;
      const mark = isCur ? `${C.emerald} (当前)${C.reset}` : "";
      const s = `${sel ? `${C.cyan}${C.bold}▶` : " "}  ${sel ? `${C.text}${C.bold}` : C.text}${m.name}${mark}  ${C.dim}${m.url}${C.reset}`;
      return sel ? `${C.bgSelect}${padRight(s, w - 4)}${C.reset}` : s;
    });
    const card = box("选择 APT 镜像源", lines, w, {
      borderColor: C.borderFocus,
      titleColor: C.cyan,
    });
    return ["", ...card.map((l) => indent + l)];
  }

  private renderShellPicker(cols: number): string[] {
    const w = Math.min(cols - 4, 94);
    const indent = " ".repeat(Math.max(1, Math.floor((cols - w) / 2)));
    const cur = this.state.status?.linuxShell || "/bin/bash";
    const installed = new Set(this.state.status?.installedShells || []);
    const lines = [
      `${C.subtext}激活后将完全接管为所选 Linux ARM64 Shell（使用独立 ${this.state.status?.linuxHome || "/home/harmonyos"} 家目录配置，不影响宿主机 ~/.zshrc）。${C.reset}`,
      "",
      ...this.shellPresets.map((sh, i) => {
        const sel = i === this.state.shellCursor;
        const isCur = sh.path === cur;
        const isInst = installed.has(sh.path);
        const tag = isCur
          ? `${C.emerald} (当前默认)${C.reset}`
          : isInst
            ? `${C.cyan} (已安装)${C.reset}`
            : `${C.amber} (回车自动 apt 安装)${C.reset}`;
        const s = `${sel ? `${C.cyan}${C.bold}▶` : " "}  ${sel ? `${C.text}${C.bold}` : C.text}${sh.name}${tag}  ${C.dim}— ${sh.desc}${C.reset}`;
        return sel ? `${C.bgSelect}${padRight(s, w - 4)}${C.reset}` : s;
      }),
    ];
    const card = box("切换默认 Linux Shell", lines, w, {
      borderColor: C.borderFocus,
      titleColor: C.cyan,
    });
    return ["", ...card.map((l) => indent + l)];
  }

  private renderUninstallConfirm(cols: number): string[] {
    const w = Math.min(cols - 4, 86);
    const indent = " ".repeat(Math.max(1, Math.floor((cols - w) / 2)));
    const root = this.state.status?.root || this.state.installRoot;

    const chk = this.state.uninstallRemoveHap ? `${C.coral}${C.bold}[✓]${C.reset}` : `${C.subtext}[ ]${C.reset}`;
    const row = (idx: number, txt: string) =>
      this.state.uninstallCursor === idx
        ? `${C.bgSelect}${padRight(`${C.cyan}${C.bold}▶ ${C.reset}${txt}`, w - 4)}${C.reset}`
        : `  ${txt}`;

    const lines = [
      `${C.coral}${C.bold}⚠ 警告：此操作将彻底删除 ${root} 及其中的所有 Linux 软件包和用户家目录数据！${C.reset}`,
      `${C.subtext}同时会停止 GPU/GUI 后台服务并移除 ~/.zshrc 中的 apt-ohos 终端接管配置（不影响宿主机 ~/Documents 等文件）。${C.reset}`,
      "",
      row(0, `${chk} 同时卸载鸿蒙 GUI 显示容器 HAP (com.aptohos.display)`),
      "",
      row(1, `${C.coral}${C.bold}确认彻底卸载 apt-ohos${C.reset}`),
      row(2, `${C.emerald}取消并返回主控制台${C.reset}`),
    ];

    const card = box("确认卸载 apt-ohos", lines, w, {
      borderColor: C.coral,
      titleColor: C.coral,
    });
    return ["", ...card.map((l) => indent + l)];
  }
}

// ============================================================================
// Main
// ============================================================================

async function main(): Promise<void> {
  const argv = process.argv.slice(2);
  const handled = await handleNonInteractive(argv);
  if (handled) return;

  if (!process.stdin.isTTY || !process.stdout.isTTY) {
    console.error("apt-ohos 交互式 TUI 需要在 TTY 终端中运行。非交互模式请使用 `apt-ohos install --yes` 或 `apt-ohos --help`。");
    process.exit(1);
  }

  let root: string | undefined;
  let distDir: string | undefined;
  let releaseBase: string | undefined;
  const forceWizard = argv[0] === "install";

  for (let i = 0; i < argv.length; i++) {
    if (argv[i] === "--root" && argv[i + 1]) root = argv[++i];
    else if (argv[i] === "--dist-dir" && argv[i + 1]) distDir = argv[++i];
    else if (argv[i] === "--release-base" && argv[i + 1]) releaseBase = argv[++i];
    else if (argv[i] === "--hdc-target" && argv[i + 1]) process.env.APT_OHOS_HDC_TARGET = argv[++i];
  }

  const app = new FullscreenTui({ root, distDir, releaseBase, forceWizard });
  await app.start(forceWizard);
}

main().catch((err) => {
  try {
    process.stdout.write(ANSI.reset + ANSI.cursorShow + ANSI.altScreenOff);
  } catch {}
  console.error("apt-ohos TUI 发生未预期错误:", err);
  process.exit(1);
});
