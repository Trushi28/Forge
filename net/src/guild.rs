use serde::{Deserialize, Serialize};
use std::time::{Duration, SystemTime};

/// Size limits for what a ping may carry. A peer's values are cut to these
/// before they reach the editor.
pub const PING_MAX_FILE: usize = 512;
pub const PING_MAX_BRANCH: usize = 128;
pub const PING_MAX_CONTEXT: usize = 2048;
pub const PING_MAX_CONTEXT_LINES: usize = 5;
pub const PING_MAX_DIAG: usize = 512;

/// What a ping carries besides the file and line: the lines around it, the
/// sender's branch and the problems the language server reports there. Every
/// field is optional on the wire, so older peers still interoperate.
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct PingDetail {
    #[serde(default)]
    pub branch: String,
    /// Up to five lines, joined with '\n'
    #[serde(default)]
    pub context: String,
    /// 1-based line number of the first context line
    #[serde(default)]
    pub context_start: i32,
    #[serde(default)]
    pub diag: String,
}

/// Cut `s` to at most `max` bytes without splitting a character.
pub fn truncate_utf8(s: &mut String, max: usize) {
    if s.len() <= max {
        return;
    }
    let mut end = max;
    while !s.is_char_boundary(end) {
        end -= 1;
    }
    s.truncate(end);
}

impl PingDetail {
    /// Apply the size limits (bytes, and at most five context lines).
    pub fn capped(mut self) -> Self {
        truncate_utf8(&mut self.branch, PING_MAX_BRANCH);
        truncate_utf8(&mut self.diag, PING_MAX_DIAG);
        if let Some((cut, _)) = self.context.match_indices('\n').nth(PING_MAX_CONTEXT_LINES - 1) {
            self.context.truncate(cut);
        }
        truncate_utf8(&mut self.context, PING_MAX_CONTEXT);
        if self.context_start < 0 {
            self.context_start = 0;
        }
        self
    }
}

/// Represents a peer on the network
#[derive(Debug, Clone)]
pub struct GuildPeer {
    pub handle: String,
    pub name: String,
    pub color: String,
    pub addr: String,
    pub last_seen: SystemTime,
    pub current_file: String,
    /// Heard from (an authenticated message) within the expiry window
    pub online: bool,
    pub last_heard: SystemTime,
    /// Their editor has had no keypress for a while (from their presence)
    pub away: bool,
}

/// Chat message
#[derive(Debug, Clone)]
pub struct ChatMessage {
    pub from: String,
    pub text: String,
    pub timestamp: SystemTime,
    pub is_dm: bool,
}

/// Ping notification
#[derive(Debug, Clone)]
pub struct PingNotification {
    pub from: String,
    pub file: String,
    pub line: i32,
    pub detail: PingDetail,
    pub timestamp: SystemTime,
}

/// A shared file entry
#[derive(Debug, Clone)]
pub struct SharedFileEntry {
    pub name: String,
    pub from: String,
    pub size: usize,
    pub timestamp: SystemTime,
}

/// Guild state: peers, chat, pings, shared files, and configuration
pub struct GuildState {
    pub guild_name: String,
    pub my_handle: String,
    pub my_color: String,
    pub peers: Vec<GuildPeer>,
    pub chat_history: Vec<ChatMessage>,
    pub pending_pings: Vec<PingNotification>,
    pub shared_files: Vec<SharedFileEntry>,
    pub port: u16,
    /// Announce ourselves over mDNS ([guild] announce_lan in config.toml)
    pub announce_lan: bool,
    /// Our own editor reports no keypress for a while
    pub my_away: bool,
}

impl Default for GuildState {
    fn default() -> Self {
        Self::new()
    }
}

impl GuildState {
    pub fn new() -> Self {
        GuildState {
            guild_name: String::new(),
            my_handle: "anon".to_string(),
            my_color: "cyan".to_string(),
            peers: Vec::new(),
            chat_history: Vec::new(),
            pending_pings: Vec::new(),
            shared_files: Vec::new(),
            port: 9876,
            announce_lan: true,
            my_away: false,
        }
    }

    /// Load configuration from profile.toml
    pub fn load_config(&mut self) {
        // Same config directory as the control socket: $XDG_CONFIG_HOME/forge
        // when it is absolute, else ~/.config/forge.
        let dir = match std::env::var("XDG_CONFIG_HOME") {
            Ok(x) if x.starts_with('/') => Some(format!("{x}/forge")),
            _ => std::env::var("HOME").ok().map(|h| format!("{h}/.config/forge")),
        };
        let Some(dir) = dir else { return };
        // The editor's config.toml may turn off the LAN announcement
        // ([guild] announce_lan = false); profile.toml is read second and wins.
        if let Ok(content) = std::fs::read_to_string(format!("{dir}/config.toml")) {
            self.apply_config_toml(&content);
        }
        if let Ok(content) = std::fs::read_to_string(format!("{dir}/profile.toml")) {
            self.apply_profile(&content);
            eprintln!(
                "forge-net: loaded profile: {} in guild '{}'",
                self.my_handle, self.guild_name
            );
        }
    }

    /// Keys of profile.toml (no sections).
    pub fn apply_profile(&mut self, content: &str) {
        for (key, val) in toml_pairs(content, None) {
            match key.as_str() {
                "handle" => self.my_handle = val,
                "guild" | "name" => self.guild_name = val,
                "color" => self.my_color = val,
                "port" => match val.parse::<u16>() {
                    Ok(p) if p > 0 => self.port = p,
                    _ => eprintln!("forge-net: ignoring invalid port '{val}'"),
                },
                "announce_lan" => self.apply_announce(&val),
                _ => {}
            }
        }
    }

    /// The editor's config.toml: only `[guild] announce_lan` concerns forge-net.
    pub fn apply_config_toml(&mut self, content: &str) {
        for (key, val) in toml_pairs(content, Some("guild")) {
            if key == "announce_lan" {
                self.apply_announce(&val);
            }
        }
    }

    fn apply_announce(&mut self, val: &str) {
        match val {
            "true" => self.announce_lan = true,
            "false" => self.announce_lan = false,
            _ => eprintln!("forge-net: ignoring invalid announce_lan '{val}'"),
        }
    }

    pub fn add_peer(&mut self, peer: GuildPeer) {
        // Update if existing, add if new
        if let Some(existing) = self.peers.iter_mut().find(|p| p.handle == peer.handle) {
            if !peer.addr.is_empty() {
                existing.addr = peer.addr;
            }
            existing.last_seen = peer.last_seen;
            if !peer.current_file.is_empty() {
                existing.current_file = peer.current_file;
            }
        } else {
            self.peers.push(peer);
        }
    }

    pub fn add_or_update_peer(
        &mut self,
        handle: String,
        guild_name: String,
        addr: String,
        current_file: String,
    ) {
        let peer = GuildPeer {
            handle,
            name: guild_name,
            color: "cyan".to_string(),
            addr,
            last_seen: SystemTime::now(),
            current_file,
            online: false,
            last_heard: SystemTime::UNIX_EPOCH,
            away: false,
        };
        self.add_peer(peer);
    }

    /// Record a peer's away flag; true if it changed.
    pub fn set_peer_away(&mut self, handle: &str, away: bool) -> bool {
        match self.peers.iter_mut().find(|p| p.handle == handle) {
            Some(p) if p.away != away => {
                p.away = away;
                true
            }
            _ => false,
        }
    }

    pub fn remove_peer(&mut self, handle: &str) {
        self.peers.retain(|p| p.handle != handle);
    }

    pub fn find_peer(&self, handle: &str) -> Option<&GuildPeer> {
        self.peers.iter().find(|p| p.handle == handle)
    }

    pub fn add_chat_message(&mut self, from: String, text: String) {
        self.push_chat(from, text, false);
    }

    pub fn add_dm(&mut self, from: String, text: String) {
        self.push_chat(from, text, true);
    }

    fn push_chat(&mut self, from: String, text: String, is_dm: bool) {
        self.chat_history.push(ChatMessage {
            from,
            text,
            timestamp: SystemTime::now(),
            is_dm,
        });
        // Keep only the last 1000 messages
        if self.chat_history.len() > 1000 {
            self.chat_history.drain(0..self.chat_history.len() - 1000);
        }
    }

    /// The last `n` chat messages and DMs, oldest first.
    pub fn recent_chat(&self, n: usize) -> &[ChatMessage] {
        let start = self.chat_history.len().saturating_sub(n);
        &self.chat_history[start..]
    }

    /// Record an authenticated message from a known peer. Returns true when
    /// the peer was not online before (so the editor can say it came online).
    pub fn mark_heard(&mut self, handle: &str) -> bool {
        match self.peers.iter_mut().find(|p| p.handle == handle) {
            Some(peer) => {
                peer.last_heard = SystemTime::now();
                peer.last_seen = peer.last_heard;
                let was_online = peer.online;
                peer.online = true;
                !was_online
            }
            None => false,
        }
    }

    /// Mark online peers not heard from within `after` as offline and return
    /// their handles.
    pub fn expire(&mut self, after: Duration) -> Vec<String> {
        let now = SystemTime::now();
        let mut gone = Vec::new();
        for peer in self.peers.iter_mut().filter(|p| p.online) {
            let silent = now.duration_since(peer.last_heard).unwrap_or_default();
            if silent > after {
                peer.online = false;
                gone.push(peer.handle.clone());
            }
        }
        gone
    }

    pub fn add_ping(&mut self, from: String, file: String, line: i32, detail: PingDetail) {
        // Only the latest pings are kept; nothing else bounds this list.
        if self.pending_pings.len() >= 50 {
            self.pending_pings.remove(0);
        }
        self.pending_pings.push(PingNotification {
            from,
            file,
            line,
            detail,
            timestamp: SystemTime::now(),
        });
    }

    pub fn pop_ping(&mut self) -> Option<PingNotification> {
        if self.pending_pings.is_empty() {
            None
        } else {
            Some(self.pending_pings.remove(0))
        }
    }

    pub fn add_shared_file(&mut self, name: String, from: String, size: usize) {
        // Remove existing with same name from same user
        self.shared_files
            .retain(|f| !(f.name == name && f.from == from));

        self.shared_files.push(SharedFileEntry {
            name,
            from,
            size,
            timestamp: SystemTime::now(),
        });
    }

    pub fn remove_shared_file(&mut self, name: &str, from: &str) {
        self.shared_files
            .retain(|f| !(f.name == name && f.from == from));
    }

    pub fn peer_count(&self) -> usize {
        self.peers.len()
    }

    pub fn online_peers(&self) -> Vec<&GuildPeer> {
        self.peers.iter().filter(|p| p.online).collect()
    }
}

/// `key = value` pairs of a flat TOML file, or of one `[section]` of it.
/// Quotes and trailing comments around simple values are removed.
fn toml_pairs(content: &str, section: Option<&str>) -> Vec<(String, String)> {
    let mut out = Vec::new();
    let mut current: Option<String> = None;
    for line in content.lines() {
        let line = line.trim();
        if line.starts_with('#') || line.is_empty() {
            continue;
        }
        if line.starts_with('[') {
            current = Some(line.trim_matches(|c| c == '[' || c == ']').trim().to_string());
            continue;
        }
        if current.as_deref() != section {
            continue;
        }
        if let Some((key, val)) = line.split_once('=') {
            let mut val = val.trim();
            if let Some(rest) = val.strip_prefix('"') {
                val = rest.split('"').next().unwrap_or("");
            } else if let Some((v, _comment)) = val.split_once(" #") {
                // `color = #ff0000` is a value, `port = 9876 # mine` has a comment
                val = v.trim();
            }
            out.push((key.trim().to_string(), val.to_string()));
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn peers_come_online_and_expire() {
        let mut gs = GuildState::new();
        gs.add_or_update_peer("ann".into(), "g".into(), "1.2.3.4:9876".into(), String::new());
        assert!(gs.online_peers().is_empty(), "discovery alone is not online");
        assert!(gs.mark_heard("ann"), "first message brings the peer online");
        assert!(!gs.mark_heard("ann"), "later messages do not repeat it");
        assert!(!gs.mark_heard("nobody"));
        assert!(gs.expire(Duration::from_secs(60)).is_empty());
        gs.peers[0].last_heard = SystemTime::now() - Duration::from_secs(120);
        assert_eq!(gs.expire(Duration::from_secs(60)), vec!["ann".to_string()]);
        assert!(gs.expire(Duration::from_secs(60)).is_empty(), "reported once");
        assert!(gs.mark_heard("ann"), "back online");
    }

    #[test]
    fn chat_history_is_capped_and_recent_is_oldest_first() {
        let mut gs = GuildState::new();
        for i in 0..1005 {
            gs.add_chat_message("ann".into(), format!("m{i}"));
        }
        gs.add_dm("bob".into(), "secret".into());
        assert_eq!(gs.chat_history.len(), 1000);
        let recent = gs.recent_chat(2);
        assert_eq!(recent[0].text, "m1004");
        assert!(recent[1].is_dm && recent[1].text == "secret");
    }

    #[test]
    fn ping_detail_is_optional_on_the_wire() {
        use crate::peer::PeerMsg;
        // A peer running an older version sends no detail fields.
        let old = r#"{"type":"PING","from":"ann","file":"a.c","line":4}"#;
        match serde_json::from_str::<PeerMsg>(old).unwrap() {
            PeerMsg::Ping { file, line, detail, .. } => {
                assert_eq!((file.as_str(), line), ("a.c", 4));
                assert_eq!(detail, PingDetail::default());
            }
            _ => panic!("not a ping"),
        }
        let msg = PeerMsg::Ping {
            from: "ann".into(),
            file: "src/a.c".into(),
            line: 7,
            detail: PingDetail {
                branch: "main".into(),
                context: "a\nb\nc".into(),
                context_start: 5,
                diag: "error: x".into(),
            },
        };
        let json = serde_json::to_string(&msg).unwrap();
        assert!(json.contains(r#""branch":"main""#), "fields sit beside file and line: {json}");
        match serde_json::from_str::<PeerMsg>(&json).unwrap() {
            PeerMsg::Ping { detail, .. } => {
                assert_eq!(detail.context, "a\nb\nc");
                assert_eq!(detail.context_start, 5);
            }
            _ => panic!("not a ping"),
        }
    }

    #[test]
    fn ping_detail_is_capped() {
        let d = PingDetail {
            branch: "é".repeat(200),
            context: (1..=9).map(|i| format!("line {i}")).collect::<Vec<_>>().join("\n"),
            context_start: -3,
            diag: "x".repeat(5000),
        }
        .capped();
        assert!(d.branch.len() <= PING_MAX_BRANCH && d.branch.chars().all(|c| c == 'é'));
        assert_eq!(d.context.lines().count(), PING_MAX_CONTEXT_LINES);
        assert!(d.context.ends_with("line 5"));
        assert_eq!(d.context_start, 0);
        assert_eq!(d.diag.len(), PING_MAX_DIAG);

        let mut s = String::from("aé");
        truncate_utf8(&mut s, 2); // would split the é
        assert_eq!(s, "a");
    }

    #[test]
    fn ping_list_is_bounded() {
        let mut gs = GuildState::new();
        for i in 0..80 {
            gs.add_ping("ann".into(), format!("f{i}"), i, PingDetail::default());
        }
        assert_eq!(gs.pending_pings.len(), 50);
        assert_eq!(gs.pending_pings[0].file, "f30");
    }

    #[test]
    fn config_files_are_read() {
        let mut gs = GuildState::new();
        assert!(gs.announce_lan);
        gs.apply_config_toml(
            "[editor]\nannounce_lan = true\n[guild]\nhandle = \"x\"\nannounce_lan = false # quiet\n[lsp]\n",
        );
        assert!(!gs.announce_lan, "[guild] announce_lan = false turns it off");
        assert_eq!(gs.my_handle, GuildState::new().my_handle, "config.toml does not set the handle");
        gs.apply_profile("handle = \"ann\"\ncolor = #ff0000\nport = 9100 # mine\nannounce_lan = true\n");
        assert_eq!(gs.my_handle, "ann");
        assert_eq!(gs.my_color, "#ff0000");
        assert_eq!(gs.port, 9100);
        assert!(gs.announce_lan);
    }

    #[test]
    fn away_is_tracked_per_peer() {
        use crate::peer::PeerMsg;
        let mut gs = GuildState::new();
        gs.add_or_update_peer("ann".into(), "g".into(), String::new(), String::new());
        assert!(!gs.set_peer_away("ann", false), "already not away");
        assert!(gs.set_peer_away("ann", true));
        assert!(gs.find_peer("ann").unwrap().away);
        assert!(!gs.set_peer_away("ann", true), "no change, no event");
        assert!(!gs.set_peer_away("nobody", true));
        // Re-adding the peer from a presence message keeps the flag until told.
        gs.add_or_update_peer("ann".into(), "g".into(), String::new(), String::new());
        assert!(gs.find_peer("ann").unwrap().away);
        // Older peers send no "away" field.
        let old = r#"{"type":"PRESENCE","from":"bob","guild":"g","file":""}"#;
        match serde_json::from_str::<PeerMsg>(old).unwrap() {
            PeerMsg::Presence { away, .. } => assert!(!away),
            _ => panic!("not presence"),
        }
    }
}
