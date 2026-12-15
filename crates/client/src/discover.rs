//! Finding farplug servers on the local network over mDNS/DNS-SD.
//!
//! A server announces itself as `_farplug._tcp.local.` with its host name,
//! port and version; this browses for those announcements instead of making
//! the user type an address.

use std::collections::BTreeMap;
use std::net::IpAddr;
use std::time::{Duration, Instant};

use anyhow::{Context, Result};
use mdns_sd::{ServiceDaemon, ServiceEvent};
use serde::{Deserialize, Serialize};

use crate::paths::Paths;

pub const SERVICE_TYPE: &str = "_farplug._tcp.local.";

/// A server found on the network.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct Found {
    /// The instance name the server announced, usually its hostname.
    pub name: String,
    /// The host name to connect to, ending in `.local.`.
    pub host: String,
    pub addresses: Vec<IpAddr>,
    pub port: u16,
    pub version: Option<String>,
}

impl Found {
    /// `host:port`, ready for `--server` or the agent.
    pub fn address(&self) -> String {
        format!("{}:{}", self.host.trim_end_matches('.'), self.port)
    }
}

/// The servers on the local network, for the CLI and GUI. Off Linux the agent
/// browses: macOS exempts it, as root, from the Local Network permission, and
/// Windows Firewall asks about each program separately.
pub fn find(paths: &Paths, timeout: Duration) -> Result<Vec<Found>> {
    if cfg!(target_os = "linux") {
        browse(timeout)
    } else {
        crate::ipc::discover(paths, timeout)
    }
}

/// Browses for `timeout` and returns the servers that answered, by name.
pub fn browse(timeout: Duration) -> Result<Vec<Found>> {
    let daemon = ServiceDaemon::new().context("starting mDNS")?;
    let events = daemon
        .browse(SERVICE_TYPE)
        .context("browsing for farplug servers")?;
    let deadline = Instant::now() + timeout;
    let mut found: BTreeMap<String, Found> = BTreeMap::new();
    while let Ok(event) = events.recv_deadline(deadline) {
        match event {
            ServiceEvent::ServiceResolved(info) => {
                let f = Found {
                    name: instance(info.get_fullname()),
                    host: info.get_hostname().to_owned(),
                    addresses: addresses(&info),
                    port: info.get_port(),
                    version: info.get_properties().get_property_val_str("version").map(Into::into),
                };
                found.insert(info.get_fullname().to_owned(), f);
            }
            ServiceEvent::ServiceRemoved(_, fullname) => {
                found.remove(&fullname);
            }
            _ => {}
        }
    }
    let _ = daemon.shutdown();
    Ok(found.into_values().collect())
}

/// "garage._farplug._tcp.local." -> "garage".
fn instance(fullname: &str) -> String {
    fullname
        .strip_suffix(SERVICE_TYPE)
        .unwrap_or(fullname)
        .trim_end_matches('.')
        .to_owned()
}

fn addresses(info: &mdns_sd::ResolvedService) -> Vec<IpAddr> {
    let mut addrs: Vec<IpAddr> = info
        .get_addresses()
        .iter()
        .map(mdns_sd::ScopedIp::to_ip_addr)
        .collect();
    addrs.sort_by_key(|ip| (ip.is_ipv6(), *ip));
    addrs.dedup();
    addrs
}

#[cfg(test)]
pub(crate) mod testing {
    use super::*;
    use mdns_sd::{IfKind, ServiceInfo};

    /// Withdraws the announcement when dropped.
    pub struct Announced(ServiceDaemon);

    impl Drop for Announced {
        fn drop(&mut self) {
            let _ = self.0.shutdown();
        }
    }

    /// Announces a server on loopback only, so that tests do not add servers
    /// to the real network.
    pub fn announce(name: &str, port: u16, version: &str) -> Announced {
        let daemon = ServiceDaemon::new().unwrap();
        daemon.disable_interface(IfKind::All).unwrap();
        daemon.enable_interface(IfKind::LoopbackV4).unwrap();
        let info = ServiceInfo::new(
            SERVICE_TYPE,
            name,
            &format!("{name}.local."),
            "127.0.0.1",
            port,
            &[("version", version)][..],
        )
        .unwrap();
        daemon.register(info).unwrap();
        Announced(daemon)
    }

    /// Repeats `search` until it returns the server called `name`.
    pub fn wait_for(name: &str, search: impl Fn() -> Result<Vec<Found>>) -> Found {
        for _ in 0..10 {
            if let Some(f) = search().unwrap().into_iter().find(|f| f.name == name) {
                return f;
            }
        }
        panic!("{name} was not found");
    }
}

#[cfg(test)]
mod tests {
    use super::testing::{announce, wait_for};
    use super::*;

    #[test]
    fn browse_finds_an_announced_server() {
        let name = format!("farplug-browse-{}", std::process::id());
        let _server = announce(&name, 4000, "9.8.7");
        let f = wait_for(&name, || browse(Duration::from_secs(1)));
        assert_eq!(f.address(), format!("{name}.local:4000"));
        assert_eq!(f.addresses, [IpAddr::from([127, 0, 0, 1])]);
        assert_eq!(f.version.as_deref(), Some("9.8.7"));
    }

    #[test]
    fn only_linux_searches_without_the_agent() {
        let dir = tempfile::tempdir().unwrap();
        let paths = Paths {
            endpoint: dir.path().join("agent"),
            state: dir.path().join("state.json"),
        };
        let found = find(&paths, Duration::from_millis(100));
        if cfg!(target_os = "linux") {
            found.unwrap();
        } else {
            let e = found.unwrap_err().to_string();
            assert!(e.contains("agent is not running"), "{e}");
        }
    }

    #[test]
    fn strips_the_service_suffix() {
        assert_eq!(instance("garage._farplug._tcp.local."), "garage");
        assert_eq!(instance("Other._farplug._tcp.local."), "Other");
    }
}
