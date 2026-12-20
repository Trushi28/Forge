//! Convergence fuzz: several replicas edit at once through a host that relays,
//! over links that deliver in order per link but interleave freely.

use forge_net::crdt::{CollabDoc, CrdtOp};
use std::collections::VecDeque;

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

struct Member {
    doc: CollabDoc,
    up: VecDeque<(usize, CrdtOp)>,   // member -> host, FIFO
    down: VecDeque<(usize, CrdtOp)>, // host -> member, FIFO; (origin, op)
    active: bool,
}

const ALPHABET: &[char] = &['a', 'b', 'c', 'd', ' ', '\n', 'é', '→', 'z'];

fn random_edit(doc: &mut CollabDoc, rng: &mut Rng) -> Option<CrdtOp> {
    let len = doc.len();
    if len > 0 && rng.below(10) < 3 {
        doc.delete(rng.below(len))
    } else {
        let ch = ALPHABET[rng.below(ALPHABET.len())];
        Some(doc.insert(rng.below(len + 1), ch))
    }
}

/// Run one randomized session. Index 0 is the host; later indexes are members.
fn run(seed: u64, steps: usize, with_churn: bool) {
    let mut rng = Rng(seed | 1);
    let initial = "héllo wörld\nsecond line\n";
    let mut host = CollabDoc::from_text(1, initial);
    let mut next_agent = 2u32;
    let mut members: Vec<Member> = Vec::new();
    let join = |host: &CollabDoc, members: &mut Vec<Member>, next_agent: &mut u32| {
        let agent = *next_agent;
        *next_agent += 1;
        let runs = host.snapshot_runs();
        let json = serde_json::to_string(&runs).unwrap();
        let runs: Vec<_> = serde_json::from_str(&json).unwrap();
        let doc = CollabDoc::from_snapshot(agent, &runs, 1 << 20).unwrap();
        assert_eq!(doc.text(), host.text(), "joiner must start from the host's text");
        members.push(Member { doc, up: VecDeque::new(), down: VecDeque::new(), active: true });
    };
    for _ in 0..3 {
        join(&host, &mut members, &mut next_agent);
    }

    for step in 0..steps {
        match rng.below(10) {
            0..=3 => {
                // a member types
                let live: Vec<usize> = (0..members.len()).filter(|&i| members[i].active).collect();
                if live.is_empty() { continue; }
                let i = live[rng.below(live.len())];
                if let Some(op) = random_edit(&mut members[i].doc, &mut rng) {
                    members[i].up.push_back((i, op));
                }
            }
            4 => {
                // the host types: forwarded to every active member
                if let Some(op) = random_edit(&mut host, &mut rng) {
                    for m in members.iter_mut().filter(|m| m.active) {
                        m.down.push_back((usize::MAX, op.clone()));
                    }
                }
            }
            5..=7 => {
                // deliver one op from a random member to the host, which relays it
                let ready: Vec<usize> = (0..members.len()).filter(|&i| !members[i].up.is_empty()).collect();
                if ready.is_empty() { continue; }
                let i = ready[rng.below(ready.len())];
                let (origin, op) = members[i].up.pop_front().unwrap();
                host.apply_op(&op);
                for (j, m) in members.iter_mut().enumerate() {
                    if j != origin && m.active {
                        m.down.push_back((origin, op.clone()));
                    }
                }
            }
            8 => {
                // deliver one op from the host to a random member
                let ready: Vec<usize> = (0..members.len()).filter(|&i| !members[i].down.is_empty()).collect();
                if ready.is_empty() { continue; }
                let i = ready[rng.below(ready.len())];
                let (_, op) = members[i].down.pop_front().unwrap();
                members[i].doc.apply_op(&op);
            }
            _ => {
                if !with_churn { continue; }
                if rng.below(2) == 0 && members.iter().filter(|m| m.active).count() < 6 {
                    join(&host, &mut members, &mut next_agent);   // late joiner, fresh agent id
                } else if let Some(i) = (0..members.len()).find(|&i| members[i].active && step % 3 == i % 3) {
                    members[i].active = false;                    // leaves; its undelivered ops are lost
                    members[i].down.clear();
                    members[i].up.clear();
                }
            }
        }
    }

    // drain everything
    loop {
        let mut moved = false;
        for i in 0..members.len() {
            while let Some((origin, op)) = members[i].up.pop_front() {
                moved = true;
                host.apply_op(&op);
                for (j, m) in members.iter_mut().enumerate() {
                    if j != origin && m.active {
                        m.down.push_back((origin, op.clone()));
                    }
                }
            }
        }
        for m in members.iter_mut() {
            while let Some((_, op)) = m.down.pop_front() {
                moved = true;
                m.doc.apply_op(&op);
            }
        }
        if !moved { break; }
    }
    let want = host.text();
    for (i, m) in members.iter().enumerate().filter(|(_, m)| m.active) {
        assert_eq!(m.doc.text(), want, "seed {seed}: member {i} diverged from the host");
    }
}

#[test]
fn three_agents_converge_without_churn() {
    for seed in 1..=300u64 {
        run(seed.wrapping_mul(0x9E3779B97F4A7C15), 400, false);
    }
}

#[test]
fn late_joiners_and_leavers_converge() {
    for seed in 1..=300u64 {
        run(seed.wrapping_mul(0xD1B54A32D192ED03), 500, true);
    }
}

#[test]
fn apply_describe_matches_a_text_diff() {
    let mut rng = Rng(77);
    let mut a = CollabDoc::from_text(1, "héllo → wörld\nline");
    let mut b = CollabDoc::from_text(2, "héllo → wörld\nline");
    for _ in 0..3000 {
        let op = if rng.below(2) == 0 {
            random_edit(&mut a, &mut rng)
        } else {
            None
        };
        let Some(op) = op else {
            if let Some(op) = random_edit(&mut b, &mut rng) { a.apply_op(&op); b.apply_op(&op); }
            continue;
        };
        let before = b.text();
        let (pos, is_insert, len) = b.apply_describe(&op);
        let after = b.text();
        if len == 0 {
            assert_eq!(before, after);
        } else if is_insert {
            assert_eq!(&after[pos..pos + len], &op_char(&op).to_string());
            assert_eq!(format!("{}{}", &before[..pos], &before[pos..]), before);
            assert_eq!(after.len(), before.len() + len);
            assert_eq!(&after[..pos], &before[..pos]);
            assert_eq!(&after[pos + len..], &before[pos..]);
        } else {
            assert_eq!(after.len() + len, before.len());
            assert_eq!(&after[..pos], &before[..pos]);
            assert_eq!(&after[pos..], &before[pos + len..]);
        }
        a.apply_op(&op);
        assert_eq!(a.text(), b.text());
    }
}

fn op_char(op: &CrdtOp) -> char {
    match op {
        CrdtOp::Insert { value, .. } => *value,
        _ => unreachable!(),
    }
}

#[test]
fn snapshot_round_trip_keeps_tombstones_and_ids() {
    let mut a = CollabDoc::from_text(1, "abcdef");
    let mut b = CollabDoc::from_text(2, "abcdef");
    let o1 = a.insert(3, 'X');
    let o2 = b.delete(1).unwrap();
    a.apply_op(&o2);
    b.apply_op(&o1);
    a.delete(0);
    let runs = a.snapshot_runs();
    assert!(runs.iter().any(|r| r.deleted), "tombstones are part of the snapshot");
    let mut c = CollabDoc::from_snapshot(3, &runs, 1000).unwrap();
    assert_eq!(c.text(), a.text());
    // an op that refers to a deleted character still lands correctly
    let late = a.insert(1, 'Q');
    c.apply_op(&late);
    assert_eq!(c.text(), a.text());
    assert!(CollabDoc::from_snapshot(3, &runs, 3).is_err(), "size cap");
    let dup = vec![runs[0].clone(), runs[0].clone()];
    assert!(CollabDoc::from_snapshot(3, &dup, 1000).is_err(), "repeated ids are refused");
}
