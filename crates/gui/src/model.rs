//! What the GUI shows, kept fresh by background threads so the UI thread
//! never blocks on the network or the agent.

use std::collections::BTreeMap;
use std::sync::mpsc::{self, RecvTimeoutError, Sender};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

use farplug::ipc::{self, DeviceAnnotation, DeviceState, DeviceStatus, Request, Status};
use farplug::paths::Paths;
#[cfg(not(target_os = "macos"))]
use farplug::Server;
use farplug_usbip::{DeviceInfo, ExportedDevice, ServerInfo};

const AGENT_POLL: Duration = Duration::from_secs(2);
const SERVER_POLL: Duration = Duration::from_secs(5);
const CHECK: Duration = Duration::from_millis(200);

#[derive(Default)]
pub struct Model {
    /// The agent's view, or why it could not be reached.
    pub agent: Option<Result<Status, String>>,
    /// Per server: what it exports, or why it could not be listed.
    pub exported: BTreeMap<String, Result<Vec<ExportedDevice>, String>>,
    /// Per server: labels and usage; missing for servers older than 0.3.2.
    pub info: BTreeMap<String, ServerInfo>,
    /// Servers announcing themselves on the local network.
    #[cfg(any(target_os = "linux", target_os = "macos"))]
    pub discovered: Vec<farplug::discover::Found>,
    /// The state each device was in on the previous poll, to notice changes
    /// worth telling the user about.
    states: BTreeMap<(String, String), DeviceState>,
    pub last_error: Option<String>,
}

pub enum Action {
    Attach {
        server: String,
        id: String,
    },
    Detach {
        server: String,
        id: String,
    },
    AddServer(String),
    RemoveServer(String),
    SetAlias {
        server: String,
        alias: Option<String>,
    },
    SetNote {
        server: String,
        id: String,
        note: Option<String>,
    },
    SetTags {
        server: String,
        id: String,
        tags: Vec<String>,
    },
}

/// One line of a server's device table.
pub struct Row<'a> {
    pub id: &'a str,
    pub exported: Option<&'a ExportedDevice>,
    pub status: Option<&'a DeviceStatus>,
    pub info: Option<&'a DeviceInfo>,
    /// The local note and tags, if the agent has any for this device.
    pub annotation: Option<&'a DeviceAnnotation>,
}

impl Row<'_> {
    /// The local note and tags as one line, attached or not.
    pub fn local_note(&self) -> Option<String> {
        self.annotation
            .map(DeviceAnnotation::display)
            .filter(|s| !s.is_empty())
    }

    /// The label from the server's config, if it sets one.
    #[cfg(any(target_os = "linux", windows, target_os = "macos"))]
    pub fn label(&self) -> Option<&str> {
        self.info?.label.as_deref()
    }

    /// The label, or the device's own name.
    pub fn description(&self) -> Option<&str> {
        let i = self.info?;
        i.label
            .as_deref()
            .or(Some(&i.description))
            .filter(|d| !d.is_empty())
    }

    /// Who else holds the device, when this machine does not.
    pub fn used_elsewhere(&self) -> Option<String> {
        match (self.status, self.info) {
            (None, Some(i)) if i.in_use => Some(match &i.used_by {
                Some(by) => format!("in use by {by}"),
                None => "in use by another client".into(),
            }),
            _ => None,
        }
    }
}

impl Model {
    pub fn alias(&self, server: &str) -> Option<&str> {
        match &self.agent {
            Some(Ok(s)) => s.aliases.get(server).map(String::as_str),
            _ => None,
        }
    }

    pub fn servers(&self) -> Vec<String> {
        match &self.agent {
            Some(Ok(s)) => s.servers.clone(),
            _ => Vec::new(),
        }
    }

    /// Devices the server exports, plus ones the agent is trying to attach
    /// that the server does not list right now (unplugged, or the server is
    /// down).
    pub fn rows(&self, server: &str) -> Vec<Row<'_>> {
        let statuses: Vec<&DeviceStatus> = match &self.agent {
            Some(Ok(s)) => s.devices.iter().filter(|d| d.server == server).collect(),
            _ => Vec::new(),
        };
        let annotations: Vec<&DeviceAnnotation> = match &self.agent {
            Some(Ok(s)) => s.annotations.iter().filter(|a| a.server == server).collect(),
            _ => Vec::new(),
        };
        let annotation = |id: &str| annotations.iter().copied().find(|a| a.id == id);
        let mut rows: Vec<Row> = match self.exported.get(server) {
            Some(Ok(devs)) => devs
                .iter()
                .map(|d| Row {
                    id: &d.device.busid,
                    exported: Some(d),
                    status: statuses.iter().copied().find(|s| s.id == d.device.busid),
                    info: None,
                    annotation: annotation(&d.device.busid),
                })
                .collect(),
            _ => Vec::new(),
        };
        for s in statuses {
            if !rows.iter().any(|r| r.id == s.id) {
                rows.push(Row {
                    id: &s.id,
                    exported: None,
                    status: Some(s),
                    info: None,
                    annotation: annotation(&s.id),
                });
            }
        }
        if let Some(info) = self.info.get(server) {
            for r in &mut rows {
                r.info = info.devices.iter().find(|i| i.id == r.id);
            }
        }
        rows.sort_by(|a, b| a.id.cmp(b.id));
        rows
    }
}

type Fetched = (Result<Vec<ExportedDevice>, String>, Option<ServerInfo>);

/// macOS lets only programs it has granted Local Network access reach the
/// LAN, and the root agent is exempt, so ask the agent there.
#[cfg(target_os = "macos")]
fn fetch(paths: &Paths, server: &str) -> Fetched {
    match ipc::exports(paths, server) {
        Ok(e) => (Ok(e.devices), e.info),
        Err(e) => (Err(format!("{e:#}")), None),
    }
}

#[cfg(not(target_os = "macos"))]
fn fetch(_: &Paths, server: &str) -> Fetched {
    let server = Server::parse(server);
    let devices = server
        .as_ref()
        .map_err(|e| format!("{e:#}"))
        .and_then(|sv| sv.devices().map_err(|e| format!("{e:#}")));
    let info = match (&server, &devices) {
        (Ok(sv), Ok(_)) => sv.info().ok(),
        _ => None,
    };
    (devices, info)
}

/// The host `ssh` would use, so the root agent never sees an alias that only
/// exists in the user's `~/.ssh/config`.
fn canonical(server: String) -> String {
    match farplug::Server::parse(&server) {
        Ok(s) => s.canonical().map(|c| c.to_string()).unwrap_or(server),
        Err(_) => server,
    }
}

/// Starts the background threads; `repaint` is called whenever the model
/// changes.
pub fn spawn(
    paths: Paths,
    repaint: impl Fn() + Send + Sync + 'static,
) -> (Arc<Mutex<Model>>, Sender<Action>) {
    let model = Arc::new(Mutex::new(Model::default()));
    let repaint = Arc::new(repaint);
    let (tx, rx) = mpsc::channel::<Action>();

    let agent_paths = paths.clone();
    let (m, r) = (model.clone(), repaint.clone());
    thread::spawn(move || {
        let paths = agent_paths;
        let mut action = None;
        loop {
            crate::launch::ensure_agent(&paths);
            let req = match action.take() {
                None => Request::Status,
                // Every action but AddServer names a server from the agent's
                // saved list, which the agent matches as saved. Rewriting one
                // saved before ssh-config lookups existed would match nothing.
                Some(Action::Attach { server, id }) => Request::Attach {
                    server,
                    devices: vec![id],
                },
                Some(Action::Detach { server, id }) => Request::Detach {
                    server: Some(server),
                    devices: vec![id],
                },
                Some(Action::AddServer(server)) => Request::AddServer {
                    server: canonical(server),
                },
                Some(Action::RemoveServer(server)) => Request::RemoveServer { server },
                Some(Action::SetAlias { server, alias }) => Request::SetAlias { server, alias },
                Some(Action::SetNote { server, id, note }) => Request::SetNote {
                    server: Some(server),
                    device: id,
                    note,
                },
                Some(Action::SetTags { server, id, tags }) => Request::SetTags {
                    server: Some(server),
                    device: id,
                    tags,
                },
            };
            let is_action = req != Request::Status;
            let result = ipc::call(&paths, req);
            let mut notices: Vec<(String, String)> = Vec::new();
            {
                let mut m = m.lock().unwrap();
                match result {
                    Ok(s) => {
                        for d in &s.devices {
                            let key = (d.server.clone(), d.id.clone());
                            let who = s
                                .aliases
                                .get(&d.server)
                                .cloned()
                                .unwrap_or_else(|| d.server.clone());
                            match (m.states.get(&key), d.state) {
                                (
                                    Some(DeviceState::Retrying | DeviceState::Connecting),
                                    DeviceState::Attached,
                                ) => notices.push((
                                    format!("{} attached", d.id),
                                    format!("from {who}"),
                                )),
                                (Some(DeviceState::Attached), DeviceState::Retrying) => {
                                    notices.push((
                                        format!("{} disconnected", d.id),
                                        format!("from {who}; reconnecting"),
                                    ))
                                }
                                _ => {}
                            }
                        }
                        m.states = s
                            .devices
                            .iter()
                            .map(|d| ((d.server.clone(), d.id.clone()), d.state))
                            .collect();
                        m.agent = Some(Ok(s));
                        if is_action {
                            m.last_error = None;
                        }
                    }
                    Err(e) if is_action => m.last_error = Some(format!("{e:#}")),
                    Err(e) => m.agent = Some(Err(format!("{e:#}"))),
                }
            }
            r();
            for (summary, body) in notices {
                crate::notify::send(&summary, &body);
            }
            action = match rx.recv_timeout(AGENT_POLL) {
                Ok(a) => Some(a),
                Err(RecvTimeoutError::Timeout) => None,
                Err(RecvTimeoutError::Disconnected) => return,
            };
        }
    });

    #[cfg(any(target_os = "linux", target_os = "macos"))]
    {
        let (m, r) = (model.clone(), repaint.clone());
        let paths = paths.clone();
        thread::spawn(move || loop {
            match farplug::discover::find(&paths, Duration::from_secs(5)) {
                Ok(found) => {
                    let changed = {
                        let mut m = m.lock().unwrap();
                        let changed = m.discovered != found;
                        m.discovered = found;
                        changed
                    };
                    if changed {
                        r();
                    }
                }
                Err(_) => thread::sleep(Duration::from_secs(30)),
            }
        });
    }

    let (m, r) = (model.clone(), repaint);
    thread::spawn(move || {
        let mut fetched: Option<(Vec<String>, Instant)> = None;
        loop {
            let servers = m.lock().unwrap().servers();
            // Fetch right away when the agent reports a new set of servers, such
            // as just after opening, instead of waiting out the poll interval.
            let due = fetched
                .as_ref()
                .is_none_or(|(prev, at)| *prev != servers || at.elapsed() >= SERVER_POLL);
            if !due {
                thread::sleep(CHECK);
                continue;
            }
            fetched = Some((servers.clone(), Instant::now()));
            let fetches: Vec<_> = servers
                .into_iter()
                .map(|s| {
                    let paths = paths.clone();
                    thread::spawn(move || {
                        let (devices, info) = fetch(&paths, &s);
                        (s, devices, info)
                    })
                })
                .collect();
            let mut exported = BTreeMap::new();
            let mut info = BTreeMap::new();
            for (s, devices, i) in fetches.into_iter().filter_map(|h| h.join().ok()) {
                if let Some(i) = i {
                    info.insert(s.clone(), i);
                }
                exported.insert(s, devices);
            }
            let mut model = m.lock().unwrap();
            model.exported = exported;
            model.info = info;
            drop(model);
            r();
        }
    });

    (model, tx)
}

#[cfg(test)]
mod tests {
    use super::*;
    use farplug::ipc::DeviceState;
    use farplug_usbip::{Speed, UsbDevice};

    fn exported(id: &str) -> ExportedDevice {
        ExportedDevice {
            device: UsbDevice {
                path: String::new(),
                busid: id.into(),
                busnum: 1,
                devnum: 2,
                speed: Speed::Full,
                vendor_id: 0x10c4,
                product_id: 0xea60,
                bcd_device: 0,
                class: 0,
                subclass: 0,
                protocol: 0,
                configuration_value: 1,
                num_configurations: 1,
                num_interfaces: 0,
            },
            interfaces: vec![],
        }
    }

    #[test]
    #[allow(clippy::field_reassign_with_default)]
    fn rows_merge_exported_and_attached() {
        let mut m = Model::default();
        m.agent = Some(Ok(Status {
            servers: vec!["gw:3240".into()],
            aliases: Default::default(),
            devices: vec![
                DeviceStatus {
                    server: "gw:3240".into(),
                    id: "zigbee".into(),
                    state: DeviceState::Attached,
                    port: Some(1),
                    note: None,
                    ..Default::default()
                },
                DeviceStatus {
                    server: "gw:3240".into(),
                    id: "gone".into(),
                    state: DeviceState::Retrying,
                    port: None,
                    note: Some("no such device".into()),
                    ..Default::default()
                },
            ],
            ..Default::default()
        }));
        m.exported.insert(
            "gw:3240".into(),
            Ok(vec![exported("zwave"), exported("zigbee")]),
        );

        let rows = m.rows("gw:3240");
        let ids: Vec<&str> = rows.iter().map(|r| r.id).collect();
        assert_eq!(ids, ["gone", "zigbee", "zwave"]);
        assert!(rows[0].exported.is_none() && rows[0].status.is_some());
        assert!(rows[1].exported.is_some() && rows[1].status.is_some());
        assert!(rows[2].exported.is_some() && rows[2].status.is_none());
    }
}
