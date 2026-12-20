//! mDNS peer discovery — zero-config LAN presence
//!
//! Uses the mdns-sd crate to announce our presence on the local network
//! and discover other Forge users. Service type: `_forge._tcp.local.`

use crate::crypto::ContactBook;
use crate::guild::{GuildPeer, GuildState};
use crate::ipc::OutgoingMsg;
use mdns_sd::{ServiceDaemon, ServiceEvent, ServiceInfo};
use std::sync::Arc;
use std::time::SystemTime;
use tokio::sync::{Mutex, broadcast};

const SERVICE_TYPE: &str = "_forge._tcp.local.";

/// Announce our presence on the LAN via mDNS
pub fn announce(
    handle: &str,
    guild: &str,
    port: u16,
    public_key_b64: &str,
    fingerprint: &str,
) -> Result<ServiceDaemon, Box<dyn std::error::Error>> {
    let mdns = ServiceDaemon::new()?;

    let host = format!("{}.local.", handle);
    let properties = [
        ("guild", guild),
        ("handle", handle),
        ("version", "0.1"),
        ("public_key", public_key_b64),
        ("fingerprint", fingerprint),
    ];

    let service = ServiceInfo::new(SERVICE_TYPE, handle, &host, "", port, &properties[..])?;

    mdns.register(service)?;
    eprintln!(
        "forge-net: announced as '{}' in guild '{}' on port {}",
        handle, guild, port
    );

    Ok(mdns)
}

/// Run the discovery loop — watches for peers joining/leaving the network
pub async fn run_discovery(
    guild_state: Arc<Mutex<GuildState>>,
    contacts: Arc<Mutex<ContactBook>>,
    events: broadcast::Sender<OutgoingMsg>,
) -> Result<(), Box<dyn std::error::Error>> {
    let mdns = ServiceDaemon::new()?;
    let receiver = mdns.browse(SERVICE_TYPE)?;

    eprintln!("forge-net: scanning for peers on LAN...");

    loop {
        match receiver.recv_async().await {
            Ok(event) => {
                match event {
                    ServiceEvent::ServiceResolved(info) => {
                        let handle = info
                            .get_property_val_str("handle")
                            .unwrap_or_default()
                            .to_string();
                        let guild_name = info
                            .get_property_val_str("guild")
                            .unwrap_or_default()
                            .to_string();
                        let public_key = info
                            .get_property_val_str("public_key")
                            .unwrap_or_default()
                            .to_string();

                        if handle.is_empty() {
                            continue;
                        }

                        // Don't add ourselves
                        {
                            let gs = guild_state.lock().await;
                            if handle == gs.my_handle {
                                continue;
                            }
                        }

                        let addr = info
                            .get_addresses()
                            .iter()
                            .next()
                            .map(|a| a.to_string())
                            .unwrap_or_default();
                        let port = info.get_port();
                        let peer_addr = format!("{}:{}", addr, port);

                        if !public_key.is_empty() {
                            let decision = contacts.lock().await.verify_or_trust(
                                &handle,
                                &guild_name,
                                &public_key,
                                Some(peer_addr.clone()),
                                None,
                            );
                            match decision {
                                Ok(crate::crypto::TrustDecision::PendingTrust { fingerprint }) => {
                                    let _ = events.send(OutgoingMsg::TrustWarning {
                                        handle: handle.clone(),
                                        expected: String::new(),
                                        received: fingerprint,
                                    });
                                }
                                Ok(crate::crypto::TrustDecision::ChangedKey { expected, received }) => {
                                    let _ = events.send(OutgoingMsg::TrustWarning {
                                        handle: handle.clone(), expected, received,
                                    });
                                }
                                Ok(crate::crypto::TrustDecision::Trusted) | Err(_) => {}
                            }
                        }

                        let peer = GuildPeer {
                            handle: handle.clone(),
                            name: guild_name.clone(),
                            color: "cyan".to_string(),
                            addr: peer_addr,
                            last_seen: SystemTime::now(),
                            current_file: String::new(),
                            online: false,
                            last_heard: SystemTime::UNIX_EPOCH,
                            away: false,
                        };

                        {
                            let mut gs = guild_state.lock().await;
                            gs.add_peer(peer);
                        }

                        eprintln!("forge-net: peer online: {} ({})", handle, guild_name);
                    }
                    ServiceEvent::ServiceRemoved(_service_type, fullname) => {
                        // Extract handle from fullname
                        let handle = fullname.split('.').next().unwrap_or("").to_string();

                        if !handle.is_empty() {
                            // A peer we are hearing from stays: mDNS can drop a
                            // service while the peer is reachable. Heartbeat
                            // expiry decides when it is offline.
                            let mut gs = guild_state.lock().await;
                            if !gs.find_peer(&handle).is_some_and(|p| p.online) {
                                gs.remove_peer(&handle);
                                eprintln!("forge-net: peer gone from mDNS: {}", handle);
                            }
                        }
                    }
                    ServiceEvent::SearchStarted(_) => {
                        eprintln!("forge-net: discovery search started");
                    }
                    _ => {}
                }
            }
            Err(e) => {
                eprintln!("forge-net: discovery recv error: {}", e);
                tokio::time::sleep(tokio::time::Duration::from_secs(1)).await;
            }
        }
    }
}
