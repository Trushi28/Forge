# Changelog

## 0.3.0

Window management, plugin management, saved sessions, many-person Guild
co-editing, and a `main.c` that is no longer one 10,000-line file.

### Editor
- **Panes.** Split right and down into a tree of panes; move focus by direction,
  resize, swap and zoom. Each pane has its own buffer, scroll position and cursor.
- **Sessions.** Open a folder and Forge comes back as you left it: files, which
  pane shows which, the layout, the active file and the cursor. `[ui] restore_session = false` turns it off.
- **Key bindings.** The Vim-style modal mode is gone; `[keys]` in the config rebinds commands.
- **Faster highlighting.** Tree-sitter parses incrementally and in slices, so typing in a big file stays smooth.

### Plugins
- `forge plugin install | enable | disable | remove | list | info`, with a
  `forge-plugin.toml` manifest that declares what a plugin may do (edit, read,
  open files, status, panel). Enabling and disabling takes effect in a running editor within a second.
- Worker plugins stay sandboxed with Bubblewrap and fail closed without it.

### Guild
- **Co-edit with up to 8 people.** The host relays every edit in order; `:collab <peer>` again brings in more
  people, and late joiners get the current document. Everyone's cursor shows in their color,
  and the Guild panel lists who is in the session.
- **Fixes found by testing.** The edit order could diverge with three or more people (the CRDT is now RGA with
  Lamport clocks), peer messages could arrive out of order (they are now numbered per session),
  and typing at the same moment as a collaborator could leave the copies different (the editor and daemon now rewrite
  edits past each other).
- Protocol version 4: update everyone together. See SECURITY.md for the trust model.

### Under the hood
- `core/main.c` is split into `editor.h`, `collab.c`, `guildui.c`, `lspui.c` and `netjson.c`.
- `make install` (with `PREFIX` and `DESTDIR`) installs `forge`, `forge-net` and the bundled plugins.
- New tests: CRDT convergence fuzz, a co-editing simulation with editors attached, a three-editor tmux run
  (`tests/e2e_guild3.py`), session and plugin-manifest fuzz.
