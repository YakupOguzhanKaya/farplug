//! Asking systemd-resolved for names the C library cannot resolve.
//!
//! The Linux client is a static musl binary, so it loads no NSS plugins:
//! names that only systemd-resolved knows (its stub resolver, LLMNR, mDNS)
//! fail in `getaddrinfo`, even though `ping` and `ssh` on the same machine
//! reach them. `resolvectl` talks to the same daemon over D-Bus, so we ask it
//! as a last resort, once the system resolver has already failed.

use std::net::{IpAddr, SocketAddr, SocketAddrV6};
use std::process::Command;

use anyhow::{anyhow, bail, Result};

/// Resolves `name` through systemd-resolved.
pub fn lookup(name: &str, port: u16) -> Result<Vec<SocketAddr>> {
    let output = Command::new("resolvectl")
        .args(["query", "--legend=no", name])
        .output()
        .map_err(|e| anyhow!("running resolvectl: {e}"))?;
    if !output.status.success() {
        bail!("resolvectl could not resolve {name}");
    }
    let mut addrs = parse(&String::from_utf8_lossy(&output.stdout), port);
    if addrs.is_empty() {
        bail!("resolvectl returned no addresses for {name}");
    }
    addrs.dedup();
    // IPv4 first: usually what a homelab server is reached by.
    addrs.sort_by_key(|a| a.is_ipv6());
    Ok(addrs)
}

/// The answer lines of `resolvectl query` look like
///
/// ```text
/// proxmox: 192.168.2.117                     -- link: enp4s0
/// ```
///
/// One line per address; anything that is not one of those lines (a failure
/// message, a flag, a legend) is ignored.
fn parse(stdout: &str, port: u16) -> Vec<SocketAddr> {
    stdout
        .lines()
        .filter_map(|line| {
            let (_, answer) = line.split_once(':')?;
            let token = answer.split_whitespace().next()?;
            let (ip, scope) = match token.split_once('%') {
                Some((ip, scope)) => (ip, scope.parse::<u32>().ok()),
                None => (token, None),
            };
            match ip.parse::<IpAddr>() {
                Ok(IpAddr::V6(ip)) if ip.is_unicast_link_local() => {
                    let scope = scope.unwrap_or(0);
                    Some(SocketAddrV6::new(ip, port, 0, scope).into())
                }
                Ok(ip) => Some(SocketAddr::new(ip, port)),
                Err(_) => None,
            }
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::parse;
    use std::net::SocketAddr;

    #[test]
    fn reads_answers_and_ignores_noise() {
        let out = "\
proxmox: 192.168.2.117                     -- link: enp4s0
proxmox: 192.168.2.117                     -- link: wlan0
proxmox: fe80::211:22ff:fe33:4455          -- link: enp4s0
proxmox: 2001:db8::1
;; Got answer.
";
        let addrs = parse(out, 3240);
        assert_eq!(
            addrs,
            vec![
                "192.168.2.117:3240".parse::<SocketAddr>().unwrap(),
                "192.168.2.117:3240".parse::<SocketAddr>().unwrap(),
                "[fe80::211:22ff:fe33:4455%0]:3240"
                    .parse::<SocketAddr>()
                    .unwrap(),
                "[2001:db8::1]:3240".parse::<SocketAddr>().unwrap(),
            ]
        );
    }

    #[test]
    fn keeps_scope_of_link_local_addresses() {
        let addrs = parse("host: fe80::1%7\n", 3240);
        assert_eq!(addrs, vec!["[fe80::1%7]:3240".parse::<SocketAddr>().unwrap()]);
    }

    #[test]
    fn ignores_failures() {
        assert!(parse("host: resolve call failed: Name not known\n", 3240).is_empty());
        assert!(parse("", 3240).is_empty());
    }
}
