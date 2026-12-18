//! Collab session management — initiate, accept, and manage
//! collaborative editing sessions between peers.

use crate::crdt::{CollabDoc, CrdtOp};
use crate::guild::GuildPeer;
use std::collections::HashMap;

/// State of a collab session
#[derive(Debug, Clone, PartialEq)]
pub enum SessionState {
    Pending, // Invitation sent, waiting for response
    Active,  // Both peers are actively editing
    Closed,  // Session has ended
}

/// A collab session between two peers editing the same file
pub struct CollabSession {
    pub id: u64,
    pub file: String,
    pub peer_handle: String,
    pub peer_addr: String,
    pub state: SessionState,
    pub agent_id: u32,
    doc: CollabDoc,
}

impl CollabSession {
    /// Create a new session as the initiator
    pub fn new_as_initiator(id: u64, file: &str, peer: &GuildPeer, initial_text: &str) -> Self {
        CollabSession {
            id,
            file: file.to_string(),
            peer_handle: peer.handle.clone(),
            peer_addr: peer.addr.clone(),
            state: SessionState::Pending,
            agent_id: 1, // initiator is always agent 1
            doc: CollabDoc::from_text(1, initial_text),
        }
    }

    /// Create a new session as the responder
    pub fn new_as_responder(id: u64, file: &str, peer: &GuildPeer, initial_text: &str) -> Self {
        CollabSession {
            id,
            file: file.to_string(),
            peer_handle: peer.handle.clone(),
            peer_addr: peer.addr.clone(),
            state: SessionState::Pending, // becomes Active when the user accepts
            agent_id: 2, // responder is always agent 2
            doc: CollabDoc::from_text(2, initial_text),
        }
    }

    /// Accept the session (transition from Pending to Active)
    pub fn accept(&mut self) {
        self.state = SessionState::Active;
    }

    /// Decline/close the session
    pub fn close(&mut self) {
        self.state = SessionState::Closed;
    }

    /// Apply a local insert and return the operation to send
    pub fn local_insert(&mut self, pos: usize, ch: char) -> CrdtOp {
        self.doc.insert(pos, ch)
    }

    /// Apply a local delete and return the operation to send
    pub fn local_delete(&mut self, pos: usize) -> Option<CrdtOp> {
        self.doc.delete(pos)
    }

    /// An edit from the editor, which counts in UTF-8 bytes; the CRDT counts
    /// characters. Insert `text` at `byte_pos`, or delete the characters of
    /// `text` (or one character when empty) starting there.
    pub fn local_edit(&mut self, byte_pos: usize, is_insert: bool, text: &str) -> Vec<CrdtOp> {
        let pos = char_index(&self.doc.text(), byte_pos);
        let mut ops = Vec::new();
        if is_insert {
            for (i, ch) in text.chars().enumerate() {
                ops.push(self.doc.insert(pos + i, ch));
            }
        } else {
            let count = text.chars().count().max(1);
            for _ in 0..count {
                match self.doc.delete(pos) {
                    Some(op) => ops.push(op),
                    None => break,
                }
            }
        }
        ops
    }

    /// Apply a remote operation from the peer
    pub fn apply_remote(&mut self, op: &CrdtOp) {
        self.doc.apply_op(op);
    }

    /// Apply a remote operation and describe it for the editor:
    /// (byte offset, is_insert, byte length). Offsets always fall on
    /// character boundaries.
    pub fn apply_remote_get_edit(&mut self, op: &CrdtOp) -> (usize, bool, usize) {
        let before = self.doc.text();
        self.doc.apply_op(op);
        let after = self.doc.text();

        // First differing character, as a byte offset
        let mut pos = 0;
        for (a, b) in before.chars().zip(after.chars()) {
            if a != b {
                break;
            }
            pos += a.len_utf8();
        }

        if after.len() > before.len() {
            (pos, true, after.len() - before.len())
        } else if after.len() < before.len() {
            (pos, false, before.len() - after.len())
        } else {
            // Same length: a no-op (e.g. a duplicate)
            (pos, true, 0)
        }
    }

    /// Get the current document text
    pub fn text(&self) -> String {
        self.doc.text()
    }

    /// Check if session is active
    pub fn is_active(&self) -> bool {
        self.state == SessionState::Active
    }
}

/// Manages all active collab sessions
pub struct CollabManager {
    sessions: HashMap<u64, CollabSession>,
    next_id: u64,
}

impl CollabManager {
    pub fn new() -> Self {
        // Both peers used to count from 1, so ids collided. Randomise the start
        // (kept < 1e9 so it still fits the C editor's `int`).
        let nanos = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.subsec_nanos() as u64)
            .unwrap_or(1);
        CollabManager {
            sessions: HashMap::new(),
            next_id: nanos % 1_000_000_000 + 1,
        }
    }

    /// Create a new session (as initiator)
    pub fn create_session(&mut self, file: &str, peer: &GuildPeer, initial_text: &str) -> u64 {
        let id = self.next_id;
        self.next_id += 1;
        let session = CollabSession::new_as_initiator(id, file, peer, initial_text);
        self.sessions.insert(id, session);
        id
    }

    /// Accept an incoming session request
    pub fn accept_session(
        &mut self,
        id: u64,
        file: &str,
        peer: &GuildPeer,
        initial_text: &str,
    ) -> u64 {
        let session = CollabSession::new_as_responder(id, file, peer, initial_text);
        self.sessions.insert(id, session);
        id
    }

    /// Get a mutable reference to a session
    pub fn get_session(&mut self, id: u64) -> Option<&mut CollabSession> {
        self.sessions.get_mut(&id)
    }

    pub fn has_session(&self, id: u64) -> bool {
        self.sessions.contains_key(&id)
    }

    /// Close a session
    pub fn close_session(&mut self, id: u64) {
        if let Some(session) = self.sessions.get_mut(&id) {
            session.close();
        }
    }

    /// Close every open session with a peer; returns their ids.
    pub fn close_sessions_with(&mut self, peer_handle: &str) -> Vec<u64> {
        let mut closed = Vec::new();
        for (id, s) in self.sessions.iter_mut() {
            if s.peer_handle == peer_handle && s.state != SessionState::Closed {
                s.close();
                closed.push(*id);
            }
        }
        closed
    }

    /// Sessions that are not closed: (id, peer) pairs.
    pub fn open_sessions(&self) -> Vec<(u64, String)> {
        self.sessions
            .iter()
            .filter(|(_, s)| s.state != SessionState::Closed)
            .map(|(id, s)| (*id, s.peer_handle.clone()))
            .collect()
    }

    /// Close every open session; returns (id, peer) pairs.
    pub fn close_all(&mut self) -> Vec<(u64, String)> {
        let mut closed = Vec::new();
        for (id, s) in self.sessions.iter_mut() {
            if s.state != SessionState::Closed {
                s.close();
                closed.push((*id, s.peer_handle.clone()));
            }
        }
        closed
    }

    /// Remove all closed sessions
    pub fn cleanup(&mut self) {
        self.sessions.retain(|_, s| s.state != SessionState::Closed);
    }

    /// Get all active session IDs
    pub fn active_sessions(&self) -> Vec<u64> {
        self.sessions
            .iter()
            .filter(|(_, s)| s.is_active())
            .map(|(id, _)| *id)
            .collect()
    }

    /// Find session by file and peer
    pub fn find_session(&self, file: &str, peer_handle: &str) -> Option<u64> {
        self.sessions
            .iter()
            .find(|(_, s)| s.file == file && s.peer_handle == peer_handle && s.is_active())
            .map(|(id, _)| *id)
    }
}

/// Character index for a byte offset (rounded down to a character boundary).
fn char_index(text: &str, byte_pos: usize) -> usize {
    let mut end = byte_pos.min(text.len());
    while end > 0 && !text.is_char_boundary(end) {
        end -= 1;
    }
    text[..end].chars().count()
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::SystemTime;

    fn peer(handle: &str) -> GuildPeer {
        GuildPeer {
            handle: handle.into(),
            name: "g".into(),
            color: "cyan".into(),
            addr: String::new(),
            last_seen: SystemTime::now(),
            current_file: String::new(),
            online: true,
            last_heard: SystemTime::now(),
        }
    }

    #[test]
    fn byte_offsets_survive_multibyte_text() {
        let p = peer("bob");
        let mut a = CollabSession::new_as_initiator(1, "f", &p, "héllo wörld");
        let mut b = CollabSession::new_as_responder(1, "f", &p, "héllo wörld");
        // insert after "héllo " (7 bytes, 6 characters)
        let ops = a.local_edit(7, true, "→ ");
        assert_eq!(a.text(), "héllo → wörld");
        let mut edits = Vec::new();
        for op in &ops {
            edits.push(b.apply_remote_get_edit(op));
        }
        assert_eq!(b.text(), "héllo → wörld");
        assert_eq!(edits[0], (7, true, "→".len()));
        assert_eq!(edits[1], (7 + "→".len(), true, 1));
        // delete "ö" (one character, two bytes) at its byte offset
        let at = a.text().find('ö').unwrap();
        let ops = a.local_edit(at, false, "ö");
        assert_eq!(ops.len(), 1);
        assert_eq!(a.text(), "héllo → wrld");
        assert_eq!(b.apply_remote_get_edit(&ops[0]), (at, false, 2));
        assert_eq!(b.text(), a.text());
    }

    #[test]
    fn remote_edit_offset_is_a_char_boundary() {
        // inserting é before è shares the first UTF-8 byte; the reported
        // offset must not land inside the character
        let p = peer("bob");
        let mut a = CollabSession::new_as_initiator(2, "f", &p, "è");
        let mut b = CollabSession::new_as_responder(2, "f", &p, "è");
        let op = a.local_insert(0, 'é');
        assert_eq!(b.apply_remote_get_edit(&op), (0, true, 2));
    }

    #[test]
    fn closing_sessions_by_peer() {
        let mut m = CollabManager::new();
        let a = m.create_session("x", &peer("ann"), "");
        let b = m.create_session("y", &peer("bob"), "");
        m.get_session(a).unwrap().accept();
        assert_eq!(m.close_sessions_with("ann"), vec![a]);
        assert!(m.close_sessions_with("ann").is_empty());
        assert_eq!(m.close_all(), vec![(b, "bob".to_string())]);
    }
}
