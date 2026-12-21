//! Lightweight zero-dependency JSON serialization & JSON5 field extraction.

pub fn escape_json(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 8);
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                out.push_str(&format!("\\u{:04x}", c as u32));
            }
            c => out.push(c),
        }
    }
    out
}

pub fn json_str(s: &str) -> String {
    format!("\"{}\"", escape_json(s))
}

pub fn json_opt_str(s: &Option<String>) -> String {
    match s {
        Some(v) => json_str(v),
        None => "null".to_string(),
    }
}

/// Extract a string value for `"key": "value"` or `key: "value"` from JSON/JSON5 text.
pub fn extract_json_string(content: &str, key: &str) -> Option<String> {
    let quoted_key = format!("\"{}\"", key);
    let mut search_from = 0usize;
    while let Some(pos) = content[search_from..].find(&quoted_key) {
        let abs = search_from + pos + quoted_key.len();
        let rest = &content[abs..];
        let trimmed = rest.trim_start();
        if let Some(after_colon) = trimmed.strip_prefix(':') {
            let val_part = after_colon.trim_start();
            if let Some(after_quote) = val_part.strip_prefix('"') {
                let mut val = String::new();
                let mut chars = after_quote.chars();
                while let Some(ch) = chars.next() {
                    if ch == '\\' {
                        if let Some(esc) = chars.next() {
                            match esc {
                                '"' => val.push('"'),
                                '\\' => val.push('\\'),
                                'n' => val.push('\n'),
                                'r' => val.push('\r'),
                                't' => val.push('\t'),
                                other => val.push(other),
                            }
                        }
                    } else if ch == '"' {
                        return Some(val);
                    } else {
                        val.push(ch);
                    }
                }
            }
        }
        search_from = abs;
    }
    None
}

pub struct EventEmitter {
    pub json_mode: bool,
}

impl EventEmitter {
    pub fn step(&self, index: usize, total: usize, id: &str, label: &str, state: &str) {
        if self.json_mode {
            println!(
                "{{\"type\":\"step\",\"index\":{},\"total\":{},\"id\":{},\"label\":{},\"state\":{}}}",
                index,
                total,
                json_str(id),
                json_str(label),
                json_str(state)
            );
        } else {
            let icon = match state {
                "done" => "[OK]",
                "error" => "[FAIL]",
                "skip" => "[SKIP]",
                _ => "==>",
            };
            println!("{} [{}/{}] {}", icon, index, total, label);
        }
    }

    pub fn log(&self, line: &str) {
        if self.json_mode {
            println!("{{\"type\":\"log\",\"message\":{}}}", json_str(line));
        } else {
            println!("    {}", line);
        }
    }

    pub fn progress(&self, percent: u32, detail: &str) {
        if self.json_mode {
            println!(
                "{{\"type\":\"progress\",\"percent\":{},\"detail\":{}}}",
                percent.min(100),
                json_str(detail)
            );
        }
    }

    pub fn done(&self, ok: bool, message: &str) {
        if self.json_mode {
            println!(
                "{{\"type\":\"done\",\"ok\":{},\"message\":{}}}",
                ok,
                json_str(message)
            );
        } else if ok {
            println!("==> {}", message);
        } else {
            eprintln!("ERROR: {}", message);
        }
    }
}
