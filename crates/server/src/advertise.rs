//! Announcing the server on the local network over mDNS/DNS-SD, so clients
//! can find it without knowing its address.

use anyhow::{Context, Result};
use mdns_sd::{ServiceDaemon, ServiceInfo};
use tracing::{info, warn};

pub const SERVICE_TYPE: &str = "_farplug._tcp.local.";
const VERSION: &str = env!("CARGO_PKG_VERSION");

/// The announcement, withdrawn when dropped. Advertising is best-effort: a
/// server that cannot use mDNS still serves clients.
pub struct Advertised {
    daemon: ServiceDaemon,
    fullname: String,
}

impl Advertised {
    pub fn start(port: u16) -> Result<Self> {
        let host = hostname();
        let info = ServiceInfo::new(
            SERVICE_TYPE,
            &host,
            &format!("{host}.local."),
            // enable_addr_auto advertises every local address instead of one.
            "",
            port,
            &[("version", VERSION)][..],
        )
        .context("building the mDNS service")?
        .enable_addr_auto();
        let daemon = ServiceDaemon::new().context("starting mDNS")?;
        daemon
            .register(info.clone())
            .context("registering the mDNS service")?;
        info!(%host, port, "announcing this server over mDNS");
        Ok(Self {
            daemon,
            fullname: info.get_fullname().to_owned(),
        })
    }
}

impl Drop for Advertised {
    fn drop(&mut self) {
        let _ = self.daemon.unregister(&self.fullname);
        let _ = self.daemon.shutdown();
    }
}

/// Start advertising, or say why not.
pub fn start(port: u16) -> Option<Advertised> {
    match Advertised::start(port) {
        Ok(a) => Some(a),
        Err(e) => {
            warn!("not announcing over mDNS: {e:#}");
            None
        }
    }
}

/// The short hostname, as a single DNS label: "proxmox", not "proxmox.lan".
fn hostname() -> String {
    let raw = std::fs::read_to_string("/proc/sys/kernel/hostname").unwrap_or_default();
    let label: String = raw
        .trim()
        .split('.')
        .next()
        .unwrap_or_default()
        .chars()
        .map(|c| {
            if c.is_ascii_alphanumeric() || c == '-' {
                c
            } else {
                '-'
            }
        })
        .collect();
    if label.is_empty() {
        "farplug".into()
    } else {
        label
    }
}

#[cfg(test)]
mod tests {
    use super::hostname;

    #[test]
    fn hostname_is_a_single_label() {
        let h = hostname();
        assert!(!h.is_empty());
        assert!(!h.contains('.'));
    }
}
