// Bridge between Bun Fullscreen TUI and our native Rust `apt-ohos-engine` + C `apt-ohos` core.

import { existsSync } from "fs";
import { dirname, join, resolve } from "path";

export interface SystemStatus {
  installed: boolean;
  root: string;
  ubuntuVersion: string | null;
  packageCount: number;
  diskUsageMb: number;
  mirror: string | null;
  envConfigured: boolean;
  guiPackagesInstalled: boolean;
  gpuBridgeInstalled: boolean;
  gpuServiceActive: boolean;
  guiServiceActive: boolean;
  virglSocketReady: boolean;
  x11SocketReady: boolean;
  hapInstalled: boolean;
  hasBrew: boolean;
  hasDevecocli: boolean;
  hasHdc: boolean;
  hasHapSignTool: boolean;
  signingToolsReady: boolean;
  huaweiLoggedIn: boolean;
  huaweiUser: string | null;
  hdcTarget: string | null;
  hdcDetectedPort: string | null;
  hdcUnauthorizedTarget: string | null;
  hdcKeyDesync: boolean;
  optWritable: boolean;
}

export interface AuthStatus {
  hasBrew: boolean;
  hasDevecocli: boolean;
  hasHdc: boolean;
  hasHapSignTool: boolean;
  signingToolsReady: boolean;
  loggedIn: boolean;
  user: string | null;
  hdcTarget: string | null;
  hdcDetectedPort: string | null;
  hdcUnauthorizedTarget: string | null;
  hdcKeyDesync: boolean;
  hapInstalled: boolean;
}

export interface UpdateInfo {
  ok: boolean;
  currentVersion: string;
  latestVersion: string | null;
  hasUpdate: boolean;
  rootInstalled: boolean;
  cliNeedsUpdate: boolean;
  runtimeNeedsUpdate: boolean;
  hapInstalled: boolean;
  installedHapVersion: string | null;
  installedHapVersionCode: number;
  latestHapVersion: string | null;
  latestHapVersionCode: number;
  hapNeedsUpdate: boolean;
  error: string | null;
}

export type EngineEvent =
  | { type: "step"; index: number; total: number; id: string; label: string; state: "running" | "done" | "error" | "skip" }
  | { type: "progress"; percent: number; detail: string }
  | { type: "log"; message: string }
  | { type: "done"; ok: boolean; message: string };

export const MIRROR_PRESETS = [
  {
    name: "清华大学 TUNA (推荐)",
    url: "https://mirrors.tuna.tsinghua.edu.cn/ubuntu-ports",
  },
  {
    name: "中国科学技术大学 USTC",
    url: "https://mirrors.ustc.edu.cn/ubuntu-ports",
  },
  {
    name: "阿里云 Aliyun",
    url: "https://mirrors.aliyun.com/ubuntu-ports",
  },
  {
    name: "华为云 HuaweiCloud",
    url: "https://repo.huaweicloud.com/ubuntu-ports",
  },
  {
    name: "Ubuntu 官方源 (ports.ubuntu.com)",
    url: "http://ports.ubuntu.com/ubuntu-ports",
  },
];

export function homeDir(): string {
  return process.env.HOME || "/storage/Users/currentUser";
}

export function defaultRoot(): string {
  return process.env.APT_OHOS_ROOT || "/opt/apt-ohos";
}

export function defaultBinDir(): string {
  const execDir = dirname(process.execPath);
  if (execDir.endsWith("/bin") && !execDir.includes("/tui/dist") && existsSync(execDir)) {
    return execDir;
  }
  const hb = join(homeDir(), ".harmonybrew", "bin");
  if (existsSync(hb)) return hb;
  return join(homeDir(), ".local", "bin");
}

export function findEngineBinary(): string {
  const envBin = process.env.APT_OHOS_ENGINE;
  if (envBin && existsSync(envBin)) return envBin;

  const execDir = dirname(process.execPath);
  const candidates = [
    join(execDir, "apt-ohos-engine"),
    join(homeDir(), ".harmonybrew", "bin", "apt-ohos-engine"),
    join(homeDir(), ".local", "bin", "apt-ohos-engine"),
    join(homeDir(), ".apt-ohos", "bin", "apt-ohos-engine"),
    join(defaultRoot(), "rt", "bin", "apt-ohos-engine"),
    resolve(execDir, "../../rust-tools/target/release/apt-ohos-engine"),
    resolve(process.cwd(), "rust-tools/target/release/apt-ohos-engine"),
    "/storage/Users/currentUser/Documents/Projects/apt-ohos/rust-tools/target/release/apt-ohos-engine",
  ];
  for (const c of candidates) {
    if (existsSync(c)) return c;
  }
  return "apt-ohos-engine";
}

export function findCoreBinary(root = defaultRoot()): string | null {
  const candidates = [
    join(root, "usr", "libexec", "apt-ohos"),
    join(root, "rt", "bin", "apt-ohos-core"),
    "/opt/apt-ohos/usr/libexec/apt-ohos",
  ];
  for (const c of candidates) {
    if (existsSync(c)) return c;
  }
  return null;
}

export function hostEnv(extra?: Record<string, string>): Record<string, string> {
  const h = homeDir();
  const root = defaultRoot().replace(/\/+$/, "");
  const parts: string[] = [];
  for (const v of ["COMMAND_LINE_TOOL_PATH", "DEVECO_SDK_HOME", "OHOS_SDK_HOME"]) {
    const val = process.env[v];
    if (val) {
      parts.push(
        `${val}/bin`,
        `${val}/node/bin`,
        `${val}/toolchains`,
        `${val}/toolchains/lib`,
        `${val}/sdk/default/openharmony/toolchains`,
        `${val}/sdk/default/openharmony/toolchains/lib`
      );
    }
  }
  parts.push(
    `${h}/.harmonybrew/bin`,
    `${h}/.harmonybrew/opt/ohos-sdk-toolchains`,
    `${h}/.harmonybrew/opt/ohos-sdk-toolchains/lib`,
    `${h}/.local/bin`,
    `${h}/npm/bin`,
    `${h}/.npm-global/bin`,
    `${h}/command-line-tools/bin`,
    `${h}/command-line-tools/node/bin`,
    `${h}/command-line-tools/sdk/default/openharmony/toolchains`,
    `${h}/command-line-tools/sdk/default/openharmony/toolchains/lib`,
    "/usr/local/bin",
    "/data/app/bin",
    "/data/service/hnp/bin",
    "/data/service/hnp/hmos-clt.org/hmos-clt_1.0.0/node/bin",
    "/data/service/hnp/hmos-clt.org/hmos-clt_1.0.0/sdk/default/openharmony/toolchains",
    "/data/service/hnp/hmos-clt.org/hmos-clt_1.0.0/sdk/default/openharmony/toolchains/lib",
    "/usr/bin",
    "/bin",
    "/system/bin",
    "/vendor/bin"
  );
  const cur = (process.env.PATH || "")
    .split(":")
    .filter((d) => d && d !== root && !d.startsWith(`${root}/`) && d !== "/opt/apt-ohos" && !d.startsWith("/opt/apt-ohos/"));
  const merged = Array.from(new Set([...parts, ...cur])).join(":");
  return {
    ...(process.env as Record<string, string>),
    PATH: merged,
    ...(extra ?? {}),
  };
}

export function ubuntuEnv(root: string): Record<string, string> {
  const h = homeDir();
  const brewPrefix = process.env.HOMEBREW_PREFIX || `${h}/.harmonybrew`;
  const base = hostEnv();
  return {
    ...base,
    APT_OHOS_ROOT: root,
    PATH: `${root}/usr/local/sbin:${root}/usr/local/bin:${root}/usr/sbin:${root}/usr/bin:${root}/sbin:${root}/bin:${root}/rt/bin:${base.PATH}`,
    TMPDIR: `${root}/tmp`,
    SSL_CERT_FILE: `${root}/etc/ssl/certs/ca-certificates.crt`,
    SSL_CERT_DIR: `${root}/etc/ssl/certs`,
    REQUESTS_CA_BUNDLE: `${root}/etc/ssl/certs/ca-certificates.crt`,
    CURL_CA_BUNDLE: `${root}/etc/ssl/certs/ca-certificates.crt`,
    NODE_EXTRA_CA_CERTS: `${root}/etc/ssl/certs/ca-certificates.crt`,
    LANG: "C.UTF-8",
    TERMINFO_DIRS: `${root}/usr/share/terminfo:${brewPrefix}/share/terminfo`,
    DISPLAY: process.env.DISPLAY || ":1",
    XDG_RUNTIME_DIR: "/run/apt-ohos-xdg",
    DBUS_SESSION_BUS_ADDRESS: "unix:path=/run/apt-ohos-xdg/bus",
    GALLIUM_DRIVER: "virpipe",
  };
}

export async function queryStatus(root = defaultRoot()): Promise<SystemStatus> {
  const engine = findEngineBinary();
  const proc = Bun.spawn([engine, "status", "--root", root], {
    stdout: "pipe",
    stderr: "pipe",
    env: hostEnv(),
  });
  const text = await new Response(proc.stdout).text();
  await proc.exited;
  try {
    return JSON.parse(text.trim()) as SystemStatus;
  } catch {
    return {
      installed: false,
      root,
      ubuntuVersion: null,
      packageCount: 0,
      diskUsageMb: 0,
      mirror: null,
      envConfigured: false,
      guiPackagesInstalled: false,
      gpuBridgeInstalled: false,
      gpuServiceActive: false,
      guiServiceActive: false,
      virglSocketReady: false,
      x11SocketReady: false,
      hapInstalled: false,
      hasBrew: false,
      hasDevecocli: false,
      hasHdc: false,
      hasHapSignTool: false,
      signingToolsReady: false,
      huaweiLoggedIn: false,
      huaweiUser: null,
      hdcTarget: null,
      hdcDetectedPort: null,
      hdcUnauthorizedTarget: null,
      hdcKeyDesync: false,
      optWritable: true,
    };
  }
}

export async function queryAuth(): Promise<AuthStatus> {
  const engine = findEngineBinary();
  const proc = Bun.spawn([engine, "auth-status"], {
    stdout: "pipe",
    stderr: "pipe",
    env: hostEnv(),
  });
  const text = await new Response(proc.stdout).text();
  await proc.exited;
  try {
    return JSON.parse(text.trim()) as AuthStatus;
  } catch {
    return {
      hasBrew: false,
      hasDevecocli: false,
      hasHdc: false,
      hasHapSignTool: false,
      signingToolsReady: false,
      loggedIn: false,
      user: null,
      hdcTarget: null,
      hdcDetectedPort: null,
      hdcUnauthorizedTarget: null,
      hdcKeyDesync: false,
      hapInstalled: false,
    };
  }
}

export async function connectHdcTarget(addr: string): Promise<{ ok: boolean; message: string }> {
  const clean = addr.trim() || "auto";
  return runEngineStream(["hdc-connect", "--addr", clean], () => {});
}

export async function resetHdcKey(): Promise<{ ok: boolean; message: string }> {
  return runEngineStream(["hdc-reset-key"], () => {});
}

export async function queryUpdate(root = defaultRoot(), distDir?: string): Promise<UpdateInfo> {
  const engine = findEngineBinary();
  const args = [engine, "check-update", "--root", root, "--bin-dir", defaultBinDir()];
  if (distDir) args.push("--dist-dir", distDir);
  const proc = Bun.spawn(args, {
    stdout: "pipe",
    stderr: "pipe",
    env: hostEnv(),
  });
  const text = await new Response(proc.stdout).text();
  await proc.exited;
  try {
    return JSON.parse(text.trim()) as UpdateInfo;
  } catch {
    return {
      ok: false,
      currentVersion: "v1.0.0",
      latestVersion: null,
      hasUpdate: false,
      rootInstalled: false,
      cliNeedsUpdate: false,
      runtimeNeedsUpdate: false,
      hapInstalled: false,
      installedHapVersion: null,
      installedHapVersionCode: 0,
      latestHapVersion: null,
      latestHapVersionCode: 0,
      hapNeedsUpdate: false,
      error: "无法解析更新检查输出",
    };
  }
}

export async function runEngineStream(
  args: string[],
  onEvent: (ev: EngineEvent) => void
): Promise<{ ok: boolean; message: string }> {
  const engine = findEngineBinary();
  const proc = Bun.spawn([engine, ...args, "--json"], {
    stdout: "pipe",
    stderr: "pipe",
    env: hostEnv(),
  });

  let finalResult: { ok: boolean; message: string } | null = null;
  let buf = "";

  const decoder = new TextDecoder();
  const reader = proc.stdout.getReader();
  while (true) {
    const { done, value } = await reader.read();
    if (done) break;
    buf += decoder.decode(value, { stream: true });
    let idx: number;
    while ((idx = buf.indexOf("\n")) !== -1) {
      const line = buf.slice(0, idx).trim();
      buf = buf.slice(idx + 1);
      if (!line) continue;
      try {
        const ev = JSON.parse(line) as EngineEvent;
        if (ev.type === "done") {
          finalResult = { ok: ev.ok, message: ev.message };
        }
        onEvent(ev);
      } catch {
        onEvent({ type: "log", message: line });
      }
    }
  }

  const errText = (await new Response(proc.stderr).text()).trim();
  const code = await proc.exited;
  if (errText) {
    for (const l of errText.split("\n")) {
      if (l.trim()) onEvent({ type: "log", message: `[stderr] ${l.trim()}` });
    }
  }

  if (finalResult) return finalResult;
  if (code === 0) return { ok: true, message: "操作完成" };
  return { ok: false, message: errText || `引擎异常退出 (exit ${code})` };
}
