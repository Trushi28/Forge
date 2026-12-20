use std::time::{Duration, SystemTime};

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
    pub context: String,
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
        if let Some(dir) = dir {
            let path = format!("{dir}/profile.toml");
            if let Ok(content) = std::fs::read_to_string(&path) {
                for line in content.lines() {
                    let line = line.trim();
                    if line.starts_with('#') || line.is_empty() {
                        continue;
                    }
                    if let Some((key, val)) = line.split_once('=') {
                        let key = key.trim();
                        let val = val.trim().trim_matches('"');
                        match key {
                            "handle" => self.my_handle = val.to_string(),
                            "guild" | "name" => self.guild_name = val.to_string(),
                            "color" => self.my_color = val.to_string(),
                            "port" => match val.parse::<u16>() {
                                Ok(p) if p > 0 => self.port = p,
                                _ => eprintln!("forge-net: ignoring invalid port '{val}'"),
                            },
                            _ => {}
                        }
                    }
                }
                eprintln!(
                    "forge-net: loaded profile: {} in guild '{}'",
                    self.my_handle, self.guild_name
                );
            }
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
        };
        self.add_peer(peer);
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

    pub fn add_ping(&mut self, from: String, file: String, line: i32, context: String) {
        self.pending_pings.push(PingNotification {
            from,
            file,
            line,
            context,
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
}
