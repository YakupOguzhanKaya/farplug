use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::Duration;

use anyhow::{bail, Context, Result};
use clap::{Parser, Subcommand};

use farplug::ipc::{self, DeviceState, Request, Status};
use farplug::paths::Paths;
use farplug::{agent, backend, supervisor, Server};
use farplug_usbip::DeviceInfo;

#[derive(Parser)]
#[command(version, about = "Use USB devices exported by a farplugd server")]
struct Cli {
    /// Server address, host or host:port, or a name given with `alias`.
    #[arg(short, long, global = true, env = "FARPLUG_SERVER")]
    server: Option<String>,
    #[command(subcommand)]
    cmd: Cmd,
}

#[derive(Subcommand)]
enum Cmd {
    /// Show the devices a server exports.
    List,
    /// Find farplug servers on the local network over mDNS.
    Discover {
        /// How long to listen, in seconds.
        #[arg(long, default_value_t = 3)]
        timeout: u64,
    },
    /// Attach devices through the agent and keep them attached, including
    /// after a reboot, until detached.
    Attach {
        #[arg(required = true)]
        devices: Vec<String>,
        /// Attach in this process instead of through the agent, until Ctrl-C.
        #[arg(long)]
        foreground: bool,
    },
    /// Detach devices and stop re-attaching them.
    Detach {
        #[arg(required_unless_present = "all")]
        devices: Vec<String>,
        /// Detach every device the agent holds.
        #[arg(long, conflicts_with = "devices")]
        all: bool,
    },
    /// Check that this OS can attach devices (driver installed and loaded).
    Check,
    /// Show what the agent is keeping attached.
    Status,
    /// Print a report for troubleshooting and sharing: versions, the agent's
    /// view, how each server resolves, and why devices are retrying.
    Diag,
    /// Remember a note about a device, shown in status and the GUI.
    Note {
        device: String,
        /// The note; without it, the note is removed.
        text: Option<String>,
    },
    /// Set the tags of a device, shown in status and the GUI.
    Tag {
        device: String,
        /// Lowercase letters, digits, '-' and '_'; without any, all are
        /// removed.
        tags: Vec<String>,
    },
    /// Give a server a name to show instead of its address, and to use with
    /// --server.
    Alias {
        server: String,
        #[arg(required_unless_present = "remove")]
        name: Option<String>,
        /// Remove the server's name.
        #[arg(long, conflicts_with = "name")]
        remove: bool,
    },
    /// Run the agent that owns attachments (normally started as a service).
    Agent,
}

fn main() -> Result<()> {
    tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_default_env().unwrap_or_else(|_| "info".into()),
        )
        .with_writer(std::io::stderr)
        .init();

    let cli = Cli::parse();
    let paths = Paths::default();
    let server = || -> Result<Server> {
        match &cli.server {
            Some(s) => resolve_alias(&paths, s),
            None => bail!("which server? pass --server or set FARPLUG_SERVER"),
        }
    };
    match cli.cmd {
        Cmd::List => list(&server()?),
        #[cfg(any(target_os = "linux", target_os = "macos"))]
        Cmd::Discover { timeout } => discover_servers(&paths, Duration::from_secs(timeout)),
        #[cfg(not(any(target_os = "linux", target_os = "macos")))]
        Cmd::Discover { .. } => bail!("service discovery is not implemented on this platform yet"),
        Cmd::Attach {
            devices,
            foreground: true,
        } => foreground(server()?, devices),
        Cmd::Attach { devices, .. } => print_status(&ipc::call(
            &paths,
            Request::Attach {
                server: server()?.to_string(),
                devices,
            },
        )?),
        Cmd::Detach { devices, all } => {
            let devices = if all {
                let mut ids: Vec<String> = ipc::call(&paths, Request::Status)?
                    .devices
                    .into_iter()
                    .map(|d| d.id)
                    .collect();
                ids.sort();
                ids.dedup();
                if ids.is_empty() {
                    return print_status(&Status::default());
                }
                ids
            } else {
                devices
            };
            print_status(&ipc::call(
                &paths,
                Request::Detach {
                    server: match (&cli.server, all) {
                        (Some(_), false) => Some(server()?.to_string()),
                        _ => None,
                    },
                    devices,
                },
            )?)
        }
        Cmd::Check => {
            backend::check()?;
            if cfg!(target_os = "macos") {
                println!(
                    "ok: on macOS, serial adapters attach as serial ports and keyboards and \
                     mice are typed by the farplug menu-bar app; other devices are not supported"
                );
            } else {
                println!("ok: this machine can attach USB/IP devices");
            }
            Ok(())
        }
        Cmd::Status => print_status(&ipc::call(&paths, Request::Status)?),
        Cmd::Diag => diag(&paths, cli.server.as_deref()),
        Cmd::Note { device, text } => print_status(&ipc::call(
            &paths,
            Request::SetNote {
                server: named_server(&paths, &cli.server)?,
                device,
                note: text,
            },
        )?),
        Cmd::Tag { device, tags } => print_status(&ipc::call(
            &paths,
            Request::SetTags {
                server: named_server(&paths, &cli.server)?,
                device,
                tags,
            },
        )?),
        Cmd::Alias {
            server: s,
            name,
            remove,
        } => {
            let target = resolve_alias(&paths, &s)?.to_string();
            let status = ipc::call(
                &paths,
                Request::SetAlias {
                    server: target.clone(),
                    alias: if remove { None } else { name },
                },
            )?;
            println!("{}", status.display(&target));
            Ok(())
        }
        Cmd::Agent => agent::run(paths),
    }
}

/// The --server option resolved through aliases, if it was given.
fn named_server(paths: &Paths, name: &Option<String>) -> Result<Option<String>> {
    match name {
        Some(name) => Ok(Some(resolve_alias(paths, name)?.to_string())),
        None => Ok(None),
    }
}

/// A server's address, looking `name` up among the agent's aliases first,
/// then `~/.ssh/config`, which the agent cannot read itself.
fn resolve_alias(paths: &Paths, name: &str) -> Result<Server> {
    let status = ipc::call(paths, Request::Status).ok();
    if let Some(known) = status.as_ref().and_then(|s| s.server_named(name)) {
        return Server::parse(known);
    }
    let server = Server::parse(name)?;
    // The agent matches saved servers as saved; one saved before ssh-config
    // lookups existed must not be rewritten.
    if status.is_some_and(|s| s.servers.contains(&server.to_string())) {
        return Ok(server);
    }
    Ok(server.canonical().unwrap_or(server))
}

fn list(server: &Server) -> Result<()> {
    let devices = server.devices()?;
    if devices.is_empty() {
        println!("{server} exports no devices right now");
        return Ok(());
    }
    let info = server.info().unwrap_or_default();
    let mut rows = vec![row(["ID", "USB ID", "SPEED", "STATE", "DESCRIPTION"])];
    for d in devices {
        let i = info.devices.iter().find(|i| i.id == d.device.busid);
        rows.push(vec![
            d.device.busid.clone(),
            format!("{:04x}:{:04x}", d.device.vendor_id, d.device.product_id),
            d.device.speed.to_string(),
            i.map(state).unwrap_or_default(),
            i.map(describe).unwrap_or_default(),
        ]);
    }
    print_table(&rows);
    Ok(())
}

#[cfg(any(target_os = "linux", target_os = "macos"))]
fn discover_servers(paths: &Paths, timeout: Duration) -> Result<()> {
    let found = farplug::discover::find(paths, timeout)?;
    if found.is_empty() {
        println!(
            "no farplug servers answered in {}s; is farplugd running on this network?",
            timeout.as_secs()
        );
        return Ok(());
    }
    let mut rows = vec![row(["NAME", "ADDRESSES", "PORT", "VERSION"])];
    for f in &found {
        rows.push(vec![
            f.name.clone(),
            f.addresses
                .iter()
                .map(ToString::to_string)
                .collect::<Vec<_>>()
                .join(", "),
            f.port.to_string(),
            f.version.clone().unwrap_or_default(),
        ]);
    }
    print_table(&rows);
    println!(
        "\nUse one with --server, e.g. `farplug --server {} list`.",
        found[0].address()
    );
    Ok(())
}

fn state(i: &DeviceInfo) -> String {
    match (i.in_use, &i.used_by) {
        (false, _) => "available".into(),
        (true, Some(by)) => format!("in use by {by}"),
        (true, None) => "in use".into(),
    }
}

fn describe(i: &DeviceInfo) -> String {
    i.label.clone().unwrap_or_else(|| i.description.clone())
}

fn print_status(s: &Status) -> Result<()> {
    if s.devices.is_empty() {
        println!("no devices attached");
        return Ok(());
    }
    let mut rows = vec![row(["SERVER", "DEVICE", "STATE", "PORT", "RETRY", "NOTE"])];
    for d in &s.devices {
        let retry = match (d.state, d.retry_in) {
            (DeviceState::Retrying, Some(secs)) => format!("{} in {secs}s", d.attempts),
            _ => "-".into(),
        };
        rows.push(vec![
            s.display(&d.server),
            d.id.clone(),
            d.state.to_string(),
            d.port.map_or("-".into(), |p| p.to_string()),
            retry,
            d.display_note(),
        ]);
    }
    print_table(&rows);
    Ok(())
}

/// Prints a report instead of failing: the point is to show what is broken.
fn diag(paths: &Paths, server: Option<&str>) -> Result<()> {
    let mut lines = vec![
        format!(
            "farplug {} ({} {})",
            env!("CARGO_PKG_VERSION"),
            std::env::consts::OS,
            std::env::consts::ARCH
        ),
        format!("agent socket: {}", paths.endpoint.display()),
        format!("agent state: {}", paths.state.display()),
        format!(
            "retry: {}s at first, doubling to {}s; watching every {}s",
            supervisor::INITIAL_BACKOFF.as_secs(),
            supervisor::MAX_BACKOFF.as_secs(),
            supervisor::WATCH_INTERVAL.as_secs()
        ),
    ];
    match ipc::call(paths, Request::Status) {
        Err(e) => lines.push(format!("agent: not reachable: {e:#}")),
        Ok(status) => {
            lines.push("agent: running".into());
            let mut servers = status.servers.clone();
            if let Some(name) = server {
                let s = match status.server_named(name) {
                    Some(known) => known.to_owned(),
                    None => Server::parse(name)?.to_string(),
                };
                if !servers.contains(&s) {
                    servers.push(s);
                }
            }
            if servers.is_empty() {
                lines.push("servers: none".into());
            }
            for s in &servers {
                match Server::parse(s).and_then(|sv| sv.resolve()) {
                    Ok(addrs) => lines.push(format!(
                        "server {}: resolves to {}",
                        status.display(s),
                        addrs
                            .iter()
                            .map(ToString::to_string)
                            .collect::<Vec<_>>()
                            .join(", ")
                    )),
                    Err(e) => lines.push(format!("server {}: {e:#}", status.display(s))),
                }
            }
            if status.devices.is_empty() {
                lines.push("devices: none".into());
            }
            for d in &status.devices {
                let mut line = format!(
                    "device {} on {}: {}",
                    d.id,
                    status.display(&d.server),
                    d.state
                );
                if let Some(since) = d.since {
                    line.push_str(&format!(" for {}", ago(since)));
                }
                if d.state == DeviceState::Retrying {
                    line.push_str(&format!(
                        " ({} attempt{}, {}s until the next)",
                        d.attempts,
                        if d.attempts == 1 { "" } else { "s" },
                        d.retry_in.unwrap_or(0)
                    ));
                }
                if let Some(note) = &d.note {
                    line.push_str(&format!(": {note}"));
                }
                lines.push(line);
            }
        }
    }
    match backend::check() {
        Ok(()) => lines.push("backend: ok".into()),
        Err(e) => lines.push(format!("backend: {e:#}")),
    }
    resolver_hints(&mut lines);
    println!("{}", lines.join("\n"));
    Ok(())
}

/// "12s", "5m", "3h": how long ago a state change was, without a date library.
fn ago(unix: u64) -> String {
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map_or(0, |d| d.as_secs());
    let secs = now.saturating_sub(unix);
    if secs < 60 {
        format!("{secs}s")
    } else if secs < 3600 {
        format!("{}m", secs / 60)
    } else {
        format!("{}h", secs / 3600)
    }
}

/// Where the name resolver looks, which explains most "resolving …" failures.
#[cfg(target_os = "linux")]
fn resolver_hints(lines: &mut Vec<String>) {
    let resolved = std::path::Path::new("/run/systemd/resolve").exists();
    lines.push(format!(
        "systemd-resolved: {}",
        if resolved { "running" } else { "not detected" }
    ));
    let Ok(text) = std::fs::read_to_string("/etc/resolv.conf") else {
        return;
    };
    let values = |key: &str| -> Vec<String> {
        text.lines()
            .filter_map(|l| l.trim().strip_prefix(key))
            .map(|rest| rest.trim().to_owned())
            .filter(|rest| !rest.is_empty())
            .collect()
    };
    let nameservers = values("nameserver");
    if !nameservers.is_empty() {
        lines.push(format!("nameservers: {}", nameservers.join(", ")));
    }
    let search = values("search");
    if !search.is_empty() {
        lines.push(format!("search domains: {}", search.join(", ")));
    }
}

#[cfg(not(target_os = "linux"))]
fn resolver_hints(_: &mut Vec<String>) {}

fn row<const N: usize>(cells: [&str; N]) -> Vec<String> {
    cells.map(str::to_owned).to_vec()
}

/// Left-aligned columns sized to their widest cell; the last column is not
/// padded.
fn print_table(rows: &[Vec<String>]) {
    let cols = rows.iter().map(Vec::len).max().unwrap_or(0);
    let widths: Vec<usize> = (0..cols)
        .map(|c| {
            rows.iter()
                .filter_map(|r| r.get(c))
                .map(|s| s.chars().count())
                .max()
                .unwrap_or(0)
        })
        .collect();
    for r in rows {
        let mut line = String::new();
        for (c, cell) in r.iter().enumerate() {
            line.push_str(cell);
            if c + 1 < r.len() {
                line.push_str(&" ".repeat(widths[c] - cell.chars().count() + 2));
            }
        }
        println!("{}", line.trim_end());
    }
}

fn foreground(server: Server, ids: Vec<String>) -> Result<()> {
    let backend = backend::platform()?;
    let stop = Arc::new(AtomicBool::new(false));
    let s = stop.clone();
    ctrlc::set_handler(move || s.store(true, Ordering::Relaxed))
        .context("installing the Ctrl-C handler")?;

    let workers: Vec<_> = ids
        .into_iter()
        .map(|id| {
            let (server, backend, stop) = (server.clone(), backend.clone(), stop.clone());
            thread::spawn(move || supervisor::keep_attached(&server, &id, &*backend, &stop, &|_| {}))
        })
        .collect();
    for w in workers {
        let _ = w.join();
    }
    Ok(())
}
