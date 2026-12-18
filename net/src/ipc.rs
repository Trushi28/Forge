use serde::{Deserialize, Serialize};
use std::sync::Arc;
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt};
use tokio::net::UnixStream;
use tokio::sync::{Mutex, broadcast};

use crate::collab::CollabManager;
use crate::guild::GuildState;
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

    #[serde(rename = "COLLAB_ACCEPT")]
    CollabAccept { session_id: u64 },

    #[serde(rename = "COLLAB_DECLINE")]
    CollabDecline { session_id: u64 },

    #[serde(rename = "COLLAB_OP")]
    CollabOp { session_id: u64, op_json: String },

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
    },

    #[serde(rename = "GUILD_STATUS")]
    GuildStatus,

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

    #[serde(rename = "PING_RECV")]
    PingRecv {
        from: String,
        file: String,
        line: i32,
    },

    #[serde(rename = "COLLAB_REQUEST")]
    CollabRequest {
        session_id: u64,
        from: String,
        file: String,
        initial_text: String,
    },

    #[serde(rename = "COLLAB_ACCEPTED")]
    CollabAccepted { session_id: u64, peer: String },

    #[serde(rename = "COLLAB_DECLINED")]
    CollabDeclined { session_id: u64, peer: String },

    #[serde(rename = "CRDT_REMOTE")]
    CrdtRemote { session_id: u64, op_json: String },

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
pub async fn handle_connection(
    stream: UnixStream,
    guild_state: Arc<Mutex<GuildState>>,
    file_pool: Arc<Mutex<FilePool>>,
    collab_mgr: Arc<Mutex<CollabManager>>,
    peer_runtime: PeerRuntime,
    events: broadcast::Sender<OutgoingMsg>,
) -> Result<(), IpcError> {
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

/// Close sessions and tell their peers (best effort).
async fn end_sessions(
    ids: &std::collections::HashSet<u64>,
    guild_state: &Arc<Mutex<GuildState>>,
    collab_mgr: &Arc<Mutex<CollabManager>>,
    peer_runtime: &PeerRuntime,
) {
    if ids.is_empty() {
        return;
    }
    let my_handle = guild_state.lock().await.my_handle.clone();
    let open: Vec<(u64, String)> = {
        let mut cm = collab_mgr.lock().await;
        let open: Vec<(u64, String)> =
            cm.open_sessions().into_iter().filter(|(id, _)| ids.contains(id)).collect();
        for (id, _) in &open {
            cm.close_session(*id);
        }
        cm.cleanup();
        open
    };
    for (session_id, peer) in open {
        let msg = PeerMsg::CollabEnd { session_id, from: my_handle.clone() };
        if let Err(e) = peer_runtime.send_to_handle(&peer, msg).await {
            eprintln!("forge-net: could not tell {peer} the session ended: {e}");
        }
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

async fn connection_loop(
    stream: UnixStream,
    guild_state: Arc<Mutex<GuildState>>,
    file_pool: Arc<Mutex<FilePool>>,
    collab_mgr: Arc<Mutex<CollabManager>>,
    peer_runtime: PeerRuntime,
    events: broadcast::Sender<OutgoingMsg>,
    owned: &mut std::collections::HashSet<u64>,
) -> Result<(), IpcError> {
    let (reader, mut writer) = stream.into_split();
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
                let gs = guild_state.lock().await;
                if let Some(peer_info) = gs.find_peer(&peer) {
                    let my_handle = gs.my_handle.clone();
                    let session_id = collab_mgr
                        .lock()
                        .await
                        .create_session(&file, peer_info, &text);
                    drop(gs);
                    eprintln!(
                        "forge-net: started collab session {} with {} on {}",
                        session_id, peer, file
                    );
                    owned.insert(session_id);
                    let sent = peer_runtime
                        .send_to_handle(
                            &peer,
                            PeerMsg::CollabRequest {
                                session_id,
                                from: my_handle,
                                file,
                                initial_text: text,
                            },
                        )
                        .await;
                    if let Err(e) = sent {
                        {
                            let mut cm = collab_mgr.lock().await;
                            cm.close_session(session_id);
                            cm.cleanup();
                        }
                        owned.remove(&session_id);
                        let reason = format!("could not reach {peer}: {e}");
                        let resp = OutgoingMsg::CollabEnded { session_id, peer, reason };
                        write_message(&mut writer, &resp).await?;
                    }
                } else {
                    drop(gs);
                    // session_id 0: no session was created
                    let reason = format!("peer '{peer}' not found");
                    let resp = OutgoingMsg::CollabEnded { session_id: 0, peer, reason };
                    write_message(&mut writer, &resp).await?;
                }
            }

            IncomingMsg::CollabAccept { session_id } => {
                // Take guild_state before collab_mgr everywhere (consistent lock order,
                // and never hold a guild_state guard across send_to_handle()).
                let my_handle = guild_state.lock().await.my_handle.clone();
                let peer = {
                    let mut cm = collab_mgr.lock().await;
                    cm.get_session(session_id).map(|session| {
                        session.accept();
                        session.peer_handle.clone()
                    })
                };
                if let Some(peer) = peer {
                    owned.insert(session_id);
                    let sent = peer_runtime
                        .send_to_handle(&peer, PeerMsg::CollabAccept { session_id, from: my_handle })
                        .await;
                    match sent {
                        Ok(()) => {
                            let resp = OutgoingMsg::CollabAccepted { session_id, peer };
                            write_message(&mut writer, &resp).await?;
                            eprintln!("forge-net: collab session {} accepted", session_id);
                        }
                        Err(e) => {
                            collab_mgr.lock().await.close_session(session_id);
                            owned.remove(&session_id);
                            let resp = OutgoingMsg::CollabEnded {
                                session_id,
                                peer: peer.clone(),
                                reason: format!("could not reach {peer}: {e}"),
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
                let peer = {
                    let mut cm = collab_mgr.lock().await;
                    cm.get_session(session_id).map(|session| {
                        session.close();
                        session.peer_handle.clone()
                    })
                };
                if let Some(peer) = peer {
                    // The requester used to wait forever: tell them.
                    let my_handle = guild_state.lock().await.my_handle.clone();
                    if let Err(e) = peer_runtime
                        .send_to_handle(&peer, PeerMsg::CollabDecline { session_id, from: my_handle })
                        .await
                    {
                        eprintln!("forge-net: could not tell {peer} about the decline: {e}");
                    }
                    let resp = OutgoingMsg::CollabDeclined { session_id, peer };
                    write_message(&mut writer, &resp).await?;
                    eprintln!("forge-net: collab session {} declined", session_id);
                }
            }

            IncomingMsg::CollabEnd { session_id } => {
                let peer = {
                    let mut cm = collab_mgr.lock().await;
                    let peer = cm.get_session(session_id).map(|s| s.peer_handle.clone());
                    cm.close_session(session_id);
                    cm.cleanup();
                    peer
                };
                owned.remove(&session_id);
                if let Some(peer) = peer {
                    let my_handle = guild_state.lock().await.my_handle.clone();
                    if let Err(e) = peer_runtime
                        .send_to_handle(&peer, PeerMsg::CollabEnd { session_id, from: my_handle })
                        .await
                    {
                        eprintln!("forge-net: could not tell {peer} the session ended: {e}");
                    }
                    let resp = OutgoingMsg::CollabEnded {
                        session_id,
                        peer,
                        reason: "you ended the session".into(),
                    };
                    write_message(&mut writer, &resp).await?;
                }
            }

            IncomingMsg::CursorSend { session_id, line, col, color } => {
                let peer = collab_mgr
                    .lock()
                    .await
                    .get_session(session_id)
                    .filter(|s| s.is_active())
                    .map(|s| s.peer_handle.clone());
                if let Some(peer) = peer {
                    let (my_handle, profile_color) = {
                        let gs = guild_state.lock().await;
                        (gs.my_handle.clone(), gs.my_color.clone())
                    };
                    // The profile color is who you are to peers; the editor's
                    // own setting is only a fallback.
                    let color = crate::peer::color_hex(&profile_color)
                        .or_else(|| crate::peer::color_hex(&color))
                        .unwrap_or_default();
                    let msg = PeerMsg::Cursor { session_id, from: my_handle, line, col, color };
                    // Cursor updates are best effort; never block the editor on them.
                    let runtime = peer_runtime.clone();
                    tokio::spawn(async move {
                        let _ = runtime.send_to_handle(&peer, msg).await;
                    });
                }
            }

            IncomingMsg::CollabOp {
                session_id,
                op_json,
            } => {
                let my_handle = guild_state.lock().await.my_handle.clone();

                // A local edit: {"pos":byte offset,"is_insert":bool,"text":"..."}
                #[derive(serde::Deserialize)]
                struct SimpleEdit {
                    pos: usize,
                    is_insert: bool,
                    text: String,
                }

                let prepared = {
                    let mut cm = collab_mgr.lock().await;
                    match cm.get_session(session_id).filter(|s| s.is_active()) {
                        None => None,
                        Some(session) => {
                            let peer = session.peer_handle.clone();
                            let ops: Vec<String> = match serde_json::from_str::<SimpleEdit>(&op_json) {
                                Ok(edit) => session
                                    .local_edit(edit.pos, edit.is_insert, &edit.text)
                                    .iter()
                                    .filter_map(|op| serde_json::to_string(op).ok())
                                    .collect(),
                                Err(_) => match serde_json::from_str(&op_json) {
                                    // Legacy: a raw CrdtOp
                                    Ok(op) => {
                                        session.apply_remote(&op);
                                        vec![op_json.clone()]
                                    }
                                    Err(e) => {
                                        eprintln!("forge-net: unreadable collab op: {e}");
                                        Vec::new()
                                    }
                                },
                            };
                            Some((peer, ops))
                        }
                    }
                };
                if let Some((peer, ops)) = prepared {
                    for serialized in ops {
                        let msg = PeerMsg::CollabOp {
                            session_id,
                            from: my_handle.clone(),
                            op_json: serialized,
                        };
                        if let Err(e) = peer_runtime.send_to_handle(&peer, msg).await {
                            // The peer's copy is now behind; say so once and stop.
                            write_message(
                                &mut writer,
                                &OutgoingMsg::Error {
                                    message: format!("edit not delivered to {peer}: {e}"),
                                },
                            )
                            .await?;
                            break;
                        }
                    }
                }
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

            IncomingMsg::Ping { target, file, line } => {
                let gs = guild_state.lock().await;
                let my_handle = gs.my_handle.clone();
                drop(gs);

                let ping = PeerMsg::Ping {
                    from: my_handle.clone(),
                    file: file.clone(),
                    line,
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
                };
                let _ = write_message(&mut writer, &resp).await;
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
                    })
                    .collect();

                let shared_files: Vec<SharedFileInfo> = pool
                    .files
                    .values()
                    .map(|f| SharedFileInfo {
                        name: f.name.clone(),
                        from: f.from.clone(),
                        size: f.size,
                    })
                    .collect();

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
