//! Desktop notifications when a device attaches or its connection drops.

use std::process::Command;

/// On unless FARPLUG_NOTIFY is 0, false, no or off.
pub fn enabled() -> bool {
    !std::env::var("FARPLUG_NOTIFY").is_ok_and(|v| is_off(&v))
}

fn is_off(value: &str) -> bool {
    matches!(
        value.trim().to_ascii_lowercase().as_str(),
        "0" | "false" | "no" | "off"
    )
}

pub fn send(summary: &str, body: &str) {
    if enabled() {
        platform(summary, body);
    }
}

#[cfg(target_os = "linux")]
fn platform(summary: &str, body: &str) {
    let _ = Command::new("notify-send")
        .args(["--app-name=farplug", "--expire-time=5000", summary, body])
        .spawn();
}

#[cfg(target_os = "macos")]
fn platform(summary: &str, body: &str) {
    let script = format!(
        "display notification {} with title {}",
        quote(body),
        quote(summary)
    );
    let _ = Command::new("osascript").args(["-e", &script]).spawn();
}

/// Windows toasts need WinRT; the tray icon's tooltip still shows the state.
#[cfg(not(any(target_os = "linux", target_os = "macos")))]
fn platform(_summary: &str, _body: &str) {}

#[cfg(target_os = "macos")]
fn quote(s: &str) -> String {
    format!("\"{}\"", s.replace('\\', "\\\\").replace('"', "\\\""))
}

#[cfg(test)]
mod tests {
    use super::is_off;

    #[test]
    fn off_values() {
        for v in ["0", "false", "NO", " off ", "Off"] {
            assert!(is_off(v), "{v:?}");
        }
        for v in ["1", "true", "on", ""] {
            assert!(!is_off(v), "{v:?}");
        }
    }
}
