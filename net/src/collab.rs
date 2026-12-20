//! Co-editing sessions for two or more people.
//!
//! One person hosts. Everyone else is a member and talks only to the host:
//!
//! ```text
//! member A ──┐
//! member B ──┼──▶ host ──▶ (forwarded, in the order the host applied them)
//! member C ──┘
//! ```
//!
//! The host applies every edit to its copy, then forwards it to the other
//! members in that order, so every replica sees each person's edits in the
//! order they were made and causes before effects. The CRDT (see `crdt.rs`)
//! takes care of concurrent edits. Members never connect to each other. If the
//! host leaves, the session ends for everyone.
//!
//! Peer messages travel on separate connections and can arrive out of order,
//! so everything that matters for the text is a numbered stream message
//! (`StreamBody`) per (session, direction), re-ordered on arrival. A gap that
//! does not close, a protocol violation or a failed send removes that member
//! rather than letting copies drift apart quietly.
//!
//! This module is pure: no sockets, no clock reads except where `Instant` is
//! passed in. It takes messages in and returns a `Step` (messages to send,
//! things to tell the editor), which makes it testable without a network.

use crate::crdt::{CollabDoc, CrdtOp, SnapRun};
use crate::editsync::{Edit, EditorSync};
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, HashMap};
use std::time::{Duration, Instant};

/// People besides the host.
pub const MAX_MEMBERS: usize = 7;
/// Largest shared document, in characters (matches the 700 KB file limit).
pub const MAX_DOC_CHARS: usize = 700 * 1024;
const SNAPSHOT_CHUNK_CHARS: usize = 32 * 1024;
const MAX_OPS_PER_MESSAGE: usize = 4096;
const MAX_BUFFERED_MESSAGES: usize = 128;
const MAX_BUFFERED_WEIGHT: usize = 8 * 1024 * 1024;
/// A new character's number may not jump this far past the host's clock.
const MAX_CLOCK_JUMP: u32 = 1 << 20;
/// How long a gap in a stream may stay open.
pub const STALL_LIMIT: Duration = Duration::from_secs(15);

/// The body of a numbered stream message.
#[derive(Debug, Clone, Serialize, Deserialize, PartialEq)]
#[serde(tag = "kind")]
pub enum StreamBody {
    /// The document as it is now, in pieces. The last piece has `last` set.
    #[serde(rename = "snapshot")]
    Snapshot { runs: Vec<SnapRun>, last: bool },
    /// Edits. `origin` is who made them; set by the host when it forwards.
    #[serde(rename = "ops")]
    Ops {
        ops: Vec<CrdtOp>,
        #[serde(default)]
        origin: String,
    },
    /// Everyone in the session, host first.
    #[serde(rename = "roster")]
    Roster { members: Vec<String> },
}

impl StreamBody {
    fn weight(&self) -> usize {
        match self {
            StreamBody::Snapshot { runs, .. } => runs.iter().map(|r| r.text.len() + 32).sum(),
            StreamBody::Ops { ops, origin } => ops.len() * 64 + origin.len(),
            StreamBody::Roster { members } => members.iter().map(|m| m.len() + 8).sum(),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SessionState {
    /// Host: nobody has accepted yet. Member: not yet accepted by the user.
    Pending,
    Active,
    Closed,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum MemberState {
    Invited,
    Active,
    Gone,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Role {
    Host,
    Member,
}

/// A numbered message for one person.
#[derive(Debug, Clone, PartialEq)]
pub struct Send {
    pub to: String,
    pub seq: u64,
    pub body: StreamBody,
}

/// Something the editor should hear about.
#[derive(Debug, Clone, PartialEq)]
pub enum Event {
    /// Member: the document has arrived; open it.
    Joined { text: String },
    /// An edit to apply to the editor's buffer (byte offsets).
    /// `id` numbers the edits sent to the editor (see `editsync`).
    Remote { id: u64, origin: String, pos: usize, is_insert: bool, len: usize, text: String },
    /// The editor's edit number `ack` has been dealt with. Edits it had held
    /// back from `from_id` on are replaced by the `Remote` events that follow.
    Ack { ack: u64, from_id: u64 },
    /// Who is in the session now, host first.
    Roster { members: Vec<String> },
    /// Host: a member accepted.
    MemberJoined { handle: String },
    /// Host: a member left or was removed.
    MemberLeft { handle: String, reason: String },
    /// Host: a member declined.
    Declined { handle: String },
    /// The session is over for this editor.
    Ended { reason: String },
}

#[derive(Debug, Default, PartialEq)]
pub struct Step {
    pub sends: Vec<Send>,
    pub events: Vec<Event>,
    /// People to tell, with an unnumbered "session ended" message.
    pub end_notify: Vec<String>,
}

impl Step {
    fn absorb(&mut self, other: Step) {
        self.sends.extend(other.sends);
        self.events.extend(other.events);
        self.end_notify.extend(other.end_notify);
    }
}

#[derive(Default)]
struct Reorder {
    next: u64,
    buf: BTreeMap<u64, StreamBody>,
    weight: usize,
    since: Option<Instant>,
}

impl Reorder {
    /// Take a numbered message; returns the ones now ready, in order.
    fn push(&mut self, seq: u64, body: StreamBody, now: Instant) -> Result<Vec<StreamBody>, &'static str> {
        if seq < self.next || self.buf.contains_key(&seq) {
            return Ok(Vec::new()); // a duplicate
        }
        if seq - self.next >= MAX_BUFFERED_MESSAGES as u64 {
            return Err("too far ahead of the stream");
        }
        self.weight += body.weight();
        self.buf.insert(seq, body);
        if self.buf.len() > MAX_BUFFERED_MESSAGES || self.weight > MAX_BUFFERED_WEIGHT {
            return Err("too much waiting for a missing message");
        }
        let mut ready = Vec::new();
        while let Some(b) = self.buf.remove(&self.next) {
            self.weight -= b.weight();
            ready.push(b);
            self.next += 1;
        }
        if !ready.is_empty() {
            self.since = None;
        }
        if !self.buf.is_empty() && self.since.is_none() {
            self.since = Some(now);
        }
        Ok(ready)
    }

    fn stalled(&self, now: Instant) -> bool {
        self.since.is_some_and(|t| now.duration_since(t) > STALL_LIMIT)
    }
}

pub struct Member {
    pub handle: String,
    pub addr: String,
    /// The agent id the host gave this person; never reused in the session.
    pub agent: u32,
    pub state: MemberState,
    tx_seq: u64,
    rx: Reorder,
}

pub struct CollabSession {
    pub id: u64,
    pub file: String,
    pub role: Role,
    pub state: SessionState,
    pub host_handle: String,
    pub my_handle: String,
    /// Host: 1. Member: assigned by the host in the invitation.
    pub my_agent: u32,
    doc: Option<CollabDoc>,
    // host side
    members: Vec<Member>,
    next_agent: u32,
    // member side
    rx: Reorder,
    tx_seq: u64,
    snapshot: Vec<SnapRun>,
    snapshot_chars: usize,
    roster: Vec<String>,
    // the editor's copy of the buffer (see `editsync`)
    sync: EditorSync,
    origins: BTreeMap<u64, String>,
}

fn clock_ok(doc: &CollabDoc, op: &CrdtOp) -> bool {
    match op {
        CrdtOp::Insert { id, .. } => id.seq as u64 <= doc.clock() as u64 + MAX_CLOCK_JUMP as u64,
        CrdtOp::Delete { .. } => true,
    }
}

impl CollabSession {
    // ── Creation ────────────────────────────────────────────

    pub fn new_host(id: u64, file: &str, my_handle: &str, text: &str) -> Self {
        CollabSession {
            id,
            file: file.to_string(),
            role: Role::Host,
            state: SessionState::Pending,
            host_handle: my_handle.to_string(),
            my_handle: my_handle.to_string(),
            my_agent: 1,
            doc: Some(CollabDoc::from_text(1, text)),
            members: Vec::new(),
            next_agent: 2,
            rx: Reorder::default(),
            tx_seq: 0,
            snapshot: Vec::new(),
            snapshot_chars: 0,
            roster: vec![my_handle.to_string()],
            sync: EditorSync::new(),
            origins: BTreeMap::new(),
        }
    }

    pub fn new_member(id: u64, file: &str, my_handle: &str, host_handle: &str, agent: u32) -> Self {
        CollabSession {
            id,
            file: file.to_string(),
            role: Role::Member,
            state: SessionState::Pending,
            host_handle: host_handle.to_string(),
            my_handle: my_handle.to_string(),
            my_agent: agent,
            doc: None,
            members: Vec::new(),
            next_agent: 0,
            rx: Reorder::default(),
            tx_seq: 0,
            snapshot: Vec::new(),
            snapshot_chars: 0,
            roster: Vec::new(),
            sync: EditorSync::new(),
            origins: BTreeMap::new(),
        }
    }

    pub fn is_host(&self) -> bool {
        self.role == Role::Host
    }

    pub fn is_closed(&self) -> bool {
        self.state == SessionState::Closed
    }

    /// Has the document (host always; member after the snapshot).
    pub fn is_live(&self) -> bool {
        self.state == SessionState::Active && self.doc.is_some()
    }

    pub fn text(&self) -> String {
        self.doc.as_ref().map(|d| d.text()).unwrap_or_default()
    }

    pub fn roster(&self) -> &[String] {
        &self.roster
    }

    /// Host: people who are invited or in the session.
    pub fn members(&self) -> impl Iterator<Item = &Member> {
        self.members.iter().filter(|m| m.state != MemberState::Gone)
    }

    /// Is `handle` the other end of a live part of this session?
    pub fn involves(&self, handle: &str) -> bool {
        if self.state == SessionState::Closed {
            return false;
        }
        match self.role {
            Role::Member => self.host_handle == handle,
            Role::Host => self.members().any(|m| m.handle == handle),
        }
    }

    /// People the editor's own messages go to: the host's active members, or the host.
    pub fn audience(&self) -> Vec<String> {
        match self.role {
            Role::Member => vec![self.host_handle.clone()],
            Role::Host => self
                .members
                .iter()
                .filter(|m| m.state == MemberState::Active)
                .map(|m| m.handle.clone())
                .collect(),
        }
    }

    // ── Host: inviting and answers ──────────────────────────

    /// Invite `handle`. Returns the agent id to put in the invitation.
    pub fn invite(&mut self, handle: &str, addr: &str) -> Result<u32, String> {
        if self.role != Role::Host || self.state == SessionState::Closed {
            return Err("only the host of a running session can invite".into());
        }
        if handle == self.my_handle {
            return Err("you cannot invite yourself".into());
        }
        if self.members().any(|m| m.handle == handle) {
            return Err(format!("{handle} is already in this session or has been invited"));
        }
        if self.members().count() >= MAX_MEMBERS {
            return Err(format!("a session holds at most {} people", MAX_MEMBERS + 1));
        }
        let agent = self.next_agent;
        self.next_agent += 1;
        self.members.push(Member {
            handle: handle.to_string(),
            addr: addr.to_string(),
            agent,
            state: MemberState::Invited,
            tx_seq: 0,
            rx: Reorder::default(),
        });
        Ok(agent)
    }

    /// Host: an invitation could not be delivered.
    pub fn invite_failed(&mut self, handle: &str, why: &str) -> Step {
        self.drop_member(handle, why, false)
    }

    fn active_roster(&self) -> Vec<String> {
        let mut r = vec![self.host_handle.clone()];
        r.extend(
            self.members
                .iter()
                .filter(|m| m.state == MemberState::Active)
                .map(|m| m.handle.clone()),
        );
        r
    }

    fn send_to(&mut self, step: &mut Step, idx: usize, body: StreamBody) {
        let m = &mut self.members[idx];
        step.sends.push(Send { to: m.handle.clone(), seq: m.tx_seq, body });
        m.tx_seq += 1;
    }

    fn send_roster(&mut self, step: &mut Step) {
        let roster = self.active_roster();
        self.roster = roster.clone();
        let idxs: Vec<usize> = (0..self.members.len())
            .filter(|&i| self.members[i].state == MemberState::Active)
            .collect();
        for i in idxs {
            self.send_to(step, i, StreamBody::Roster { members: roster.clone() });
        }
        step.events.push(Event::Roster { members: roster });
    }

    /// Host: `from` accepted. They get the whole document, then the roster.
    /// Taking the snapshot and adding them to the forward set happen in this
    /// one call, so no edit can fall between the two.
    pub fn on_accept(&mut self, from: &str) -> Step {
        let mut step = Step::default();
        let Some(idx) = self.members.iter().position(|m| m.handle == from && m.state == MemberState::Invited)
        else {
            return step;
        };
        let Some(doc) = self.doc.as_ref() else { return step };
        let runs = doc.snapshot_runs();
        self.members[idx].state = MemberState::Active;
        self.state = SessionState::Active;
        // chunk the runs so no message gets near the frame limit
        let mut chunk: Vec<SnapRun> = Vec::new();
        let mut chars = 0usize;
        let mut chunks: Vec<Vec<SnapRun>> = Vec::new();
        for run in runs {
            let mut rest = run;
            loop {
                let room = SNAPSHOT_CHUNK_CHARS.saturating_sub(chars).max(1);
                let n = rest.text.chars().count();
                if n <= room {
                    chars += n;
                    chunk.push(rest);
                    break;
                }
                let cut: usize = rest.text.char_indices().nth(room).map(|(i, _)| i).unwrap_or(rest.text.len());
                let tail = rest.text.split_off(cut);
                let head = SnapRun { agent: rest.agent, seq: rest.seq, deleted: rest.deleted, text: std::mem::take(&mut rest.text) };
                chunk.push(head);
                chunks.push(std::mem::take(&mut chunk));
                chars = 0;
                rest = SnapRun { agent: rest.agent, seq: rest.seq.wrapping_add(room as u32), deleted: rest.deleted, text: tail };
            }
            if chars >= SNAPSHOT_CHUNK_CHARS {
                chunks.push(std::mem::take(&mut chunk));
                chars = 0;
            }
        }
        chunks.push(chunk); // the last one, possibly empty
        let total = chunks.len();
        for (i, runs) in chunks.into_iter().enumerate() {
            self.send_to(&mut step, idx, StreamBody::Snapshot { runs, last: i + 1 == total });
        }
        step.events.push(Event::MemberJoined { handle: from.to_string() });
        self.send_roster(&mut step);
        step
    }

    pub fn on_decline(&mut self, from: &str) -> Step {
        let mut step = Step::default();
        let Some(idx) = self.members.iter().position(|m| m.handle == from && m.state == MemberState::Invited)
        else {
            return step;
        };
        self.members[idx].state = MemberState::Gone;
        step.events.push(Event::Declined { handle: from.to_string() });
        self.close_if_empty(&mut step, "everyone you invited said no");
        step
    }

    fn close_if_empty(&mut self, step: &mut Step, reason: &str) {
        if self.role == Role::Host
            && self.state != SessionState::Closed
            && !self.members.iter().any(|m| m.state != MemberState::Gone)
        {
            self.state = SessionState::Closed;
            step.events.push(Event::Ended { reason: reason.to_string() });
        }
    }

    /// Host: remove a person. `tell` also sends them an "ended" notice.
    fn drop_member(&mut self, handle: &str, reason: &str, tell: bool) -> Step {
        let mut step = Step::default();
        let Some(idx) = self.members.iter().position(|m| m.handle == handle && m.state != MemberState::Gone)
        else {
            return step;
        };
        let was_active = self.members[idx].state == MemberState::Active;
        self.members[idx].state = MemberState::Gone;
        if tell {
            step.end_notify.push(handle.to_string());
        }
        if was_active {
            step.events.push(Event::MemberLeft { handle: handle.to_string(), reason: reason.to_string() });
            self.send_roster(&mut step);
        } else {
            step.events.push(Event::Declined { handle: handle.to_string() });
        }
        self.close_if_empty(&mut step, "everyone else left");
        step
    }

    // ── Both: leaving ───────────────────────────────────────

    /// The other end said it is leaving (host: a member; member: the host).
    pub fn on_end(&mut self, from: &str) -> Step {
        match self.role {
            Role::Host => self.drop_member(from, &format!("{from} left the session"), false),
            Role::Member => {
                let mut step = Step::default();
                if from == self.host_handle && self.state != SessionState::Closed {
                    self.state = SessionState::Closed;
                    step.events.push(Event::Ended { reason: format!("{from} ended the session") });
                }
                step
            }
        }
    }

    /// This side ends it: the host closes it for everyone, a member leaves.
    pub fn end_local(&mut self) -> Step {
        let mut step = Step::default();
        if self.state == SessionState::Closed {
            return step;
        }
        step.end_notify = match self.role {
            Role::Host => self.members().map(|m| m.handle.clone()).collect(),
            Role::Member => vec![self.host_handle.clone()],
        };
        self.state = SessionState::Closed;
        for m in self.members.iter_mut() {
            m.state = MemberState::Gone;
        }
        step.events.push(Event::Ended { reason: "you ended the session".into() });
        step
    }

    /// The peer went silent (no heartbeat for a long while).
    pub fn on_peer_offline(&mut self, handle: &str) -> Step {
        match self.role {
            Role::Host => self.drop_member(handle, &format!("{handle} went offline"), false),
            Role::Member if handle == self.host_handle => self.lose_host("the host went offline"),
            Role::Member => Step::default(),
        }
    }

    /// A numbered message could not be delivered (after retrying).
    pub fn on_send_failed(&mut self, to: &str) -> Step {
        match self.role {
            Role::Host => self.drop_member(to, &format!("lost the connection to {to}"), false),
            Role::Member => self.lose_host("lost the connection to the host"),
        }
    }

    fn lose_host(&mut self, reason: &str) -> Step {
        let mut step = Step::default();
        if self.state != SessionState::Closed {
            self.state = SessionState::Closed;
            step.end_notify.push(self.host_handle.clone());
            step.events.push(Event::Ended { reason: reason.to_string() });
        }
        step
    }

    /// Anyone we have not heard from for a while: drop them. Call about once a second.
    pub fn check_stalls(&mut self, now: Instant) -> Step {
        let mut step = Step::default();
        match self.role {
            Role::Member => {
                if self.state != SessionState::Closed && self.rx.stalled(now) {
                    step.absorb(self.lose_host("a message from the host never arrived"));
                }
            }
            Role::Host => {
                let stalled: Vec<String> = self
                    .members
                    .iter()
                    .filter(|m| m.state == MemberState::Active && m.rx.stalled(now))
                    .map(|m| m.handle.clone())
                    .collect();
                for h in stalled {
                    step.absorb(self.drop_member(&h, &format!("a message from {h} never arrived"), true));
                }
            }
        }
        step
    }

    // ── Editing ─────────────────────────────────────────────

    /// A local edit (byte offset), made by an editor that had applied our
    /// remote edits up to `seen`. Returns the messages carrying it.
    pub fn local_edit(&mut self, byte_pos: usize, is_insert: bool, text: &str, seen: u64) -> Step {
        let mut step = Step::default();
        if !self.is_live() {
            return step;
        }
        // The editor made this edit without having seen our newest remote edits:
        // move it past them (and them past it) before it touches the document.
        let edit = if is_insert {
            Edit::Ins { pos: byte_pos, text: text.to_string() }
        } else {
            Edit::Del { pos: byte_pos, len: text.len() }
        };
        let (apply_here, ack) = self.sync.local(vec![edit], seen);
        let doc = self.doc.as_mut().unwrap();
        let mut ops = Vec::new();
        for e in apply_here {
            let full = doc.text();
            match e {
                Edit::Ins { pos, text } => {
                    if pos > full.len() || !full.is_char_boundary(pos) {
                        continue;
                    }
                    let at = full[..pos].chars().count();
                    for (i, ch) in text.chars().enumerate() {
                        if doc.slot_count() >= MAX_DOC_CHARS {
                            break;
                        }
                        ops.push(doc.insert(at + i, ch));
                    }
                }
                Edit::Del { pos, len } => {
                    let end = pos.saturating_add(len);
                    if end > full.len() || !full.is_char_boundary(pos) || !full.is_char_boundary(end) {
                        continue;
                    }
                    let at = full[..pos].chars().count();
                    for _ in 0..full[pos..end].chars().count() {
                        match doc.delete(at) {
                            Some(op) => ops.push(op),
                            None => break,
                        }
                    }
                }
            }
        }
        step.events.push(Event::Ack { ack: ack.ack, from_id: ack.from_id });
        for (id, e) in ack.events {
            let origin = self.origins.get(&id).cloned().unwrap_or_default();
            step.events.push(match e {
                Edit::Ins { pos, text } => Event::Remote { id, origin, pos, is_insert: true, len: text.len(), text },
                Edit::Del { pos, len } => {
                    Event::Remote { id, origin, pos, is_insert: false, len, text: String::new() }
                }
            });
        }
        self.prune_origins();
        for chunk in ops.chunks(MAX_OPS_PER_MESSAGE) {
            let body = StreamBody::Ops { ops: chunk.to_vec(), origin: String::new() };
            match self.role {
                Role::Member => {
                    step.sends.push(Send { to: self.host_handle.clone(), seq: self.tx_seq, body });
                    self.tx_seq += 1;
                }
                Role::Host => {
                    let idxs: Vec<usize> = (0..self.members.len())
                        .filter(|&i| self.members[i].state == MemberState::Active)
                        .collect();
                    for i in idxs {
                        self.send_to(&mut step, i, body.clone());
                    }
                }
            }
        }
        step
    }

    /// A numbered message arrived from `from`.
    pub fn on_stream(&mut self, from: &str, seq: u64, body: StreamBody, now: Instant) -> Step {
        let mut step = match self.role {
            Role::Host => self.host_receive(from, seq, body, now),
            Role::Member => self.member_receive(from, seq, body, now),
        };
        // Number the edits bound for the editor, in the order they were applied.
        for ev in step.events.iter_mut() {
            if let Event::Remote { id, origin, pos, is_insert, len, text } = ev {
                let edit = if *is_insert {
                    Edit::Ins { pos: *pos, text: text.clone() }
                } else {
                    Edit::Del { pos: *pos, len: *len }
                };
                *id = self.sync.remote(edit);
                self.origins.insert(*id, origin.clone());
            }
        }
        step
    }

    /// The editor says it has applied our remote edits up to `seen`.
    pub fn editor_seen(&mut self, seen: u64) -> Step {
        self.sync.seen(seen);
        self.prune_origins();
        Step::default()
    }

    fn prune_origins(&mut self) {
        match self.sync.oldest() {
            Some(oldest) => self.origins = self.origins.split_off(&oldest),
            None => self.origins.clear(),
        }
    }

    fn host_receive(&mut self, from: &str, seq: u64, body: StreamBody, now: Instant) -> Step {
        let Some(idx) = self.members.iter().position(|m| m.handle == from && m.state == MemberState::Active)
        else {
            return Step::default();
        };
        let ready = match self.members[idx].rx.push(seq, body, now) {
            Ok(r) => r,
            Err(why) => return self.drop_member(from, &format!("{from}: {why}"), true),
        };
        let mut step = Step::default();
        for body in ready {
            let StreamBody::Ops { ops, .. } = body else {
                return merge(step, self.drop_member(from, &format!("{from} sent something a member may not"), true));
            };
            if ops.len() > MAX_OPS_PER_MESSAGE {
                return merge(step, self.drop_member(from, &format!("{from} sent too many edits at once"), true));
            }
            let agent = self.members[idx].agent;
            let doc = self.doc.as_mut().unwrap();
            let mut applied = Vec::with_capacity(ops.len());
            for op in ops {
                // A member may only create characters under its own id, and may
                // not push the clock far ahead or grow the document without limit.
                let ok = match &op {
                    CrdtOp::Insert { id, .. } => id.agent == agent && clock_ok(doc, &op) && doc.slot_count() < MAX_DOC_CHARS,
                    CrdtOp::Delete { .. } => true,
                };
                if !ok {
                    return merge(step, self.drop_member(from, &format!("{from} sent an edit that is not allowed"), true));
                }
                let (pos, is_insert, len) = doc.apply_describe(&op);
                if len > 0 {
                    let text = match &op {
                        CrdtOp::Insert { value, .. } => value.to_string(),
                        _ => String::new(),
                    };
                    step.events.push(Event::Remote { id: 0, origin: from.to_string(), pos, is_insert, len, text });
                }
                applied.push(op);
            }
            // forward in the order applied, to everyone but the author
            let others: Vec<usize> = (0..self.members.len())
                .filter(|&i| i != idx && self.members[i].state == MemberState::Active)
                .collect();
            for i in others {
                self.send_to(&mut step, i, StreamBody::Ops { ops: applied.clone(), origin: from.to_string() });
            }
        }
        step
    }

    fn member_receive(&mut self, from: &str, seq: u64, body: StreamBody, now: Instant) -> Step {
        if from != self.host_handle || self.state == SessionState::Closed {
            return Step::default();
        }
        let ready = match self.rx.push(seq, body, now) {
            Ok(r) => r,
            Err(why) => return self.lose_host(&format!("the host's stream broke: {why}")),
        };
        let mut step = Step::default();
        for body in ready {
            match body {
                StreamBody::Snapshot { runs, last } => {
                    if self.doc.is_some() {
                        return merge(step, self.lose_host("the host sent a second snapshot"));
                    }
                    self.snapshot_chars += runs.iter().map(|r| r.text.chars().count()).sum::<usize>();
                    if self.snapshot_chars > MAX_DOC_CHARS {
                        return merge(step, self.lose_host("the shared document is too large"));
                    }
                    self.snapshot.extend(runs);
                    if last {
                        let runs = std::mem::take(&mut self.snapshot);
                        match CollabDoc::from_snapshot(self.my_agent, &runs, MAX_DOC_CHARS) {
                            Ok(doc) => {
                                let text = doc.text();
                                self.doc = Some(doc);
                                self.state = SessionState::Active;
                                step.events.push(Event::Joined { text });
                            }
                            Err(e) => return merge(step, self.lose_host(&format!("bad snapshot: {e}"))),
                        }
                    }
                }
                StreamBody::Ops { ops, origin } => {
                    let Some(doc) = self.doc.as_mut() else {
                        return merge(step, self.lose_host("edits arrived before the document"));
                    };
                    if ops.len() > MAX_OPS_PER_MESSAGE {
                        return merge(step, self.lose_host("the host sent too many edits at once"));
                    }
                    let who = if origin.is_empty() { self.host_handle.clone() } else { origin };
                    for op in ops {
                        if !clock_ok(doc, &op) || doc.slot_count() >= MAX_DOC_CHARS + MAX_OPS_PER_MESSAGE {
                            return merge(step, self.lose_host("the host sent an edit that is not allowed"));
                        }
                        let (pos, is_insert, len) = doc.apply_describe(&op);
                        if len > 0 {
                            let text = match &op {
                                CrdtOp::Insert { value, .. } => value.to_string(),
                                _ => String::new(),
                            };
                            step.events.push(Event::Remote { id: 0, origin: who.clone(), pos, is_insert, len, text });
                        }
                    }
                }
                StreamBody::Roster { members } => {
                    if members.len() > MAX_MEMBERS + 1 || members.first() != Some(&self.host_handle) {
                        return merge(step, self.lose_host("the host sent a bad roster"));
                    }
                    self.roster = members.clone();
                    step.events.push(Event::Roster { members });
                }
            }
        }
        step
    }

    // ── Cursors (unnumbered, best effort) ───────────────────

    /// A cursor update arrived from `from`, claiming to be `claimed_origin`'s.
    /// Returns who it belongs to and who it should be relayed to, or None to ignore it.
    pub fn accept_cursor(&self, from: &str, claimed_origin: &str) -> Option<(String, Vec<String>)> {
        if !self.is_live() {
            return None;
        }
        match self.role {
            Role::Host => {
                let ok = self.members.iter().any(|m| m.handle == from && m.state == MemberState::Active);
                if !ok {
                    return None;
                }
                // whatever the member claims, it is theirs
                let relay = self
                    .members
                    .iter()
                    .filter(|m| m.state == MemberState::Active && m.handle != from)
                    .map(|m| m.handle.clone())
                    .collect();
                Some((from.to_string(), relay))
            }
            Role::Member => {
                if from != self.host_handle {
                    return None;
                }
                let who = if claimed_origin.is_empty() { from } else { claimed_origin };
                if who == self.my_handle || !self.roster.iter().any(|r| r == who) {
                    return None;
                }
                Some((who.to_string(), Vec::new()))
            }
        }
    }
}

fn merge(mut a: Step, b: Step) -> Step {
    a.absorb(b);
    a
}

/// Character index for a byte offset (rounded down to a character boundary).
/// All sessions this daemon is part of.
pub struct CollabManager {
    sessions: HashMap<u64, CollabSession>,
    next_id: u64,
}

impl Default for CollabManager {
    fn default() -> Self {
        Self::new()
    }
}

impl CollabManager {
    pub fn new() -> Self {
        // Ids come from the host; random starts keep two hosts from colliding
        // (and below 1e9 so they still fit the C editor's `int`).
        let nanos = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.subsec_nanos() as u64)
            .unwrap_or(1);
        CollabManager { sessions: HashMap::new(), next_id: nanos % 1_000_000_000 + 1 }
    }

    pub fn new_id(&mut self) -> u64 {
        let id = self.next_id;
        self.next_id += 1;
        id
    }

    pub fn insert(&mut self, s: CollabSession) {
        self.sessions.insert(s.id, s);
    }

    pub fn get(&mut self, id: u64) -> Option<&mut CollabSession> {
        self.sessions.get_mut(&id)
    }

    pub fn has(&self, id: u64) -> bool {
        self.sessions.contains_key(&id)
    }

    pub fn remove(&mut self, id: u64) {
        self.sessions.remove(&id);
    }

    /// Sessions that are not closed.
    pub fn open_ids(&self) -> Vec<u64> {
        self.sessions.values().filter(|s| !s.is_closed()).map(|s| s.id).collect()
    }

    pub fn all_ids(&self) -> Vec<u64> {
        self.sessions.keys().copied().collect()
    }

    /// Forget closed sessions.
    pub fn cleanup(&mut self) {
        self.sessions.retain(|_, s| !s.is_closed());
    }
}
