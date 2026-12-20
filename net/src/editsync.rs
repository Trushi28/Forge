//! Keeping the editor's buffer and the daemon's CRDT copy in step.
//!
//! The editor and the daemon are two replicas joined by one ordered link. The
//! editor sends edits as byte positions in *its* buffer; the daemon applies
//! remote edits to its copy and tells the editor where. Both can happen at
//! once, so a position can be stale by the time it arrives (the editor typed
//! while a remote edit was already on its way). This module fixes that on the
//! daemon's side, so the editor stays simple:
//!
//! * Every edit the daemon sends the editor gets an id, and stays in
//!   `unapplied` until the editor says (with its next edit) that it applied it.
//! * An edit from the editor says which remote edit it had applied last
//!   (`seen`). Whatever came after is concurrent: the daemon transforms the
//!   editor's edit past it before touching the CRDT, and rebases the
//!   unapplied remote edits past the editor's edit, and sends those back with
//!   the acknowledgement.
//! * The editor holds remote edits back while any of its own are unanswered,
//!   and applies the rebased ones once every edit has been acknowledged.
//!
//! Positions are bytes at character boundaries. Remote edits are one
//! character each; editor edits can be longer. Ties between two inserts at the
//! same spot go to the editor's edit first: the CRDT puts a new character
//! straight after the visible one before it, ahead of anything concurrent
//! there, so this is the order the document ends up in. Putting the remote
//! edit first would move the editor's character to after it, splitting a word
//! being typed (two people typing "A>" and "B>" at once gave "AB>>").

#[derive(Debug, Clone, PartialEq)]
pub enum Edit {
    Ins { pos: usize, text: String },
    Del { pos: usize, len: usize },
}

impl Edit {
    fn len(&self) -> usize {
        match self {
            Edit::Ins { text, .. } => text.len(),
            Edit::Del { len, .. } => *len,
        }
    }
}

/// `a`, rewritten to apply after `b`, when both were made against the same text.
/// `a_first` decides who goes first when two inserts land on the same spot.
pub fn transform(a: &Edit, b: &Edit, a_first: bool) -> Vec<Edit> {
    match (a, b) {
        (Edit::Ins { pos: p, text }, Edit::Ins { pos: q, text: s }) => {
            let shifted = *q < *p || (*q == *p && !a_first);
            vec![Edit::Ins { pos: if shifted { p + s.len() } else { *p }, text: text.clone() }]
        }
        (Edit::Ins { pos: p, text }, Edit::Del { pos: q, len: l }) => {
            let pos = if *p <= *q {
                *p
            } else if *p >= q + l {
                p - l
            } else {
                *q // inside the deleted stretch: it lands where that stretch was
            };
            vec![Edit::Ins { pos, text: text.clone() }]
        }
        (Edit::Del { pos: p, len: l }, Edit::Ins { pos: q, text: s }) => {
            if *q <= *p {
                vec![Edit::Del { pos: p + s.len(), len: *l }]
            } else if *q >= p + l {
                vec![a.clone()]
            } else {
                // text was inserted in the middle of the range: delete the two halves
                vec![
                    Edit::Del { pos: *p, len: q - p },
                    Edit::Del { pos: p + s.len(), len: p + l - q },
                ]
            }
        }
        (Edit::Del { pos: p, len: l }, Edit::Del { pos: q, len: m }) => {
            if p + l <= *q {
                vec![a.clone()]
            } else if q + m <= *p {
                vec![Edit::Del { pos: p - m, len: *l }]
            } else {
                let overlap = (p + l).min(q + m) - (*p).max(*q);
                let left = *l - overlap;
                if left == 0 {
                    vec![]
                } else {
                    vec![Edit::Del { pos: (*p).min(*q), len: left }]
                }
            }
        }
    }
}

/// Transform two lists of edits made against the same text: returns
/// (a after b, b after a).
pub fn transform_lists(a: Vec<Edit>, b: Vec<Edit>, a_first: bool) -> (Vec<Edit>, Vec<Edit>) {
    if a.is_empty() || b.is_empty() {
        return (a, b);
    }
    if a.len() == 1 && b.len() == 1 {
        return (transform(&a[0], &b[0], a_first), transform(&b[0], &a[0], !a_first));
    }
    if a.len() > 1 {
        let (a1, b1) = transform_lists(vec![a[0].clone()], b, a_first);
        let (a2, b2) = transform_lists(a[1..].to_vec(), b1, a_first);
        return ([a1, a2].concat(), b2);
    }
    let (a1, b1) = transform_lists(a, vec![b[0].clone()], a_first);
    let (a2, b2) = transform_lists(a1, b[1..].to_vec(), a_first);
    (a2, [b1, b2].concat())
}

/// What the daemon remembers about the editor it is talking to.
#[derive(Debug, Default)]
pub struct EditorSync {
    /// Editor edits answered so far.
    ops_processed: u64,
    next_id: u64,
    /// Remote edits sent to the editor that it has not yet reported applying,
    /// in the order the editor will apply them (rebased as needed).
    unapplied: Vec<(u64, Edit)>,
}

/// The answer to an editor edit.
#[derive(Debug, Clone, PartialEq)]
pub struct Ack {
    /// How many editor edits have now been answered.
    pub ack: u64,
    /// The editor should drop any held remote edit with an id from here on
    /// and use `events` instead.
    pub from_id: u64,
    pub events: Vec<(u64, Edit)>,
}

impl EditorSync {
    pub fn new() -> Self {
        EditorSync { ops_processed: 0, next_id: 1, unapplied: Vec::new() }
    }

    /// A remote edit was applied to the daemon's copy; the editor must too.
    /// Returns its id.
    pub fn remote(&mut self, edit: Edit) -> u64 {
        let id = self.next_id;
        self.next_id += 1;
        self.unapplied.push((id, edit));
        id
    }

    /// An edit from the editor, made after it had applied remote edits up to
    /// `seen`. Returns the edits to apply to the daemon's copy, and the answer.
    pub fn local(&mut self, edit: Vec<Edit>, seen: u64) -> (Vec<Edit>, Ack) {
        self.unapplied.retain(|(id, _)| *id > seen);
        let mut e = edit;
        let mut rebased: Vec<(u64, Edit)> = Vec::with_capacity(self.unapplied.len());
        for (id, u) in std::mem::take(&mut self.unapplied) {
            let (u_after, e_after) = transform_lists(vec![u], e, false);
            e = e_after;
            // A remote edit that gets split keeps one id for all its pieces, so
            // ids never go backwards and "applied up to id N" stays meaningful.
            for piece in u_after {
                if piece.len() > 0 {
                    rebased.push((id, piece));
                }
            }
        }
        self.unapplied = rebased.clone();
        self.ops_processed += 1;
        let ack = Ack { ack: self.ops_processed, from_id: seen.saturating_add(1), events: rebased };
        (e, ack)
    }

    /// The editor reported (with no edit of its own) that it applied up to `seen`.
    pub fn seen(&mut self, seen: u64) {
        self.unapplied.retain(|(id, _)| *id > seen);
    }

    /// The oldest remote edit the editor has not confirmed, if any.
    pub fn oldest(&self) -> Option<u64> {
        self.unapplied.first().map(|(id, _)| *id)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn apply(text: &mut String, e: &Edit) {
        match e {
            Edit::Ins { pos, text: t } => text.insert_str(*pos, t),
            Edit::Del { pos, len } => {
                text.replace_range(*pos..*pos + *len, "");
            }
        }
    }

    fn apply_all(text: &mut String, es: &[Edit]) {
        for e in es {
            apply(text, e);
        }
    }

    #[test]
    fn a_delete_split_by_an_insert_deletes_both_halves() {
        let a = Edit::Del { pos: 1, len: 3 };
        let b = Edit::Ins { pos: 2, text: "X".into() };
        let after = transform(&a, &b, false);
        assert_eq!(after.len(), 2);
        let mut s = "abcde".to_string();
        apply(&mut s, &b);
        apply_all(&mut s, &after);
        assert_eq!(s, "aXe");
    }

    /// TP1: both orders give the same text.
    #[test]
    fn transforms_converge_on_every_small_case() {
        let base = "héllo";
        let boundaries: Vec<usize> = base.char_indices().map(|(i, _)| i).chain([base.len()]).collect();
        let mut cases: Vec<Edit> = Vec::new();
        for &p in &boundaries {
            cases.push(Edit::Ins { pos: p, text: "→x".into() });
            for &q in &boundaries {
                if q > p {
                    cases.push(Edit::Del { pos: p, len: q - p });
                }
            }
        }
        for a in &cases {
            for b in &cases {
                for a_first in [true, false] {
                    let mut left = base.to_string();
                    apply(&mut left, a);
                    apply_all(&mut left, &transform(b, a, !a_first));
                    let mut right = base.to_string();
                    apply(&mut right, b);
                    apply_all(&mut right, &transform(a, b, a_first));
                    assert_eq!(left, right, "a={a:?} b={b:?} a_first={a_first}");
                }
            }
        }
    }
}
