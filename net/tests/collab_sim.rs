//! The co-editing protocol without a network: sessions exchange messages
//! through a pool that delivers them in random order, sometimes twice.

use forge_net::collab::{
    CollabSession, Event, MemberState, Role, SessionState, Step, StreamBody, MAX_MEMBERS,
};
use forge_net::crdt::{CharId, CrdtOp};
use std::collections::BTreeMap;
use std::time::{Duration, Instant};

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        self.0
    }
    fn below(&mut self, n: usize) -> usize {
        if n == 0 { 0 } else { (self.next() % n as u64) as usize }
    }
}

enum Msg {
    Stream { seq: u64, body: StreamBody },
    Accept,
    End,
}

struct Sim {
    sessions: BTreeMap<String, CollabSession>,
    pool: Vec<(String, String, Msg)>, // (to, from, msg)
    events: BTreeMap<String, Vec<Event>>,
    now: Instant,
}

impl Sim {
    fn new(initial: &str) -> Sim {
        let mut sessions = BTreeMap::new();
        sessions.insert("host".to_string(), CollabSession::new_host(1, "f.txt", "host", initial));
        Sim { sessions, pool: Vec::new(), events: BTreeMap::new(), now: Instant::now() }
    }

    fn apply(&mut self, who: &str, step: Step) {
        for send in step.sends {
            self.pool.push((send.to, who.to_string(), Msg::Stream { seq: send.seq, body: send.body }));
        }
        for to in step.end_notify {
            self.pool.push((to, who.to_string(), Msg::End));
        }
        self.events.entry(who.to_string()).or_default().extend(step.events);
    }

    fn invite(&mut self, name: &str) -> Result<(), String> {
        let agent = self.sessions.get_mut("host").unwrap().invite(name, "")?;
        self.sessions
            .insert(name.to_string(), CollabSession::new_member(1, "f.txt", name, "host", agent));
        // the member accepts: the answer travels like any other message
        self.pool.push(("host".into(), name.into(), Msg::Accept));
        Ok(())
    }

    fn deliver(&mut self, idx: usize, dup: bool) {
        let (to, from, msg) = self.pool.swap_remove(idx);
        let (seq, body) = match &msg {
            Msg::Stream { seq, body } => (Some(*seq), Some(body.clone())),
            _ => (None, None),
        };
        if dup {
            // the same message arrives a second time later
            let again = match &msg {
                Msg::Stream { seq, body } => Msg::Stream { seq: *seq, body: body.clone() },
                Msg::Accept => Msg::Accept,
                Msg::End => Msg::End,
            };
            self.pool.push((to.clone(), from.clone(), again));
        }
        let now = self.now;
        let Some(s) = self.sessions.get_mut(&to) else { return };
        let step = match msg {
            Msg::Stream { .. } => s.on_stream(&from, seq.unwrap(), body.unwrap(), now),
            Msg::Accept => s.on_accept(&from),
            Msg::End => s.on_end(&from),
        };
        self.apply(&to, step);
    }

    fn drain(&mut self, rng: &mut Rng) {
        let mut guard = 0;
        while !self.pool.is_empty() {
            let i = rng.below(self.pool.len());
            self.deliver(i, false);
            guard += 1;
            assert!(guard < 200_000, "the pool never drains");
        }
    }

    fn live(&self) -> Vec<String> {
        self.sessions.iter().filter(|(_, s)| s.is_live()).map(|(n, _)| n.clone()).collect()
    }
}

fn type_somewhere(sim: &mut Sim, who: &str, rng: &mut Rng) {
    let s = sim.sessions.get_mut(who).unwrap();
    if !s.is_live() {
        return;
    }
    let text = s.text();
    let pos = if text.is_empty() { 0 } else { rng.below(text.len() + 1) };
    let step = if rng.below(10) < 3 && !text.is_empty() {
        let start = text.char_indices().map(|(i, _)| i).nth(rng.below(text.chars().count())).unwrap();
        let ch: String = text[start..].chars().next().unwrap().to_string();
        s.local_edit(start, false, &ch, u64::MAX)
    } else {
        let piece = ["a", "é", "→→", "\n", "xyz", " "][rng.below(6)];
        s.local_edit(pos, true, piece, u64::MAX)
    };
    sim.apply(who, step);
}

fn check_converged(sim: &Sim) {
    let host = &sim.sessions["host"];
    let want = host.text();
    for name in sim.live() {
        assert_eq!(sim.sessions[&name].text(), want, "{name} diverged from the host");
    }
    // everyone live agrees on who is in the room
    let roster: Vec<String> = host.roster().to_vec();
    for name in sim.live() {
        if name != "host" {
            assert_eq!(sim.sessions[&name].roster(), roster.as_slice(), "{name}'s roster");
        }
    }
}

#[test]
fn many_people_converge_through_a_shuffled_network() {
    for seed in 1..=150u64 {
        let mut rng = Rng(seed.wrapping_mul(0x9E3779B97F4A7C15) | 1);
        let mut sim = Sim::new("héllo wörld\nsecond line\n");
        let names = ["ann", "bob", "cy", "di", "eve"];
        let mut invited = 0;
        for _ in 0..600 {
            match rng.below(12) {
                0 if invited < names.len() => {
                    // refused once everyone has left and the session has closed
                    if sim.invite(names[invited]).is_ok() {
                        invited += 1;
                    } else {
                        assert!(sim.sessions["host"].is_closed());
                    }
                }
                1..=5 => {
                    let who: Vec<String> = sim.live();
                    if !who.is_empty() {
                        let w = who[rng.below(who.len())].clone();
                        type_somewhere(&mut sim, &w, &mut rng);
                    }
                }
                6..=9 if !sim.pool.is_empty() => {
                    let i = rng.below(sim.pool.len());
                    let dup = rng.below(8) == 0;
                    sim.deliver(i, dup);
                }
                10 => {
                    // a member leaves
                    let members: Vec<String> =
                        sim.live().into_iter().filter(|n| n != "host").collect();
                    if !members.is_empty() && rng.below(3) == 0 {
                        let m = members[rng.below(members.len())].clone();
                        let step = sim.sessions.get_mut(&m).unwrap().end_local();
                        sim.apply(&m, step);
                    }
                }
                _ => {}
            }
        }
        sim.drain(&mut rng);
        check_converged(&sim);
    }
}

#[test]
fn the_host_ending_ends_it_for_everyone() {
    let mut rng = Rng(5);
    let mut sim = Sim::new("abc");
    sim.invite("ann").unwrap();
    sim.invite("bob").unwrap();
    sim.drain(&mut rng);
    assert_eq!(sim.live().len(), 3);
    let step = sim.sessions.get_mut("host").unwrap().end_local();
    sim.apply("host", step);
    sim.drain(&mut rng);
    for n in ["ann", "bob", "host"] {
        assert!(sim.sessions[n].is_closed(), "{n} should be closed");
    }
    assert!(sim.events["ann"].iter().any(|e| matches!(e, Event::Ended { .. })));
}

#[test]
fn a_member_leaving_updates_the_others_and_the_session_carries_on() {
    let mut rng = Rng(9);
    let mut sim = Sim::new("abc");
    sim.invite("ann").unwrap();
    sim.invite("bob").unwrap();
    sim.drain(&mut rng);
    let step = sim.sessions.get_mut("ann").unwrap().end_local();
    sim.apply("ann", step);
    sim.drain(&mut rng);
    assert!(sim.sessions["ann"].is_closed());
    assert!(sim.sessions["host"].is_live() && sim.sessions["bob"].is_live());
    assert_eq!(sim.sessions["bob"].roster(), ["host", "bob"]);
    assert!(sim.events["host"].iter().any(|e| matches!(e, Event::MemberLeft { handle, .. } if handle == "ann")));
    // last member leaves: the host's session ends
    let step = sim.sessions.get_mut("bob").unwrap().end_local();
    sim.apply("bob", step);
    sim.drain(&mut rng);
    assert!(sim.sessions["host"].is_closed());
}

#[test]
fn a_late_joiner_gets_a_working_copy_and_a_fresh_agent() {
    let mut rng = Rng(3);
    let mut sim = Sim::new("start");
    sim.invite("ann").unwrap();
    sim.drain(&mut rng);
    for _ in 0..80 {
        type_somewhere(&mut sim, "host", &mut rng);
        type_somewhere(&mut sim, "ann", &mut rng);
    }
    sim.drain(&mut rng);
    sim.invite("bob").unwrap();
    // edits keep flowing while bob's document is on its way
    for _ in 0..40 {
        type_somewhere(&mut sim, "host", &mut rng);
        type_somewhere(&mut sim, "ann", &mut rng);
        if !sim.pool.is_empty() {
            let i = rng.below(sim.pool.len());
            sim.deliver(i, false);
        }
        type_somewhere(&mut sim, "bob", &mut rng);
    }
    sim.drain(&mut rng);
    for _ in 0..40 {
        type_somewhere(&mut sim, "bob", &mut rng);
    }
    sim.drain(&mut rng);
    check_converged(&sim);
    assert_eq!(sim.sessions["bob"].my_agent, 3, "agent ids are handed out in order");
}

#[test]
fn a_big_document_travels_in_pieces() {
    let mut rng = Rng(11);
    let big: String = (0..150_000).map(|i| if i % 61 == 60 { '\n' } else { 'a' }).collect();
    let mut sim = Sim::new(&big);
    sim.invite("ann").unwrap();
    sim.drain(&mut rng);
    let snapshots = sim.events.get("ann").map(|v| v.len()).unwrap_or(0);
    assert!(snapshots >= 1);
    assert_eq!(sim.sessions["ann"].text(), big);
}

fn insert_op(agent: u32, seq: u32) -> CrdtOp {
    CrdtOp::Insert { id: CharId { agent, seq }, value: 'x', parent: None }
}

fn joined_pair() -> Sim {
    let mut rng = Rng(1);
    let mut sim = Sim::new("abc");
    sim.invite("ann").unwrap();
    sim.invite("bob").unwrap();
    sim.drain(&mut rng);
    sim
}

#[test]
fn a_member_cannot_write_under_someone_elses_id_or_jump_the_clock() {
    for (agent, seq, why) in [(1u32, 10u32, "the host's id"), (3, 10, "another member's id"), (2, u32::MAX, "a huge clock")] {
        let mut sim = joined_pair();
        let now = sim.now;
        // ann is agent 2, bob is agent 3
        let step = sim.sessions.get_mut("host").unwrap().on_stream(
            "ann",
            0,
            StreamBody::Ops { ops: vec![insert_op(agent, seq)], origin: String::new() },
            now,
        );
        assert!(step.end_notify.contains(&"ann".to_string()), "{why}: ann should be dropped");
        assert_eq!(sim.sessions["host"].text(), "abc", "{why}: nothing may be applied");
        assert!(step.sends.iter().all(|s| s.to != "bob" || matches!(s.body, StreamBody::Roster { .. })),
            "{why}: the edit must not be relayed");
    }
}

#[test]
fn a_member_cannot_send_snapshots_or_rosters() {
    let mut sim = joined_pair();
    let now = sim.now;
    let step = sim.sessions.get_mut("host").unwrap().on_stream(
        "ann",
        0,
        StreamBody::Roster { members: vec!["host".into(), "mallory".into()] },
        now,
    );
    assert!(step.end_notify.contains(&"ann".to_string()));
    assert_eq!(sim.sessions["host"].roster(), ["host", "bob"]);
}

#[test]
fn strangers_are_ignored_by_the_host() {
    let mut sim = joined_pair();
    let now = sim.now;
    let step = sim.sessions.get_mut("host").unwrap().on_stream(
        "mallory",
        0,
        StreamBody::Ops { ops: vec![insert_op(9, 5)], origin: String::new() },
        now,
    );
    assert_eq!(step, Step::default());
    // and answers nobody asked for do nothing
    assert_eq!(sim.sessions.get_mut("host").unwrap().on_accept("mallory"), Step::default());
}

#[test]
fn a_member_only_listens_to_its_host() {
    let mut sim = joined_pair();
    let now = sim.now;
    let step = sim.sessions.get_mut("ann").unwrap().on_stream(
        "bob", // a fellow member trying to talk directly
        99,
        StreamBody::Ops { ops: vec![insert_op(3, 5)], origin: "host".into() },
        now,
    );
    assert_eq!(step, Step::default());
    assert_eq!(sim.sessions["ann"].text(), "abc");
}

#[test]
fn a_gap_that_never_closes_drops_the_member() {
    let mut sim = joined_pair();
    let t0 = sim.now;
    // ann's message 1 arrives but message 0 never does
    let step = sim.sessions.get_mut("host").unwrap().on_stream(
        "ann",
        1,
        StreamBody::Ops { ops: vec![insert_op(2, 5)], origin: String::new() },
        t0,
    );
    assert!(step.events.is_empty(), "held back, not applied");
    assert_eq!(sim.sessions["host"].text(), "abc");
    assert_eq!(sim.sessions.get_mut("host").unwrap().check_stalls(t0 + Duration::from_secs(5)), Step::default());
    let step = sim.sessions.get_mut("host").unwrap().check_stalls(t0 + Duration::from_secs(20));
    assert!(step.events.iter().any(|e| matches!(e, Event::MemberLeft { handle, .. } if handle == "ann")));
    assert!(step.end_notify.contains(&"ann".to_string()));
    assert_eq!(sim.sessions["host"].roster(), ["host", "bob"]);
}

#[test]
fn a_flood_of_future_messages_is_refused() {
    let mut sim = joined_pair();
    let now = sim.now;
    let mut dropped = false;
    for seq in 1..500u64 {
        let step = sim.sessions.get_mut("host").unwrap().on_stream(
            "ann",
            seq,
            StreamBody::Ops { ops: vec![insert_op(2, seq as u32)], origin: String::new() },
            now,
        );
        if step.end_notify.contains(&"ann".to_string()) {
            dropped = true;
            break;
        }
    }
    assert!(dropped, "buffering messages from the future must be bounded");
}

#[test]
fn a_failed_send_removes_that_member_only() {
    let mut sim = joined_pair();
    let step = sim.sessions.get_mut("host").unwrap().on_send_failed("ann");
    assert!(step.events.iter().any(|e| matches!(e, Event::MemberLeft { handle, .. } if handle == "ann")));
    assert!(sim.sessions["host"].is_live());
    // a member that cannot reach the host is out of the session
    let step = sim.sessions.get_mut("bob").unwrap().on_send_failed("host");
    assert!(step.events.iter().any(|e| matches!(e, Event::Ended { .. })));
    assert!(sim.sessions["bob"].is_closed());
}

#[test]
fn cursors_are_attributed_by_the_host_not_claimed_by_members() {
    let sim = joined_pair();
    let host = &sim.sessions["host"];
    // ann claims to be bob: the host knows better
    let (who, relay) = host.accept_cursor("ann", "bob").unwrap();
    assert_eq!(who, "ann");
    assert_eq!(relay, vec!["bob".to_string()]);
    assert!(host.accept_cursor("mallory", "").is_none());

    // a member trusts an origin only from the host, and only for someone in the room
    let bob = &sim.sessions["bob"];
    assert_eq!(bob.accept_cursor("host", "ann").unwrap().0, "ann");
    assert_eq!(bob.accept_cursor("host", "").unwrap().0, "host");
    assert!(bob.accept_cursor("host", "stranger").is_none());
    assert!(bob.accept_cursor("host", "bob").is_none(), "not your own cursor back");
    assert!(bob.accept_cursor("ann", "host").is_none(), "members do not talk to each other");
}

#[test]
fn the_room_has_a_limit_and_each_guest_a_distinct_agent() {
    let mut s = CollabSession::new_host(1, "f", "host", "");
    let mut agents = std::collections::HashSet::new();
    for i in 0..MAX_MEMBERS {
        assert!(agents.insert(s.invite(&format!("m{i}"), "").unwrap()));
    }
    assert!(s.invite("extra", "").is_err());
    assert_eq!(s.role, Role::Host);
    assert_eq!(s.state, SessionState::Pending);
    assert!(s.members().all(|m| m.state == MemberState::Invited));
}

// ── Editors attached to the sessions ──────────────────────────────────
//
// Everything above types straight into a session's text. A real editor sits
// beside its daemon on a link of its own, and keeps typing while remote edits
// are on their way. This model editor behaves like the C one: it holds remote
// edits back while any of its own are unanswered.

#[derive(Default)]
struct ModelEditor {
    joined: bool,
    text: String,
    sent: u64,
    acked: u64,
    seen: u64,
    held: Vec<(u64, usize, bool, usize, String)>, // id, pos, is_insert, len, text
    outbox: Vec<(usize, bool, String, u64)>,      // pos, is_insert, text, seen (FIFO)
}

impl ModelEditor {
    fn apply(&mut self, pos: usize, is_insert: bool, len: usize, text: &str) {
        if is_insert {
            self.text.insert_str(pos, text);
        } else {
            self.text.replace_range(pos..pos + len, "");
        }
    }
    fn hear(&mut self, ev: Event) {
        match ev {
            Event::Joined { text } => {
                self.text = text;
                self.joined = true;
            }
            Event::Remote { id, pos, is_insert, len, text, .. } => {
                if self.sent > self.acked {
                    self.held.push((id, pos, is_insert, len, text));
                } else {
                    self.apply(pos, is_insert, len, &text);
                    self.seen = id;
                }
            }
            Event::Ack { ack, from_id } => {
                self.acked = ack;
                self.held.retain(|h| h.0 < from_id);
            }
            _ => {}
        }
        if self.sent == self.acked {
            for (id, pos, is_insert, len, text) in std::mem::take(&mut self.held) {
                self.apply(pos, is_insert, len, &text);
                self.seen = id;
            }
        }
    }
    fn type_something(&mut self, rng: &mut Rng) {
        let bounds: Vec<usize> =
            self.text.char_indices().map(|(i, _)| i).chain([self.text.len()]).collect();
        let (pos, is_insert, text) = if rng.below(10) < 3 && bounds.len() > 1 {
            let i = rng.below(bounds.len() - 1);
            let j = (i + 1 + rng.below(3)).min(bounds.len() - 1);
            (bounds[i], false, self.text[bounds[i]..bounds[j]].to_string())
        } else {
            (bounds[rng.below(bounds.len())], true, ["x", "é", "→→", "\n", "abc"][rng.below(5)].to_string())
        };
        self.apply(pos, is_insert, text.len(), &text);
        self.sent += 1;
        self.outbox.push((pos, is_insert, text, self.seen));
    }
}

#[test]
fn editors_that_type_while_edits_are_in_flight_end_up_with_the_same_text() {
    for seed in 1..=120u64 {
        let mut rng = Rng(seed.wrapping_mul(0x9E3779B97F4A7C15) | 1);
        let start = "héllo wörld\nsecond line\n";
        let mut sim = Sim::new(start);
        let names = ["host", "bob", "cy"];
        let mut editors: BTreeMap<String, ModelEditor> = BTreeMap::new();
        editors.insert("host".into(), ModelEditor { text: start.into(), ..Default::default() });
        for n in &names[1..] {
            sim.invite(n).unwrap();
            editors.insert((*n).into(), ModelEditor::default());
        }
        let pump = |sim: &mut Sim, editors: &mut BTreeMap<String, ModelEditor>, who: &str| {
            if let Some(evs) = sim.events.get_mut(who) {
                if !evs.is_empty() {
                    let ev = evs.remove(0);
                    editors.get_mut(who).unwrap().hear(ev);
                    return true;
                }
            }
            false
        };
        for _ in 0..400 {
            let who = names[rng.below(3)];
            // the host's editor starts sending once the first guest has accepted
            if who == "host" && sim.sessions["host"].is_live() {
                editors.get_mut("host").unwrap().joined = true;
            }
            match rng.below(10) {
                0..=3 => {
                    if editors[who].joined {
                        editors.get_mut(who).unwrap().type_something(&mut rng);
                    }
                }
                4 | 5 => {
                    let e = editors.get_mut(who).unwrap();
                    if !e.outbox.is_empty() {
                        let (pos, ins, text, seen) = e.outbox.remove(0);
                        let step = sim.sessions.get_mut(who).unwrap().local_edit(pos, ins, &text, seen);
                        sim.apply(who, step);
                    }
                }
                6 | 7 => {
                    pump(&mut sim, &mut editors, who);
                }
                _ => {
                    if !sim.pool.is_empty() {
                        let i = rng.below(sim.pool.len());
                        sim.deliver(i, rng.below(8) == 0);
                    }
                }
            }
        }
        // let everything settle
        for _ in 0..100_000 {
            let mut moved = false;
            for who in names {
                let e = editors.get_mut(who).unwrap();
                if !e.outbox.is_empty() {
                    let (pos, ins, text, seen) = e.outbox.remove(0);
                    let step = sim.sessions.get_mut(who).unwrap().local_edit(pos, ins, &text, seen);
                    sim.apply(who, step);
                    moved = true;
                }
                moved |= pump(&mut sim, &mut editors, who);
            }
            if !sim.pool.is_empty() {
                let i = rng.below(sim.pool.len());
                sim.deliver(i, false);
                moved = true;
            }
            if !moved {
                break;
            }
        }
        let want = sim.sessions["host"].text();
        for who in sim.live() {
            assert_eq!(sim.sessions[&who].text(), want, "seed {seed}: {who}'s daemon diverged");
            let e = &editors[&who];
            assert_eq!(e.text, want, "seed {seed}: {who}'s editor diverged from its daemon");
        }
    }
}
