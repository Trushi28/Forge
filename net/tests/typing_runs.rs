//! Two people type a short run at the same spot at the same time. Each run must
//! stay in one piece ("A>" and "B>", in either order), never interleave.
//!
//! Each side is a daemon (CollabDoc + EditorSync) whose editor typed its second
//! character before the other side's first one had reached it.

use forge_net::crdt::{CollabDoc, CrdtOp};
use forge_net::editsync::{Edit, EditorSync};

struct Side {
    doc: CollabDoc,
    sync: EditorSync,
}

impl Side {
    fn new(agent: u32) -> Self {
        Side { doc: CollabDoc::from_text(agent, "xyz"), sync: EditorSync::new() }
    }

    /// The editor inserted `ch` at char position `pos` (ASCII, so bytes ==
    /// chars), having applied remote edits up to `seen`.
    fn local(&mut self, pos: usize, ch: char, seen: u64) -> Vec<CrdtOp> {
        let (apply, _ack) = self.sync.local(vec![Edit::Ins { pos, text: ch.to_string() }], seen);
        let mut ops = Vec::new();
        for e in apply {
            if let Edit::Ins { pos, text } = e {
                for (i, c) in text.chars().enumerate() {
                    ops.push(self.doc.insert(pos + i, c));
                }
            }
        }
        ops
    }

    fn remote(&mut self, op: &CrdtOp) {
        let (pos, is_insert, len) = self.doc.apply_describe(op);
        assert!(is_insert && len == 1);
        let text = self.doc.text()[pos..pos + len].to_string();
        self.sync.remote(Edit::Ins { pos, text });
    }
}

#[test]
fn concurrent_runs_at_the_same_spot_do_not_interleave() {
    for (a_agent, b_agent) in [(1, 2), (2, 1)] {
        let mut a = Side::new(a_agent);
        let mut b = Side::new(b_agent);

        // both type their first character at the top
        let a1 = a.local(0, 'A', 0);
        let b1 = b.local(0, 'B', 0);
        // each receives the other's first character...
        for op in &b1 { a.remote(op); }
        for op in &a1 { b.remote(op); }
        // ...but its editor types the second one before applying it
        let a2 = a.local(1, '>', 0);
        let b2 = b.local(1, '>', 0);
        for op in &b2 { a.remote(op); }
        for op in &a2 { b.remote(op); }

        let text = a.doc.text();
        assert_eq!(text, b.doc.text(), "copies diverged");
        assert!(
            text == "A>B>xyz" || text == "B>A>xyz",
            "runs interleaved: {text:?} (agents {a_agent}, {b_agent})"
        );
    }
}
