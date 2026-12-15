use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::Sender;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use eframe::egui::{self, Color32, RichText};
use farplug::ipc::DeviceState;
use farplug::paths::Paths;

use crate::instance::{self, Claim, Instance};
use crate::model::{self, Action, Model};
use crate::theme::{self, Palette};

pub fn run() -> eframe::Result {
    let instance = match instance::claim("window") {
        Claim::Elsewhere => return Ok(()),
        Claim::Here(i) => i,
    };
    // On macOS eframe makes the window icon the Dock icon, and with none given
    // it uses egui's logo. An empty icon is the one value it leaves alone, so
    // the Dock keeps the bundle's .icns with the margin Apple's grid expects.
    #[cfg(target_os = "macos")]
    let icon = egui::IconData::default();
    #[cfg(not(target_os = "macos"))]
    let icon = egui::IconData {
        rgba: include_bytes!("../assets/icon-64.rgba").to_vec(),
        width: 64,
        height: 64,
    };
    let options = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_title("farplug")
            .with_inner_size([780.0, 420.0])
            .with_min_inner_size([420.0, 240.0])
            .with_icon(icon),
        ..Default::default()
    };
    eframe::run_native(
        "farplug",
        options,
        Box::new(|cc| {
            let ctx = cc.egui_ctx.clone();
            let (model, actions) = model::spawn(Paths::default(), move || ctx.request_repaint());
            let raise = Arc::new(AtomicBool::new(false));
            let (r, ctx) = (raise.clone(), cc.egui_ctx.clone());
            if let Some(i) = &instance {
                i.serve(move || {
                    r.store(true, Ordering::Relaxed);
                    ctx.request_repaint();
                });
            }
            Ok(Box::new(Window {
                model,
                actions,
                new_server: String::new(),
                renaming: None,
                editing: None,
                raise,
                _instance: instance,
                theme: theme::Follower::new(&cc.egui_ctx),
                palette: Palette::default(),
            }))
        }),
    )
}

/// A device's local note and tags while they are being edited. They are
/// client-local: kept by the agent, never sent to the server.
struct NoteEditor {
    server: String,
    id: String,
    note: String,
    tags: String,
}

struct Window {
    model: Arc<Mutex<Model>>,
    actions: Sender<Action>,
    new_server: String,
    /// The server being renamed, and the name typed so far.
    renaming: Option<(String, String)>,
    /// The device whose note and tags are being edited, and the values typed.
    editing: Option<NoteEditor>,
    /// Set when another launch asked for this window.
    raise: Arc<AtomicBool>,
    _instance: Option<Instance>,
    theme: theme::Follower,
    palette: Palette,
}

impl eframe::App for Window {
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        if let Some(p) = self.theme.poll(ctx) {
            self.palette = p;
        }
        let palette = self.palette;
        if self.raise.swap(false, Ordering::Relaxed) {
            ctx.send_viewport_cmd(egui::ViewportCommand::Minimized(false));
            ctx.send_viewport_cmd(egui::ViewportCommand::Focus);
        }
        let model = self.model.clone();
        let m = model.lock().unwrap();

        egui::TopBottomPanel::bottom("status").show(ctx, |ui| {
            ui.horizontal_wrapped(|ui| match (&m.agent, &m.last_error) {
                (_, Some(e)) => {
                    ui.colored_label(ui.visuals().error_fg_color, e);
                }
                (Some(Err(e)), _) => {
                    ui.colored_label(ui.visuals().error_fg_color, e);
                }
                (None, _) => {
                    ui.label("Connecting to the agent…");
                }
                (Some(Ok(_)), _) => {
                    dot(ui, palette.green, true);
                    ui.label(
                        "Agent running. Attached devices stay attached when this window closes.",
                    );
                }
            });
        });

        egui::CentralPanel::default().show(ctx, |ui| {
            ui.horizontal(|ui| {
                let edit = ui.add(
                    egui::TextEdit::singleline(&mut self.new_server)
                        .hint_text("server, e.g. usbgw.local")
                        .desired_width(240.0),
                );
                let enter = edit.lost_focus() && ui.input(|i| i.key_pressed(egui::Key::Enter));
                if (ui.button("Add server").clicked() || enter)
                    && !self.new_server.trim().is_empty()
                {
                    let _ = self
                        .actions
                        .send(Action::AddServer(self.new_server.trim().to_owned()));
                    self.new_server.clear();
                }
            });
            #[cfg(any(target_os = "linux", target_os = "macos"))]
            self.discovered_servers(ui, &m);
            ui.separator();

            let servers = m.servers();
            if servers.is_empty() && matches!(m.agent, Some(Ok(_))) {
                ui.label("Add the server that exports your USB devices.");
            }
            egui::ScrollArea::both().show(ui, |ui| {
                for server in &servers {
                    self.server_section(ui, &m, server);
                    ui.add_space(8.0);
                }
            });
        });

        // The model thread repaints on changes; this keeps "retrying" fresh.
        ctx.request_repaint_after(Duration::from_secs(2));
    }
}

impl Window {
    /// The note and tags editor for the device being edited, if it is on this
    /// server.
    fn note_editor(&mut self, ui: &mut egui::Ui, server: &str) {
        if !self
            .editing
            .as_ref()
            .is_some_and(|e| e.server == server)
        {
            return;
        }
        let (mut save, mut cancel) = (false, false);
        let Some(e) = self.editing.as_mut() else {
            return;
        };
        egui::Frame::group(ui.style()).show(ui, |ui| {
            ui.horizontal(|ui| {
                ui.label("Note");
                ui.add(
                    egui::TextEdit::singleline(&mut e.note)
                        .desired_width(240.0)
                        .hint_text("e.g. Zigbee coordinator for HA"),
                );
            });
            ui.horizontal(|ui| {
                ui.label("Tags");
                ui.add(
                    egui::TextEdit::singleline(&mut e.tags)
                        .desired_width(240.0)
                        .hint_text("home lab, comma or space separated"),
                );
            });
            ui.horizontal(|ui| {
                save = ui.button("Save").clicked();
                cancel = ui.button("Cancel").clicked();
            });
        });
        if save {
            let e = self.editing.take().unwrap();
            let note = Some(e.note.trim().to_owned()).filter(|n| !n.is_empty());
            let tags: Vec<String> = e
                .tags
                .split(|c: char| c == ',' || c.is_whitespace())
                .filter(|t| !t.is_empty())
                .map(str::to_owned)
                .collect();
            let _ = self.actions.send(Action::SetNote {
                server: e.server.clone(),
                id: e.id.clone(),
                note,
            });
            let _ = self.actions.send(Action::SetTags {
                server: e.server,
                id: e.id,
                tags,
            });
        } else if cancel {
            self.editing = None;
        }
    }

    /// Servers announcing themselves over mDNS that are not added yet.
    #[cfg(any(target_os = "linux", target_os = "macos"))]
    fn discovered_servers(&mut self, ui: &mut egui::Ui, m: &Model) {
        let known = m.servers();
        let new: Vec<&farplug::discover::Found> = m
            .discovered
            .iter()
            .filter(|f| match farplug::Server::parse(&f.address()) {
                Ok(s) => !known.contains(&s.to_string()),
                Err(_) => false,
            })
            .collect();
        if new.is_empty() {
            return;
        }
        egui::CollapsingHeader::new(format!("Found on this network ({})", new.len()))
            .default_open(true)
            .show(ui, |ui| {
                for f in new {
                    ui.horizontal(|ui| {
                        match &f.version {
                            Some(v) => ui.label(format!("{} — {} (v{v})", f.name, f.address())),
                            None => ui.label(format!("{} — {}", f.name, f.address())),
                        };
                        if ui
                            .small_button("Add")
                            .on_hover_text("Show this server's devices")
                            .clicked()
                        {
                            let _ = self.actions.send(Action::AddServer(f.address()));
                        }
                    });
                }
            });
    }

    fn server_section(&mut self, ui: &mut egui::Ui, m: &Model, server: &str) {
        let editing = matches!(&self.renaming, Some((s, _)) if s == server);
        ui.horizontal(|ui| {
            if editing {
                let Some((_, text)) = self.renaming.as_mut() else {
                    return;
                };
                let edit = ui.add(
                    egui::TextEdit::singleline(text)
                        .hint_text("name, e.g. living-room-pi")
                        .desired_width(200.0),
                );
                let enter = edit.lost_focus() && ui.input(|i| i.key_pressed(egui::Key::Enter));
                let save = ui.button("Save").clicked() || enter;
                let cancel = ui.button("Cancel").clicked();
                if save {
                    let alias = Some(text.trim().to_owned()).filter(|a| !a.is_empty());
                    let _ = self.actions.send(Action::SetAlias {
                        server: server.to_owned(),
                        alias,
                    });
                }
                if save || cancel {
                    self.renaming = None;
                }
                return;
            }
            match m.alias(server) {
                Some(a) => {
                    ui.heading(a);
                    ui.weak(server);
                }
                None => {
                    ui.heading(server);
                }
            }
            if ui
                .small_button("Rename")
                .on_hover_text("Give this server a name")
                .clicked()
            {
                let current = m.alias(server).unwrap_or_default().to_owned();
                self.renaming = Some((server.to_owned(), current));
            }
            if ui
                .small_button("Remove")
                .on_hover_text("Forget this server and detach its devices")
                .clicked()
            {
                let _ = self.actions.send(Action::RemoveServer(server.to_owned()));
            }
        });
        self.note_editor(ui, server);
        match m.exported.get(server) {
            Some(Err(e)) => {
                ui.colored_label(self.palette.amber, format!("Cannot reach server: {e}"));
            }
            None => {
                ui.label("Loading…");
            }
            Some(Ok(_)) => {}
        }

        let rows = m.rows(server);
        if rows.is_empty() {
            if let Some(Ok(_)) = m.exported.get(server) {
                ui.label("This server exports no devices right now.");
            }
            return;
        }
        egui::Grid::new(server)
            .striped(true)
            .num_columns(6)
            .spacing([12.0, 6.0])
            .show(ui, |ui| {
                for row in rows {
                    let (filled, color, note) = match row.status {
                        Some(s) if s.state == DeviceState::Attached => {
                            let note = s.display_note();
                            (
                                true,
                                self.palette.green,
                                if note.is_empty() {
                                    "attached".into()
                                } else {
                                    note
                                },
                            )
                        }
                        Some(s) => {
                            let mut note = s.display_note();
                            if note.is_empty() {
                                note = "connecting".into();
                            }
                            if let (DeviceState::Retrying, Some(secs)) = (s.state, s.retry_in) {
                                if s.attempts > 0 {
                                    note.push_str(&format!(", attempt {}", s.attempts));
                                }
                                note.push_str(&format!(", next in {secs}s"));
                            }
                            (true, self.palette.amber, note)
                        }
                        None => {
                            let mut note = row.local_note().unwrap_or_default();
                            if let Some(busy) = row.used_elsewhere() {
                                if !note.is_empty() {
                                    note.push_str(" · ");
                                }
                                note.push_str(&busy);
                            }
                            (false, ui.visuals().weak_text_color(), note)
                        }
                    };
                    dot(ui, color, filled);
                    ui.label(RichText::new(row.id).strong());
                    ui.weak(row.description().unwrap_or_default());
                    match row.exported {
                        Some(d) => ui.label(format!(
                            "{:04x}:{:04x}  {}",
                            d.device.vendor_id, d.device.product_id, d.device.speed
                        )),
                        None => ui.weak("not exported now"),
                    };
                    ui.label(note);
                    let (label, action) = match row.status {
                        Some(_) => (
                            "Detach",
                            Action::Detach {
                                server: server.to_owned(),
                                id: row.id.to_owned(),
                            },
                        ),
                        None => (
                            "Attach",
                            Action::Attach {
                                server: server.to_owned(),
                                id: row.id.to_owned(),
                            },
                        ),
                    };
                    let busy = row.used_elsewhere().is_some();
                    ui.horizontal(|ui| {
                        let button = ui
                            .add_enabled(!busy, egui::Button::new(label))
                            .on_disabled_hover_text("Another client is using this device");
                        if button.clicked() {
                            let _ = self.actions.send(action);
                        }
                        if ui
                            .small_button("Note…")
                            .on_hover_text("Add a local note or tags")
                            .clicked()
                        {
                            let (note, tags) = match row.status {
                                Some(s) => (
                                    s.annotation.clone().unwrap_or_default(),
                                    s.tags.join(", "),
                                ),
                                None => match row.annotation {
                                    Some(a) => (
                                        a.note.clone().unwrap_or_default(),
                                        a.tags.join(", "),
                                    ),
                                    None => (String::new(), String::new()),
                                },
                            };
                            self.editing = Some(NoteEditor {
                                server: server.to_owned(),
                                id: row.id.to_owned(),
                                note,
                                tags,
                            });
                        }
                    });
                    ui.end_row();
                }
            });
    }
}

fn dot(ui: &mut egui::Ui, color: Color32, filled: bool) {
    let (rect, _) = ui.allocate_exact_size(egui::vec2(10.0, 10.0), egui::Sense::hover());
    if filled {
        ui.painter().circle_filled(rect.center(), 4.5, color);
    } else {
        ui.painter()
            .circle_stroke(rect.center(), 4.0, egui::Stroke::new(1.5_f32, color));
    }
}
