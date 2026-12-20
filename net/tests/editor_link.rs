//! The editor <-> daemon link under concurrent edits: a model editor (a String
//! that holds remote edits back while its own are unanswered) against the real
//! `EditorSync`. After any interleaving, both ends must hold the same text.

use forge_net::editsync::{Ack, Edit, EditorSync};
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

fn apply(text: &mut String, e: &Edit) {
    match e {
        Edit::Ins { pos, text: t } => text.insert_str(*pos, t),
        Edit::Del { pos, len } => text.replace_range(*pos..*pos + *len, ""),
    }
}

fn boundaries(s: &str) -> Vec<usize> {
    s.char_indices().map(|(i, _)| i).chain([s.len()]).collect()
}

enum ToEditor {
    Remote(u64, Edit),
    Ack(Ack),
}

struct Editor {
    text: String,
    sent: u64,
    acked: u64,
    seen: u64,
    held: Vec<(u64, Edit)>,
}

impl Editor {
    fn pending(&self) -> bool {
        self.sent > self.acked
    }
    fn receive(&mut self, m: ToEditor) {
        match m {
            ToEditor::Remote(id, e) => {
                if self.pending() {
                    self.held.push((id, e));
                } else {
                    apply(&mut self.text, &e);
                    self.seen = id;
                }
            }
            ToEditor::Ack(a) => {
                self.acked = a.ack;
                self.held.retain(|(id, _)| *id < a.from_id);
                self.held.extend(a.events);
                if !self.pending() {
                    for (id, e) in std::mem::take(&mut self.held) {
                        apply(&mut self.text, &e);
                        self.seen = id;
                    }
                }
            }
        }
    }
}

fn run(seed: u64, steps: usize) {
    let mut rng = Rng(seed | 1);
    let start = "héllo wörld\nsecond line→\n";
    let mut daemon = start.to_string();
    let mut link = EditorSync::new();
    let mut editor = Editor { text: start.to_string(), sent: 0, acked: 0, seen: 0, held: Vec::new() };
    let mut to_daemon: VecDeque<(Edit, u64)> = VecDeque::new();
    let mut to_editor: VecDeque<ToEditor> = VecDeque::new();

    let deliver_daemon = |daemon: &mut String, link: &mut EditorSync, to_editor: &mut VecDeque<ToEditor>, edit: Edit, seen: u64| {
        let (apply_here, ack) = link.local(vec![edit], seen);
        for e in &apply_here {
            apply(daemon, e);
        }
        to_editor.push_back(ToEditor::Ack(ack));
    };

    for _ in 0..steps {
        match rng.below(10) {
            0..=2 => {
                // a remote edit lands on the daemon's copy: one character
                let b = boundaries(&daemon);
                let edit = if rng.below(10) < 3 && b.len() > 1 {
                    let i = rng.below(b.len() - 1);
                    Edit::Del { pos: b[i], len: b[i + 1] - b[i] }
                } else {
                    let ch = ["a", "é", "→", "\n", "z"][rng.below(5)];
                    Edit::Ins { pos: b[rng.below(b.len())], text: ch.into() }
                };
                apply(&mut daemon, &edit);
                let id = link.remote(edit.clone());
                to_editor.push_back(ToEditor::Remote(id, edit));
            }
            3..=5 => {
                // the user types or deletes in the editor
                let b = boundaries(&editor.text);
                let edit = if rng.below(10) < 4 && b.len() > 1 {
                    let i = rng.below(b.len() - 1);
                    let j = (i + 1 + rng.below(4)).min(b.len() - 1);
                    Edit::Del { pos: b[i], len: b[j] - b[i] }
                } else {
                    let t = ["x", "yé", "→→", "\n", "abc"][rng.below(5)];
                    Edit::Ins { pos: b[rng.below(b.len())], text: t.into() }
                };
                apply(&mut editor.text, &edit);
                editor.sent += 1;
                to_daemon.push_back((edit, editor.seen));
            }
            6 | 7 => {
                if let Some((edit, seen)) = to_daemon.pop_front() {
                    deliver_daemon(&mut daemon, &mut link, &mut to_editor, edit, seen);
                }
            }
            _ => {
                if let Some(m) = to_editor.pop_front() {
                    editor.receive(m);
                }
            }
        }
    }
    while !to_daemon.is_empty() || !to_editor.is_empty() {
        if let Some((edit, seen)) = to_daemon.pop_front() {
            deliver_daemon(&mut daemon, &mut link, &mut to_editor, edit, seen);
        }
        if let Some(m) = to_editor.pop_front() {
            editor.receive(m);
        }
    }
    assert!(!editor.pending() && editor.held.is_empty());
    assert_eq!(editor.text, daemon, "seed {seed}: the editor and the daemon disagree");
}

#[test]
fn editor_and_daemon_agree_after_any_interleaving() {
    for seed in 1..=3000u64 {
        run(seed.wrapping_mul(0x9E3779B97F4A7C15), 120);
    }
}

#[test]
fn long_sessions_stay_in_step() {
    for seed in 1..=40u64 {
        run(seed.wrapping_mul(0xD1B54A32D192ED03), 3000);
    }
}
