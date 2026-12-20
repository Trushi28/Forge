# Forge

A terminal code editor in C, with an optional Rust companion (`forge-net`) for LAN/remote collaboration.

- Piece-tree buffer, multi-buffer tabs, undo tree, multi-cursor, soft wrap
- Dockable panels: put the file explorer, search results, timeline, guild and tab bar on any side, save the layout
- Find/replace bar (case, whole word, POSIX regex with `\1` groups) and project-wide search
- Crash recovery from swap files, reload when files change on disk, CRLF preserved
- LSP client: completion, diagnostics with a Problems panel, hover, signature help, go-to-definition, find references, rename with preview, code actions, formatting, document outline
- Optional git integration via libgit2: live diff gutter, stage/unstage/revert hunks, commit, branches, compare with HEAD, inline blame, per-file timeline
- Command palette, fuzzy file finder, six themes, live config reload
- Extensible with ForgeScript, shell hooks, and out-of-process worker plugins
- **Guild** (experimental): peer chat, file sharing, pings, and CRDT co-editing

Linux only for now.

## Build

Requires GCC or Clang and Make. libgit2, tree-sitter with its C grammar, utf8proc, and a Rust toolchain are optional.

```sh
make                 # builds ./forge (libgit2 auto-detected; WITH_GIT=0/1 to force)
./forge path/to/file.c
./forge a.c b.c:120:4 +30 c.h   # several files; jump to line[:col]
./forge --help

make net             # builds forge-net (needs cargo)
make plugins         # builds the example .so plugins
```

When `tree-sitter` and `tree-sitter-c` are discoverable through `pkg-config`, Forge uses the C grammar for `.c` and `.h` files. Other languages and C++ use the built-in tokenizer. Set `WITH_TREE_SITTER=0` to disable the optional parser.

`./build.sh` wraps the same steps with dependency checks (`./build.sh all`, `release`, `install`, `setup`).

**Install.** `./build.sh install` puts `forge` and `forge-net` in `~/.local/bin`. For a system-wide or packaged install:

```sh
sudo make install                              # /usr/local/bin/forge, forge-net, share/forge/plugins/
make install PREFIX=/usr DESTDIR=/tmp/pkg      # staging for a package
sudo make uninstall
```

`forge-net` is built with cargo during `make install` when cargo is available; without it only the editor is installed and Guild stays off. The bundled plugins are installed under `share/forge/plugins/<name>`; enable one with `forge plugin install /usr/local/share/forge/plugins/autopairs`.

## Keys

`F1` opens the full list, generated from the command palette so it always matches the build.

| Key | Action |
|---|---|
| `Ctrl+S` / `Alt+S` | Save / save as |
| `Ctrl+N` / `Alt+W` | New buffer / close tab (asks if modified) |
| `Ctrl+Q` | Quit; with unsaved changes asks *Save all / Discard / Cancel* |
| `Ctrl+P` | Command palette (`>` for files, `:42` for line 42, `:command` for guild commands) |
| `F1` | Keyboard shortcuts |
| `Alt+E` | File explorer: open it, focus it, close it (see below) |
| `F6` | Move the keyboard between the editor and open panels |
| `Alt+Z` | Toggle word wrap |
| `Ctrl+F` / `Ctrl+H` | Find / find and replace (see below) |
| `Ctrl+R` / `F3` | Previous / next match |
| `Alt+F` / `F4` | Search the project / next result |
| `Ctrl+Z` / `Ctrl+Y` | Undo / redo (redo follows the branch you took last) |
| `Alt+U` | Undo history: every earlier state, including undone branches |
| `Ctrl+C` / `Ctrl+X` / `Ctrl+V` | Copy / cut (the line when nothing is selected) / paste |
| `Tab` / `Shift+Tab` | Indent / dedent the selected lines |
| `Ctrl+/` | Toggle line comment (block comments for CSS, HTML, ...) |
| `Alt+↑` / `Alt+↓` | Move the line or selection |
| `Alt+M` | Jump to the matching bracket (the pair under the cursor is highlighted) |
| `Alt+Shift+F` | Format with `[lang.*].formatter` |
| `Alt+Q` / `Alt+P` | Record a keyboard macro (start/stop) / play it (palette: *Play Macro N Times*) |
| `Ctrl+K` | Hover docs |
| `F2` | Rename symbol (all files; shows every change and asks first) |
| `Alt+.` | Code actions (quick fixes, refactorings) |
| `Alt+K` | Signature help (also shown automatically after `(` and `,`) |
| `Alt+O` or `@` in the palette | Go to a symbol in this file |
| `F8` / `F7` | Next / previous problem; `Alt+D` shows the Problems panel |
| `Ctrl+]` | Go to definition |
| `Alt+G` | Git actions (stage, commit, branches, compare with HEAD) |
| `Ctrl+T` | Git timeline of this file (`←` `→` browse, `Enter` view commit, `Ctrl+D` mark what differs from your version, `r` restore it into the buffer, `Esc` back) |
| `Ctrl+B` | Git blame |
| `Ctrl+G` | Guild panel |
| `Ctrl+D` | Duplicate line |
| `Ctrl+U` / `Ctrl+W` | Delete to line start / delete word (`Ctrl+W` moves to the next pane when split) |
| `Ctrl+\\` | Split into two panes side by side, or back to one |
| `Ctrl+A` / `Ctrl+E` | Line start / end |
| `Ctrl+←` / `Ctrl+→` | Word jump |
| `Shift+arrows` | Select |
| `Alt+click`, `Ctrl+Alt+↑/↓` | Add cursor (`Esc` clears) |
| `Ctrl+PgUp` / `Ctrl+PgDn` | Switch buffers |

Enter keeps the indentation, indents after `{` `(` `[` (and `:` in Python and YAML), splits `{|}` onto three lines, and typing a closing bracket on a blank line lines it up with its block.

With word wrap on, long lines continue on rows marked `↪`. Up/Down, PageUp/PageDown, the mouse and the scroll wheel move by screen row and keep the column you started from.

### File explorer

`forge some/folder` makes that folder the working directory and opens the explorer; otherwise `Alt+E` opens it at the project root (the git work tree). Files are colored by git status, with `M` modified, `U` untracked, `S` staged, `D` deleted, and `!` for conflicts.

| Key (explorer focused) | Action |
|---|---|
| `↑` `↓` / `j` `k` | Move |
| `Enter` / `Space` / click | Open a file, expand or collapse a folder |
| `←` `→` / `h` `l` | Collapse / expand |
| `a` / `A` | New file / new folder in the selected folder (`docs/intro.md` creates the folders too) |
| `r` / `F2` | Rename (open tabs follow) |
| `d` / `Delete` | Delete a file or an empty folder (asks first; refuses files with unsaved changes) |
| `.` | Show or hide dotfiles |
| `R` / `F5` | Refresh |
| `Esc` / `Tab` | Back to the editor; `q` closes the explorer |

### Editor panes

The editor area is a tree of splits, up to six panes, side by side or stacked. Every pane has its own tab (buffer), cursor position and scroll; the same buffer can be open in several panes. All of this is in the palette (`Ctrl+P`) and can be bound to keys with `[keys]`:

| Command | What it does |
|---|---|
| Split Right / Split Down | Split the pane you are in; the new pane shows the next buffer |
| Close Pane | Close this pane (the buffer stays open); its neighbour takes the room |
| Next Pane (`Ctrl+W`) | Cycle the keyboard through the panes |
| Focus Pane Left / Right / Up / Down | Move to the neighbour in that direction, the one beside your cursor |
| Swap Panes | Exchange this pane with the next one |
| Pane Wider / Narrower / Taller / Shorter | Move the nearest divider by 5% |
| Maximize Pane | Show only this pane; run it again to get the others back |
| Toggle Split View (`Ctrl+\\`) | Two panes side by side, or back to one |

Click in a pane to move there. Drag the divider between side-by-side panes with the mouse to resize them. A pane needs at least 20 columns by 4 rows; a split that would not fit is refused, and a terminal that becomes too small folds the panes back into one.

*Save Layout* also stores the shape of the panes (`[ui] panes = "s50(t50(p,p),p)"`: `s` = side by side, `t` = stacked, the number is the percentage for the first part), as the default arrangement.

**Sessions.** When you start `forge` with no file names (alone, or with a folder), it reopens what was open in that project last time: the tabs, the cursor in each file, the exact pane layout and which file each pane shows. It is written on exit to `~/.local/state/forge/sessions/` (or `$XDG_STATE_HOME/forge/sessions/`), one small file per project, never inside the project, so a cloned repository cannot make Forge open anything. Only existing regular files inside the project are restored, and a file that has since been deleted is skipped. `forge file.c` just edits that file and leaves the saved session alone. Turn it off with `[ui] restore_session = false`, or delete the file to forget one project.

```toml
[keys]
"Alt+\\"       = "Split Right"
"Alt+-"        = "Split Down"
"Alt+0"        = "Close Pane"
"Alt+Shift+H"  = "Focus Pane Left"
"Alt+Shift+J"  = "Focus Pane Down"
"Alt+Shift+K"  = "Focus Pane Up"
"Alt+Shift+L"  = "Focus Pane Right"
"Alt+Shift+M"  = "Maximize Pane"
```

### Panels and layout

Panels sit in four dock slots around the editor: `top`, `bottom`, `left` and `right`. A panel only takes space while it is open. The palette has *Move Panel* (left/right/top/bottom), *Grow Panel*, *Shrink Panel*, *Maximize Panel* (the focused panel takes all the room and the editor shrinks to its 20×4 minimum; run it again to restore), *Toggle Tab Bar*, the presets *Layout: Default*, *Layout: Minimal* and *Layout: IDE*, and *Save Layout*, which writes `~/.config/forge/layout.toml`. That file is read after `config.toml` and reloaded when it changes.

Panels: `tabs`, `explorer`, `results` (project search), `references`, `diagnostics`, `timeline`, `guild`, `plugin` (filled by scripts and workers). Slots are carved in the order they are listed, so the first slot gets the full edge. The editor always keeps at least 20×4 cells, and panels that don't fit are skipped.

```toml
[ui]
layout = "ide"            # start from a preset: default | minimal | ide
tabs = "always"           # show the tab bar even with one file open

[ui.slots.left]
side = "left"
size = 32                 # columns for left/right slots, rows for top/bottom
widgets = ["explorer"]

[ui.slots.bottom]
side = "bottom"
size = 12
widgets = ["results", "references", "timeline"]
```

### Find and replace

`Ctrl+F` opens a bar under the text, seeded with the selection or the word under the cursor. Matches are highlighted as you type, with an *N of M* counter.

| In the bar | |
|---|---|
| `Enter` / `↓` | Next match (in the Replace field: replace this match and go to the next) |
| `↑` / `Alt+Enter` | Previous match |
| `Tab` | Switch between Find and Replace |
| `Alt+A` | Replace all (one undo step) |
| `Alt+C` / `Alt+W` / `Alt+R` | Toggle match case / whole word / regex |
| `Esc` | Close, leaving the match selected |

Regex mode uses POSIX extended syntax; in the replacement `\1`…`\9` and `&` insert groups, `\n` and `\t` insert a newline or tab. Each replacement is a normal undo step.

`Alt+F` searches every file under the project root (the enclosing git work tree) with `rg`, or `grep -rnI` when ripgrep is missing, using the bar's case and regex options. Results open in a panel: `↑` `↓` to move, `Enter` to open, `Tab` back to the editor, `F4` for the next result, `Esc` to close.

### Undo history

Undo is a tree: undoing and then typing starts a new branch instead of throwing the old one away. `Alt+U` opens the *Undo history* panel (newest first): `▶` is where the buffer is now, `●` changes that are part of it, `○` undone changes and other branches, `✓` the saved state. `Enter` (or a click) moves the buffer to that state, one undoable step at a time; going back to the saved state clears the modified mark. While co-editing, undo and redo are sent to peers like typing, with the same 512-byte limit per change.

### Git

The gutter compares the buffer, saved or not, with the staged version: a green `┃` marks added lines, a yellow `┃` changed lines, and a red `▁` lines removed below. `Alt+G` lists the actions (each is also in `Ctrl+P` as *Git: …*):

| Action | What it does |
|---|---|
| Stage Hunk / Unstage Hunk | The change under the cursor (save first: staging works on the file on disk) |
| Revert Hunk | Puts the staged lines back into the buffer, as one undo step |
| Stage File / Unstage File | The whole file; an untracked file is added |
| Commit… | Commits the staged changes with your `user.name`/`user.email`. Hooks and signing are not run, so use the `git` command for repositories that rely on them |
| Switch Branch… | Lists local branches or creates one from the current commit. Refused while a buffer has unsaved edits, tracked files have changes, or a co-editing session is active. Open files are reloaded; one the branch doesn't have keeps its text and is marked unsaved |
| Compare with HEAD | The last committed version opens in the other pane |

### Saving and recovery

- Unsaved edits are written to swap files in `$XDG_CACHE_HOME/forge/swap` (default `~/.cache/forge/swap`) after two seconds of idle time, and also when Forge is killed by `SIGTERM` or `SIGHUP`. Opening a file with a newer swap offers *Recover / Compare side by side / Delete it / Later*.
- If a file changes on disk, a clean buffer reloads (the reload can be undone); a modified one asks whether to reload or keep your version. Saving over a newer file asks first.
- CRLF files are edited as LF and saved as CRLF; the status bar shows the line ending (palette: *Toggle Line Endings*).

## Configuration

`~/.config/forge/config.toml`, reloaded on change. `./build.sh setup` writes a starter file.

```toml
[editor]
tab_width  = 4
use_spaces = true
scrolloff  = 8
wrap       = false        # soft-wrap long lines (Alt+Z toggles)
trim_trailing_whitespace = false   # on save
final_newline = false              # add a trailing newline on save
theme      = "catppuccin"   # catppuccin | dracula | tokyo_night | gruvbox | solarized | light

[lsp]
auto_detect = true

[git]
timeline = true

[ui]
split_ratio = 50          # left pane percentage, clamped to 25..75

[ui.slots.statusbar]
widgets = ["filename", "git_branch", "lsp_status", "cursor_pos", "theme", "encoding", "line_count"]

[hooks]
on_save = "clang-format -i $FILE"   # runs via sh; $FILE is quoted for you

[lang.python]              # any language id: c, cpp, python, rust, go, js, ts, make, ...
indent = 4
use_spaces = true
formatter = "black -q $FILE"   # runs on a temp copy; the result is applied as one undo step
lsp = "pylsp"                  # or "off"
trim_trailing_whitespace = true
final_newline = true
```

### Key bindings

`[keys]` binds a key to any command from the palette (`Ctrl+P`), by its title. User bindings are checked first, ahead of ForgeScript `on_key` and the built-in keys, and `F1` lists them. `"none"` frees a built-in key so nothing happens when you press it.

```toml
[keys]
"Alt+\\"      = "Toggle Split View"
"Alt+="       = "Grow Panel"
"Alt+-"       = "Shrink Panel"
"F9"          = "Save Layout"
"Ctrl+D"      = "none"            # stop Ctrl+D duplicating the line
```

Key names are `Ctrl+A`…`Ctrl+Z` (also `Ctrl+\\`, `Ctrl+]`, `Ctrl+/`), `Alt+<character>` (`Alt+Shift+M` for a capital), `F1`…`F12`, and `Alt+Up`, `Alt+Down`, `Alt+Enter`, `Ctrl+PageUp`, `Ctrl+PageDown`, `Ctrl+Left`, `Ctrl+Right`, `Shift+Tab`. Terminals cannot tell some keys apart, so these are refused with a message: `Ctrl+Shift+<letter>`, `Ctrl+Alt+<letter>`, and `Ctrl+I`, `Ctrl+M`, `Ctrl+H` (they are Tab, Enter and Backspace). A plain letter cannot be bound, because it would stop you typing it. An unknown command is reported in the status bar when you press the key and when the file loads.

`[lang.*]` values override `[editor]` for that language. `formatter = "lsp"` formats with the language server instead of a command. Without a formatter, `Alt+Shift+F` uses the server if it can format. Built-in formatter defaults: `clang-format` (C, C++), `black` (Python), `rustfmt`, `gofmt`. Makefiles always indent with tabs.

Language servers are found on `$PATH`: `clangd`, `pyright-langserver` / `pylsp`, `rust-analyzer`,
`typescript-language-server`, `gopls`, `lua-language-server`.

## Extending Forge

Everything below is off by default except hooks, which you write yourself.

| Mechanism | Runs | Enable |
|---|---|---|
| Shell hooks (`[hooks]`) | `sh -c`, as you | set a command |
| ForgeScript (`~/.config/forge/scripts/*.fs`) | in-editor VM | drop a file in; `run` needs `[scripts] allow_shell = true` |
| Worker plugins (`~/.config/forge/plugins/*.forge-plugin`) | Bubblewrap namespace with restricted filesystem, no network, and resource limits | `[plugins] allow_workers = true`; requires `bwrap` and working user/network namespaces. Reading editor text also needs `allow_read = true` |
| Native `.so` plugins | **inside the editor, full privileges** | `[plugins] allow_legacy_native = true` |

Worker loading fails closed if Bubblewrap cannot create the sandbox. The worker can read its executable, system runtime files, and `/etc`; `/tmp` is its only writable path. It cannot read the host project or home directory, even though events include the file path; with `[plugins] allow_read = true` it can ask the editor for the text of the open buffer, nothing else. Shell hooks and opt-in native plugins are not sandboxed and run with your account's permissions. Bubblewrap reduces worker access but is not a substitute for an independent security audit.

**ForgeScript** files are checked about once a second: new, edited and deleted scripts take effect without a restart, and a mistake is reported in the status bar with its file and line.

```
// Ctrl+P → "Insert banner"
command "Insert banner" {
    insert "// generated for " + file
}

// Runs on a selection; the key is consumed only then
on keypress Ctrl+X {
    wrap selection with "**" and "**"
}

// Runs with or without a selection
on_key Alt+U {
    replace selection with "[" + selection + "]"
}

on save  { notify "saved " + file }
on focus { status "lang: " + language }

// Redrawn whenever the cursor or text changes
widget "Cursor" {
    text "line " + lineno
    text "word: " + word
}
widget "Lang" in status { text "[" + language + "]" }
```

| Part | Forms |
|---|---|
| Blocks | `on save`, `on open`, `on close`, `on focus` (also `on_focus`), `on keypress KEY` (only with a selection), `on_key KEY` (always), `command "Title"`, `widget "Title"` / `widget "Title" in status` |
| Keys | `Ctrl+A`…`Ctrl+Z`, `Alt+A`…`Alt+Z`, `F1`…`F12` |
| Statements | `notify`, `status` (a status bar segment), `insert`, `replace selection with`, `wrap selection with A and B`, `open` (project files only), `goto LINE`, `text` (widgets only), `name = value`, `run` (needs `[scripts] allow_shell = true`) |
| Values | `"strings"` joined with `+`, numbers, variables, `file`, `selection`, `line`, `word`, `language`, `cursor`, `lineno` |

A `widget` fills the `plugin` panel (docked on the right by default; move it like any panel) or, with `in status`, a status bar segment. Scripts in `<project>/scripts/user/` are loaded only with `[scripts] allow_project = true`, because a repository you open should not run code by itself.

**Worker plugins** speak one JSON object per line over stdin/stdout:

```json
{"protocol":3,"event":"keypress","key":40,"seq":12,"file":"/path/to/file.c"}
{"protocol":3,"action":"insert","text":")","keep_cursor":true,"seq":12}
```

Events: `save`, `open`, `close`, `keypress` (typed characters) and `response`. Actions:

| Action | Fields | Notes |
|---|---|---|
| `notify` | `message` | status message |
| `insert` | `text`, optional `keep_cursor` | at the cursor, through undo |
| `replace_selection` | `text` | or insert when nothing is selected |
| `delete` | `before`, `after` | characters around the cursor, up to 64 each |
| `goto` | `line`, optional `col` (1-based) | |
| `open_file` | `path` | refused outside the project |
| `set_status` | `text` | this worker's status bar segment; `""` removes it |
| `render_widget` | `title`, `lines` (up to 40) | fills the `plugin` panel |
| `request` | `id`, `what` | `selection`, `line`, `word`, `cursor`, `language`, `stats` or `text`; answered with a `response` event. Needs `[plugins] allow_read = true`, otherwise the answer is `"ok":false` |

Edits may carry the `seq` of the event they answer; the editor drops them if you typed or moved since, so a slow worker never inserts text in the wrong place. Control characters are removed from anything shown on screen. Protocol 2 workers (`notify`, `insert`) keep working. Responses over 4 KiB or invalid output stop the worker; a slow worker drops events rather than blocking the editor.

### Managing plugins

Worker plugins can be installed, listed and switched on and off from the command line. A managed plugin is a folder with a manifest and its worker:

```toml
# forge-plugin.toml
name        = "autopairs"            # lowercase letters, digits, - and _
version     = "1.0.0"
description = "Closes brackets and quotes"
kind        = "worker"               # the only managed kind: sandboxed
entry       = "autopairs.forge-plugin"
min_forge   = "0.2"                  # optional
permissions = ["edit"]               # edit, read, open, status, panel
```

```
make plugins                                  # builds build/packages/<name>/ for the bundled workers
forge plugin install build/packages/autopairs # copies it in, disabled
forge plugin info    autopairs                # what it asks for, in plain words
forge plugin enable  autopairs                # shows the permissions and asks; --yes skips the question
forge plugin list
forge plugin disable autopairs
forge plugin remove  autopairs
```

Installing never enables. `enable` prints every permission the manifest asks for and, without a terminal, refuses unless you pass `--yes`. Local folders only: Forge does not download anything. The state lives in `~/.config/forge/plugins.toml`. A running Forge notices a change within a second and starts or stops the worker; nothing needs restarting. The sandbox above still applies, and `[plugins] allow_workers = true` is still required (reading text also needs `allow_read = true`).

The manifest is enforced, not advisory. A managed worker that sends an action it did not ask for (an `insert` with only `status`, say) has that action dropped and the status bar says which permission is missing:

| Permission | Allows actions |
|---|---|
| `edit` | `insert`, `replace_selection`, `delete`, `goto` |
| `read` | `request` |
| `open` | `open_file` |
| `status` | `notify`, `set_status` |
| `panel` | `render_widget` |

A bad manifest (unknown key or permission, path in `entry`, missing `permissions`) is rejected by `install` with the line at fault. Loose `*.forge-plugin` files without a manifest keep working exactly as before, as "legacy" workers with no permission limits; `forge plugin list` marks them. ForgeScript stays a file in `scripts/`, and native `.so` plugins stay opt-in and unmanaged.

Bundled workers, built by `make plugins` into `build/` (or one at a time with `./forge plugin build plugins/<name>.c`):

- `autopairs` closes brackets and quotes, and steps over a closer you type yourself.
- `statusbar` shows the word count (needs `allow_read`).
- `hello_worker` and `notify-on-save.forge-plugin` are minimal examples.

**Native plugins** (`core/forge_api.h`) get the same actions as functions: `forge_insert`, `forge_delete`, `forge_replace_selection`, `forge_set_status`, `forge_open_file`, `forge_goto` and `forge_render_widget`. Their edits now go through undo and collaboration like typed text.

## Guild (experimental)

`forge-net` is started automatically by the editor and talks to it over a Unix socket
(`~/.config/forge/net/forge-net.sock`). Set your identity in `~/.config/forge/profile.toml`:

```toml
handle = "yourname"
guild  = "your guild"
color  = "cyan"   # or "#rrggbb": your cursor color in other people's editors
port   = 9876     # TCP port for peers (default 9876)
```

(With `XDG_CONFIG_HOME` set, both files live under `$XDG_CONFIG_HOME/forge` instead.)

- **Discovery:** mDNS on the LAN, or invite codes. Optional WebRTC for other networks (see below).
- **Transport:** TCP with X25519 key exchange (identity + per-connection ephemeral keys), XChaCha20-Poly1305.
- **Trust:** first contact is pinned by fingerprint. Verify it out-of-band, then approve with `:trust accept <fingerprint>`. A changed key is rejected until you approve it again.
- **Invites:** `:invite [host:port]` opens a tab with a code and your fingerprint. The other person runs `:invite accept` and pastes it into the prompt (the code is too long for the palette).
- **Presence:** the guild panel (`Ctrl+G`) lists peers as online (`●`) once they have been heard from, and offline (`○`) after 100 s of silence; the status bar says when either changes. Heartbeats go out every 30 s.
- **Chat:** `:chat <text>` to everyone, `:dm <peer> <text>` to one person. The panel keeps the latest messages, and the last 100 are replayed when the editor reconnects to a running `forge-net`.
- **Commands** (type them in `Ctrl+P`; `:` followed by digits still goes to a line): `:ping`, `:share`, `:grab <peer> <file>`, `:drop <file>`.
- **Limits:** shared files and collab buffers are capped at 700 KB; a co-editing session holds at most 8 people (the host and 7 guests).

### Co-editing

`:collab <peer>` offers the current buffer. The peer sees the request in the status bar and answers with `:collab_accept` (the text opens in a tab named *collab · <host>*) or `:collab_decline`; a busy editor declines automatically. Run `:collab <peer>` again while the session is running to bring in more people, up to 8 in all. A late joiner gets the document as it is now. While a session runs:

- **The host relays.** The person who started the session applies every edit and passes it on, in order. Guests talk only to the host, so they don't need to trust each other, only the host. If the host ends the session or goes offline, it ends for everyone; there is no host hand-over.
- Edits travel as CRDT operations, so simultaneous typing converges. Positions are converted between the editor's byte offsets and the CRDT's characters, so non-ASCII text is safe. Single edits over 512 bytes (a big paste or replace) are refused while co-editing.
- Everyone's cursor shows as a block in that person's profile color. The Guild panel (`Ctrl+G`) lists who is in the session, each with their cursor color.
- `Ctrl+Z` undoes your own edits. It stops at a collaborator's edit, because older history no longer lines up with the text.
- Only the shared buffer takes part; switching to another tab keeps working, and remote edits still land in the shared one.
- A guest leaves with `:collab_end`; the others carry on. The host's `:collab_end` ends it for everyone. Closing the shared buffer, losing the connection to `forge-net`, or the host going offline ends it too, and the editor says why. A guest who stops answering or breaks the protocol is dropped by the host, and the others are told.

**Remote peers.** Set `FORGE_RENDEZVOUS_URL` (a `wss://` signaling broker) before `forge-net` starts. ICE uses
`FORGE_STUN_SERVERS`, and optionally `FORGE_TURN_URL` / `FORGE_TURN_USERNAME` / `FORGE_TURN_CREDENTIAL`.
Run a broker with `forge-net --rendezvous-server 127.0.0.1:8765` behind a TLS proxy. Forge does not host a broker or TURN server.

The protocol has not been independently audited. Don't use Guild for sensitive data.
See [SECURITY.md](SECURITY.md) for the current trust model, hardening notes, and remaining review work.

## Known limitations

- Unicode editing uses grapheme boundaries for cursor movement and deletion. Full UAX #29 behavior and Unicode word classes use optional utf8proc; the built-in fallback covers common combining marks, emoji ZWJ sequences, regional-indicator flags, and broad non-ASCII word ranges. Terminal font widths can still differ from Forge's estimate.
- C and header files use the optional tree-sitter C grammar when installed; C++ and Rust, Python, JavaScript/TypeScript, Go, shell, JSON, TOML, and unknown files use the built-in tokenizer. Python triple-quoted strings and JavaScript template literals carry across lines. The tokenizer does not parse nested syntax or template interpolation.
- Clipboard uses `wl-clipboard`, `xclip`, or `xsel`; paste is capped at 8 MiB and inserts at all active cursors. Replacing a visual selection is single-cursor only. Large pastes are refused during Guild co-editing to avoid silently diverging peers.
- Editor panes: up to six, side by side or stacked (see *Editor panes*). Only side-by-side dividers can be dragged with the mouse; stacked panes are resized with the Pane Taller / Shorter commands. Panes cannot float, and the editor area stays in the middle; panels dock around it, and *Maximize Panel* squeezes it to its minimum. A pane shows one buffer at a time (switch with `Ctrl+PgUp` / `Ctrl+PgDn`). `[ui].split_ratio` sets where the first side-by-side split starts (25 to 75). Forge has no Vim-style modal mode; an old `modal = true` is ignored with a warning. Rebind keys with `[keys]` instead.
- Status bar fields can be reordered or hidden with `[ui.slots.statusbar].widgets`; supported fields are `filename`, `git_branch`, `lsp_status`, `cursor_pos`, `theme`, `encoding`, `line_count`, `scroll` (All/Top/Bot/NN%), `clock` (HH:MM) and `wrap`, up to 12 of them. Segments from scripts and plugins follow them. When the bar is too narrow, fields are dropped from the front. `mode_indicator` remains on the left beside the status message. Panels can be docked on any side (see *Panels and layout*), but there are no floating windows and a slot holds panels of one orientation. Older `[ui.slots.topbar]`, `bottombar` and `right_panel` sections still load and are mapped to `top`, `bottom` and `right`.

## Development

```sh
make test            # C unit tests
make fuzz            # ASan/UBSan: piece-tree fuzz, IPC framing, LSP JSON, palette rendering
make gittest         # libgit2 integration (WITH_GIT=1)
make bench           # first-frame and keystroke latency in a pty (needs python3)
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
