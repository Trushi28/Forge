use serde::{Deserialize, Serialize};
use std::sync::Arc;
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt};
use tokio::sync::{Mutex, broadcast};

use crate::collab::{CollabManager, CollabSession};
use crate::guild::{GuildState, PingDetail};
use crate::peer::{PeerMsg, PeerRuntime};
use crate::transfer::FilePool;

/// Messages from the C editor to forge-net
#[derive(Debug, Deserialize)]
#[serde(tag = "type")]
pub enum IncomingMsg {
    #[serde(rename = "CHAT_SEND")]
    ChatSend { guild: String, text: String },

    #[serde(rename = "DM_SEND")]
    DmSend { target: String, text: String },

    #[serde(rename = "INVITE_CREATE")]
    InviteCreate {
        addr: Option<String>,
        relay: Option<String>,
    },

    #[serde(rename = "INVITE_ACCEPT")]
    InviteAccept { code: String },

    #[serde(rename = "TRUST_ACCEPT")]
    TrustAccept { fingerprint: String },

    #[serde(rename = "COLLAB_START")]
    CollabStart {
        peer: String,
        file: String,
        #[serde(default)]
        text: String,
    },

    /// Add another person to a session you host
    #[serde(rename = "COLLAB_INVITE")]
    CollabInvite { session_id: u64, peer: String },

    #[serde(rename = "COLLAB_ACCEPT")]
    CollabAccept { session_id: u64 },

    #[serde(rename = "COLLAB_DECLINE")]
    CollabDecline { session_id: u64 },

    #[serde(rename = "COLLAB_OP")]
    CollabOp { session_id: u64, op_json: String },
    /// The editor applied our remote edits up to `seen` (and made no edit of its own)
    #[serde(rename = "COLLAB_SEEN")]
    CollabSeen { session_id: u64, seen: u64 },

    #[serde(rename = "FILE_SHARE")]
    FileShare { name: String, data_b64: String },

    #[serde(rename = "FILE_GRAB")]
    FileGrab { from: String, name: String },

    #[serde(rename = "FILE_DROP")]
    FileDrop { name: String },

    #[serde(rename = "PING")]
    Ping {
        target: String,
        file: String,
        line: i32,
        #[serde(flatten)]
        detail: PingDetail,
    },

    #[serde(rename = "GUILD_STATUS")]
    GuildStatus,

    /// The editor has had no keypress for a while (or has again)
    #[serde(rename = "SET_AWAY")]
    SetAway { away: bool },

    /// Where the local cursor is in a co-editing session (the editor throttles)
    #[serde(rename = "CURSOR_SEND")]
    CursorSend {
        session_id: u64,
        line: i32,
        col: i32,
        #[serde(default)]
        color: String,
    },

    #[serde(rename = "COLLAB_END")]
    CollabEnd { session_id: u64 },
}

/// Messages from forge-net to the C editor
#[derive(Debug, Clone, Serialize)]
#[serde(tag = "type")]
pub enum OutgoingMsg {
    #[serde(rename = "CHAT_RECV")]
    ChatRecv { from: String, text: String },

    #[serde(rename = "DM_RECV")]
    DmRecv { from: String, text: String },

    #[serde(rename = "INVITE_CREATED")]
    InviteCreated { code: String, fingerprint: String },

    #[serde(rename = "INVITE_ACCEPTED")]
    InviteAccepted { handle: String, fingerprint: String },

    #[serde(rename = "TRUST_WARNING")]
    TrustWarning {
        handle: String,
        expected: String,
        received: String,
    },

    #[serde(rename = "TRUST_ACCEPTED")]
    TrustAccepted { handle: String, fingerprint: String },

    #[serde(rename = "ERROR")]
    Error { message: String },

    #[serde(rename = "PEER_ONLINE")]
    PeerOnline { handle: String, file: String },

    #[serde(rename = "PEER_OFFLINE")]
    PeerOffline { handle: String },

    #[serde(rename = "PEER_AWAY")]
    PeerAway { handle: String, away: bool },

    #[serde(rename = "PING_RECV")]
    PingRecv {
        from: String,
        file: String,
        line: i32,
        #[serde(flatten)]
        detail: PingDetail,
    },

    #[serde(rename = "COLLAB_REQUEST")]
    CollabRequest {
        session_id: u64,
        from: String,
        file: String,
    },

    /// A session you asked for exists (its first invitation is on its way)
    #[serde(rename = "COLLAB_STARTED")]
    CollabStarted { session_id: u64, peer: String },

    /// A member's copy of the document has arrived (sent after you accept)
    #[serde(rename = "COLLAB_JOINED")]
    CollabJoined {
        session_id: u64,
        host: String,
        file: String,
        text: String,
    },

    /// Everyone in the session, host first
    #[serde(rename = "COLLAB_ROSTER")]
    CollabRoster { session_id: u64, members: Vec<String> },

    /// Someone left a session you host; it carries on
    #[serde(rename = "COLLAB_MEMBER_LEFT")]
    CollabMemberLeft { session_id: u64, peer: String, reason: String },

    #[serde(rename = "COLLAB_ACCEPTED")]
    CollabAccepted { session_id: u64, peer: String },

    #[serde(rename = "COLLAB_DECLINED")]
    CollabDeclined { session_id: u64, peer: String },

    #[serde(rename = "CRDT_REMOTE")]
    CrdtRemote { session_id: u64, op_json: String },
    /// Your edit number `ack` was dealt with. Remote edits you held back with an
    /// id of `from_id` or more are replaced by the CRDT_REMOTE messages that follow.
    #[serde(rename = "COLLAB_ACK")]
    CollabAck { session_id: u64, ack: u64, from_id: u64 },

    #[serde(rename = "FILE_RECEIVED")]
    FileReceived {
        name: String,
        from: String,
        size: usize,
        #[serde(skip_serializing_if = "Option::is_none")]
        data_b64: Option<String>,
    },

    /// The collaborator's cursor (line and byte column, 0-based)
    #[serde(rename = "CURSOR_REMOTE")]
    CursorRemote {
        session_id: u64,
        peer: String,
        line: i32,
        col: i32,
        color: String,
    },

    #[serde(rename = "COLLAB_ENDED")]
    CollabEnded {
        session_id: u64,
        peer: String,
        reason: String,
    },

    /// Recent chat, sent once when the editor connects
    #[serde(rename = "CHAT_HISTORY")]
    ChatHistory { messages: Vec<ChatEntry> },

    #[serde(rename = "GUILD_STATUS_RESP")]
    GuildStatusResp {
        guild_name: String,
        my_handle: String,
        peer_count: usize,
        peers: Vec<PeerInfo>,
        shared_files: Vec<SharedFileInfo>,
        chat_count: usize,
    },
}

#[derive(Debug, Clone, Serialize)]
pub struct PeerInfo {
    pub handle: String,
    pub addr: String,
    pub current_file: String,
    pub online: bool,
    pub away: bool,
}

#[derive(Debug, Clone, Serialize)]
pub struct ChatEntry {
    pub from: String,
    pub text: String,
    pub time: u64,
    pub dm: bool,
}

#[derive(Debug, Clone, Serialize)]
pub struct SharedFileInfo {
    pub name: String,
    pub from: String,
    pub size: usize,
    /// Unix seconds when it was shared
    pub time: u64,
}

/// Read a length-prefixed message from the stream
type IpcError = Box<dyn std::error::Error + Send + Sync>;

async fn read_message<R>(stream: &mut R) -> Result<String, IpcError>
where
    R: AsyncRead + Unpin,
{
    let mut len_buf = [0u8; 4];
    stream.read_exact(&mut len_buf).await?;
    let len = u32::from_be_bytes(len_buf) as usize;

    if len > 1024 * 1024 {
        return Err("message too large".into());
    }

    let mut msg_buf = vec![0u8; len];
    stream.read_exact(&mut msg_buf).await?;
    Ok(String::from_utf8(msg_buf)?)
}

/// Write a length-prefixed message to the stream
async fn write_message(
    stream: &mut (impl AsyncWrite + Unpin),
    msg: &OutgoingMsg,
) -> Result<(), IpcError> {
    let json = serde_json::to_string(msg)?;
    let len = json.len() as u32;
    stream.write_all(&len.to_be_bytes()).await?;
    stream.write_all(json.as_bytes()).await?;
    Ok(())
}

/// Handle a single connection from the C editor. Co-editing sessions this
/// editor started or joined end when it disconnects, and the peer is told.
pub async fn handle_connection<S>(
    stream: S,
    guild_state: Arc<Mutex<GuildState>>,
    file_pool: Arc<Mutex<FilePool>>,
    collab_mgr: Arc<Mutex<CollabManager>>,
    peer_runtime: PeerRuntime,
    events: broadcast::Sender<OutgoingMsg>,
) -> Result<(), IpcError>
where
    // A Unix socket on Linux and macOS, a named pipe on Windows.
    S: tokio::io::AsyncRead + tokio::io::AsyncWrite + Send + 'static,
{
    let mut owned = std::collections::HashSet::new();
    let result = connection_loop(
        stream,
        guild_state.clone(),
        file_pool,
        collab_mgr.clone(),
        peer_runtime.clone(),
        events,
        &mut owned,
    )
    .await;
    end_sessions(&owned, &guild_state, &collab_mgr, &peer_runtime).await;
    result
}

/// End the sessions this editor owned and tell everyone (best effort).
async fn end_sessions(
    ids: &std::collections::HashSet<u64>,
    _guild_state: &Arc<Mutex<GuildState>>,
    _collab_mgr: &Arc<Mutex<CollabManager>>,
    peer_runtime: &PeerRuntime,
) {
    for id in ids {
        peer_runtime.run_session(*id, |s, _| s.end_local()).await;
    }
}

fn chat_history_msg(gs: &GuildState) -> OutgoingMsg {
    let messages = gs
        .recent_chat(100)
        .iter()
        .map(|m| ChatEntry {
            from: m.from.clone(),
            text: m.text.clone(),
            time: m
                .timestamp
                .duration_since(std::time::UNIX_EPOCH)
                .map(|d| d.as_secs())
                .unwrap_or(0),
            dm: m.is_dm,
        })
        .collect();
    OutgoingMsg::ChatHistory { messages }
}

async fn connection_loop<S>(
    stream: S,
    guild_state: Arc<Mutex<GuildState>>,
    file_pool: Arc<Mutex<FilePool>>,
    collab_mgr: Arc<Mutex<CollabManager>>,
    peer_runtime: PeerRuntime,
    events: broadcast::Sender<OutgoingMsg>,
    owned: &mut std::collections::HashSet<u64>,
) -> Result<(), IpcError>
where
    S: tokio::io::AsyncRead + tokio::io::AsyncWrite + Send + 'static,
{
    let (reader, mut writer) = tokio::io::split(stream);
    let mut event_rx = events.subscribe();

    // Replay recent chat so a restarted editor sees the conversation.
    let history = chat_history_msg(&*guild_state.lock().await);
    write_message(&mut writer, &history).await?;

    // read_message() is not cancel-safe: if a broadcast event won the select!
    // race, a half-read frame would be dropped and the stream desynchronised.
    // Read in its own task and select on the (cancel-safe) channel instead.
    let (in_tx, mut in_rx) = tokio::sync::mpsc::channel::<String>(64);
    tokio::spawn(async move {
        let mut reader = reader;
        while let Ok(json) = read_message(&mut reader).await {
            if in_tx.send(json).await.is_err() {
                break;
            }
        }
    });

    loop {
        let json = tokio::select! {
            event = event_rx.recv() => {
                match event {
                    Ok(msg) => {
                        let _ = write_message(&mut writer, &msg).await;
                        continue;
                    }
                    Err(broadcast::error::RecvError::Lagged(_)) => continue,
                    Err(broadcast::error::RecvError::Closed) => return Ok(()),
                }
            }
            read = in_rx.recv() => match read {
                Some(j) => j,
                None => return Ok(()),
            },
        };

        let msg: IncomingMsg = match serde_json::from_str(&json) {
            Ok(m) => m,
            Err(e) => {
                eprintln!("forge-net: invalid message: {}", e);
                continue;
            }
        };

        match msg {
            IncomingMsg::InviteCreate { addr, relay } => {
                match peer_runtime.invite(addr, relay).await {
                    Ok(code) => {
                        let resp = OutgoingMsg::InviteCreated {
                            code,
                            fingerprint: peer_runtime.identity.fingerprint(),
                        };
                        write_message(&mut writer, &resp).await?;
                    }
                    Err(e) => {
                        write_message(&mut writer, &OutgoingMsg::Error { message: e }).await?;
                    }
                }
            }

            IncomingMsg::InviteAccept { code } => match peer_runtime.accept_invite(&code).await {
                Ok(invite) => {
                    let resp = OutgoingMsg::InviteAccepted {
                        handle: invite.handle,
                        fingerprint: invite.fingerprint,
                    };
                    write_message(&mut writer, &resp).await?;
                }
                Err(e) => {
                    write_message(&mut writer, &OutgoingMsg::Error { message: e }).await?;
                }
            },

            IncomingMsg::TrustAccept {
                fingerprint,
            } => {
                let result = peer_runtime.contacts.lock().await.accept_pending_fingerprint(&fingerprint);
                match result {
                    Ok(contact) => {
                        write_message(&mut writer, &OutgoingMsg::TrustAccepted {
                            handle: contact.handle, fingerprint: contact.fingerprint,
                        }).await?;
                    }
                    Err(e) => {
                        write_message(&mut writer, &OutgoingMsg::Error { message: e }).await?;
                    }
                }
            }

            IncomingMsg::ChatSend { guild: _, text } => {
                let mut gs = guild_state.lock().await;
                let handle = gs.my_handle.clone();
                gs.add_chat_message(handle.clone(), text.clone());
                drop(gs);

                // NB: never lock guild_state inside the argument list of a call that
                // itself locks it: the temporary guard lives until the end of the
                // statement, so broadcast() below used to deadlock the whole daemon.
                peer_runtime
                    .broadcast(PeerMsg::Chat {
                        from: handle,
                        text: text.clone(),
                    })
                    .await;
                eprintln!("forge-net: chat: {}", text);
            }

            IncomingMsg::DmSend { target, text } => {
                let handle = guild_state.lock().await.my_handle.clone();
                let sent = peer_runtime
                    .send_to_handle(
                        &target,
                        PeerMsg::Dm {
                            from: handle,
                            to: target.clone(),
                            text: text.clone(),
                        },
                    )
                    .await;
                match sent {
                    // kept as "to <peer>" so a replayed history reads the same
                    Ok(()) => guild_state.lock().await.add_dm(format!("to {target}"), text),
                    Err(e) => {
                        let message = format!("DM to {target} not delivered: {e}");
                        write_message(&mut writer, &OutgoingMsg::Error { message }).await?;
                    }
                }
            }

            IncomingMsg::CollabStart { peer, file, text } => {
                if text.len() > 700 * 1024 {
                    let message = "that buffer is too large to co-edit (700 KB limit)".to_string();
                    write_message(&mut writer, &OutgoingMsg::Error { message }).await?;
                    continue;
                }
                let my_handle = guild_state.lock().await.my_handle.clone();
                let session_id = {
                    let mut cm = collab_mgr.lock().await;
                    let id = cm.new_id();
                    cm.insert(CollabSession::new_host(id, &file, &my_handle, &text));
                    id
                };
                owned.insert(session_id);
                match invite_member(&guild_state, &collab_mgr, &peer_runtime, session_id, &peer).await {
                    Ok(()) => {
                        eprintln!("forge-net: started collab session {session_id} with {peer} on {file}");
                        let resp = OutgoingMsg::CollabStarted { session_id, peer };
                        write_message(&mut writer, &resp).await?;
                    }
                    Err(reason) => {
                        collab_mgr.lock().await.remove(session_id);
                        owned.remove(&session_id);
                        // session_id 0 would mean "no session was created"
                        let resp = OutgoingMsg::CollabEnded { session_id, peer, reason };
                        write_message(&mut writer, &resp).await?;
                    }
                }
            }

            IncomingMsg::CollabInvite { session_id, peer } => {
                if !owned.contains(&session_id) {
                    let message = "you are not hosting that session".to_string();
                    write_message(&mut writer, &OutgoingMsg::Error { message }).await?;
                    continue;
                }
                if let Err(reason) =
                    invite_member(&guild_state, &collab_mgr, &peer_runtime, session_id, &peer).await
                {
                    let message = format!("could not invite {peer}: {reason}");
                    write_message(&mut writer, &OutgoingMsg::Error { message }).await?;
                }
            }

            IncomingMsg::CollabAccept { session_id } => {
                // A member accepts: only the host can answer with the document.
                let my_handle = guild_state.lock().await.my_handle.clone();
                let host = {
                    let mut cm = collab_mgr.lock().await;
                    cm.get(session_id)
                        .filter(|s| !s.is_host() && !s.is_closed() && !s.is_live())
                        .map(|s| s.host_handle.clone())
                };
                if let Some(host) = host {
                    owned.insert(session_id);
                    let sent = peer_runtime
                        .send_to_handle(&host, PeerMsg::CollabAccept { session_id, from: my_handle })
                        .await;
                    match sent {
                        Ok(()) => eprintln!("forge-net: collab session {session_id} accepted; waiting for the document"),
                        Err(e) => {
                            collab_mgr.lock().await.remove(session_id);
                            owned.remove(&session_id);
                            let resp = OutgoingMsg::CollabEnded {
                                session_id,
                                peer: host.clone(),
                                reason: format!("could not reach {host}: {e}"),
                            };
                            write_message(&mut writer, &resp).await?;
                        }
                    }
                } else {
                    let message = "that collaboration request is no longer open".to_string();
                    write_message(&mut writer, &OutgoingMsg::Error { message }).await?;
                }
            }

            IncomingMsg::CollabDecline { session_id } => {
                let host = {
                    let mut cm = collab_mgr.lock().await;
                    let host = cm
                        .get(session_id)
                        .filter(|s| !s.is_host() && !s.is_live())
                        .map(|s| s.host_handle.clone());
                    if host.is_some() {
                        cm.remove(session_id);
                    }
                    host
                };
                if let Some(host) = host {
                    // The requester used to wait forever: tell them.
                    let my_handle = guild_state.lock().await.my_handle.clone();
                    if let Err(e) = peer_runtime
                        .send_to_handle(&host, PeerMsg::CollabDecline { session_id, from: my_handle })
                        .await
                    {
                        eprintln!("forge-net: could not tell {host} about the decline: {e}");
                    }
                    let resp = OutgoingMsg::CollabDeclined { session_id, peer: host };
                    write_message(&mut writer, &resp).await?;
                    eprintln!("forge-net: collab session {session_id} declined");
                }
            }

            IncomingMsg::CollabEnd { session_id } => {
                owned.remove(&session_id);
                peer_runtime.run_session(session_id, |s, _| s.end_local()).await;
            }

            IncomingMsg::CursorSend { session_id, line, col, color } => {
                let audience = {
                    let mut cm = collab_mgr.lock().await;
                    cm.get(session_id).filter(|s| s.is_live()).map(|s| s.audience())
                };
                if let Some(audience) = audience {
                    let profile_color = guild_state.lock().await.my_color.clone();
                    // The profile color is who you are to peers; the editor's
                    // own setting is only a fallback.
                    let color = crate::peer::color_hex(&profile_color)
                        .or_else(|| crate::peer::color_hex(&color))
                        .unwrap_or_default();
                    for to in audience {
                        // `from` is filled in with our handle when it is sent
                        let msg = PeerMsg::Cursor {
                            session_id,
                            from: String::new(),
                            line,
                            col,
                            color: color.clone(),
                            origin: String::new(),
                        };
                        peer_runtime.spawn_cursor(to, msg);
                    }
                }
            }

            IncomingMsg::CollabOp { session_id, op_json } => {
                // A local edit: {"pos":byte offset,"is_insert":bool,"text":"..."}
                #[derive(serde::Deserialize)]
                struct SimpleEdit {
                    pos: usize,
                    is_insert: bool,
                    text: String,
                    /// the last remote edit the editor had applied when it made this one
                    #[serde(default = "everything")]
                    seen: u64,
                }
                fn everything() -> u64 {
                    u64::MAX
                }
                match serde_json::from_str::<SimpleEdit>(&op_json) {
                    Ok(edit) => {
                        let known = peer_runtime
                            .run_session(session_id, |s, _| s.local_edit(edit.pos, edit.is_insert, &edit.text, edit.seen))
                            .await;
                        if !known {
                            let message = "that co-editing session has ended".to_string();
                            write_message(&mut writer, &OutgoingMsg::Error { message }).await?;
                        }
                    }
                    Err(e) => eprintln!("forge-net: unreadable collab edit: {e}"),
                }
            }

            IncomingMsg::CollabSeen { session_id, seen } => {
                peer_runtime
                    .run_session(session_id, |s, _| s.editor_seen(seen))
                    .await;
            }

            IncomingMsg::FileShare { name, data_b64 } => {
                let data = crate::transfer::base64_decode_pub(&data_b64);
                let size = data.len();
                let gs = guild_state.lock().await;
                let my_handle = gs.my_handle.clone();
                drop(gs);

                let file = crate::transfer::SharedFile {
                    name: name.clone(),
                    from: my_handle.clone(),
                    size: data.len(),
                    timestamp: std::time::SystemTime::now()
                        .duration_since(std::time::SystemTime::UNIX_EPOCH)
                        .map(|d| d.as_secs())
                        .unwrap_or(0),
                    data,
                };

                // Lock order is guild_state -> file_pool everywhere (GuildStatus takes
                // them that way); never hold the pool while locking guild_state.
                file_pool.lock().await.add_file(file);

                // Track in guild state
                let mut gs = guild_state.lock().await;
                gs.add_shared_file(name.clone(), my_handle.clone(), size);
                drop(gs);

                peer_runtime
                    .broadcast(PeerMsg::FileOffer {
                        from: my_handle,
                        name: name.clone(),
                        data_b64,
                    })
                    .await;

                eprintln!("forge-net: file shared: {}", name);
            }

            IncomingMsg::FileGrab { from, name } => {
                let pool = file_pool.lock().await;
                let key = format!("{}:{}", from, name);
                if let Some(file) = pool.files.get(&key).filter(|f| f.size > 700 * 1024) {
                    // IPC frames are capped at 1MB (base64 adds 33%); refuse instead of
                    // sending a frame the editor would treat as stream corruption.
                    let message = format!("{} too large to grab over IPC (700KB limit)", file.name);
                    drop(pool);
                    write_message(&mut writer, &OutgoingMsg::Error { message }).await?;
                } else if let Some(file) = pool.files.get(&key) {
                    let data_b64 = crate::transfer::base64_encode_pub(&file.data);
                    let resp = OutgoingMsg::FileReceived {
                        name: file.name.clone(),
                        from: file.from.clone(),
                        size: file.size,
                        data_b64: Some(data_b64),
                    };
                    let _ = write_message(&mut writer, &resp).await;
                    eprintln!("forge-net: file grabbed: {}", name);
                } else {
                    drop(pool);
                    let message = format!("{from} is no longer sharing {name}");
                    write_message(&mut writer, &OutgoingMsg::Error { message }).await?;
                }
            }

            IncomingMsg::FileDrop { name } => {
                let gs = guild_state.lock().await;
                let my_handle = gs.my_handle.clone();
                drop(gs);

                file_pool.lock().await.remove_file(&my_handle, &name);

                let mut gs = guild_state.lock().await;
                gs.remove_shared_file(&name, &my_handle);
                drop(gs);

                peer_runtime
                    .broadcast(PeerMsg::FileDrop {
                        from: my_handle,
                        name: name.clone(),
                    })
                    .await;

                eprintln!("forge-net: file dropped: {}", name);
            }

            IncomingMsg::Ping { target, mut file, line, detail } => {
                let gs = guild_state.lock().await;
                let my_handle = gs.my_handle.clone();
                drop(gs);

                crate::guild::truncate_utf8(&mut file, crate::guild::PING_MAX_FILE);
                let detail = detail.capped();
                let ping = PeerMsg::Ping {
                    from: my_handle.clone(),
                    file: file.clone(),
                    line,
                    detail: detail.clone(),
                };
                if target == "all" {
                    peer_runtime.broadcast(ping).await;
                } else if let Err(e) = peer_runtime.send_to_handle(&target, ping).await {
                    write_message(&mut writer, &OutgoingMsg::Error { message: e }).await?;
                }

                // Also notify the local editor of the outgoing ping
                let resp = OutgoingMsg::PingRecv {
                    from: my_handle.clone(),
                    file,
                    line,
                    detail,
                };
                let _ = write_message(&mut writer, &resp).await;
            }

            IncomingMsg::SetAway { away } => {
                let changed = {
                    let mut gs = guild_state.lock().await;
                    let changed = gs.my_away != away;
                    gs.my_away = away;
                    changed
                };
                if changed {
                    peer_runtime.send_presence().await;
                }
            }

            IncomingMsg::GuildStatus => {
                let gs = guild_state.lock().await;
                let pool = file_pool.lock().await;

                let peers: Vec<PeerInfo> = gs
                    .peers
                    .iter()
                    .map(|p| PeerInfo {
                        handle: p.handle.clone(),
                        addr: p.addr.clone(),
                        current_file: p.current_file.clone(),
                        online: p.online,
                        away: p.away,
                    })
                    .collect();

                let mut shared_files: Vec<SharedFileInfo> = pool
                    .files
                    .values()
                    .map(|f| SharedFileInfo {
                        name: f.name.clone(),
                        from: f.from.clone(),
                        size: f.size,
                        time: f.timestamp,
                    })
                    .collect();
                // Newest first, and only as many as the panel can list.
                shared_files.sort_by(|a, b| b.time.cmp(&a.time).then(a.name.cmp(&b.name)));
                shared_files.truncate(32);

                let resp = OutgoingMsg::GuildStatusResp {
                    guild_name: gs.guild_name.clone(),
                    my_handle: gs.my_handle.clone(),
                    peer_count: gs.peers.len(),
                    peers,
                    shared_files,
                    chat_count: gs.chat_history.len(),
                };
                write_message(&mut writer, &resp).await?;
            }
        }
    }
}

/// Invite `peer` to a session this daemon hosts and send the invitation.
/// Err(reason) means nobody was invited.
async fn invite_member(
    guild_state: &Arc<Mutex<GuildState>>,
    collab_mgr: &Arc<Mutex<CollabManager>>,
    peer_runtime: &PeerRuntime,
    session_id: u64,
    peer: &str,
) -> Result<(), String> {
    let (my_handle, addr) = {
        let gs = guild_state.lock().await;
        let Some(info) = gs.find_peer(peer) else {
            return Err(format!("peer '{peer}' not found"));
        };
        (gs.my_handle.clone(), info.addr.clone())
    };
    let (agent, file) = {
        let mut cm = collab_mgr.lock().await;
        let Some(session) = cm.get(session_id) else {
            return Err("that session has ended".into());
        };
        let agent = session.invite(peer, &addr)?;
        (agent, session.file.clone())
    };
    let sent = peer_runtime
        .send_to_handle(peer, PeerMsg::CollabRequest { session_id, from: my_handle, file, agent })
        .await;
    if let Err(e) = sent {
        let peer = peer.to_string();
        // Take them back out; an Ended event follows if nobody is left.
        let mut cm = collab_mgr.lock().await;
        if let Some(s) = cm.get(session_id) {
            let _ = s.invite_failed(&peer, "unreachable");
        }
        return Err(format!("could not reach {peer}: {e}"));
    }
    Ok(())
}
