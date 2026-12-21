// Pure TypeScript / Bun Fullscreen ANSI TUI Rendering Primitives
// - Alternate screen buffer + synchronized output (zero flicker)
// - 24-bit TrueColor HarmonyOS-inspired palette
// - Accurate CJK / Emoji double-width layout math for crisp borders

export const ESC = "\x1b";

export const ANSI = {
  altScreenOn: `${ESC}[?1049h`,
  altScreenOff: `${ESC}[?1049l`,
  cursorHide: `${ESC}[?25l`,
  cursorShow: `${ESC}[?25h`,
  clearScreen: `${ESC}[2J${ESC}[H`,
  home: `${ESC}[H`,
  syncStart: `${ESC}[?2026h`,
  syncEnd: `${ESC}[?2026l`,
  reset: `${ESC}[0m`,
  bold: `${ESC}[1m`,
  dim: `${ESC}[2m`,
  italic: `${ESC}[3m`,
  underline: `${ESC}[4m`,
  inverse: `${ESC}[7m`,
};

export function fg(r: number, g: number, b: number): string {
  return `${ESC}[38;2;${r};${g};${b}m`;
}

export function bg(r: number, g: number, b: number): string {
  return `${ESC}[48;2;${r};${g};${b}m`;
}

export const C = {
  reset: ANSI.reset,
  bold: ANSI.bold,
  dim: ANSI.dim,
  // HarmonyOS PC Dark Slate + Electric Cyan Palette
  brand: fg(56, 189, 248),       // #38BDF8 sky blue
  cyan: fg(34, 211, 238),        // #22D3EE electric cyan
  emerald: fg(52, 211, 153),     // #34D399 success green
  amber: fg(251, 191, 36),       // #FBBF24 warning amber
  coral: fg(251, 113, 133),      // #FB7185 error coral
  violet: fg(167, 139, 250),     // #A78BFA accent violet
  text: fg(241, 245, 249),       // #F1F5F9 crisp white
  subtext: fg(148, 163, 184),    // #94A3B8 slate muted
  border: fg(51, 65, 85),        // #334155 card border
  borderFocus: fg(56, 189, 248), // #38BDF8 focused border
  bgHeader: bg(15, 23, 42),      // #0F172A deep navy
  bgSelect: bg(30, 58, 95),      // #1E3A5F selected row
  bgBadgeOk: bg(6, 78, 59),      // #064E3B dark emerald
  bgBadgeWarn: bg(120, 53, 15),  // #78350F dark amber
  bgBadgeErr: bg(136, 19, 55),   // #881337 dark rose
  bgBarTrack: fg(51, 65, 85),
};

const ANSI_STRIP_RE = /\x1b\[[0-9;?]*[ -/]*[@-~]/g;

export function stripAnsi(s: string): string {
  return s.replace(ANSI_STRIP_RE, "");
}

function isWideCodePoint(cp: number): boolean {
  if (cp < 0x1100) return false;
  return (
    (cp >= 0x1100 && cp <= 0x115f) ||
    cp === 0x2329 ||
    cp === 0x232a ||
    (cp >= 0x2e80 && cp <= 0x303e) ||
    (cp >= 0x3040 && cp <= 0x33ff) ||
    (cp >= 0x3400 && cp <= 0x4dbf) ||
    (cp >= 0x4e00 && cp <= 0xa4cf) ||
    (cp >= 0xa960 && cp <= 0xa97f) ||
    (cp >= 0xac00 && cp <= 0xd7ff) ||
    (cp >= 0xf900 && cp <= 0xfaff) ||
    (cp >= 0xfe10 && cp <= 0xfe19) ||
    (cp >= 0xfe30 && cp <= 0xfe6f) ||
    (cp >= 0xff00 && cp <= 0xff60) ||
    (cp >= 0xffe0 && cp <= 0xffe6) ||
    (cp >= 0x1f300 && cp <= 0x1faff) ||
    (cp >= 0x20000 && cp <= 0x3fffd)
  );
}

export function charWidth(ch: string): number {
  const cp = ch.codePointAt(0) ?? 0;
  if (cp === 0 || (cp < 0x20) || (cp >= 0x7f && cp < 0xa0)) return 0;
  // Combining marks
  if (
    (cp >= 0x0300 && cp <= 0x036f) ||
    (cp >= 0x200b && cp <= 0x200f) ||
    (cp >= 0xfe00 && cp <= 0xfe0f)
  ) {
    return 0;
  }
  return isWideCodePoint(cp) ? 2 : 1;
}

export function strWidth(s: string): number {
  const plain = stripAnsi(s);
  let w = 0;
  for (const ch of plain) {
    w += charWidth(ch);
  }
  return w;
}

export function truncate(s: string, maxW: number): string {
  if (maxW <= 0) return "";
  if (strWidth(s) <= maxW) return s;

  let out = "";
  let w = 0;
  let i = 0;
  const target = Math.max(0, maxW - 1);
  while (i < s.length) {
    if (s[i] === "\x1b" && s[i + 1] === "[") {
      const m = s.slice(i).match(/^\x1b\[[0-9;?]*[ -/]*[@-~]/);
      if (m) {
        out += m[0];
        i += m[0].length;
        continue;
      }
    }
    const cp = s.codePointAt(i)!;
    const ch = String.fromCodePoint(cp);
    const cw = charWidth(ch);
    if (w + cw > target) break;
    out += ch;
    w += cw;
    i += ch.length;
  }
  return `${out}…${C.reset}`;
}

export function padRight(s: string, width: number): string {
  const t = truncate(s, width);
  const w = strWidth(t);
  return w < width ? t + " ".repeat(width - w) : t;
}

export function padCenter(s: string, width: number): string {
  const t = truncate(s, width);
  const w = strWidth(t);
  if (w >= width) return t;
  const left = Math.floor((width - w) / 2);
  const right = width - w - left;
  return " ".repeat(left) + t + " ".repeat(right);
}

export function box(
  title: string,
  lines: string[],
  width: number,
  options?: { borderColor?: string; titleColor?: string; padX?: number }
): string[] {
  const bc = options?.borderColor ?? C.border;
  const tc = options?.titleColor ?? C.brand;
  const padX = options?.padX ?? 1;
  const innerW = Math.max(4, width - 2);
  const contentW = Math.max(1, innerW - padX * 2);

  let top: string;
  if (title) {
    const titleStr = ` ${title} `;
    const tw = strWidth(titleStr);
    const rem = Math.max(0, innerW - tw - 1);
    top = `${bc}╭─${tc}${C.bold}${truncate(titleStr, innerW - 1)}${C.reset}${bc}${"─".repeat(rem)}╮${C.reset}`;
  } else {
    top = `${bc}╭${"─".repeat(innerW)}╮${C.reset}`;
  }

  const out: string[] = [top];
  const padStr = " ".repeat(padX);
  for (const line of lines) {
    out.push(`${bc}│${C.reset}${padStr}${padRight(line, contentW)}${C.reset}${padStr}${bc}│${C.reset}`);
  }
  out.push(`${bc}╰${"─".repeat(innerW)}╯${C.reset}`);
  return out;
}

export function sideBySide(left: string[], right: string[], leftW: number, gap = 2): string[] {
  const rows = Math.max(left.length, right.length);
  const gapStr = " ".repeat(gap);
  const emptyLeft = " ".repeat(leftW);
  const out: string[] = [];
  for (let i = 0; i < rows; i++) {
    const l = i < left.length ? padRight(left[i], leftW) : emptyLeft;
    const r = i < right.length ? right[i] : "";
    out.push(`${l}${gapStr}${r}`);
  }
  return out;
}

export function progressBar(percent: number, width: number): string {
  const p = Math.max(0, Math.min(100, Math.round(percent)));
  const barW = Math.max(10, width);
  const filled = Math.round((p / 100) * barW);
  const empty = barW - filled;
  return `${C.cyan}${"█".repeat(filled)}${C.bgBarTrack}${"░".repeat(empty)}${C.reset} ${C.bold}${C.text}${String(p).padStart(3, " ")}%${C.reset}`;
}

export function badge(label: string, tone: "ok" | "warn" | "err" | "info"): string {
  switch (tone) {
    case "ok":
      return `${C.bgBadgeOk}${C.emerald}${C.bold} ${label} ${C.reset}`;
    case "warn":
      return `${C.bgBadgeWarn}${C.amber}${C.bold} ${label} ${C.reset}`;
    case "err":
      return `${C.bgBadgeErr}${C.coral}${C.bold} ${label} ${C.reset}`;
    default:
      return `${C.bgSelect}${C.cyan}${C.bold} ${label} ${C.reset}`;
  }
}

export function termSize(): { cols: number; rows: number } {
  const cols = Math.max(60, process.stdout.columns || 100);
  const rows = Math.max(20, process.stdout.rows || 32);
  return { cols, rows };
}

export function renderScreen(lines: string[]): void {
  const { cols, rows } = termSize();
  const clamped = lines.slice(0, rows);
  while (clamped.length < rows) clamped.push("");
  const frame = clamped.map((l) => padRight(l, cols)).join("\r\n");
  process.stdout.write(`${ANSI.syncStart}${ANSI.home}${frame}${ANSI.syncEnd}`);
}
