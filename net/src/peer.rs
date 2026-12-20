//! Encrypted peer-to-peer protocol for Forge guild traffic.

use crate::collab::{CollabManager, CollabSession, Event, Step, StreamBody};
use crate::crypto::CryptoSession;
use crate::crypto::{ContactBook, EncryptedFrame, Identity, Invite, TrustDecision};
use crate::guild::GuildState;
use crate::ipc::OutgoingMsg;
use crate::rtc_transport;
use crate::transfer::{FilePool, SharedFile};
use base64::engine::general_purpose::URL_SAFE_NO_PAD;
use base64::Engine;
use rand_core::{OsRng, RngCore};
use serde::{Deserialize, Serialize};
use std::net::{IpAddr, Ipv4Addr, SocketAddr, UdpSocket};
use std::sync::Arc;
use std::time::{SystemTime, UNIX_EPOCH};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{broadcast, Mutex, Semaphore};
use tokio::time::{timeout, Duration};

const MAX_PLAIN_FRAME: usize = 128 * 1024;
const MAX_ENCRYPTED_FRAME: usize = 2 * 1024 * 1024;
const MAX_SHARED_FILE_BYTES: usize = 700 * 1024;
const MAX_SHARED_FILE_B64: usize = MAX_SHARED_FILE_BYTES.div_ceil(3) * 4;
/// 4: co-editing is numbered streams relayed by a host (see collab.rs)
const PROTOCOL_VERSION: u16 = 4;

#[derive(Clone)]
pub struct PeerRuntime {
    pub identity: Arc<Identity>,
    pub contacts: Arc<Mutex<ContactBook>>,
    pub guild_state: Arc<Mutex<GuildState>>,
    pub file_pool: Arc<Mutex<FilePool>>,
    pub collab_mgr: Arc<Mutex<CollabManager>>,
    pub events: broadcast::Sender<OutgoingMsg>,
    pub listen_port: u16,
    pub rtc_peers: Arc<Mutex<std::collections::HashMap<String, Arc<RtcPeer>>>>,
}

pub struct RtcPeer {
    pub channel: Arc<dyn webrtc::data_channel::DataChannel>,
    pub session: Mutex<CryptoSession>,
}

impl RtcPeer {
    pub(crate) async fn send(&self, message: &PeerMsg) -> Result<(), String> {
        let body = serde_json::to_vec(message).map_err(|error| error.to_string())?;
        if body.len() > rtc_transport::RTC_MAX_PEER_MESSAGE {
            return Err("message exceeds WebRTC data-channel limit".into());
        }
        let mut session = self.session.lock().await;
        let chunks = body.chunks(8 * 1024).len();
        if chunks == 1 {
            let frame = session.encrypt(&body)?;
            let text = serde_json::to_string(&rtc_transport::PeerWireFrame::Encrypted(frame))
                .map_err(|error| error.to_string())?;
            return self
                .channel
                .send_text(&text)
                .await
                .map_err(|error| error.to_string());
        }
        if chunks > u16::MAX as usize {
            return Err("message needs too many WebRTC fragments".into());
        }
        let message_id = rtc_transport::next_message_id();
        for (index, chunk) in body.chunks(8 * 1024).enumerate() {
            let frame = session.encrypt(chunk)?;
            let wire = rtc_transport::PeerWireFrame::EncryptedChunk {
                message_id,
                index: index as u16,
                total: chunks as u16,
                frame,
            };
            let text = serde_json::to_string(&wire).map_err(|error| error.to_string())?;
            self.channel
                .send_text(&text)
                .await
                .map_err(|error| error.to_string())?;
        }
        Ok(())
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct PlainHello {
    pub version: u16,
    pub handle: String,
    pub guild: String,
    pub public_key_b64: String,
    pub fingerprint: String,
    pub ephemeral_key_b64: String,
    /// Port the sender listens on (the connection's source port is ephemeral).
    #[serde(default)]
    pub port: u16,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "type")]
pub enum PeerMsg {
    #[serde(rename = "PRESENCE")]
    Presence {
        from: String,
        guild: String,
        file: String,
        /// No keypress in their editor for a while; older peers leave it out
        #[serde(default)]
        away: bool,
    },

    #[serde(rename = "CHAT")]
    Chat { from: String, text: String },

    #[serde(rename = "DM")]
    Dm {
        from: String,
        to: String,
        text: String,
    },

    #[serde(rename = "PING")]
    Ping {
        from: String,
        file: String,
        line: i32,
        #[serde(flatten)]
        detail: crate::guild::PingDetail,
    },

    #[serde(rename = "FILE_OFFER")]
    FileOffer {
        from: String,
        name: String,
        data_b64: String,
    },

    #[serde(rename = "FILE_DROP")]
    FileDrop { from: String, name: String },

    #[serde(rename = "COLLAB_REQUEST")]
    CollabRequest {
        session_id: u64,
        from: String,
        file: String,
        /// The agent id the host assigns to the person invited
        agent: u32,
    },

    #[serde(rename = "COLLAB_ACCEPT")]
    CollabAccept { session_id: u64, from: String },

    #[serde(rename = "COLLAB_DECLINE")]
    CollabDecline { session_id: u64, from: String },

    /// A numbered message of the session's text stream (see collab.rs)
    #[serde(rename = "COLLAB_STREAM")]
    CollabStream {
        session_id: u64,
        from: String,
        seq: u64,
        body: StreamBody,
    },

    #[serde(rename = "CURSOR")]
    Cursor {
        session_id: u64,
        from: String,
        line: i32,
        col: i32,
        /// The sender's guild color ("#rrggbb"); absent from older peers
        #[serde(default)]
        color: String,
        /// Whose cursor this is. Only the host may relay someone else's.
        #[serde(default)]
        origin: String,
    },

    #[serde(rename = "COLLAB_END")]
    CollabEnd { session_id: u64, from: String },
}

impl PeerRuntime {
    pub async fn invite(
        &self,
        addr: Option<String>,
        relay: Option<String>,
    ) -> Result<String, String> {
        let gs = self.guild_state.lock().await;
        let signal_url = std::env::var("FORGE_RENDEZVOUS_URL").ok();
        let signal_room = signal_url.as_ref().map(|_| {
            let mut token = [0u8; 32];
            OsRng.fill_bytes(&mut token);
            URL_SAFE_NO_PAD.encode(token)
        });
        let invite = Invite {
            handle: gs.my_handle.clone(),
            guild: gs.guild_name.clone(),
            public_key_b64: self.identity.public_key_b64(),
            fingerprint: self.identity.fingerprint(),
            addr: addr.or_else(|| local_endpoint(self.listen_port)),
            relay,
            signal_url: signal_url.clone(),
            signal_room: signal_room.clone(),
        };
        let encoded = invite.encode()?;
        drop(gs);
        if let (Some(url), Some(room)) = (signal_url, signal_room) {
            validate_signal_endpoint(&url)?;
            let runtime = self.clone();
            tokio::spawn(async move {
                if let Err(error) = rtc_transport::run(runtime, url, room, false).await {
                    eprintln!("forge-net: Guild WebRTC host session failed: {error}");
                }
            });
        }
        Ok(encoded)
    }

    pub async fn accept_invite(&self, code: &str) -> Result<Invite, String> {
        let invite = Invite::decode(code)?;
        self.contacts.lock().await.add_invite(invite.clone())?;
        if let Some(addr) = &invite.addr {
            let mut gs = self.guild_state.lock().await;
            gs.add_or_update_peer(
                invite.handle.clone(),
                invite.guild.clone(),
                addr.clone(),
                String::new(),
            );
        }
        if let Some(addr) = invite.addr.clone() {
            let runtime = self.clone();
            let (from, guild) = {
                let gs = self.guild_state.lock().await;
                (gs.my_handle.clone(), gs.guild_name.clone())
            };
            tokio::spawn(async move {
                let message = PeerMsg::Presence {
                    from,
                    guild,
                    file: String::new(),
                    away: false,
                };
                if let Err(error) = runtime.send_to_addr(&addr, message).await {
                    eprintln!("forge-net: direct invite probe failed: {error}");
                }
            });
        }
        if let (Some(url), Some(room)) = (&invite.signal_url, &invite.signal_room) {
            validate_signal_endpoint(url)?;
            let runtime = self.clone();
            let url = url.clone();
            let room = room.clone();
            tokio::spawn(async move {
                if let Err(error) = rtc_transport::run(runtime, url, room, true).await {
                    eprintln!("forge-net: Guild WebRTC guest session failed: {error}");
                }
            });
        }
        Ok(invite)
    }

    pub async fn broadcast(&self, msg: PeerMsg) {
        let peers = {
            let gs = self.guild_state.lock().await;
            gs.peers.clone()
        };

        for peer in peers {
            let runtime = self.clone();
            let msg = msg.clone();
            tokio::spawn(async move {
                if let Err(e) = runtime.send_to_handle(&peer.handle, msg).await {
                    eprintln!("forge-net: failed to send to {}: {}", peer.handle, e);
                }
            });
        }
    }

    /// Tell every known peer and trusted contact that we are here (and
    /// whether we are away). Sent by the heartbeat and when "away" changes.
    pub async fn send_presence(&self) {
        let (from, guild, away, mut handles) = {
            let gs = self.guild_state.lock().await;
            let known: Vec<String> = gs.peers.iter().map(|p| p.handle.clone()).collect();
            (gs.my_handle.clone(), gs.guild_name.clone(), gs.my_away, known)
        };
        // Trusted contacts too: after a restart they are not in the
        // peer list until they are heard from.
        for h in self.contacts.lock().await.reachable() {
            if !handles.contains(&h) {
                handles.push(h);
            }
        }
        let msg = PeerMsg::Presence { from, guild, file: String::new(), away };
        for handle in handles {
            let runtime = self.clone();
            let msg = msg.clone();
            tokio::spawn(async move {
                let _ = runtime.send_to_handle(&handle, msg).await;
            });
        }
    }

    /// Heartbeat and expiry: announce ourselves every 30 s; a peer silent for
    /// 100 s is reported offline and its co-editing sessions end.
    pub fn spawn_presence_tasks(&self) {
        let runtime = self.clone();
        tokio::spawn(async move {
            let mut tick = tokio::time::interval(Duration::from_secs(30));
            loop {
                tick.tick().await;
                runtime.send_presence().await;
            }
        });
        let runtime = self.clone();
        tokio::spawn(async move {
            let mut tick = tokio::time::interval(Duration::from_secs(10));
            loop {
                tick.tick().await;
                runtime.expire_peers(Duration::from_secs(100)).await;
            }
        });
        let runtime = self.clone();
        tokio::spawn(async move {
            let mut tick = tokio::time::interval(Duration::from_secs(2));
            loop {
                tick.tick().await;
                runtime.check_collab_stalls().await;
            }
        });
    }

    pub async fn expire_peers(&self, after: Duration) {
        let gone = self.guild_state.lock().await.expire(after);
        for handle in &gone {
            let _ = self.events.send(OutgoingMsg::PeerOffline { handle: handle.clone() });
        }
        // End sessions with peers that just went silent. A peer not heard
        // from yet (e.g. a request sent right after a restart) keeps its session.
        if !gone.is_empty() {
            self.peers_went_offline(&gone).await;
        }
    }

    pub async fn send_to_handle(&self, handle: &str, msg: PeerMsg) -> Result<(), String> {
        let rtc_peer = self.rtc_peers.lock().await.get(handle).cloned();
        if let Some(peer) = rtc_peer {
            if let Ok(()) = peer.send(&msg).await {
                return Ok(());
            }
        }
        let addr = {
            let gs = self.guild_state.lock().await;
            // a peer known only from a message may have no address yet
            gs.find_peer(handle).map(|p| p.addr.clone()).filter(|a| !a.is_empty())
        };
        let addr = if let Some(addr) = addr {
            addr
        } else {
            self.contacts
                .lock()
                .await
                .get(handle)
                .and_then(|c| c.addr)
                .ok_or_else(|| format!("peer '{handle}' not found"))?
        };
        self.send_to_addr(&addr, msg).await
    }

    pub async fn send_to_addr(&self, addr: &str, msg: PeerMsg) -> Result<(), String> {
        let mut stream = TcpStream::connect(addr).await.map_err(|e| e.to_string())?;
        let (ephemeral_secret, ephemeral_public) = Identity::new_ephemeral();
        let hello = self.local_hello(ephemeral_public).await;
        write_json(&mut stream, &hello, MAX_PLAIN_FRAME).await?;
        let remote: PlainHello = read_json(&mut stream, MAX_PLAIN_FRAME).await?;
        self.verify_remote(&remote, Some(addr.to_string())).await?;

        let mut session = self.identity.session_with_ephemeral(
            &remote.public_key_b64,
            &ephemeral_secret,
            &remote.ephemeral_key_b64,
        )?;
        let body = serde_json::to_vec(&msg).map_err(|e| e.to_string())?;
        let frame = session.encrypt(&body)?;
        write_json(&mut stream, &frame, MAX_ENCRYPTED_FRAME).await?;
        Ok(())
    }

    pub(crate) async fn local_hello(&self, ephemeral_key_b64: String) -> PlainHello {
        let gs = self.guild_state.lock().await;
        PlainHello {
            version: PROTOCOL_VERSION,
            handle: gs.my_handle.clone(),
            guild: gs.guild_name.clone(),
            public_key_b64: self.identity.public_key_b64(),
            fingerprint: self.identity.fingerprint(),
            ephemeral_key_b64,
            port: self.listen_port,
        }
    }

    pub(crate) async fn verify_remote(
        &self,
        hello: &PlainHello,
        addr: Option<String>,
    ) -> Result<(), String> {
        if hello.version != PROTOCOL_VERSION {
            return Err(format!("unsupported peer protocol {}", hello.version));
        }

        let (decision, previous_pending) = {
            let mut contacts = self.contacts.lock().await;
            let previous = contacts
                .pending_fingerprint(&hello.handle)
                .map(str::to_string);
            let decision = contacts.verify_or_trust(
                &hello.handle,
                &hello.guild,
                &hello.public_key_b64,
                addr,
                None,
            )?;
            (decision, previous)
        };

        match decision {
            TrustDecision::Trusted => Ok(()),
            TrustDecision::PendingTrust { fingerprint } => {
                if previous_pending.as_deref() != Some(fingerprint.as_str()) {
                    let _ = self.events.send(OutgoingMsg::TrustWarning {
                        handle: hello.handle.clone(),
                        expected: String::new(),
                        received: fingerprint,
                    });
                }
                Err(format!(
                    "peer '{}' is awaiting fingerprint approval",
                    hello.handle
                ))
            }
            TrustDecision::ChangedKey { expected, received } => {
                if previous_pending.as_deref() != Some(received.as_str()) {
                    let _ = self.events.send(OutgoingMsg::TrustWarning {
                        handle: hello.handle.clone(),
                        expected,
                        received: received.clone(),
                    });
                }
                Err(format!(
                    "peer '{}' key changed; received {}",
                    hello.handle, received
                ))
            }
        }
    }
}

fn validate_signal_endpoint(url: &str) -> Result<(), String> {
    if url.starts_with("wss://")
        || url.starts_with("ws://127.0.0.1:")
        || url.starts_with("ws://localhost:")
        || url.starts_with("ws://[::1]:")
    {
        Ok(())
    } else {
        Err("rendezvous URL must use wss:// (ws:// is allowed only on loopback)".into())
    }
}

pub async fn listen(port: u16, runtime: PeerRuntime) -> Result<(), Box<dyn std::error::Error>> {
    let listener = TcpListener::bind(format!("0.0.0.0:{port}")).await?;
    let connections = Arc::new(Semaphore::new(64));
    eprintln!("forge-net: encrypted peer listener on port {port}");

    loop {
        let (stream, addr) = listener.accept().await?;
        let permit = match connections.clone().try_acquire_owned() {
            Ok(permit) => permit,
            Err(_) => {
                eprintln!("forge-net: rejecting peer connection at capacity");
                drop(stream);
                continue;
            }
        };
        let runtime = runtime.clone();
        tokio::spawn(async move {
            let _permit = permit;
            if let Err(e) = handle_inbound(stream, addr.to_string(), runtime).await {
                eprintln!("forge-net: peer connection failed: {e}");
            }
        });
    }
}

async fn handle_inbound(
    mut stream: TcpStream,
    addr: String,
    runtime: PeerRuntime,
) -> Result<(), String> {
    let remote: PlainHello = timeout(
        Duration::from_secs(10),
        read_json(&mut stream, MAX_PLAIN_FRAME),
    )
    .await
    .map_err(|_| "peer handshake timed out".to_string())??;
    let (ephemeral_secret, ephemeral_public) = Identity::new_ephemeral();
    let hello = runtime.local_hello(ephemeral_public).await;
    write_json(&mut stream, &hello, MAX_PLAIN_FRAME).await?;
    // `addr` is the connection's source address (ephemeral port). Reply to the
    // peer's advertised listen port instead, or later sends to it would fail.
    let peer_addr = match (addr.parse::<std::net::SocketAddr>(), remote.port) {
        (Ok(a), p) if p != 0 => std::net::SocketAddr::new(a.ip(), p).to_string(),
        _ => String::new(),
    };
    runtime
        .verify_remote(
            &remote,
            if peer_addr.is_empty() {
                None
            } else {
                Some(peer_addr.clone())
            },
        )
        .await?;

    {
        let mut gs = runtime.guild_state.lock().await;
        gs.add_or_update_peer(
            remote.handle.clone(),
            remote.guild.clone(),
            peer_addr,
            String::new(),
        );
    }

    let mut session = runtime.identity.session_with_ephemeral(
        &remote.public_key_b64,
        &ephemeral_secret,
        &remote.ephemeral_key_b64,
    )?;
    let frame: EncryptedFrame = timeout(
        Duration::from_secs(30),
        read_json(&mut stream, MAX_ENCRYPTED_FRAME),
    )
    .await
    .map_err(|_| "encrypted message timed out".to_string())??;
    let body = session.decrypt(&frame)?;
    let msg: PeerMsg = serde_json::from_slice(&body).map_err(|e| e.to_string())?;
    handle_peer_msg(msg, &runtime, &remote.handle).await;
    Ok(())
}

pub(crate) async fn handle_peer_msg(
    mut msg: PeerMsg,
    runtime: &PeerRuntime,
    authenticated_peer: &str,
) {
    if let PeerMsg::Dm { to, .. } = &msg {
        let local_handle = runtime.guild_state.lock().await.my_handle.clone();
        if to != &local_handle {
            return;
        }
    }
    match &mut msg {
        PeerMsg::Presence { from, .. }
        | PeerMsg::Chat { from, .. }
        | PeerMsg::Dm { from, .. }
        | PeerMsg::Ping { from, .. }
        | PeerMsg::FileOffer { from, .. }
        | PeerMsg::FileDrop { from, .. }
        | PeerMsg::CollabRequest { from, .. }
        | PeerMsg::CollabAccept { from, .. }
        | PeerMsg::CollabDecline { from, .. }
        | PeerMsg::CollabStream { from, .. }
        | PeerMsg::Cursor { from, .. }
        | PeerMsg::CollabEnd { from, .. } => *from = authenticated_peer.to_string(),
    }
    handle_peer_msg_inner(msg, runtime, authenticated_peer).await;
    // Any authenticated message shows the peer is online.
    let came_online = runtime.guild_state.lock().await.mark_heard(authenticated_peer);
    if came_online {
        let file = runtime
            .guild_state
            .lock()
            .await
            .find_peer(authenticated_peer)
            .map(|p| p.current_file.clone())
            .unwrap_or_default();
        let _ = runtime.events.send(OutgoingMsg::PeerOnline {
            handle: authenticated_peer.to_string(),
            file,
        });
    }
}

async fn handle_peer_msg_inner(msg: PeerMsg, runtime: &PeerRuntime, authenticated_peer: &str) {
    match msg {
        PeerMsg::Presence { from, guild, file, away } => {
            // Online/offline events come from mark_heard and the expiry task.
            let changed = {
                let mut gs = runtime.guild_state.lock().await;
                gs.add_or_update_peer(from.clone(), guild, String::new(), file);
                gs.set_peer_away(&from, away)
            };
            if changed {
                let _ = runtime.events.send(OutgoingMsg::PeerAway { handle: from, away });
            }
        }
        PeerMsg::Chat { from, text } => {
            runtime
                .guild_state
                .lock()
                .await
                .add_chat_message(from.clone(), text.clone());
            let _ = runtime.events.send(OutgoingMsg::ChatRecv { from, text });
        }
        PeerMsg::Dm { from, to: _, text } => {
            runtime
                .guild_state
                .lock()
                .await
                .add_dm(from.clone(), text.clone());
            let _ = runtime.events.send(OutgoingMsg::DmRecv { from, text });
        }
        PeerMsg::Ping { from, mut file, line, detail } => {
            crate::guild::truncate_utf8(&mut file, crate::guild::PING_MAX_FILE);
            let detail = detail.capped();
            runtime.guild_state.lock().await.add_ping(
                from.clone(),
                file.clone(),
                line,
                detail.clone(),
            );
            let _ = runtime.events.send(OutgoingMsg::PingRecv {
                from,
                file,
                line,
                detail,
            });
        }
        PeerMsg::FileOffer {
            from,
            name,
            data_b64,
        } => {
            if data_b64.len() > MAX_SHARED_FILE_B64 { return; }
            let data = crate::transfer::base64_decode_pub(&data_b64);
            if data.len() > MAX_SHARED_FILE_BYTES { return; }
            let size = data.len();
            let file = SharedFile {
                name: name.clone(),
                from: from.clone(),
                size,
                timestamp: now_secs(),
                data,
            };
            runtime.file_pool.lock().await.add_file(file);
            runtime
                .guild_state
                .lock()
                .await
                .add_shared_file(name.clone(), from.clone(), size);
            let _ = runtime.events.send(OutgoingMsg::FileReceived {
                name,
                from,
                size,
                data_b64: None,
            });
        }
        PeerMsg::FileDrop { from, name } => {
            runtime.file_pool.lock().await.remove_file(&from, &name);
            runtime
                .guild_state
                .lock()
                .await
                .remove_shared_file(&name, &from);
        }
        PeerMsg::CollabRequest { session_id, from, file, agent } => {
            if agent < 2 {
                return;
            }
            let peer_known = runtime.guild_state.lock().await.find_peer(&from).is_some();
            let me = runtime.guild_state.lock().await.my_handle.clone();
            if !peer_known {
                return;
            }
            let file: String = file.chars().map(|c| if c.is_control() { ' ' } else { c }).take(200).collect();
            {
                let mut cm = runtime.collab_mgr.lock().await;
                if cm.has(session_id) {
                    return;
                }
                cm.insert(CollabSession::new_member(session_id, &file, &me, &from, agent));
            }
            let _ = runtime.events.send(OutgoingMsg::CollabRequest {
                session_id,
                from,
                file,
            });
        }
        PeerMsg::CollabAccept { session_id, from } => {
            runtime.run_session(session_id, |s, _| s.on_accept(&from)).await;
        }
        PeerMsg::CollabDecline { session_id, from } => {
            runtime.run_session(session_id, |s, _| s.on_decline(&from)).await;
        }
        PeerMsg::CollabStream { session_id, from, seq, body } => {
            let known = runtime
                .run_session(session_id, |s, now| s.on_stream(&from, seq, body, now))
                .await;
            if !known {
                // e.g. we restarted mid-session: tell the sender it is over
                // instead of silently dropping its edits.
                runtime.tell_ended(session_id, authenticated_peer);
            }
        }
        PeerMsg::Cursor { session_id, from, line, col, color, origin } => {
            let verdict = {
                let mut cm = runtime.collab_mgr.lock().await;
                match cm.get(session_id) {
                    None => Err(true),
                    Some(s) => s.accept_cursor(&from, &origin).ok_or(false),
                }
            };
            let (who, relay) = match verdict {
                Ok(v) => v,
                Err(unknown) => {
                    if unknown {
                        runtime.tell_ended(session_id, authenticated_peer);
                    }
                    return;
                }
            };
            if line < 0 || col < 0 {
                return;
            }
            let color = if is_hex_color(&color) { color } else { String::new() };
            let _ = runtime.events.send(OutgoingMsg::CursorRemote {
                session_id,
                peer: who.clone(),
                line,
                col,
                color: color.clone(),
            });
            for to in relay {
                let msg = PeerMsg::Cursor {
                    session_id,
                    from: String::new(), // filled in as the sender's own handle below
                    line,
                    col,
                    color: color.clone(),
                    origin: who.clone(),
                };
                runtime.spawn_cursor(to, msg);
            }
        }
        PeerMsg::CollabEnd { session_id, from } => {
            runtime.run_session(session_id, |s, _| s.on_end(&from)).await;
        }
    }
}

type BoxFuture = std::pin::Pin<Box<dyn std::future::Future<Output = ()> + Send>>;

impl PeerRuntime {
    /// Run `f` on a session and carry out what it asks for. False if there is
    /// no such session.
    pub async fn run_session<F>(&self, id: u64, f: F) -> bool
    where
        F: FnOnce(&mut CollabSession, std::time::Instant) -> Step,
    {
        let (step, host, file) = {
            let mut cm = self.collab_mgr.lock().await;
            let Some(s) = cm.get(id) else { return false };
            let step = f(s, std::time::Instant::now());
            let meta = (s.host_handle.clone(), s.file.clone());
            cm.cleanup();
            (step, meta.0, meta.1)
        };
        self.dispatch(id, host, file, step).await;
        true
    }

    /// Send what a step asks for, and tell the editor what happened.
    pub(crate) async fn dispatch(&self, id: u64, host: String, file: String, step: Step) {
        let me = self.guild_state.lock().await.my_handle.clone();
        let mut too_big = false;
        for ev in step.events {
            let msg = event_to_outgoing(id, &host, &file, ev);
            // The editor link carries at most 1 MiB per message (escaping can
            // double a text full of newlines): better to say so than to break it.
            if matches!(msg, OutgoingMsg::CollabJoined { .. })
                && serde_json::to_string(&msg).map(|j| j.len() > 1_000_000).unwrap_or(true)
            {
                too_big = true;
                continue;
            }
            let _ = self.events.send(msg);
        }
        if too_big {
            let _ = self.events.send(OutgoingMsg::CollabEnded {
                session_id: id,
                peer: host.clone(),
                reason: "the shared document is too large for the editor link".into(),
            });
            tokio::spawn(self.end_session(id));
        }
        for send in step.sends {
            let rt = self.clone();
            let from = me.clone();
            tokio::spawn(async move {
                // numbered messages tolerate any arrival order, so each travels on its own
                let msg = PeerMsg::CollabStream { session_id: id, from, seq: send.seq, body: send.body };
                let mut result = rt.send_to_handle(&send.to, msg.clone()).await;
                if result.is_err() {
                    tokio::time::sleep(Duration::from_millis(300)).await;
                    result = rt.send_to_handle(&send.to, msg).await;
                }
                if let Err(e) = result {
                    eprintln!("forge-net: could not reach {} for session {}: {}", send.to, id, e);
                    rt.send_failed(id, send.to).await;
                }
            });
        }
        for to in step.end_notify {
            let rt = self.clone();
            let from = me.clone();
            tokio::spawn(async move {
                let _ = rt.send_to_handle(&to, PeerMsg::CollabEnd { session_id: id, from }).await;
            });
        }
    }

    /// A numbered message could not be delivered: that person is out of the
    /// session (or, for a member, the session is over).
    fn send_failed(&self, id: u64, to: String) -> BoxFuture {
        let rt = self.clone();
        Box::pin(async move {
            rt.run_session(id, |s, _| s.on_send_failed(&to)).await;
        })
    }

    /// End our side of a session (boxed: dispatch and run_session call each other).
    fn end_session(&self, id: u64) -> BoxFuture {
        let rt = self.clone();
        Box::pin(async move {
            rt.run_session(id, |s, _| s.end_local()).await;
        })
    }

    pub(crate) fn tell_ended(&self, id: u64, peer: &str) {
        let rt = self.clone();
        let peer = peer.to_string();
        tokio::spawn(async move {
            let me = rt.guild_state.lock().await.my_handle.clone();
            let _ = rt.send_to_handle(&peer, PeerMsg::CollabEnd { session_id: id, from: me }).await;
        });
    }

    /// Best effort; a lost cursor update does not matter.
    pub(crate) fn spawn_cursor(&self, to: String, mut msg: PeerMsg) {
        let rt = self.clone();
        tokio::spawn(async move {
            if let PeerMsg::Cursor { from, .. } = &mut msg {
                *from = rt.guild_state.lock().await.my_handle.clone();
            }
            let _ = rt.send_to_handle(&to, msg).await;
        });
    }

    /// Tell every open session that `peer` has gone silent.
    pub(crate) async fn peers_went_offline(&self, gone: &[String]) {
        let ids = self.collab_mgr.lock().await.open_ids();
        for id in ids {
            for handle in gone {
                let h = handle.clone();
                self.run_session(id, move |s, _| s.on_peer_offline(&h)).await;
            }
        }
    }

    /// Drop people whose stream has a gap that never closed. Call every second or two.
    pub(crate) async fn check_collab_stalls(&self) {
        let ids = self.collab_mgr.lock().await.open_ids();
        for id in ids {
            self.run_session(id, |s, now| s.check_stalls(now)).await;
        }
    }
}

fn event_to_outgoing(id: u64, host: &str, file: &str, ev: Event) -> OutgoingMsg {
    match ev {
        Event::Joined { text } => OutgoingMsg::CollabJoined {
            session_id: id,
            host: host.to_string(),
            file: file.to_string(),
            text,
        },
        Event::Remote { id: edit_id, origin, pos, is_insert, len, text } => OutgoingMsg::CrdtRemote {
            session_id: id,
            op_json: serde_json::json!({
                "id": edit_id, "pos": pos, "is_insert": is_insert, "text_len": len, "text": text,
                "origin": origin,
            })
            .to_string(),
        },
        Event::Ack { ack, from_id } => OutgoingMsg::CollabAck { session_id: id, ack, from_id },
        Event::Roster { members } => OutgoingMsg::CollabRoster { session_id: id, members },
        Event::MemberJoined { handle } => OutgoingMsg::CollabAccepted { session_id: id, peer: handle },
        Event::MemberLeft { handle, reason } => {
            OutgoingMsg::CollabMemberLeft { session_id: id, peer: handle, reason }
        }
        Event::Declined { handle } => OutgoingMsg::CollabDeclined { session_id: id, peer: handle },
        Event::Ended { reason } => OutgoingMsg::CollabEnded { session_id: id, peer: host.to_string(), reason },
    }
}

async fn read_json<T: for<'de> Deserialize<'de>>(
    stream: &mut TcpStream,
    max_len: usize,
) -> Result<T, String> {
    let mut len_buf = [0u8; 4];
    stream
        .read_exact(&mut len_buf)
        .await
        .map_err(|e| e.to_string())?;
    let len = u32::from_be_bytes(len_buf) as usize;
    if len == 0 || len > max_len {
        return Err("peer frame too large".to_string());
    }
    let mut buf = vec![0u8; len];
    stream
        .read_exact(&mut buf)
        .await
        .map_err(|e| e.to_string())?;
    serde_json::from_slice(&buf).map_err(|e| e.to_string())
}

async fn write_json<T: Serialize>(
    stream: &mut TcpStream,
    value: &T,
    max_len: usize,
) -> Result<(), String> {
    let bytes = serde_json::to_vec(value).map_err(|e| e.to_string())?;
    if bytes.len() > max_len {
        return Err("peer frame too large".to_string());
    }
    let len = (bytes.len() as u32).to_be_bytes();
    stream.write_all(&len).await.map_err(|e| e.to_string())?;
    stream.write_all(&bytes).await.map_err(|e| e.to_string())?;
    Ok(())
}

/// "#rrggbb", the only color form forwarded to the editor.
pub(crate) fn is_hex_color(s: &str) -> bool {
    s.len() == 7 && s.starts_with('#') && s[1..].bytes().all(|b| b.is_ascii_hexdigit())
}

/// A profile color ("#rrggbb" or a name the editor also knows) as "#rrggbb".
pub fn color_hex(color: &str) -> Option<String> {
    const NAMES: &[(&str, &str)] = &[
        ("cyan", "#00b7c3"), ("magenta", "#c64fbd"), ("pink", "#e86aa6"),
        ("green", "#3fae5a"), ("yellow", "#d7b62a"), ("orange", "#e5862d"),
        ("red", "#d6454c"), ("blue", "#3d7fe0"), ("purple", "#8d63d9"),
        ("teal", "#2a9d8f"), ("white", "#e6e6e6"),
    ];
    let lower = color.trim().to_ascii_lowercase();
    let hex = NAMES.iter().find(|(n, _)| *n == lower).map(|(_, h)| h.to_string()).unwrap_or(lower);
    is_hex_color(&hex).then_some(hex)
}

fn now_secs() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0)
}

fn local_endpoint(port: u16) -> Option<String> {
    let socket = UdpSocket::bind(SocketAddr::from((Ipv4Addr::UNSPECIFIED, 0))).ok()?;
    if socket.connect("8.8.8.8:80").is_ok() {
        if let Ok(addr) = socket.local_addr() {
            if !addr.ip().is_unspecified() && !addr.ip().is_loopback() {
                return Some(format!("{}:{port}", addr.ip()));
            }
        }
    }
    Some(format!("{}:{port}", IpAddr::V4(Ipv4Addr::LOCALHOST)))
}
