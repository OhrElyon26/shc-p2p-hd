//! Minimal two-screen egui GUI (Home / Session), per Phase 0 answer Q4.
use std::sync::Arc;

use crate::app::{App, Cmd, Quality, Role};

pub struct Gui {
    app: Arc<App>,
    join_id: String,
    session_name: String,
    lan: bool,
    copied_at: Option<std::time::Instant>,
    paste_hint: bool,
    display_name: String,
    first_run_name: bool,
    chat_input: String,
}

impl Gui {
    pub fn new(app: Arc<App>) -> Self {
        let lan = app.snapshot().lan_mode;
        let display_name = app.local_name_display();
        let first_run_name = display_name.starts_with("Player-");
        Self { app, join_id: String::new(), session_name: "Stronghold Crusader".into(), lan,
               copied_at: None, paste_hint: false, display_name, first_run_name,
               chat_input: String::new(),
        }
    }

    fn save_name(&mut self) {
        let name = self.display_name.trim().to_string();
        if name.is_empty() { return; }
        self.first_run_name = false;
        self.app.send_cmd(Cmd::SetDisplayName(name));
    }
}

impl eframe::App for Gui {
    fn ui(&mut self, ui: &mut egui::Ui, _frame: &mut eframe::Frame) {
        ui.ctx().request_repaint_after(std::time::Duration::from_millis(500));
        let s = self.app.snapshot();

        egui::Panel::top("top").show(ui, |ui| {
            ui.horizontal(|ui| {
                ui.heading("SHC-P2P");
                ui.separator();
                // Connection quality: Direct / Relayed / "not connected".
                let (q, color) = match s.quality {
                    Quality::Direct => ("Direct", egui::Color32::from_rgb(46, 160, 67)),
                    Quality::Relayed => ("Relayed", egui::Color32::from_rgb(210, 153, 34)),
                    Quality::Unknown => ("not connected", egui::Color32::GRAY),
                };
                ui.colored_label(color, format!("quality: {q}"));
                if s.rtt_ms > 0 { ui.label(format!("{} ms", s.rtt_ms)); }
                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    // Relay reachability: online to the relay, else not.
                    if s.relay_online {
                        ui.colored_label(egui::Color32::from_rgb(46, 160, 67), "relay: online");
                    } else {
                        ui.colored_label(egui::Color32::GRAY, "relay: connecting...");
                    }
                });
            });
        });

        egui::CentralPanel::default().show(ui, |ui| {
            match s.role {
                Role::Idle => self.home(ui, &s),
                _ => self.session(ui, &s),
            }
        });
    }
}

impl Gui {
    fn home(&mut self, ui: &mut egui::Ui, s: &crate::app::AppState) {
        self.app.set_chat_viewing(false);
        ui.add_space(8.0);
        ui.heading("Play Stronghold Crusader over the internet or LAN");
        ui.add_space(12.0);

        // Display name: first-run prompt, then an editable field.
        if self.first_run_name {
            ui.group(|ui| {
                ui.colored_label(egui::Color32::from_rgb(210, 153, 34),
                    "Welcome! Set the name other players will see:");
                ui.horizontal(|ui| {
                    ui.label("Name:");
                    let r = ui.add(egui::TextEdit::singleline(&mut self.display_name).desired_width(240.0));
                    // BUG-03: auto-save on Enter or focus loss, so Host/Join never
                    // carries a stale name just because Save was not clicked.
                    let done = r.lost_focus()
                        || (r.has_focus() && ui.input(|i| i.key_pressed(egui::Key::Enter)));
                    if done { self.save_name(); }
                    if ui.button("Save").clicked() { self.save_name(); }
                });
                ui.label(egui::RichText::new("You can change this anytime in the field below.").small());
            });
            ui.add_space(10.0);
        } else {
            ui.horizontal(|ui| {
                ui.label(egui::RichText::new("Name:").strong());
                let resp = ui.add(egui::TextEdit::singleline(&mut self.display_name).desired_width(200.0));
                if resp.changed() { self.first_run_name = false; }
                // BUG-8: the first-run prompt commits on Enter or focus loss;
                // this field only committed on the Save button, so typing a
                // name and clicking away silently discarded it.
                let done = resp.lost_focus()
                    || (resp.has_focus() && ui.input(|i| i.key_pressed(egui::Key::Enter)));
                if done { self.save_name(); }
                if ui.button("Save").clicked() { self.save_name(); }
            });
            ui.add_space(10.0);
        }

        ui.group(|ui| {
            ui.label(egui::RichText::new("Your endpoint ID").strong());
            ui.horizontal(|ui| {
                let mut id = s.endpoint_id.clone();
                // BUG-02: read-only, selectable text. An editable field that
                // discards every keystroke next frame looks broken.
                ui.add(egui::TextEdit::singleline(&mut id)
                    .desired_width(460.0)
                    .font(egui::TextStyle::Monospace)
                    .interactive(false));
                if ui.button("Copy").clicked() {
                    // Write the OS clipboard directly; egui's OutputCommand
                    // clipboard path can be dropped before the frame is flushed.
                    let _ = arboard::Clipboard::new()
                        .and_then(|mut cb| cb.set_text(s.endpoint_id.clone()));
                    self.copied_at = Some(std::time::Instant::now());
                }
                if self.copied_at.map(|t| t.elapsed().as_secs() < 2).unwrap_or(false) {
                    ui.colored_label(egui::Color32::from_rgb(46, 160, 67), "copied");
                }
            });
            ui.label(egui::RichText::new("Send this to your friend. It is public, like a phone number.").small());
        });

        ui.add_space(14.0);
        ui.columns(2, |cols| {
            cols[0].group(|ui| {
                ui.heading("Host");
                ui.label("Session name");
                ui.add(egui::TextEdit::singleline(&mut self.session_name).desired_width(f32::INFINITY));
                if ui.add_sized([160.0, 32.0], egui::Button::new("Host a game")).clicked() {
                    self.paste_hint = false;
                    self.app.send_cmd(Cmd::Host { name: self.session_name.clone() });
                }
                ui.label(egui::RichText::new("Start the game and create a session.").small());
            });
            cols[1].group(|ui| {
                ui.heading("Join");
                ui.label("Friend's endpoint ID");
                ui.horizontal(|ui| {
                    if ui.button("Paste").clicked() {
                        if let Ok(mut cb) = arboard::Clipboard::new() {
                            if let Ok(txt) = cb.get_text() {
                                self.join_id = txt.trim().to_string();
                            }
                        }
                    }
                    ui.label("Ctrl+V or use Paste");
                });
                ui.add(egui::TextEdit::singleline(&mut self.join_id).desired_width(f32::INFINITY));
                let id_trim = self.join_id.trim();
                // BUG-04: iroh endpoint IDs are 64 hex chars; catch typos before dialling.
                let id_ok = id_trim.is_empty()
                    || (id_trim.len() == 64 && id_trim.chars().all(|c| c.is_ascii_hexdigit()));
                if !id_trim.is_empty() && !id_ok {
                    ui.colored_label(egui::Color32::from_rgb(220, 80, 80),
                        format!("Invalid endpoint ID - must be 64 hex characters (you have {})", id_trim.len()));
                }
                ui.horizontal(|ui| {
                    if ui.add_sized([160.0, 32.0], egui::Button::new("Join a game")).clicked() {
                        if id_trim.is_empty() {
                            self.paste_hint = true;
                        } else if !id_ok {
                            self.paste_hint = false;
                        } else {
                            self.paste_hint = false;
                            self.app.send_cmd(Cmd::Join { endpoint: self.join_id.clone() });
                        }
                    }
                    if ui.checkbox(&mut self.lan, "LAN only").changed() {
                        self.app.send_cmd(Cmd::SetLan(self.lan));
                    }
                });
                if self.paste_hint {
                    ui.colored_label(egui::Color32::from_rgb(220, 80, 80),
                        "Paste your friend's endpoint ID first (Paste button or Ctrl+V).");
                }
                ui.label(egui::RichText::new("Then pick the session in the game's lobby.").small());
            });
        });

        ui.add_space(12.0);
        if s.chat_unread > 0 {
            ui.colored_label(egui::Color32::from_rgb(210, 153, 34),
                format!("{} unread chat message(s) - open the session screen to read", s.chat_unread));
        }
        ui.horizontal(|ui| {
            ui.label("Status:");
            ui.label(egui::RichText::new(&s.status).strong());
        });
        if let Some(err) = &s.error {
            ui.colored_label(egui::Color32::from_rgb(220, 80, 80), format!("Warning: {err}"));
            if ui.button("Retry").clicked() { self.app.send_cmd(Cmd::Retry); }
        }
        if let Some(warn) = &s.warning {
            ui.horizontal(|ui| {
                ui.colored_label(egui::Color32::from_rgb(210, 153, 34), format!("! {warn}"));
                if ui.button("Retry").clicked() { self.app.send_cmd(Cmd::Retry); }
            });
        }
        if !s.lan_sessions.is_empty() {
            ui.add_space(8.0);
            ui.heading("Games found on your LAN");
            for l in &s.lan_sessions {
                ui.label(format!("- {} - {} players", l.name, l.players));
            }
        }
        ui.add_space(8.0);
        ui.label(egui::RichText::new(
            "The game must be running with dplayx.dll beside its EXE. \
             Nothing needs administrator rights; delete the files to uninstall.").small());
    }

    fn session(&mut self, ui: &mut egui::Ui, s: &crate::app::AppState) {
        // Viewing the session screen clears the unread badge (messages are visible).
        self.app.set_chat_viewing(true);
        ui.add_space(6.0);
        ui.horizontal(|ui| {
            ui.heading(if s.role == Role::Host { "Hosting" } else { "In a session" });
            ui.separator();
            ui.label(&s.session_name);
        });
        ui.add_space(6.0);
        ui.label(&s.status);
        ui.add_space(10.0);
        if s.peers.is_empty() {
            ui.label("Waiting for players...");
        } else {
            egui::Grid::new("peers").striped(true).min_col_width(80.0).show(ui, |ui| {
                ui.label(egui::RichText::new("Player").strong());
                ui.label(egui::RichText::new("Version").strong());
                ui.label(egui::RichText::new("Connection").strong());
                ui.label(egui::RichText::new("RTT").strong());
                ui.end_row();
                for p in &s.peers {
                    ui.label(format!("#{} {}", p.index + 1, p.name));
                    // P0 #6: peer version; red when it differs from the host.
                    if p.version.is_empty() {
                        ui.weak("?");
                    } else if !s.host_version.is_empty() && p.version != s.host_version {
                        ui.colored_label(egui::Color32::from_rgb(220, 83, 83), &p.version)
                            .on_hover_text(format!("Version mismatch: host is {} - players on different versions may desync", s.host_version));
                    } else {
                        ui.label(&p.version);
                    }
                    match p.quality {
                        Quality::Direct => ui.colored_label(egui::Color32::from_rgb(46, 160, 67), "Direct"),
                        Quality::Relayed => ui.colored_label(egui::Color32::from_rgb(210, 153, 34), "Relayed"),
                        Quality::Unknown => ui.label("unknown"),
                    };
                    // P0 #3: "--" until the first latency sample arrives.
                    if p.rtt_ms > 0 { ui.label(format!("{} ms", p.rtt_ms)); } else { ui.label("--"); }
                    ui.end_row();
                }
            });
        }
        ui.add_space(12.0);
        // P0 #5: lobby chat. Visible while the session is open (game running).
        ui.separator();
        ui.horizontal(|ui| {
            ui.label(egui::RichText::new("Chat").strong());
            ui.weak("(times UTC)");
            if s.chat_suppressed > 0 {
                ui.colored_label(egui::Color32::from_rgb(220, 83, 83),
                    format!("{} message(s) dropped: you are chatting too fast", s.chat_suppressed));
            }
            if !s.chat_muted.is_empty() {
                ui.weak(format!("muted: {}", s.chat_muted.len()));
            }
            // Mute/unmute per player (local only).
            if !s.peers.is_empty() {
                ui.menu_button("Mute", |ui| {
                    for p in &s.peers {
                        let muted = s.chat_muted.contains(&p.index);
                        let label = format!("#{} {}", p.index + 1, p.name);
                        if ui.selectable_label(muted, label).clicked() {
                            self.app.send_cmd(Cmd::ToggleMute(p.index));
                        }
                    }
                });
            }
        });
        egui::ScrollArea::vertical().max_height(120.0).stick_to_bottom(true).show(ui, |ui| {
            if s.chat.is_empty() {
                ui.weak("No messages yet.");
            }
            for line in &s.chat {
                ui.horizontal_wrapped(|ui| {
                    ui.label(egui::RichText::new(hhmmss(line.ts_ms)).weak().monospace());
                    if s.chat_muted.contains(&line.from) {
                        ui.label(egui::RichText::new(format!("{}:", line.name)).italics());
                    } else {
                        ui.label(egui::RichText::new(format!("{}:", line.name)).strong());
                    }
                    ui.label(&line.text);
                });
            }
        });
        let resp = ui.add(
            egui::TextEdit::singleline(&mut self.chat_input)
                .hint_text("Type a message and press Enter")
                .desired_width(f32::INFINITY),
        );
        // BUG-06: lost_focus() && Enter is racy in egui (the focus loss can
        // land a frame late, so Enter sometimes does nothing). Check the key
        // while the field still has focus, then consume it.
        let enter = ui.input(|i| i.key_pressed(egui::Key::Enter));
        let send_now = (enter && resp.has_focus()) || ui.button("Send").clicked();
        if send_now && !self.chat_input.trim().is_empty() {
            self.app.send_cmd(Cmd::SendChat(self.chat_input.clone()));
            self.chat_input.clear();
        }
        if enter {
            // Keep the field focused so the next message does not need a click.
            resp.request_focus();
        }
        ui.horizontal(|ui| {
            // BUG-05: a single teardown action. "Back" duplicated "Leave session"
            // and gave the impression you could return home without ending it.
            if ui.add_sized([160.0, 32.0],
                    egui::Button::new("Leave session & return home")).clicked() {
                self.app.send_cmd(Cmd::Stop);
            }
            if ui.button("Retry").clicked() { self.app.send_cmd(Cmd::Retry); }
            if ui.button("Open logs folder").clicked() {
                // BUG-10: log_path is the .log *file*; passing it to explorer
                // launched the file's default handler instead of the folder.
                let p = std::path::Path::new(&s.log_path)
                    .parent()
                    .map(|d| d.to_path_buf())
                    .unwrap_or_else(|| std::path::PathBuf::from("."));
                let _ = std::process::Command::new("explorer").arg(p).spawn();
            }
        });
        if let Some(err) = &s.error {
            ui.colored_label(egui::Color32::from_rgb(220, 80, 80), format!("Warning: {err}"));
        }
        if let Some(warn) = &s.warning {
            ui.horizontal(|ui| {
                ui.colored_label(egui::Color32::from_rgb(210, 153, 34), format!("! {warn}"));
                if ui.button("Retry").clicked() { self.app.send_cmd(Cmd::Retry); }
            });
        }
        ui.add_space(10.0);
        ui.label(egui::RichText::new(
            "If the connection is Relayed, latency is a little higher but the game still works. \
             It switches to Direct automatically when your networks allow it.").small());
    }
}

/// Render an epoch-milliseconds timestamp as `HH:MM:SS` (UTC).
fn hhmmss(ts_ms: u64) -> String {
    let day = (ts_ms / 1000) % 86_400;
    format!("{:02}:{:02}:{:02}", day / 3600, (day % 3600) / 60, day % 60)
}

pub fn run(app: Arc<App>) -> eframe::Result<()> {
    let opts = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_inner_size([900.0, 620.0])
            .with_min_inner_size([720.0, 480.0])
            .with_title("SHC-P2P - Stronghold Crusader multiplayer"),
        ..Default::default()
    };
    eframe::run_native("SHC-P2P", opts, Box::new(move |_cc| Ok(Box::new(Gui::new(app)))))
}












