use forge_net::collab;
use forge_net::crypto;
use forge_net::discovery;
use forge_net::guild;
use forge_net::ipc;
use forge_net::peer;
use forge_net::rendezvous;
use forge_net::transfer;

use std::path::PathBuf;
use std::sync::Arc;
#[cfg(unix)]
use tokio::net::UnixListener;
use tokio::sync::{Mutex, broadcast};

use collab::CollabManager;
use crypto::{ContactBook, Identity};
use peer::PeerRuntime;
use transfer::FilePool;


#[tokio::main]
async fn main() {
    if let Some(index) = std::env::args().position(|arg| arg == "--rendezvous-server") {
        let bind = std::env::args()
            .nth(index + 1)
            .unwrap_or_else(|| "127.0.0.1:8765".to_string());
        if let Err(error) = rendezvous::run_server(&bind).await {
            eprintln!("forge-net: rendezvous server failed: {error}");
            std::process::exit(1);
        }
        return;
    }
    eprintln!("forge-net v{} starting...", env!("CARGO_PKG_VERSION"));

    // The control socket lives in the per-user config dir (not world-writable /tmp).
    let net_dir = net_config_dir();
    let _ = std::fs::create_dir_all(&net_dir);
    let sock = socket_path();
    #[cfg(unix)]
    {
        if tokio::net::UnixStream::connect(&sock).await.is_ok() {
            eprintln!("forge-net: already running on {}", sock.display());
            return;
        }
        let _ = std::fs::remove_file(&sock);
    }
    #[cfg(windows)]
    let pipe_name = pipe::name(&sock);
    #[cfg(windows)]
    if tokio::net::windows::named_pipe::ClientOptions::new().open(&pipe_name).is_ok() {
        eprintln!("forge-net: already running on {pipe_name}");
        return;
    }

    // Initialize guild state and load config
    let guild_state = Arc::new(Mutex::new(guild::GuildState::new()));
    {
        let mut gs = guild_state.lock().await;
        gs.load_config();
    }

    // Initialize shared state
    let file_pool = Arc::new(Mutex::new(FilePool::new()));
    let collab_mgr = Arc::new(Mutex::new(CollabManager::new()));
    let identity = match Identity::load_or_create(&net_dir) {
        Ok(identity) => Arc::new(identity),
        Err(e) => {
            eprintln!("forge-net: failed to load identity: {e}");
            return;
        }
    };
    let contacts = match ContactBook::load(&net_dir) {
        Ok(book) => Arc::new(Mutex::new(book)),
        Err(e) => {
            eprintln!("forge-net: failed to load contacts: {e}");
            return;
        }
    };
    let (events, _) = broadcast::channel(512);
    eprintln!("forge-net: identity fingerprint {}", identity.fingerprint());

    // Start mDNS announcement
    let gs = guild_state.lock().await;
    let handle = gs.my_handle.clone();
    let guild_name = gs.guild_name.clone();
    let port = gs.port;
    let announce_lan = gs.announce_lan;
    drop(gs);

    if !announce_lan {
        eprintln!("forge-net: not announcing on the LAN ([guild] announce_lan = false)");
    } else {
        match discovery::announce(
            &handle,
            &guild_name,
            port,
            &identity.public_key_b64(),
            &identity.fingerprint(),
        ) {
            Ok(_mdns) => {
                eprintln!("forge-net: mDNS announced");
                // Keep mdns daemon alive by not dropping it
                // It will be cleaned up when the process exits
                std::mem::forget(_mdns);
            }
            Err(e) => {
                eprintln!("forge-net: mDNS announce failed: {}", e);
            }
        }
    }

    // Start mDNS discovery in background
    let gs = guild_state.clone();
    let cb = contacts.clone();
    let ev = events.clone();
    tokio::spawn(async move {
        if let Err(e) = discovery::run_discovery(gs, cb, ev).await {
            eprintln!("forge-net: discovery error: {}", e);
        }
    });

    // NOTE: the old plaintext file-transfer listener was removed: it accepted
    // unauthenticated files. Files travel as encrypted FILE_OFFER peer messages.

    // Start encrypted peer listener in background
    let peer_runtime = PeerRuntime {
        identity: identity.clone(),
        contacts: contacts.clone(),
        guild_state: guild_state.clone(),
        file_pool: file_pool.clone(),
        collab_mgr: collab_mgr.clone(),
        events: events.clone(),
        listen_port: port,
        rtc_peers: Arc::new(Mutex::new(std::collections::HashMap::new())),
    };
    peer_runtime.spawn_presence_tasks();
    let peer_listener_runtime = peer_runtime.clone();
    tokio::spawn(async move {
        if let Err(e) = peer::listen(port, peer_listener_runtime).await {
            eprintln!("forge-net: peer listener error: {}", e);
        }
    });

    let ctx = Conn {
        gs: guild_state.clone(),
        fp: file_pool.clone(),
        cm: collab_mgr.clone(),
        pr: peer_runtime.clone(),
        ev: events.clone(),
    };

    // Windows: a named pipe that only this user can open, one instance per
    // editor connection (core/ipc.c connects to the same name).
    #[cfg(windows)]
    {
        let mut server = match pipe::create(&pipe_name, true) {
            Ok(s) => s,
            Err(e) => {
                eprintln!("forge-net: failed to create pipe {pipe_name}: {e}");
                return;
            }
        };
        eprintln!("forge-net: listening on {pipe_name}");
        let shutdown = tokio::signal::ctrl_c();
        tokio::pin!(shutdown);
        loop {
            tokio::select! {
                result = server.connect() => {
                    if let Err(e) = result {
                        eprintln!("forge-net: accept error: {e}");
                        continue;
                    }
                    let next = match pipe::create(&pipe_name, false) {
                        Ok(s) => s,
                        Err(e) => {
                            eprintln!("forge-net: failed to create pipe {pipe_name}: {e}");
                            return;
                        }
                    };
                    let connected = std::mem::replace(&mut server, next);
                    ctx.spawn(connected);
                }
                _ = &mut shutdown => {
                    eprintln!("forge-net: shutting down...");
                    return;
                }
            }
        }
    }

    // Listen for connections from the C editor
    #[cfg(unix)]
    let listener = match UnixListener::bind(&sock) {
        Ok(l) => l,
        Err(e) => {
            eprintln!("forge-net: failed to bind socket {}: {}", sock.display(), e);
            return;
        }
    };

    // Set socket permissions so the editor can connect
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let _ = std::fs::set_permissions(&sock, std::fs::Permissions::from_mode(0o600));
    }

    #[cfg(unix)]
    eprintln!("forge-net: listening on {}", sock.display());

    // Handle graceful shutdown
    #[cfg(unix)]
    let shutdown = tokio::signal::ctrl_c();
    #[cfg(unix)]
    tokio::pin!(shutdown);

    #[cfg(unix)]
    loop {
        tokio::select! {
            result = listener.accept() => {
                match result {
                    Ok((stream, _addr)) => ctx.spawn(stream),
                    Err(e) => {
                        eprintln!("forge-net: accept error: {}", e);
                    }
                }
            }
            _ = &mut shutdown => {
                eprintln!("forge-net: shutting down...");
                let _ = std::fs::remove_file(&sock);
                break;
            }
        }
    }
}

/// What a connection from the editor needs.
struct Conn {
    gs: Arc<Mutex<guild::GuildState>>,
    fp: Arc<Mutex<FilePool>>,
    cm: Arc<Mutex<CollabManager>>,
    pr: PeerRuntime,
    ev: broadcast::Sender<ipc::OutgoingMsg>,
}

impl Conn {
    fn spawn<S>(&self, stream: S)
    where
        S: tokio::io::AsyncRead + tokio::io::AsyncWrite + Send + 'static,
    {
        let (gs, fp, cm, pr, ev) =
            (self.gs.clone(), self.fp.clone(), self.cm.clone(), self.pr.clone(), self.ev.clone());
        tokio::spawn(async move {
            if let Err(e) = ipc::handle_connection(stream, gs, fp, cm, pr, ev).await {
                eprintln!("forge-net: connection error: {}", e);
            }
        });
    }
}

#[cfg(windows)]
mod pipe {
    //! The editor link on Windows, where tokio has no Unix sockets.
    use std::io;
    use std::path::Path;
    use tokio::net::windows::named_pipe::{NamedPipeServer, ServerOptions};
    use windows_sys::Win32::Foundation::{CloseHandle, HANDLE, LocalFree};
    use windows_sys::Win32::Security::Authorization::{
        ConvertSidToStringSidW, ConvertStringSecurityDescriptorToSecurityDescriptorW,
        SDDL_REVISION_1,
    };
    use windows_sys::Win32::Security::{
        GetTokenInformation, PSECURITY_DESCRIPTOR, SECURITY_ATTRIBUTES, TOKEN_QUERY, TOKEN_USER,
        TokenUser,
    };
    use windows_sys::Win32::System::Threading::{GetCurrentProcess, OpenProcessToken};

    /// One pipe per config folder, as one socket per folder elsewhere: a hash
    /// of the socket path, lowercased with forward slashes. core/ipc.c
    /// (ipc_pipe_name) computes the same.
    pub fn name(socket: &Path) -> String {
        let mut h: u64 = 0xcbf29ce484222325;
        for b in socket.to_string_lossy().bytes() {
            let c = if b == b'\\' { b'/' } else { b.to_ascii_lowercase() };
            h ^= c as u64;
            h = h.wrapping_mul(0x100000001b3);
        }
        format!(r"\\.\pipe\forge-net-{h:016x}")
    }

    /// The current user's SID as text ("S-1-5-21-...").
    fn user_sid() -> io::Result<String> {
        unsafe {
            let mut token: HANDLE = std::ptr::null_mut();
            if OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &mut token) == 0 {
                return Err(io::Error::last_os_error());
            }
            let mut buf = vec![0u8; 256];
            let mut len = 0u32;
            let ok = GetTokenInformation(token, TokenUser, buf.as_mut_ptr().cast(), buf.len() as u32, &mut len);
            CloseHandle(token);
            if ok == 0 {
                return Err(io::Error::last_os_error());
            }
            let user = &*(buf.as_ptr() as *const TOKEN_USER);
            let mut text: *mut u16 = std::ptr::null_mut();
            if ConvertSidToStringSidW(user.User.Sid, &mut text) == 0 {
                return Err(io::Error::last_os_error());
            }
            let mut n = 0;
            while *text.add(n) != 0 {
                n += 1;
            }
            let sid = String::from_utf16_lossy(std::slice::from_raw_parts(text, n));
            LocalFree(text.cast());
            Ok(sid)
        }
    }

    /// A pipe instance that only this user (and SYSTEM) can open, and no
    /// remote machine: the default pipe ACL would let every local account
    /// read it.
    pub fn create(name: &str, first: bool) -> io::Result<NamedPipeServer> {
        let sddl = format!("D:P(A;;GA;;;{})(A;;GA;;;SY)", user_sid()?);
        let wide: Vec<u16> = sddl.encode_utf16().chain(Some(0)).collect();
        unsafe {
            let mut sd: PSECURITY_DESCRIPTOR = std::ptr::null_mut();
            if ConvertStringSecurityDescriptorToSecurityDescriptorW(
                wide.as_ptr(),
                SDDL_REVISION_1,
                &mut sd,
                std::ptr::null_mut(),
            ) == 0
            {
                return Err(io::Error::last_os_error());
            }
            let mut sa = SECURITY_ATTRIBUTES {
                nLength: std::mem::size_of::<SECURITY_ATTRIBUTES>() as u32,
                lpSecurityDescriptor: sd,
                bInheritHandle: 0,
            };
            let server = ServerOptions::new()
                .first_pipe_instance(first)
                .reject_remote_clients(true)
                .create_with_security_attributes_raw(name, (&mut sa as *mut SECURITY_ATTRIBUTES).cast());
            LocalFree(sd);
            server
        }
    }
}

fn socket_path() -> PathBuf {
    net_config_dir().join("forge-net.sock")
}

fn net_config_dir() -> PathBuf {
    if let Ok(config_home) = std::env::var("XDG_CONFIG_HOME") {
        let path = PathBuf::from(config_home);
        if path.is_absolute() {
            return path.join("forge/net");
        }
    }
    // Windows: %APPDATA%, as the editor's win_env_defaults() sets it.
    #[cfg(windows)]
    if let Ok(appdata) = std::env::var("APPDATA") {
        if !appdata.is_empty() {
            return PathBuf::from(appdata.replace('\\', "/")).join("forge/net");
        }
    }

    if let Ok(home) = std::env::var("HOME") {
        if !home.is_empty() {
            PathBuf::from(home).join(".config/forge/net")
        } else {
            PathBuf::from("/tmp/forge-net")
        }
    } else {
        PathBuf::from("/tmp/forge-net")
    }
}
