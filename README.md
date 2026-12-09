# Forge

A terminal code editor in C, with an optional Rust companion (`forge-net`) for LAN/remote collaboration.

- Piece-tree buffer, multi-buffer tabs, undo tree, multi-cursor, incremental search
- LSP client: completion, diagnostics, hover, go-to-definition, find references
- Optional git integration via libgit2: diff gutter, inline blame, commit timeline
- Command palette, fuzzy file finder, six themes, live config reload
- Extensible with ForgeScript, shell hooks, and out-of-process worker plugins
- **Guild** (experimental): peer chat, file sharing, pings, and CRDT co-editing

Linux only for now.

## Build

Requires GCC or Clang and Make. libgit2, tree-sitter with its C grammar, utf8proc, and a Rust toolchain are optional.

```sh
make                 # builds ./forge (libgit2 auto-detected; WITH_GIT=0/1 to force)
./forge path/to/file.c

make net             # builds forge-net (needs cargo)
make plugins         # builds the example .so plugins
```

When `tree-sitter` and `tree-sitter-c` are discoverable through `pkg-config`, Forge uses the C grammar for `.c` and `.h` files. Other languages and C++ use the built-in tokenizer. Set `WITH_TREE_SITTER=0` to disable the optional parser.

`./build.sh` wraps the same steps with dependency checks (`./build.sh all`, `release`, `install`, `setup`).

## Keys

| Key | Action |
|---|---|
| `Ctrl+S` / `Ctrl+Q` | Save / quit |
| `Ctrl+P` | Command palette (`>` for files, `:` for go-to-line) |
| `Ctrl+F` / `Ctrl+R` | Search forward / backward |
| `Ctrl+Z` / `Ctrl+Y` | Undo / redo |
| `Ctrl+K` | Hover docs |
| `Ctrl+]` | Go to definition |
| `Ctrl+T` | Git timeline (`←` `→` browse, `Enter` view commit, `Esc` back) |
| `Ctrl+B` | Git blame |
| `Ctrl+G` | Guild panel |
| `Ctrl+D` | Duplicate line |
| `Ctrl+U` / `Ctrl+W` | Delete to line start / delete word (`Ctrl+W` focuses the other pane when split) |
| `Ctrl+\\` | Toggle vertical split |
| `Ctrl+A` / `Ctrl+E` | Line start / end |
| `Ctrl+←` / `Ctrl+→` | Word jump |
| `Shift+arrows` | Select (`Ctrl+C` copies selection, `Ctrl+V` pastes) |
| `Alt+click`, `Ctrl+Alt+↑/↓` | Add cursor (`Esc` clears) |
| `Ctrl+PgUp` / `Ctrl+PgDn` | Switch buffers |
| Optional modal mode (`[editor].modal = true`) | `i/a/I/A` insert, `Esc` normal, `h/j/k/l` move, `w/b` word jump, `0/$` line bounds, `gg/G` document bounds, `x` delete, `dd/yy` delete or yank line, `p/P` paste line register, `u` undo, `v/y/d` visual selection, `o/O` open line below/above |

## Configuration

`~/.config/forge/config.toml`, reloaded on change. `./build.sh setup` writes a starter file.

```toml
[editor]
tab_width  = 4
use_spaces = true
scrolloff  = 8
modal      = false        # enable the basic normal/insert/visual modes
theme      = "catppuccin"   # catppuccin | dracula | tokyo_night | gruvbox | solarized | light

[lsp]
auto_detect = true

[git]
timeline = true

[ui]
split_ratio = 50          # left pane percentage, clamped to 25..75

[ui.slots.statusbar]
widgets = ["filename", "git_branch", "lsp_status", "cursor_pos", "theme", "encoding", "line_count"]

[ui.slots.bottombar]
visible = true
widgets = ["git_timeline"]

[hooks]
on_save = "clang-format -i $FILE"   # runs via sh; $FILE is quoted for you

[lang.c]
formatter = "clang-format -i $FILE"
```

Language servers are found on `$PATH`: `clangd`, `pyright-langserver` / `pylsp`, `rust-analyzer`,
`typescript-language-server`, `gopls`, `lua-language-server`.

## Extending Forge

Everything below is off by default except hooks, which you write yourself.

| Mechanism | Runs | Enable |
|---|---|---|
| Shell hooks (`[hooks]`) | `sh -c`, as you | set a command |
| ForgeScript (`~/.config/forge/scripts/*.fs`) | in-editor VM | drop a file in; `run` needs `[scripts] allow_shell = true` |
| Worker plugins (`~/.config/forge/plugins/*.forge-plugin`) | Bubblewrap namespace with restricted filesystem, no network, and resource limits | `[plugins] allow_workers = true`; requires `bwrap` and working user/network namespaces |
| Native `.so` plugins | **inside the editor, full privileges** | `[plugins] allow_legacy_native = true` |

Worker loading fails closed if Bubblewrap cannot create the sandbox. The worker can read its executable, system runtime files, and `/etc`; `/tmp` is its only writable path. It cannot read the host project or home directory, even though events include the file path. Shell hooks and opt-in native plugins are not sandboxed and run with your account's permissions. Bubblewrap reduces worker access but is not a substitute for an independent security audit.

**ForgeScript**

```
on keypress Ctrl+X {
    wrap selection with "**" and "**"
}
```

Key bindings run when a selection is active; a matching script consumes the key. `run` remains disabled unless `[scripts] allow_shell = true`.

**Worker plugins** speak one JSON object per line over stdin/stdout:

```json
{"protocol":2,"event":"save","key":0,"file":"/path/to/file.c"}
{"protocol":2,"action":"notify","message":"Saved"}
{"protocol":2,"action":"insert","text":"generated text"}
```

Events: `save`, `open`, `close`, `keypress`. Actions: `notify`, `insert`. Responses over 4 KiB or invalid output stop the worker; a slow worker drops events rather than blocking the editor.
Build a C worker with `./forge plugin build plugins/hello_worker.c`; see also `plugins/notify-on-save.forge-plugin`.

## Guild (experimental)

`forge-net` is started automatically by the editor and talks to it over a Unix socket
(`~/.config/forge/net/forge-net.sock`). Set your identity in `~/.config/forge/profile.toml`:

```toml
handle = "yourname"
guild  = "your guild"
color  = "cyan"
```

- **Discovery:** mDNS on the LAN. Optional WebRTC for other networks (see below).
- **Transport:** TCP with X25519 key exchange (identity + per-connection ephemeral keys), XChaCha20-Poly1305.
- **Trust:** first contact is pinned by fingerprint. Verify it out-of-band, then approve with `:trust accept <fingerprint>`. A changed key is rejected until you approve it again.
- **Commands** (palette): `:chat <text>`, `:ping`, `:share`, `:grab <peer> <file>`, `:drop <file>`, `:collab <peer>`, `:collab_accept`.
- **Limits:** shared files and collab buffers are capped at 700 KB.

**Remote peers.** Set `FORGE_RENDEZVOUS_URL` (a `wss://` signaling broker) before `forge-net` starts. ICE uses
`FORGE_STUN_SERVERS`, and optionally `FORGE_TURN_URL` / `FORGE_TURN_USERNAME` / `FORGE_TURN_CREDENTIAL`.
Run a broker with `forge-net --rendezvous-server 127.0.0.1:8765` behind a TLS proxy. Forge does not host a broker or TURN server.

The protocol has not been independently audited. Don't use Guild for sensitive data.
See [SECURITY.md](SECURITY.md) for the current trust model, hardening notes, and remaining review work.

## Known limitations

- Unicode editing uses grapheme boundaries for cursor movement and deletion. Full UAX #29 behavior and Unicode word classes use optional utf8proc; the built-in fallback covers common combining marks, emoji ZWJ sequences, regional-indicator flags, and broad non-ASCII word ranges. Terminal font widths can still differ from Forge's estimate.
- C and header files use the optional tree-sitter C grammar when installed; C++ and Rust, Python, JavaScript/TypeScript, Go, shell, JSON, TOML, and unknown files use the built-in tokenizer. Python triple-quoted strings and JavaScript template literals carry across lines. The tokenizer does not parse nested syntax or template interpolation.
- Clipboard uses `wl-clipboard`, `xclip`, or `xsel`; paste is capped at 8 MiB and inserts at all active cursors. Replacing a visual selection is single-cursor only. Large pastes are refused during Guild co-editing to avoid silently diverging peers.
- Split view supports two buffers side by side. Open another tab, toggle with `Ctrl+\\`, switch focus with `Ctrl+W`, and use `Ctrl+PgUp` / `Ctrl+PgDn` to change the focused pane's buffer. Both panes can also show the same buffer; `[ui].split_ratio` adjusts the left pane from 25% to 75%. Optional modal editing includes basic line yank/delete and paste commands, but it is not a full Vim implementation.
- Status bar fields can be reordered or hidden with `[ui.slots.statusbar].widgets`; supported fields are `filename`, `git_branch`, `lsp_status`, `cursor_pos`, `theme`, `encoding`, and `line_count`. `mode_indicator` remains on the left beside the status message. The bottom bar visibility can be configured; arbitrary widget layouts are not implemented.

## Development

```sh
make test            # C unit tests
make fuzz            # ASan/UBSan: piece-tree fuzz, IPC framing, LSP JSON, palette rendering
make gittest         # libgit2 integration (WITH_GIT=1)
(cd net && cargo test)
```

```
core/      C editor (buffer, render, lsp, git, palette, plugins, ipc, ...)
net/       Rust: forge-net (guild, crypto, CRDT, WebRTC, rendezvous broker)
plugins/   example plugins
scripts/   example ForgeScript
tests/     C tests
```

See [CONTRIBUTING.md](CONTRIBUTING.md).
