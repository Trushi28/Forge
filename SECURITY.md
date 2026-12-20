# Security review notes

This file records a source-level review of Forge's current security boundaries. It is not an independent audit or a claim that the protocols are safe for sensitive data.

## Guild

- Peer traffic uses X25519 identity and per-connection ephemeral keys, HKDF-SHA256, and XChaCha20-Poly1305. Encrypted frames carry an authenticated, strictly increasing sequence number; replays and out-of-order frames are rejected.
- New peer identities use trust on first use. Compare the displayed fingerprint with the peer over a separate trusted channel before accepting it. A changed key requires explicit approval.
- Rendezvous signaling is plaintext at the application layer. Use `wss://` except for loopback development brokers. A broker can observe connection metadata and can disrupt or deny service; peer message content is encrypted separately.
- Peer and signaling payload sizes, collaboration text, file shares, and RTC fragment assembly are bounded. The TCP listener caps concurrent peers and gives handshakes a timeout.
- The persistent identity secret is created with mode `0600` on Unix. Protect the Forge config directory as part of the user's account security.
- Only a session's own peer can edit it: an edit naming another peer's session is dropped, and only well-formed CRDT operations reach the editor (raw edit text used to be passed through for sessions the daemon did not know).
- Text that comes from the network (chat, DMs, handles, file names, collaboration requests) has control characters, including escape sequences, replaced before it reaches the terminal. Cursor colors are forwarded only as `#rrggbb`.
- Peers are shown online only after an authenticated message; discovery alone does not count. Heartbeats go to known peers and trusted contacts every 30 s, and a peer silent for 100 s is marked offline and its sessions end.
- Protocol version 4 is incompatible with older peers; update everyone together.
- Co-editing is a host-relay star. A guest accepts session traffic only from the host, and the host only from the people it invited (a stranger, or a guest posing as the host, is ignored). A message about a session you are not part of is dropped.
- The host decides who wrote what. It assigns every guest a distinct agent id, never reuses one, and stamps relayed edits and cursors with the author's name. A guest cannot claim another person's name: an `origin` or cursor owner sent by a guest is ignored, and only the host's is believed.
- The host checks each guest's edits: characters may only be created under that guest's own id, the logical clock may not jump far ahead, and the document may not grow past its limit. A guest that breaks these rules is removed.
- Session messages are numbered per direction and reordered; a duplicate or old number is ignored and a gap that stays open for 15 s removes that person. Buffered messages are capped by count and by size. Only the host may send a snapshot or the list of people, which are size-capped (a guest's are refused).
- The link between the editor and its own daemon is trusted (a local socket in the user's config directory), but it is bounded too: a message over 1 MiB is refused, and an editor whose edits go unanswered for 8 s ends the session instead of waiting forever.

## Plugins and local commands

- Worker plugins require Bubblewrap and fail closed when the namespace sandbox cannot start. The worker has no network namespace, no host home or project mount, a read-only system runtime, and a private writable `/tmp`, with CPU, address-space, and file-descriptor limits.
- Worker protocol 3 lets a worker edit the open buffer (through undo), move the cursor, open files and fill a panel or status segment. `open_file` resolves symlinks and refuses anything outside the project root. Text a worker sends for display has control characters, including escape sequences, replaced before it reaches the terminal. Reading buffer text (`request`) is refused unless `[plugins] allow_read = true`.
- ForgeScript runs in the editor process but can only call the actions above plus `run`, which needs `[scripts] allow_shell = true`. Scripts inside an opened project (`scripts/user/`) are not loaded unless `[scripts] allow_project = true`, so cloning and opening a repository does not run its scripts.
- Native `.so` plugins and configured shell hooks run with the editor user's privileges. They are not sandboxed.
- Bubblewrap is a defense-in-depth boundary, not a substitute for reviewing plugin code or running an independent sandbox audit.

## Remaining review work

- Guild has not received an independent cryptographic or protocol audit. The source changes here are an internal review and hardening pass only.
- TOFU relies on users checking fingerprints correctly. Key revocation, recovery, and identity migration need a documented operational design.
- The rendezvous service is an availability and metadata dependency. Deployments should restrict access and apply connection and room quotas at the proxy.
- The worker integration tests skip themselves where Bubblewrap cannot create namespaces; run them on a host where unprivileged namespaces are enabled.
