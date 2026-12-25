//! Resolving names the way `ssh` does: a `Host` alias in `~/.ssh/config`
//! can name the machine's real host.
//!
//! Only `Host` and `HostName` are understood; `Include` and `Match` are not
//! followed. The agent runs as root and cannot see the user's file, so the
//! CLI and GUI rewrite the address before handing it over.

use std::path::PathBuf;

/// The real host for `name`, if the user's ssh config names one.
pub fn hostname(name: &str) -> Option<String> {
    let home = std::env::var_os("HOME").or_else(|| std::env::var_os("USERPROFILE"))?;
    let text = std::fs::read_to_string(PathBuf::from(home).join(".ssh/config")).ok()?;
    hostname_in(&text, name)
}

/// The lookup itself, over the file's contents.
pub fn hostname_in(config: &str, name: &str) -> Option<String> {
    let mut in_block = false;
    for line in config.lines() {
        let Some((key, value)) = keyword(line) else {
            continue;
        };
        if key.eq_ignore_ascii_case("host") {
            in_block = block_matches(value, name);
        } else if key.eq_ignore_ascii_case("match") {
            in_block = false;
        } else if in_block && key.eq_ignore_ascii_case("hostname") && !value.is_empty() {
            // %h is the original name; ssh expands it here too.
            return Some(value.replace("%h", name));
        }
    }
    None
}

/// A `Host` line matches when a positive pattern matches and no `!` pattern
/// does, as ssh does.
fn block_matches(patterns: &str, name: &str) -> bool {
    let mut positive = false;
    for pattern in patterns.split_whitespace() {
        match pattern.strip_prefix('!') {
            Some(negated) if wildcard(negated, name) => return false,
            None if wildcard(pattern, name) => positive = true,
            _ => {}
        }
    }
    positive
}

fn wildcard(pattern: &str, name: &str) -> bool {
    let p: Vec<char> = pattern.to_ascii_lowercase().chars().collect();
    let n: Vec<char> = name.to_ascii_lowercase().chars().collect();
    glob(&p, &n)
}

fn glob(pattern: &[char], name: &[char]) -> bool {
    match pattern.first() {
        None => name.is_empty(),
        Some('*') => (0..=name.len()).any(|i| glob(&pattern[1..], &name[i..])),
        Some('?') => !name.is_empty() && glob(&pattern[1..], &name[1..]),
        Some(c) => name.first() == Some(c) && glob(&pattern[1..], &name[1..]),
    }
}

/// "HostName foo" -> ("HostName", "foo"), with an optional `=`.
fn keyword(line: &str) -> Option<(&str, &str)> {
    let line = line.trim();
    if line.is_empty() || line.starts_with('#') {
        return None;
    }
    let end = line.find(|c: char| c.is_whitespace() || c == '=')?;
    let value = line[end..]
        .trim_start_matches(|c: char| c.is_whitespace() || c == '=')
        .trim();
    Some((line[..end].trim(), value))
}

#[cfg(test)]
mod tests {
    use super::hostname_in;

    const CONFIG: &str = "\
Host garage
    HostName 192.168.2.179

Host zigbee
    HostName 10.55.0.2
    Port 2222

Host *.lan
    HostName %h.internal

Host !gw *
    HostName fallback.example
";

    #[test]
    fn finds_the_first_matching_host_name() {
        assert_eq!(hostname_in(CONFIG, "garage").as_deref(), Some("192.168.2.179"));
        assert_eq!(hostname_in(CONFIG, "GARAGE").as_deref(), Some("192.168.2.179"));
        assert_eq!(hostname_in(CONFIG, "zigbee").as_deref(), Some("10.55.0.2"));
    }

    #[test]
    fn wildcards_and_percent_h() {
        assert_eq!(
            hostname_in(CONFIG, "box.lan").as_deref(),
            Some("box.lan.internal")
        );
        assert_eq!(
            hostname_in(CONFIG, "printer").as_deref(),
            Some("fallback.example")
        );
        assert_eq!(hostname_in(CONFIG, "gw"), None);
    }

    #[test]
    fn first_block_wins_and_comments_are_ignored() {
        let config = "\
# Host garage
Host garage
    HostName first
Host garage
    HostName second
";
        assert_eq!(hostname_in(config, "garage").as_deref(), Some("first"));
    }

    #[test]
    fn equals_separator() {
        assert_eq!(
            hostname_in("Host=garage\nHostName=192.0.2.1\n", "garage").as_deref(),
            Some("192.0.2.1")
        );
    }
}
