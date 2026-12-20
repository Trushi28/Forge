//! CRDT engine — conflict-free replicated data type for collaborative editing
//!
//! A sequence CRDT (RGA) for collaborative text editing.
//!
//! Each character has a unique id (agent, seq). `seq` is a Lamport clock: a new
//! character always gets a number higher than any it has seen, so a character
//! sorts after everything it was typed in response to. Siblings (characters
//! typed after the same neighbour) are ordered newest first, ties broken by
//! agent. Operations commute as long as each arrives after the ones it
//! depends on (the session delivers in causal order); applying one twice is
//! harmless. `tests/crdt_converge.rs` fuzzes this with several agents.

use serde::{Deserialize, Serialize};
use std::collections::HashMap;

/// Unique identifier for a CRDT character
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub struct CharId {
    pub agent: u32,
    pub seq: u32,
}

/// A character in the CRDT document
#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct CrdtChar {
    pub id: CharId,
    pub value: char,
    pub deleted: bool,
    /// ID of the character this was inserted after (None = beginning)
    pub parent: Option<CharId>,
}

/// Newer characters sort before older siblings: compare (seq, agent).
fn newer(a: &CharId, b: &CharId) -> bool {
    (a.seq, a.agent) > (b.seq, b.agent)
}

/// An operation that can be sent over the network
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(tag = "op_type")]
pub enum CrdtOp {
    #[serde(rename = "insert")]
    Insert {
        id: CharId,
        value: char,
        parent: Option<CharId>,
    },
    #[serde(rename = "delete")]
    Delete { id: CharId },
}

/// A run of characters with consecutive ids (agent, seq), (agent, seq+1), ...
/// all live or all deleted. See `CollabDoc::snapshot_runs`.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct SnapRun {
    pub agent: u32,
    pub seq: u32,
    #[serde(default)]
    pub deleted: bool,
    pub text: String,
}

/// A collaborative document backed by a sequence CRDT
pub struct CollabDoc {
    chars: Vec<CrdtChar>,
    agent: u32,
    /// Lamport clock: the highest `seq` seen or generated
    seq_counter: u32,
    /// Map from CharId to index in chars array for fast lookup
    id_index: HashMap<CharId, usize>,
}

impl CollabDoc {
    /// Create a new empty document with the given agent ID
    pub fn new(agent: u32) -> Self {
        CollabDoc {
            chars: Vec::new(),
            agent,
            seq_counter: 0,
            id_index: HashMap::new(),
        }
    }

    /// Create a document initialized with text
    pub fn from_text(agent: u32, text: &str) -> Self {
        let mut doc = Self::new(agent);
        let mut parent: Option<CharId> = None;

        for (i, ch) in text.chars().enumerate() {
            let initial_seq = i as u32 + 1;
            let id = CharId {
                agent: 0,
                seq: initial_seq,
            };
            let crdt_char = CrdtChar {
                id,
                value: ch,
                deleted: false,
                parent,
            };
            let idx = doc.chars.len();
            doc.chars.push(crdt_char);
            doc.id_index.insert(id, idx);
            parent = Some(id);
            doc.seq_counter = initial_seq;
        }

        doc
    }

    /// Get the next unique ID for this agent
    fn next_id(&mut self) -> CharId {
        self.seq_counter = self.seq_counter.saturating_add(1); // above anything seen so far
        CharId {
            agent: self.agent,
            seq: self.seq_counter,
        }
    }

    /// Insert a character at a logical position. Returns the operation to broadcast.
    pub fn insert(&mut self, pos: usize, value: char) -> CrdtOp {
        let parent = self.parent_for(pos);

        let id = self.next_id();
        let op = CrdtOp::Insert {
            id,
            value,
            parent,
        };

        self.apply_op(&op);
        op
    }

    /// Delete the character at a logical position. Returns the operation to broadcast.
    pub fn delete(&mut self, pos: usize) -> Option<CrdtOp> {
        let mut visible_count = 0;
        let mut target_id = None;

        for c in &self.chars {
            if !c.deleted {
                if visible_count == pos {
                    target_id = Some(c.id);
                    break;
                }
                visible_count += 1;
            }
        }

        target_id.map(|id| {
            let op = CrdtOp::Delete { id };
            self.apply_op(&op);
            op
        })
    }

    /// Apply a remote operation (or our own, idempotently)
    pub fn apply_op(&mut self, op: &CrdtOp) {
        match op {
            CrdtOp::Insert { id, value, parent } => {
                // Check if already applied
                if self.id_index.contains_key(id) {
                    return;
                }
                // The parent must be here already (causal delivery). If it is
                // not, the operation is dropped rather than misplaced.
                if let Some(p) = parent {
                    if !self.id_index.contains_key(p) {
                        return;
                    }
                }
                self.seq_counter = self.seq_counter.max(id.seq);

                let crdt_char = CrdtChar {
                    id: *id,
                    value: *value,
                    deleted: false,
                    parent: *parent,
                };

                // Find insertion position
                let insert_idx = self.find_insert_idx(id, parent);

                // Incremental index update: bump indices >= insert_idx by 1
                for idx_val in self.id_index.values_mut() {
                    if *idx_val >= insert_idx {
                        *idx_val += 1;
                    }
                }

                // Insert into chars vec and add new index entry
                self.chars.insert(insert_idx, crdt_char);
                self.id_index.insert(*id, insert_idx);
            }
            CrdtOp::Delete { id } => {
                if let Some(&idx) = self.id_index.get(id) {
                    self.chars[idx].deleted = true;
                }
            }
        }
    }

    /// The character a new one at visible position `pos` goes after.
    fn parent_for(&self, pos: usize) -> Option<CharId> {
        if pos == 0 {
            return None;
        }
        let mut seen = 0;
        for c in &self.chars {
            if c.deleted {
                continue;
            }
            seen += 1;
            if seen == pos {
                return Some(c.id);
            }
        }
        // past the end: after the last visible character
        self.chars.iter().rev().find(|c| !c.deleted).map(|c| c.id)
    }

    /// RGA integration: right after the parent, skipping over every character
    /// that is newer than the one being placed (its newer siblings and their
    /// descendants all are).
    fn find_insert_idx(&self, id: &CharId, parent: &Option<CharId>) -> usize {
        let mut idx = parent
            .and_then(|p| self.id_index.get(&p).copied())
            .map(|i| i + 1)
            .unwrap_or(0);
        while idx < self.chars.len() && newer(&self.chars[idx].id, id) {
            idx += 1;
        }
        idx
    }

    /// Apply `op` and describe what changed for an editor that counts UTF-8
    /// bytes: (byte offset, is_insert, byte length). An op that changes nothing
    /// (a duplicate, or a delete of something already gone) reports length 0.
    /// Unlike diffing the whole text before and after, this allocates nothing.
    pub fn apply_describe(&mut self, op: &CrdtOp) -> (usize, bool, usize) {
        match op {
            CrdtOp::Insert { id, value, .. } => {
                if self.id_index.contains_key(id) {
                    return (self.visible_bytes_before(self.id_index[id]), true, 0);
                }
                self.apply_op(op);
                let idx = self.id_index[id];
                (self.visible_bytes_before(idx), true, value.len_utf8())
            }
            CrdtOp::Delete { id } => match self.id_index.get(id).copied() {
                Some(idx) if !self.chars[idx].deleted => {
                    let pos = self.visible_bytes_before(idx);
                    let len = self.chars[idx].value.len_utf8();
                    self.chars[idx].deleted = true;
                    (pos, false, len)
                }
                Some(idx) => (self.visible_bytes_before(idx), false, 0),
                None => (0, false, 0),
            },
        }
    }

    fn visible_bytes_before(&self, idx: usize) -> usize {
        self.chars[..idx.min(self.chars.len())]
            .iter()
            .filter(|c| !c.deleted)
            .map(|c| c.value.len_utf8())
            .sum()
    }

    /// The whole document, tombstones included, as runs of consecutive ids.
    /// A late joiner starts from this: the text alone cannot be used, because
    /// later edits refer to the ids of characters (including deleted ones).
    pub fn snapshot_runs(&self) -> Vec<SnapRun> {
        let mut runs: Vec<SnapRun> = Vec::new();
        for c in &self.chars {
            if let Some(last) = runs.last_mut() {
                let next_seq = last.seq as u64 + last.text.chars().count() as u64;
                if last.agent == c.id.agent && next_seq == c.id.seq as u64 && last.deleted == c.deleted {
                    last.text.push(c.value);
                    continue;
                }
            }
            runs.push(SnapRun {
                agent: c.id.agent,
                seq: c.id.seq,
                deleted: c.deleted,
                text: c.value.to_string(),
            });
        }
        runs
    }

    /// Rebuild a document from `snapshot_runs`, for a participant whose own
    /// agent id has never been used in this document.
    pub fn from_snapshot(agent: u32, runs: &[SnapRun], max_chars: usize) -> Result<Self, String> {
        let mut doc = Self::new(agent);
        let mut total = 0usize;
        for run in runs {
            for (i, ch) in run.text.chars().enumerate() {
                total += 1;
                if total > max_chars {
                    return Err("document is too large".into());
                }
                let seq = run
                    .seq
                    .checked_add(i as u32)
                    .ok_or_else(|| "snapshot id overflow".to_string())?;
                let id = CharId { agent: run.agent, seq };
                if doc.id_index.contains_key(&id) {
                    return Err("snapshot repeats a character id".into());
                }
                let parent = doc.chars.last().map(|c| c.id);
                doc.id_index.insert(id, doc.chars.len());
                doc.chars.push(CrdtChar { id, value: ch, deleted: run.deleted, parent });
                doc.seq_counter = doc.seq_counter.max(seq);
            }
        }
        Ok(doc)
    }

    /// Get the current text content
    pub fn text(&self) -> String {
        self.chars
            .iter()
            .filter(|c| !c.deleted)
            .map(|c| c.value)
            .collect()
    }

    /// Characters held, deleted ones included. Bounds memory.
    pub fn slot_count(&self) -> usize {
        self.chars.len()
    }

    /// Highest sequence number seen or generated (the Lamport clock).
    pub fn clock(&self) -> u32 {
        self.seq_counter
    }

    /// Get the visible character count
    pub fn len(&self) -> usize {
        self.chars.iter().filter(|c| !c.deleted).count()
    }

    /// Check if empty
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    /// Get the agent ID
    pub fn agent_id(&self) -> u32 {
        self.agent
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_basic_insert() {
        let mut doc = CollabDoc::new(1);
        doc.insert(0, 'H');
        doc.insert(1, 'i');
        assert_eq!(doc.text(), "Hi");
    }

    #[test]
    fn test_delete() {
        let mut doc = CollabDoc::from_text(1, "Hello");
        doc.delete(0);
        assert_eq!(doc.text(), "ello");
    }

    #[test]
    fn test_concurrent_insert() {
        // Two agents insert at the same position
        let mut doc1 = CollabDoc::from_text(1, "ac");
        let mut doc2 = CollabDoc::from_text(2, "ac");

        let op1 = doc1.insert(1, 'b'); // agent 1 inserts 'b' at pos 1
        let op2 = doc2.insert(1, 'x'); // agent 2 inserts 'x' at pos 1

        // Apply remote ops
        doc1.apply_op(&op2);
        doc2.apply_op(&op1);

        // Both should converge to the same text
        assert_eq!(doc1.text(), doc2.text());
    }

    #[test]
    fn test_from_text_roundtrip() {
        let text = "Hello, World!\nLine 2\nLine 3";
        let doc = CollabDoc::from_text(1, text);
        assert_eq!(doc.text(), text);
        assert_eq!(doc.len(), text.len());
    }

    #[test]
    fn test_interleaved_insert_delete() {
        let mut doc = CollabDoc::from_text(1, "abc");
        doc.insert(1, 'X');  // aXbc
        assert_eq!(doc.text(), "aXbc");
        doc.delete(2);       // aXc
        assert_eq!(doc.text(), "aXc");
        doc.insert(3, 'Y');  // aXcY
        assert_eq!(doc.text(), "aXcY");
        doc.delete(0);       // XcY
        assert_eq!(doc.text(), "XcY");
    }

    #[test]
    fn test_concurrent_delete() {
        let mut doc1 = CollabDoc::from_text(1, "abc");
        let mut doc2 = CollabDoc::from_text(2, "abc");

        let op1 = doc1.delete(0).unwrap();  // agent1 deletes 'a'
        let op2 = doc2.delete(2).unwrap();  // agent2 deletes 'c'

        doc1.apply_op(&op2);
        doc2.apply_op(&op1);

        // Both should converge to "b"
        assert_eq!(doc1.text(), doc2.text());
        assert_eq!(doc1.text(), "b");
    }

    #[test]
    fn test_idempotent_apply() {
        let mut doc = CollabDoc::from_text(1, "ab");
        let op = doc.insert(1, 'X');  // aXb

        // Apply the same op again — should be a no-op
        doc.apply_op(&op);
        assert_eq!(doc.text(), "aXb");
    }

    #[test]
    fn test_stress_many_inserts() {
        let mut doc = CollabDoc::new(1);
        for i in 0..200 {
            doc.insert(i, 'a');
        }
        assert_eq!(doc.len(), 200);
        assert_eq!(doc.text().len(), 200);

        // Delete every other character
        for i in (0..100).rev() {
            doc.delete(i * 2);
        }
        assert_eq!(doc.len(), 100);
    }
}

