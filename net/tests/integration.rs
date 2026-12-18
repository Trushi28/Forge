//! Integration tests for the forge-net layer.
//!
//! These test the key subsystems together:
//!   - CRDT convergence across multiple peers
//!   - Collab session lifecycle
//!   - IPC message serialization/deserialization
//!   - Guild state management

use forge_net::crdt::CollabDoc;
use forge_net::collab::{CollabManager, SessionState};
use forge_net::guild::{GuildPeer, GuildState};
use forge_net::ipc::{IncomingMsg, OutgoingMsg};
use std::time::SystemTime;

// ═══════════════════════════════════════════════════════════════
// CRDT convergence tests
// ═══════════════════════════════════════════════════════════════

#[test]
fn test_crdt_two_peer_convergence() {
    // Simulate two peers making interleaved edits
    let mut peer1 = CollabDoc::from_text(1, "Hello");
    let mut peer2 = CollabDoc::from_text(2, "Hello");

    // Peer1 inserts " World" at end
    let ops1: Vec<_> = " World".chars().enumerate().map(|(i, c)| {
        peer1.insert(5 + i, c)
    }).collect();

    // Peer2 inserts "!" at end (before receiving peer1's ops)
    let op2 = peer2.insert(5, '!');

    // Exchange ops
    for op in &ops1 {
        peer2.apply_op(op);
    }
    peer1.apply_op(&op2);

    // Both should converge
    assert_eq!(peer1.text(), peer2.text());
    // The text should contain all characters
    let text = peer1.text();
    assert!(text.contains("Hello"), "should contain Hello");
    assert!(text.contains("World"), "should contain World");
    assert!(text.contains("!"), "should contain !");
}

#[test]
fn test_crdt_three_peer_convergence() {
    // Three peers all start from same text
    let mut p1 = CollabDoc::from_text(1, "abc");
    let mut p2 = CollabDoc::from_text(2, "abc");
    let mut p3 = CollabDoc::from_text(3, "abc");

    // Each peer inserts at position 1
    let op1 = p1.insert(1, 'X');
    let op2 = p2.insert(1, 'Y');
    let op3 = p3.insert(1, 'Z');

    // Exchange all ops
    for op in [&op1, &op2, &op3] {
        p1.apply_op(op);
        p2.apply_op(op);
        p3.apply_op(op);
    }

    // All three must converge
    assert_eq!(p1.text(), p2.text());
    assert_eq!(p2.text(), p3.text());
    // All 6 chars should be present
    assert_eq!(p1.len(), 6); // a + X + Y + Z + b + c
}

#[test]
fn test_crdt_delete_convergence() {
    let mut p1 = CollabDoc::from_text(1, "abcde");
    let mut p2 = CollabDoc::from_text(2, "abcde");

    // Peer1 deletes 'b', peer2 deletes 'd'
    let op1 = p1.delete(1).unwrap();
    let op2 = p2.delete(3).unwrap();

    p1.apply_op(&op2);
    p2.apply_op(&op1);

    assert_eq!(p1.text(), p2.text());
    assert_eq!(p1.text(), "ace");
}

#[test]
fn test_crdt_concurrent_insert_and_delete() {
    let mut p1 = CollabDoc::from_text(1, "abc");
    let mut p2 = CollabDoc::from_text(2, "abc");

    // Peer1 inserts 'X' at pos 1, peer2 deletes char at pos 1 ('b')
    let op1 = p1.insert(1, 'X');
    let op2 = p2.delete(1).unwrap();

    p1.apply_op(&op2);
    p2.apply_op(&op1);

    assert_eq!(p1.text(), p2.text());
    // 'X' was inserted, 'b' was deleted — "aXc"
    let text = p1.text();
    assert!(text.contains('X'));
    assert!(!text.contains('b'));
}

// ═══════════════════════════════════════════════════════════════
// Collab session lifecycle
// ═══════════════════════════════════════════════════════════════

fn make_peer(handle: &str) -> GuildPeer {
    GuildPeer {
        handle: handle.to_string(),
        name: "test-guild".to_string(),
        color: "cyan".to_string(),
        addr: "127.0.0.1:9876".to_string(),
        last_seen: SystemTime::now(),
        current_file: String::new(),
        online: true,
        last_heard: SystemTime::now(),
    }
}

#[test]
fn test_collab_session_create_accept_close() {
    let mut mgr = CollabManager::new();
    let peer = make_peer("alice");

    // Create session
    let id = mgr.create_session("main.c", &peer, "int main() {}");
    assert!(id > 0);

    // Session should be pending
    {
        let session = mgr.get_session(id).unwrap();
        assert_eq!(session.state, SessionState::Pending);
        assert_eq!(session.file, "main.c");
        assert_eq!(session.peer_handle, "alice");
    }

    // Accept
    {
        let session = mgr.get_session(id).unwrap();
        session.accept();
        assert_eq!(session.state, SessionState::Active);
    }

    // Active sessions should include this one
    let active = mgr.active_sessions();
    assert!(active.contains(&id));

    // Close
    mgr.close_session(id);
    {
        let session = mgr.get_session(id).unwrap();
        assert_eq!(session.state, SessionState::Closed);
    }

    // Cleanup should remove it
    mgr.cleanup();
    assert!(mgr.get_session(id).is_none());
}

#[test]
fn test_collab_local_edits_produce_ops() {
    let mut mgr = CollabManager::new();
    let peer = make_peer("bob");

    let id = mgr.create_session("test.rs", &peer, "fn main()");
    let session = mgr.get_session(id).unwrap();
    session.accept();

    // Local insert
    let op = session.local_insert(9, '{');
    assert_eq!(session.text(), "fn main(){");

    // Editor edits arrive as byte offsets and become one op per character
    let ops = session.local_edit("fn main(){".len(), true, "é}");
    assert_eq!(ops.len(), 2);
    assert_eq!(session.text(), "fn main(){é}");

    // Verify the op can be applied to another doc
    let mut remote = CollabDoc::from_text(2, "fn main()");
    remote.apply_op(&op);
    assert_eq!(remote.text(), "fn main(){");
}

#[test]
fn test_collab_find_session() {
    let mut mgr = CollabManager::new();
    let alice = make_peer("alice");
    let bob = make_peer("bob");

    let id1 = mgr.create_session("file1.c", &alice, "");
    let id2 = mgr.create_session("file2.c", &bob, "");

    mgr.get_session(id1).unwrap().accept();
    mgr.get_session(id2).unwrap().accept();

    assert_eq!(mgr.find_session("file1.c", "alice"), Some(id1));
    assert_eq!(mgr.find_session("file2.c", "bob"), Some(id2));
    assert_eq!(mgr.find_session("file3.c", "charlie"), None);
}

// ═══════════════════════════════════════════════════════════════
// IPC message serialization
// ═══════════════════════════════════════════════════════════════

#[test]
fn test_ipc_incoming_msg_deserialization() {
    // ChatSend
    let json = r#"{"type":"CHAT_SEND","guild":"test","text":"hello"}"#;
    let msg: IncomingMsg = serde_json::from_str(json).unwrap();
    match msg {
        IncomingMsg::ChatSend { guild, text } => {
            assert_eq!(guild, "test");
            assert_eq!(text, "hello");
        }
        _ => panic!("expected ChatSend"),
    }

    // CollabStart
    let json = r#"{"type":"COLLAB_START","peer":"alice","file":"main.c"}"#;
    let msg: IncomingMsg = serde_json::from_str(json).unwrap();
    match msg {
        IncomingMsg::CollabStart { peer, file, .. } => {
            assert_eq!(peer, "alice");
            assert_eq!(file, "main.c");
        }
        _ => panic!("expected CollabStart"),
    }

    // Cursor (color optional)
    let json = r#"{"type":"CURSOR_SEND","session_id":7,"line":3,"col":4}"#;
    let msg: IncomingMsg = serde_json::from_str(json).unwrap();
    assert!(matches!(msg, IncomingMsg::CursorSend { session_id: 7, line: 3, col: 4, .. }));

    let json = r#"{"type":"COLLAB_END","session_id":7}"#;
    let msg: IncomingMsg = serde_json::from_str(json).unwrap();
    assert!(matches!(msg, IncomingMsg::CollabEnd { session_id: 7 }));

    // STATUS was never sent by the editor and is gone
    assert!(serde_json::from_str::<IncomingMsg>(r#"{"type":"STATUS"}"#).is_err());
}

#[test]
fn test_ipc_outgoing_msg_serialization() {
    let msg = OutgoingMsg::ChatRecv {
        from: "alice".to_string(),
        text: "hi".to_string(),
    };
    let json = serde_json::to_string(&msg).unwrap();
    assert!(json.contains("\"type\":\"CHAT_RECV\""));
    assert!(json.contains("\"from\":\"alice\""));
    assert!(json.contains("\"text\":\"hi\""));

    // Verify it round-trips
    let parsed: serde_json::Value = serde_json::from_str(&json).unwrap();
    assert_eq!(parsed["type"], "CHAT_RECV");
}

#[test]
fn test_ipc_collab_op_format() {
    // The C editor sends COLLAB_OP with a JSON op_json field
    let json = r#"{"type":"COLLAB_OP","session_id":1,"op_json":"{\"pos\":5,\"is_insert\":true,\"text\":\"x\"}"}"#;
    let msg: IncomingMsg = serde_json::from_str(json).unwrap();
    match msg {
        IncomingMsg::CollabOp { session_id, op_json } => {
            assert_eq!(session_id, 1);
            assert!(op_json.contains("pos"));
        }
        _ => panic!("expected CollabOp"),
    }
}

// ═══════════════════════════════════════════════════════════════
// Guild state management
// ═══════════════════════════════════════════════════════════════

#[test]
fn test_guild_peer_management() {
    let mut gs = GuildState::new();
    assert_eq!(gs.peer_count(), 0);

    gs.add_or_update_peer(
        "alice".to_string(),
        "guild1".to_string(),
        "1.2.3.4:9876".to_string(),
        "main.c".to_string(),
    );
    assert_eq!(gs.peer_count(), 1);
    assert!(gs.find_peer("alice").is_some());
    assert_eq!(gs.find_peer("alice").unwrap().addr, "1.2.3.4:9876");

    // Update same peer
    gs.add_or_update_peer(
        "alice".to_string(),
        "guild1".to_string(),
        "1.2.3.4:9999".to_string(),
        "test.rs".to_string(),
    );
    assert_eq!(gs.peer_count(), 1); // should not duplicate
    assert_eq!(gs.find_peer("alice").unwrap().addr, "1.2.3.4:9999");

    // Add another peer
    gs.add_or_update_peer(
        "bob".to_string(),
        "guild1".to_string(),
        "5.6.7.8:9876".to_string(),
        String::new(),
    );
    assert_eq!(gs.peer_count(), 2);

    // Remove
    gs.remove_peer("alice");
    assert_eq!(gs.peer_count(), 1);
    assert!(gs.find_peer("alice").is_none());
}

#[test]
fn test_guild_chat_history() {
    let mut gs = GuildState::new();
    gs.add_chat_message("alice".to_string(), "hello".to_string());
    gs.add_chat_message("bob".to_string(), "hi there".to_string());

    assert_eq!(gs.chat_history.len(), 2);
    assert_eq!(gs.chat_history[0].from, "alice");
    assert_eq!(gs.chat_history[1].text, "hi there");

    // DMs
    gs.add_dm("charlie".to_string(), "secret msg".to_string());
    assert_eq!(gs.chat_history.len(), 3);
    assert!(gs.chat_history[2].is_dm);
}

#[test]
fn test_guild_shared_files() {
    let mut gs = GuildState::new();
    gs.add_shared_file("README.md".to_string(), "alice".to_string(), 1024);
    gs.add_shared_file("main.c".to_string(), "bob".to_string(), 2048);

    assert_eq!(gs.shared_files.len(), 2);

    // Update existing file from same user
    gs.add_shared_file("README.md".to_string(), "alice".to_string(), 4096);
    assert_eq!(gs.shared_files.len(), 2); // should replace, not add

    // Remove
    gs.remove_shared_file("main.c", "bob");
    assert_eq!(gs.shared_files.len(), 1);
}

#[test]
fn test_guild_pings() {
    let mut gs = GuildState::new();
    gs.add_ping("alice".to_string(), "main.c".to_string(), 42, String::new());
    gs.add_ping("bob".to_string(), "test.rs".to_string(), 10, String::new());

    assert_eq!(gs.pending_pings.len(), 2);

    let ping = gs.pop_ping().unwrap();
    assert_eq!(ping.from, "alice");
    assert_eq!(ping.line, 42);

    assert_eq!(gs.pending_pings.len(), 1);
}

// ═══════════════════════════════════════════════════════════════
// Regression tests for the collab handshake and the crypto nonce
// ═══════════════════════════════════════════════════════════════

#[test]
fn test_collab_responder_session_syncs_initial_text() {
    // Initiator and responder start from the same document text, so ops converge.
    let peer = make_peer("peer");
    let mut a = CollabManager::new();
    let mut b = CollabManager::new();
    let id = a.create_session("f.c", &peer, "hello");
    // Responder-side session is created from the request (Pending until accepted).
    b.accept_session(id, "f.c", &peer, "hello");
    assert_eq!(b.get_session(id).unwrap().state, SessionState::Pending);
    b.get_session(id).unwrap().accept();
    assert!(b.active_sessions().contains(&id));

    let op = a.get_session(id).unwrap().local_insert(5, '!');
    let (pos, is_insert, len) = b.get_session(id).unwrap().apply_remote_get_edit(&op);
    assert_eq!((pos, is_insert, len), (5, true, 1));
    assert_eq!(b.get_session(id).unwrap().text(), "hello!");
}

#[test]
fn test_crypto_nonce_not_reused_across_sessions() {
    use forge_net::crypto::Identity;
    let dir_a = std::env::temp_dir().join(format!("forge-test-a-{}", std::process::id()));
    let dir_b = std::env::temp_dir().join(format!("forge-test-b-{}", std::process::id()));
    let a = Identity::load_or_create(&dir_a).unwrap();
    let b = Identity::load_or_create(&dir_b).unwrap();

    // Two separate connections (= two fresh sessions) sending their first message.
    let f1 = a.session(&b.public_key_b64()).unwrap().encrypt(b"one").unwrap();
    let f2 = a.session(&b.public_key_b64()).unwrap().encrypt(b"two").unwrap();
    assert_ne!(f1.nonce_b64, f2.nonce_b64, "(key, nonce) must never repeat");

    // And the other side can still decrypt.
    let mut rx1 = b.session(&a.public_key_b64()).unwrap();
    let mut rx2 = b.session(&a.public_key_b64()).unwrap();
    assert_eq!(rx1.decrypt(&f1).unwrap(), b"one");
    assert_eq!(rx2.decrypt(&f2).unwrap(), b"two");
    let _ = std::fs::remove_dir_all(dir_a);
    let _ = std::fs::remove_dir_all(dir_b);
}

#[test]
fn test_ipc_collab_start_text_is_optional() {
    let msg: IncomingMsg =
        serde_json::from_str(r#"{"type":"COLLAB_START","peer":"a","file":"f","text":"x\ny"}"#).unwrap();
    match msg {
        IncomingMsg::CollabStart { text, .. } => assert_eq!(text, "x\ny"),
        _ => panic!(),
    }
    let old: IncomingMsg = serde_json::from_str(r#"{"type":"COLLAB_START","peer":"a","file":"f"}"#).unwrap();
    assert!(matches!(old, IncomingMsg::CollabStart { .. }));
}

// ═══════════════════════════════════════════════════════════════
// End-to-end: the IPC connection handler must keep answering after chat
// ═══════════════════════════════════════════════════════════════

#[tokio::test]
async fn test_ipc_chat_does_not_deadlock_daemon() {
    use forge_net::crypto::{ContactBook, Identity};
    use forge_net::peer::PeerRuntime;
    use forge_net::transfer::FilePool;
    use std::sync::Arc;
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    use tokio::sync::{broadcast, Mutex};

    let dir = std::env::temp_dir().join(format!("forge-test-ipc-{}", std::process::id()));
    let guild_state = Arc::new(Mutex::new(GuildState::new()));
    let file_pool = Arc::new(Mutex::new(FilePool::new()));
    let collab_mgr = Arc::new(Mutex::new(CollabManager::new()));
    let (events, _) = broadcast::channel(16);
    let rt = PeerRuntime {
        identity: Arc::new(Identity::load_or_create(&dir).unwrap()),
        contacts: Arc::new(Mutex::new(ContactBook::load(&dir).unwrap())),
        guild_state: guild_state.clone(),
        file_pool: file_pool.clone(),
        collab_mgr: collab_mgr.clone(),
        events: events.clone(),
        listen_port: 0,
        rtc_peers: Arc::new(Mutex::new(std::collections::HashMap::new())),
    };

    let (mut client, server) = tokio::net::UnixStream::pair().unwrap();
    tokio::spawn(forge_net::ipc::handle_connection(
        server, guild_state, file_pool, collab_mgr, rt, events,
    ));

    async fn send(c: &mut tokio::net::UnixStream, json: &str) {
        c.write_all(&(json.len() as u32).to_be_bytes()).await.unwrap();
        c.write_all(json.as_bytes()).await.unwrap();
    }
    async fn recv(c: &mut tokio::net::UnixStream) -> String {
        let mut h = [0u8; 4];
        c.read_exact(&mut h).await.unwrap();
        let mut b = vec![0u8; u32::from_be_bytes(h) as usize];
        c.read_exact(&mut b).await.unwrap();
        String::from_utf8(b).unwrap()
    }

    // The daemon first replays chat history (empty here)
    let first = recv(&mut client).await;
    assert!(first.contains("CHAT_HISTORY"), "{first}");

    // A chat (with quotes/backslashes) followed by GUILD_STATUS: the
    // broadcast() call once deadlocked on guild_state and the status request
    // was never answered.
    send(&mut client, r#"{"type":"CHAT_SEND","guild":"","text":"say \"hi\" \\ ok"}"#).await;
    send(&mut client, r#"{"type":"GUILD_STATUS"}"#).await;
    let resp = tokio::time::timeout(std::time::Duration::from_secs(3), recv(&mut client))
        .await
        .expect("daemon deadlocked after CHAT_SEND");
    assert!(resp.contains("GUILD_STATUS_RESP"), "{resp}");
    let _ = std::fs::remove_dir_all(dir);
}

// ═══════════════════════════════════════════════════════════════
// End-to-end over the IPC socket: history, errors, session ends
// ═══════════════════════════════════════════════════════════════

struct Harness {
    client: tokio::net::UnixStream,
    guild_state: std::sync::Arc<tokio::sync::Mutex<GuildState>>,
    collab_mgr: std::sync::Arc<tokio::sync::Mutex<CollabManager>>,
    runtime: forge_net::peer::PeerRuntime,
    events: tokio::sync::broadcast::Sender<OutgoingMsg>,
    dir: std::path::PathBuf,
}

impl Harness {
    fn new(tag: &str, gs: GuildState) -> Harness {
        use forge_net::crypto::{ContactBook, Identity};
        use forge_net::transfer::FilePool;
        use std::sync::Arc;
        use tokio::sync::{broadcast, Mutex};
        let dir = std::env::temp_dir().join(format!("forge-test-{tag}-{}", std::process::id()));
        let guild_state = Arc::new(Mutex::new(gs));
        let file_pool = Arc::new(Mutex::new(FilePool::new()));
        let collab_mgr = Arc::new(Mutex::new(CollabManager::new()));
        let (events, _) = broadcast::channel(16);
        let runtime = forge_net::peer::PeerRuntime {
            identity: Arc::new(Identity::load_or_create(&dir).unwrap()),
            contacts: Arc::new(Mutex::new(ContactBook::load(&dir).unwrap())),
            guild_state: guild_state.clone(),
            file_pool,
            collab_mgr: collab_mgr.clone(),
            events: events.clone(),
            listen_port: 0,
            rtc_peers: Arc::new(Mutex::new(std::collections::HashMap::new())),
        };
        let (client, server) = tokio::net::UnixStream::pair().unwrap();
        tokio::spawn(forge_net::ipc::handle_connection(
            server,
            guild_state.clone(),
            runtime.file_pool.clone(),
            collab_mgr.clone(),
            runtime.clone(),
            events.clone(),
        ));
        Harness { client, guild_state, collab_mgr, runtime, events, dir }
    }

    async fn send(&mut self, json: &str) {
        use tokio::io::AsyncWriteExt;
        self.client.write_all(&(json.len() as u32).to_be_bytes()).await.unwrap();
        self.client.write_all(json.as_bytes()).await.unwrap();
    }

    async fn recv(&mut self) -> String {
        use tokio::io::AsyncReadExt;
        let fut = async {
            let mut h = [0u8; 4];
            self.client.read_exact(&mut h).await.unwrap();
            let mut b = vec![0u8; u32::from_be_bytes(h) as usize];
            self.client.read_exact(&mut b).await.unwrap();
            String::from_utf8(b).unwrap()
        };
        tokio::time::timeout(std::time::Duration::from_secs(5), fut)
            .await
            .expect("no reply from the daemon")
    }
}

impl Drop for Harness {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.dir);
    }
}

/// A peer whose address refuses connections.
fn unreachable_peer(handle: &str) -> GuildPeer {
    let addr = {
        let l = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        l.local_addr().unwrap().to_string()
    }; // listener dropped: nothing listens there now
    GuildPeer { addr, ..make_peer(handle) }
}

#[tokio::test]
async fn test_ipc_replays_chat_history_on_connect() {
    let mut gs = GuildState::new();
    gs.add_chat_message("ann".into(), "first".into());
    gs.add_dm("bob".into(), "psst \"quoted\"".into());
    let mut h = Harness::new("history", gs);
    let v: serde_json::Value = serde_json::from_str(&h.recv().await).unwrap();
    assert_eq!(v["type"], "CHAT_HISTORY");
    let m = v["messages"].as_array().unwrap();
    assert_eq!(m.len(), 2);
    assert_eq!(m[0]["from"], "ann");
    assert_eq!(m[1]["text"], "psst \"quoted\"");
    assert_eq!(m[1]["dm"], true);
}

#[tokio::test]
async fn test_ipc_reports_failures_instead_of_dropping_them() {
    let mut gs = GuildState::new();
    gs.add_peer(unreachable_peer("bob"));
    let mut h = Harness::new("errors", gs);
    h.recv().await; // history

    // grabbing a file nobody shares
    h.send(r#"{"type":"FILE_GRAB","from":"bob","name":"x.c"}"#).await;
    let v: serde_json::Value = serde_json::from_str(&h.recv().await).unwrap();
    assert_eq!(v["type"], "ERROR");
    assert!(v["message"].as_str().unwrap().contains("x.c"));

    // collaborating with an unknown peer
    h.send(r#"{"type":"COLLAB_START","peer":"ghost","file":"a","text":""}"#).await;
    let v: serde_json::Value = serde_json::from_str(&h.recv().await).unwrap();
    assert_eq!(v["type"], "COLLAB_ENDED");
    assert_eq!(v["peer"], "ghost");

    // ... and with one that cannot be reached: the session is not left open
    h.send(r#"{"type":"COLLAB_START","peer":"bob","file":"a","text":"hi"}"#).await;
    let v: serde_json::Value = serde_json::from_str(&h.recv().await).unwrap();
    assert_eq!(v["type"], "COLLAB_ENDED", "{v}");
    assert!(v["reason"].as_str().unwrap().contains("could not reach bob"));
    assert!(h.collab_mgr.lock().await.open_sessions().is_empty());

    // accepting a request whose sender has gone away
    let id = h.collab_mgr.lock().await.accept_session(42, "a", &unreachable_peer("bob"), "x");
    h.send(&format!(r#"{{"type":"COLLAB_ACCEPT","session_id":{id}}}"#)).await;
    let v: serde_json::Value = serde_json::from_str(&h.recv().await).unwrap();
    assert_eq!(v["type"], "COLLAB_ENDED", "{v}");
    assert!(h.collab_mgr.lock().await.open_sessions().is_empty());

    // accepting something that was never offered
    h.send(r#"{"type":"COLLAB_ACCEPT","session_id":999}"#).await;
    let v: serde_json::Value = serde_json::from_str(&h.recv().await).unwrap();
    assert_eq!(v["type"], "ERROR");
}

#[tokio::test]
async fn test_ipc_collab_end_closes_the_session() {
    let mut gs = GuildState::new();
    gs.add_peer(unreachable_peer("bob"));
    let mut h = Harness::new("end", gs);
    h.recv().await;
    let id = {
        let mut cm = h.collab_mgr.lock().await;
        let id = cm.create_session("a", &unreachable_peer("bob"), "x");
        cm.get_session(id).unwrap().accept();
        id
    };
    // cursor updates for a live session are accepted silently
    h.send(&format!(r#"{{"type":"CURSOR_SEND","session_id":{id},"line":0,"col":1,"color":"\u001b[31m"}}"#)).await;
    h.send(&format!(r#"{{"type":"COLLAB_END","session_id":{id}}}"#)).await;
    let v: serde_json::Value = serde_json::from_str(&h.recv().await).unwrap();
    assert_eq!(v["type"], "COLLAB_ENDED", "{v}");
    assert_eq!(v["session_id"], id);
    assert!(h.collab_mgr.lock().await.open_sessions().is_empty());
}

#[tokio::test]
async fn test_silent_peer_goes_offline_and_its_session_ends() {
    let mut gs = GuildState::new();
    let mut bob = make_peer("bob");
    bob.last_heard = SystemTime::now() - std::time::Duration::from_secs(300);
    gs.add_peer(bob);
    gs.peers[0].online = true;
    gs.peers[0].last_heard = SystemTime::now() - std::time::Duration::from_secs(300);
    gs.add_peer(make_peer("ann"));
    gs.mark_heard("ann");
    let mut cid = make_peer("cid"); // known, never heard from
    cid.online = false;
    cid.last_heard = SystemTime::UNIX_EPOCH;
    gs.add_peer(cid);
    let h = Harness::new("expire", gs);
    let mut rx = h.events.subscribe();
    let (with_bob, with_ann) = {
        let mut cm = h.collab_mgr.lock().await;
        let b = cm.create_session("a", &make_peer("bob"), "");
        let a = cm.create_session("b", &make_peer("ann"), "");
        cm.get_session(b).unwrap().accept();
        cm.get_session(a).unwrap().accept();
        (b, a)
    };
    // a request still waiting for cid's answer
    let pending = h.collab_mgr.lock().await.create_session("c", &make_peer("cid"), "");
    h.runtime.expire_peers(std::time::Duration::from_secs(100)).await;

    let mut offline = Vec::new();
    let mut ended = Vec::new();
    while let Ok(ev) = rx.try_recv() {
        match ev {
            OutgoingMsg::PeerOffline { handle } => offline.push(handle),
            OutgoingMsg::CollabEnded { session_id, .. } => ended.push(session_id),
            _ => {}
        }
    }
    assert_eq!(offline, vec!["bob".to_string()]);
    assert_eq!(ended, vec![with_bob]);
    let mut open: Vec<u64> = h.collab_mgr.lock().await.open_sessions().iter().map(|s| s.0).collect();
    open.sort();
    let mut want = vec![with_ann, pending];
    want.sort();
    assert_eq!(open, want, "only the silent peer's session ends");
    assert!(!h.guild_state.lock().await.find_peer("bob").unwrap().online);
}

// ═══════════════════════════════════════════════════════════════
// Two daemons over the real encrypted peer link
// ═══════════════════════════════════════════════════════════════

fn free_port() -> u16 {
    std::net::TcpListener::bind("127.0.0.1:0").unwrap().local_addr().unwrap().port()
}

fn runtime_for(handle: &str, dir: &std::path::Path, port: u16) -> forge_net::peer::PeerRuntime {
    use forge_net::crypto::{ContactBook, Identity};
    use forge_net::transfer::FilePool;
    use std::sync::Arc;
    use tokio::sync::{broadcast, Mutex};
    let mut gs = GuildState::new();
    gs.my_handle = handle.to_string();
    gs.guild_name = "test-guild".into();
    gs.port = port;
    let (events, _) = broadcast::channel(64);
    forge_net::peer::PeerRuntime {
        identity: Arc::new(Identity::load_or_create(dir).unwrap()),
        contacts: Arc::new(Mutex::new(ContactBook::load(dir).unwrap())),
        guild_state: Arc::new(Mutex::new(gs)),
        file_pool: Arc::new(Mutex::new(FilePool::new())),
        collab_mgr: Arc::new(Mutex::new(CollabManager::new())),
        events,
        listen_port: port,
        rtc_peers: Arc::new(Mutex::new(std::collections::HashMap::new())),
    }
}

async fn trust(a: &forge_net::peer::PeerRuntime, b_handle: &str, b: &forge_net::peer::PeerRuntime) {
    let invite = forge_net::crypto::Invite {
        handle: b_handle.to_string(),
        guild: "test-guild".into(),
        public_key_b64: b.identity.public_key_b64(),
        fingerprint: b.identity.fingerprint(),
        addr: Some(format!("127.0.0.1:{}", b.listen_port)),
        relay: None,
        signal_url: None,
        signal_room: None,
    };
    a.contacts.lock().await.add_invite(invite).unwrap();
}

async fn next_event(
    rx: &mut tokio::sync::broadcast::Receiver<OutgoingMsg>,
    want: impl Fn(&OutgoingMsg) -> bool,
) -> OutgoingMsg {
    let fut = async {
        loop {
            let ev = rx.recv().await.unwrap();
            if want(&ev) {
                return ev;
            }
        }
    };
    tokio::time::timeout(std::time::Duration::from_secs(5), fut)
        .await
        .expect("event never arrived")
}

#[tokio::test]
async fn test_two_daemons_relay_edits_cursor_presence_and_end() {
    use forge_net::peer::PeerMsg;
    let base = std::env::temp_dir().join(format!("forge-test-pair-{}", std::process::id()));
    let (pa, pb) = (free_port(), free_port());
    let alice = runtime_for("alice", &base.join("a"), pa);
    let bob = runtime_for("bob", &base.join("b"), pb);
    trust(&alice, "bob", &bob).await;
    trust(&bob, "alice", &alice).await;
    for (rt, port) in [(&alice, pa), (&bob, pb)] {
        let rt = rt.clone();
        tokio::spawn(async move {
            let _ = forge_net::peer::listen(port, rt).await;
        });
    }
    tokio::time::sleep(std::time::Duration::from_millis(100)).await;

    // a shared session on both sides
    let text = "héllo";
    let sid = {
        let mut cm = alice.collab_mgr.lock().await;
        let id = cm.create_session("f.txt", &make_peer("bob"), text);
        cm.get_session(id).unwrap().accept();
        id
    };
    {
        let mut cm = bob.collab_mgr.lock().await;
        cm.accept_session(sid, "f.txt", &make_peer("alice"), text);
        cm.get_session(sid).unwrap().accept();
    }
    let mut bob_rx = bob.events.subscribe();

    // presence: alice's first message brings her online on bob's side
    alice
        .send_to_handle("bob", PeerMsg::Presence { from: "alice".into(), guild: "test-guild".into(), file: "f.txt".into() })
        .await
        .unwrap();
    let ev = next_event(&mut bob_rx, |e| matches!(e, OutgoingMsg::PeerOnline { .. })).await;
    assert!(matches!(ev, OutgoingMsg::PeerOnline { ref handle, .. } if handle == "alice"));
    // bob now knows alice from her heartbeat alone (no address in it):
    // replies must still reach her through the trusted contact's address
    let mut alice_rx = alice.events.subscribe();
    bob.send_to_handle("alice", PeerMsg::Chat { from: "bob".into(), text: "hi back".into() })
        .await
        .expect("reply to a peer known only from its heartbeat");
    next_event(&mut alice_rx, |e| matches!(e, OutgoingMsg::ChatRecv { .. })).await;

    // an edit after the two-byte "é", as the editor sends it (byte offsets)
    let ops = {
        let mut cm = alice.collab_mgr.lock().await;
        cm.get_session(sid).unwrap().local_edit("hé".len(), true, "→")
    };
    for op in ops {
        let op_json = serde_json::to_string(&op).unwrap();
        alice
            .send_to_handle("bob", PeerMsg::CollabOp { session_id: sid, from: "alice".into(), op_json })
            .await
            .unwrap();
    }
    let ev = next_event(&mut bob_rx, |e| matches!(e, OutgoingMsg::CrdtRemote { .. })).await;
    let json = serde_json::to_value(&ev).unwrap();
    let op: serde_json::Value = serde_json::from_str(json["op_json"].as_str().unwrap()).unwrap();
    assert_eq!(op["pos"], 3, "byte offset after \"hé\": {op}");
    assert_eq!(op["is_insert"], true);
    assert_eq!(op["text"], "→");
    assert_eq!(bob.collab_mgr.lock().await.get_session(sid).unwrap().text(), "hé→llo");

    // cursor relay, with the sender's color; a bad color is dropped
    alice
        .send_to_handle("bob", PeerMsg::Cursor { session_id: sid, from: "alice".into(), line: 0, col: 6, color: "#3fae5a".into() })
        .await
        .unwrap();
    let ev = next_event(&mut bob_rx, |e| matches!(e, OutgoingMsg::CursorRemote { .. })).await;
    match ev {
        OutgoingMsg::CursorRemote { session_id, peer, line, col, color } => {
            assert_eq!((session_id, peer.as_str(), line, col, color.as_str()), (sid, "alice", 0, 6, "#3fae5a"));
        }
        _ => unreachable!(),
    }
    alice
        .send_to_handle("bob", PeerMsg::Cursor { session_id: sid, from: "alice".into(), line: 1, col: 0, color: "\u{1b}[31m".into() })
        .await
        .unwrap();
    let ev = next_event(&mut bob_rx, |e| matches!(e, OutgoingMsg::CursorRemote { .. })).await;
    assert!(matches!(ev, OutgoingMsg::CursorRemote { ref color, .. } if color.is_empty()));

    // a cursor for a session alice is not part of is ignored, then the end arrives
    alice
        .send_to_handle("bob", PeerMsg::Cursor { session_id: sid + 1, from: "alice".into(), line: 9, col: 9, color: String::new() })
        .await
        .unwrap();
    alice
        .send_to_handle("bob", PeerMsg::CollabEnd { session_id: sid, from: "alice".into() })
        .await
        .unwrap();
    let ev = next_event(&mut bob_rx, |e| {
        matches!(e, OutgoingMsg::CollabEnded { .. } | OutgoingMsg::CursorRemote { .. })
    })
    .await;
    assert!(matches!(ev, OutgoingMsg::CollabEnded { session_id, .. } if session_id == sid), "{ev:?}");
    assert!(bob.collab_mgr.lock().await.open_sessions().is_empty());
    let _ = std::fs::remove_dir_all(base);
}

#[test]
fn test_profile_colors_become_hex() {
    use forge_net::peer::color_hex;
    assert_eq!(color_hex("Magenta").as_deref(), Some("#c64fbd"));
    assert_eq!(color_hex("#A0b1C2").as_deref(), Some("#a0b1c2"));
    assert_eq!(color_hex("\u{1b}[31m"), None);
    assert_eq!(color_hex("chartreuse"), None);
}

#[tokio::test]
async fn test_ops_are_only_accepted_from_the_sessions_peer() {
    use forge_net::peer::PeerMsg;
    let base = std::env::temp_dir().join(format!("forge-test-forge-{}", std::process::id()));
    let (pa, pb) = (free_port(), free_port());
    let alice = runtime_for("alice", &base.join("a"), pa);
    let bob = runtime_for("bob", &base.join("b"), pb);
    trust(&alice, "bob", &bob).await;
    trust(&bob, "alice", &alice).await;
    for (rt, port) in [(&alice, pa), (&bob, pb)] {
        let rt = rt.clone();
        tokio::spawn(async move {
            let _ = forge_net::peer::listen(port, rt).await;
        });
    }
    tokio::time::sleep(std::time::Duration::from_millis(100)).await;

    // bob co-edits with carol; alice tries to write into that session
    let carol_sid = {
        let mut cm = bob.collab_mgr.lock().await;
        let id = cm.create_session("f", &make_peer("carol"), "abc");
        cm.get_session(id).unwrap().accept();
        id
    };
    let forged = r#"{"pos":0,"is_insert":true,"text":"evil"}"#.to_string();
    let mut bob_rx = bob.events.subscribe();
    alice
        .send_to_handle("bob", PeerMsg::CollabOp { session_id: carol_sid, from: "alice".into(), op_json: forged })
        .await
        .unwrap();

    // alice thinks she has a session bob does not know (bob restarted)
    let lost = {
        let mut cm = alice.collab_mgr.lock().await;
        let id = cm.create_session("g", &make_peer("bob"), "x");
        cm.get_session(id).unwrap().accept();
        id
    };
    let mut alice_rx = alice.events.subscribe();
    let op = {
        let mut cm = alice.collab_mgr.lock().await;
        cm.get_session(lost).unwrap().local_insert(0, 'y')
    };
    alice
        .send_to_handle("bob", PeerMsg::CollabOp { session_id: lost, from: "alice".into(), op_json: serde_json::to_string(&op).unwrap() })
        .await
        .unwrap();
    let ev = next_event(&mut alice_rx, |e| matches!(e, OutgoingMsg::CollabEnded { .. })).await;
    assert!(matches!(ev, OutgoingMsg::CollabEnded { session_id, .. } if session_id == lost));
    assert!(alice.collab_mgr.lock().await.open_sessions().is_empty());

    // nothing from the forged op ever reached bob's editor
    while let Ok(ev) = bob_rx.try_recv() {
        assert!(!matches!(ev, OutgoingMsg::CrdtRemote { .. }), "forged op forwarded: {ev:?}");
    }
    assert_eq!(bob.collab_mgr.lock().await.get_session(carol_sid).unwrap().text(), "abc");
    let _ = std::fs::remove_dir_all(base);
}
