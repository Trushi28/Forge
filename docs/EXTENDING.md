# Extending Forge

This guide is for people and for AI models writing extensions for Forge. Everything in it is checked against the source. The examples it points to are run by `make test` (`tests/test_features.c`, the `test_example_*` tests), so they keep working.

- [1. Pick the right tool](#1-pick-the-right-tool)
- [2. Keys and shell hooks (no code)](#2-keys-and-shell-hooks-no-code)
- [3. ForgeScript](#3-forgescript)
- [4. Worker plugins (protocol 3)](#4-worker-plugins-protocol-3)
- [5. Native C plugins](#5-native-c-plugins)
- [6. Worked examples](#6-worked-examples)
- [7. Sharing a plugin](#7-sharing-a-plugin)
- [8. Notes for AI models](#8-notes-for-ai-models)

## 1. Pick the right tool

| You want to | Use | Runs | Off by default? |
|---|---|---|---|
| Bind a key to an existing command | `[keys]`, leader keys | in the editor | no |
| Run a program when a file is saved, opened, closed, or on commit | `[hooks]` | `sh -c`, as you | no (you write it) |
| Small text helpers, palette commands, a status segment or a simple panel | ForgeScript (`.fs`) | in-editor VM, no file or network access | no, but `run` needs `[scripts] allow_shell` |
| Anything that needs real logic: parsing, counting, state | Worker plugin, any language | separate process in a sandbox (Bubblewrap on Linux, Seatbelt on macOS, AppContainer on Windows) | yes: `[plugins] allow_workers` |
| Calling editor internals directly | Native `.so` (C) | **inside the editor, full privileges** | yes: `[plugins] allow_legacy_native` |

Use the first one that can do the job. ForgeScript is the easiest and safest. Workers can do anything a program can, but they can only touch the editor through the actions listed below, and they cannot read your files. Native plugins can crash the editor and do anything you can, so they are meant only for code you wrote or trust completely.

Config lives in `~/.config/forge/config.toml`. Everything Forge keeps there (config, layout, scripts, plugins) moves to `$XDG_CONFIG_HOME/forge/` when `XDG_CONFIG_HOME` is set to an absolute path. Paths below use the default.

## 2. Keys and shell hooks (no code)

```toml
[keys]
"F9" = "Save Layout"              # any command palette title (Ctrl+P)
"Ctrl+D" = "none"                 # free a built-in key
leader = "Alt+Space"              # then one more key:
"leader+f" = "Open File"
"leader+g" = "Git: Commit"
leader_timeout = 1000             # ms to wait for the second key

[hooks]
on_save = "clang-format -i $FILE"
on_open = ""
on_close = ""
on_git_commit = "notify-send \"$FORGE_COMMIT\" \"$FORGE_COMMIT_MESSAGE\""
```

Running the tests after every commit made in Forge, with the result as a desktop notification:

```toml
[hooks]
on_git_commit = "make test >/tmp/forge-commit-tests.log 2>&1 && notify-send 'tests pass' \"$FORGE_COMMIT\" || notify-send 'TESTS FAIL' \"$FORGE_COMMIT: see /tmp/forge-commit-tests.log\""
```

- `$FILE` becomes the file path, quoted for the shell. Don't put quotes around it yourself.
- Hooks run in the background through `/bin/sh -c`, with stdout and stderr thrown away. Forge does not wait for them.
- `on_git_commit` runs after a commit made from Forge's Git menu, in the work tree, with `FORGE_COMMIT` (the short id) and `FORGE_COMMIT_MESSAGE` set. Commits made outside Forge need a git hook.
- A binding to a title that doesn't exist is reported in the status bar when the config loads and when you press the key. The README's *Key bindings* section lists every key name.

## 3. ForgeScript

Put `*.fs` files in `~/.config/forge/scripts/`. They are checked about once a second: new, edited and deleted files take effect without a restart. A mistake shows in the status bar as `file.fs:LINE: message`, and the rest of your scripts keep working.

Scripts in `<project>/scripts/user/` load only with `[scripts] allow_project = true`. That way a repository you open cannot run code by itself.

### 3.1 Blocks

A script is a list of blocks, at most 16 per file and 32 files in all.

```
on save    { ... }        // after a save
on open    { ... }        // a file was opened
on close   { ... }        // a file was closed
on focus   { ... }        // the editor got focus (also written on_focus { ... })

on keypress Ctrl+B { ... }   // only when there is a selection; otherwise the key works as usual
on_key Alt+U { ... }         // always; the key is consumed

command "Title" { ... }      // shows up in Ctrl+P

widget "Title" { text ... }            // the plugin panel
widget "Title" in panel { text ... }   // the same
widget "Title" in status { text ... }  // a status bar segment
```

Keys: `Ctrl+A` to `Ctrl+Z`, `Alt+A` to `Alt+Z`, `F1` to `F12`, written exactly like that. Bindings from `[keys]` come first. After them, script keys are checked **before** the editor's built-in keys, so `on_key Ctrl+S` replaces Save. To be safe, pick keys that are free by default: `Alt+B`, `Alt+H`, `Alt+I`, `Alt+J`, `Alt+L`, `Alt+N`, `Alt+T`, `Alt+V`, `Alt+X` and `Alt+Y`.

Widgets are redrawn whenever the cursor or the text changes. The plugin panel (docked on the right by default) appears as soon as a widget has something to show. Workers and native plugins fill the same panel. To put it elsewhere, run *Move Panel* from Ctrl+P while it is focused, or set it in config:

```toml
[ui.slots.bottom]
side = "bottom"
size = 10
widgets = ["results", "references", "diagnostics", "timeline", "plugin"]
```

The `widgets` list replaces that slot's defaults, so keep the panels that were already there. A panel listed in one slot is taken out of every other slot.

### 3.2 Statements

| Statement | Does |
|---|---|
| `notify EXPR` | a status bar message |
| `status EXPR` | this block's own status bar segment (`""` removes it) |
| `insert EXPR` | inserts at the cursor, through undo |
| `replace selection with EXPR` | replaces the selection, or inserts if there is none |
| `wrap selection with EXPR and EXPR` | puts text before and after the selection |
| `open EXPR` | opens a file; only paths inside the project |
| `goto EXPR` | moves to a line (1-based) |
| `text EXPR` | one line of a widget (widgets only; up to 40 lines) |
| `name = EXPR` | sets a variable |
| `run EXPR` | a shell command, like a hook (`$FILE` works); needs `[scripts] allow_shell = true` |

### 3.3 Values

An expression is values joined with `+`, which joins text: `"a" + "b"` is `ab`, and `1 + 2` is `12`.

| Value | Is |
|---|---|
| `"text"` | a string; `\n`, `\t`, `\"`, `\\` work |
| `123` | a number, used as text |
| `file` | the current file path |
| `selection` | the selected text (empty when nothing is selected) |
| `line`, `word` | the cursor's line, the word under the cursor |
| `cursor`, `lineno` | `LINE:COL` and the line number |
| `language` | the language id, e.g. `c`, `rust`, `markdown` |
| any other name | a variable; empty until set |

Variables belong to their script, are shared by all its blocks, and keep their value until the script is reloaded (at most 32 per script).

**There is no `if`, no loops, no arithmetic and no functions.** If you need them, write a worker. Comments are `// ...`. Every string or value is cut at 255 bytes.

### 3.4 Errors you will see

```
markdown.fs:3: unknown statement 'frobnicate'
markdown.fs:9: missing '}'
markdown.fs:1: expected 'on', 'on_key', 'on_focus', 'command' or 'widget', found 'style'
markdown.fs:4: 'text' is only allowed inside a widget
markdown.fs:1: widgets go 'in panel' or 'in status', not 'sidebar'
markdown.fs:1: unknown event 'blur' (save, open, close, focus, keypress)
markdown.fs:2: expected 'and', found 'b'
markdown.fs:1: expected a quoted title, found '{'
```

## 4. Worker plugins (protocol 3)

A worker is any executable that reads events on stdin and writes actions on stdout, one JSON object per line. Forge starts one copy per enabled plugin and keeps it running.

### 4.1 The sandbox and the limits

- It runs in a sandbox with no network: Bubblewrap on Linux, Seatbelt (`sandbox-exec`) on macOS, an AppContainer in a job object on Windows. It can read its own executable and system runtime files (on Linux also `/etc`). Its only writable path is a private, empty temp folder: `/tmp` on Linux, `$TMPDIR` on macOS, `%TEMP%` on Windows (`HOME` points there too). **It cannot read your home or the project**, even though events carry file paths. The only way to see text is a `request` (needs `[plugins] allow_read = true`).
- On macOS a worker cannot start other processes, and a script worker's interpreter must be in `/usr/bin` or `/bin` (Apple's `/usr/bin/python3` forwards to the Xcode tools, which the sandbox does not open). Compiled workers work the same everywhere.
- On Windows a worker must be a compiled `.exe` that needs no DLL of its own (`cl` links its C runtime in), because only the `.exe` is copied into the sandbox. It cannot start other processes, and its stderr goes nowhere. Its stdout may end lines with `\r\n`; Forge accepts that.
- Limits: 30 s of CPU time in total, 512 MiB of memory (not enforced by macOS), 32 open files (not on Windows), no core dumps.
- If a line from the worker is over 4 KiB, or isn't valid, the editor stops the worker.
- Forge never waits for a worker. If the worker's stdin pipe is full, events are dropped.
- Don't write to stderr: it lands on the editor's terminal. If you need a log, write it under `/tmp`.
- A worker that crashes or is stopped is restarted after 1 s, then 2 s, then 4 s. If it fails again within a minute of the first restart, it stays off until the plugins are reloaded. Exiting with status 0 means "I'm done", and it is not restarted. When the editor closes stdin, exit 0.
- `[plugins] allow_workers = true` is required. If the sandbox can't start (on Linux: no Bubblewrap or no user namespaces), workers don't run at all, and nothing runs unsandboxed.

### 4.2 Events (editor → worker)

```json
{"protocol":3,"event":"open","key":0,"seq":3,"file":"/home/me/proj/a.c"}
{"protocol":3,"event":"keypress","key":40,"seq":12,"file":"/home/me/proj/a.c"}
{"protocol":3,"event":"response","id":2,"what":"stats","ok":true,"truncated":false,"value":"120 800 4100"}
{"protocol":3,"event":"response","id":3,"what":"text","ok":false,"error":"permission denied ([plugins] allow_read = false)"}
```

| Event | When | Fields |
|---|---|---|
| `open`, `save`, `close` | file events | `file` |
| `keypress` | a typed character | `key` (its code), `file` |
| `response` | the answer to your `request` | `id`, `what`, `ok`, then `value` and `truncated`, or `error` |

Every event has a `seq` (which input it follows). Parse by field name and ignore fields and events you don't know.

### 4.3 Actions (worker → editor)

| Action | Fields | Permission | Notes |
|---|---|---|---|
| `notify` | `message` | `status` | a status bar message |
| `set_status` | `text` | `status` | this worker's status bar segment; `""` removes it |
| `insert` | `text`, optional `keep_cursor` | `edit` | at the cursor, through undo |
| `replace_selection` | `text` | `edit` | or an insert when nothing is selected |
| `delete` | `before`, `after` | `edit` | characters around the cursor, up to 64 each |
| `goto` | `line`, optional `col` (1-based) | `edit` | |
| `open_file` | `path` | `open` | refused outside the project |
| `render_widget` | `title`, `lines` (array of strings, up to 40) | `panel` | fills the plugin panel |
| `request` | `id` (number), `what` | `read` | answered by a `response` event |

`what` is one of:

| `what` | value |
|---|---|
| `selection` | the selected text (`""` if none) |
| `line` | the cursor's line |
| `word` | the word under the cursor |
| `cursor` | `LINE:COL`, 1-based |
| `lineno` | the line number |
| `language` | the language id |
| `stats` | `"LINES WORDS BYTES"` of the whole buffer |
| `text` | the whole buffer |

Values are cut at 3 KiB, and `"truncated":true` says so.

Every action line carries `"protocol":3`. Edits may also carry the `seq` of the event they answer. If you typed or moved since, the editor drops them, so a slow worker never inserts text in the wrong place. Control characters are removed from anything shown on screen. Write JSON strings properly escaped (`\"`, `\\`, `\n`).

A worker without a manifest (a loose `*.forge-plugin` file) is allowed every action. A managed one gets only what its manifest lists, and Forge shows that list before you enable it.

### 4.4 Packaging: forge-plugin.toml

```toml
name = "doc-stats"            # letters, digits, - and _
version = "1.0.0"
description = "One line"
kind = "worker"
entry = "doc-stats.forge-plugin"   # the executable, inside this folder
min_forge = "0.2"
permissions = ["read", "panel"]    # edit, read, open, status, panel
```

```sh
./forge plugin build my-plugin/main.c my-plugin/my-plugin.forge-plugin   # C only; any language works
./forge plugin install my-plugin        # copies the folder; does not enable it
./forge plugin enable my-plugin         # shows the permissions and asks
./forge plugin list | info | disable | remove
```

A running Forge picks up enable and disable within a second.

### 4.5 Testing a worker without the editor

Workers are plain programs, so pipe lines into them:

```sh
printf '%s\n' '{"protocol":3,"event":"open","key":0,"seq":1,"file":"/x/a.md"}' | ./my-plugin.forge-plugin
```

For a full run, put `[plugins] allow_workers = true` (and `allow_read = true` if you use `request`) in config, then `forge plugin enable`. Forge prints `forge: started plugin worker: NAME` on its stderr, so run it as `forge 2>/tmp/forge.log` to see that line (and any problem with the sandbox).

## 5. Native C plugins

`forge_api.h` (API v1) is the in-process interface. A `.so` in `~/.config/forge/plugins/` is loaded with `dlopen` at start-up, and only when `[plugins] allow_legacy_native = true`. It runs **inside the editor with your permissions, unsandboxed**. A crash in it is a crash of the editor.

```c
#include "forge_api.h"

static void on_save(const char *path) { forge_notify(path); }

FORGE_PLUGIN_INIT {               /* runs during dlopen: register here, draw later */
    forge_on_save(on_save);
}
```

```sh
cc -shared -fPIC -O2 -I core -o ~/.config/forge/plugins/my-plugin.so my-plugin.c
# macOS: add -undefined dynamic_lookup (the forge_* functions come from the editor)
```

| Group | Functions |
|---|---|
| Events | `forge_on_save(cb(path))`, `forge_on_open(cb(path))`, `forge_on_close(cb(path))`, `forge_on_keypress(cb(key, buf))` |
| Edits | `forge_insert(text)`, `forge_delete(n)`, `forge_replace_selection(text)`, `forge_cursor_move(dcol, drow)`, `forge_goto(line, col)` (1-based) |
| UI | `forge_notify(msg)`, `forge_set_status(text)` (a segment; `""` clears), `forge_render_widget(title, lines, count)` (the plugin panel, up to 40 lines) |
| Files | `forge_get_filepath()`, `forge_open_file(path)` (project only) |
| Buffer | `forge_buffer_line_count(buf)`, `forge_buffer_get_line(buf, i)` (0-based; **free the result**), `forge_buffer_get_cursor(buf, &line, &col)` (0-based), `forge_buffer_char_count(buf)`, `forge_buffer_word_count(buf)` |
| Shell | `forge_run(cmd)`: like a hook, `$FILE` expands |

Every call runs on the editor thread. Don't block in a callback: the editor stops until you return. For a panel, use `forge_render_widget`. The older `forge_widget_*` slot functions draw straight to the terminal, are overwritten by the next frame, and are kept only for old plugins.

## 6. Worked examples

All of these are run by `make test`.

### 6.1 `scripts/examples/markdown.fs`: keys and palette commands

```
on keypress Alt+B { wrap selection with "**" and "**" }
command "Markdown: Link from selection" {
    replace selection with "[" + selection + "](https://)"
}
widget "Markdown" in status { text "md " + language }
```

Select `Forge`, press Ctrl+P and choose "Markdown: Link from selection", and the selection becomes `[Forge](https://)`. With nothing selected, Alt+B does nothing and keeps its usual meaning.

### 6.2 `scripts/examples/cursor-panel.fs`: a panel and variables

```
widget "Cursor" {
    text "file:  " + file
    text "at:    " + cursor
    text "note:  " + note
}
on open { note = "opened " + file }
on save { note = "saved at line " + lineno }
```

`note` is shared by every block of the script, so the panel shows what the last handler wrote.

### 6.3 `plugins/examples/doc-stats/`: a worker that draws a panel

It asks for `stats` and `selection` on every `open`, `save` and typed character. It keeps the request ids, and when both answers are in, it sends one `render_widget`:

```
→ {"protocol":3,"event":"save","key":0,"seq":7,"file":"/p/a.md"}
← {"protocol":3,"action":"request","id":1,"what":"stats"}
← {"protocol":3,"action":"request","id":2,"what":"selection"}
→ {"protocol":3,"event":"response","id":1,"what":"stats","ok":true,"truncated":false,"value":"120 800 4100"}
→ {"protocol":3,"event":"response","id":2,"what":"selection","ok":true,"truncated":false,"value":"one two\nthree"}
← {"protocol":3,"action":"render_widget","title":"Doc stats","lines":["File","  120 lines, 800 words, 4100 bytes","","Selection","  2 lines, 3 words, 13 bytes"]}
```

Its manifest asks for `read` and `panel` only. When a `response` has `"ok":false` (usually `allow_read` is off), it says so in the panel instead of failing silently.

```sh
./forge plugin build plugins/examples/doc-stats/doc-stats.c plugins/examples/doc-stats/doc-stats.forge-plugin
./forge plugin install plugins/examples/doc-stats && ./forge plugin enable doc-stats
```

For an editing worker, read `plugins/autopairs.c`: it answers `keypress` with `insert` and `delete`, and passes the event's `seq` so a late answer is dropped.

### 6.4 `plugins/examples/native-panel/`: the same idea in-process

On every typed character it fills the panel with the cursor position, the line and word counts, and the current line, read through `forge_buffer_*`. On save it calls `forge_notify` and sets its status segment. Note the `free()` after `forge_buffer_get_line`.

## 7. Sharing a plugin

1. Put the plugin in a public repository: `forge-plugin.toml`, the source, and how to build it.
2. Tag the repository with the `forge-plugin` topic on GitHub. `forge plugin search` then finds it as *unlisted*.
3. To have it *listed*, open a pull request that adds a row to [`plugins/REGISTRY.md`](../plugins/REGISTRY.md).

Search never installs anything. Users clone, read, build and `forge plugin install` the folder themselves.

## 8. Notes for AI models

When you write an extension for a user:

- **Pick the smallest tool** (section 1). Don't write a worker for something ForgeScript can do, and don't write a native plugin unless the user asks for one. When you do, tell them it runs unsandboxed.
- **ForgeScript has only what section 3 lists.** No `if`, loops, arithmetic, functions, `let` or semicolons. Keys only in the forms `Ctrl+X`, `Alt+X` and `F1`–`F12`. `text` only inside `widget`. If the logic needs a condition, write a worker.
- **Don't bind keys that are already used** unless the user wants to override them. Script keys win over built-in keys, and `[keys]` wins over both.
- **Workers:**
  - print exactly one JSON object per line on stdout, with `"protocol":3`;
  - flush after each line (`fflush(stdout)` or `setvbuf(stdout, NULL, _IONBF, 0)` in C, `flush=True` in Python; not `_IOLBF` with size 0, which stops the program on Windows);
  - never print anything else on stdout, and never write to stderr;
  - escape strings in JSON;
  - keep each line under 4 KiB;
  - ignore unknown fields and events;
  - exit 0 when stdin closes;
  - don't open the user's files or the network: the sandbox forbids it. Use `request` for text.
- **Manifests ask for the fewest permissions** that work, and the README for the plugin should say why it needs each one.
- **Tell the user which config switches it needs:** `allow_workers`, `allow_read`, `allow_shell`, `allow_project`, `allow_legacy_native`.
- **Test it** the way section 4.5 shows before saying it works.

A minimal Python worker that shows the language in the status bar (manifest permissions: `["read", "status"]`):

```python
#!/usr/bin/env python3
import json, sys

def send(obj):
    obj["protocol"] = 3
    print(json.dumps(obj), flush=True)

for line in sys.stdin:
    try:
        ev = json.loads(line)
    except ValueError:
        continue
    if ev.get("event") in ("open", "save"):
        send({"action": "request", "id": 1, "what": "language"})
    elif ev.get("event") == "response" and ev.get("ok"):
        send({"action": "set_status", "text": "lang: " + ev["value"]})
```

Python needs to be visible inside the sandbox. On Linux, system paths like `/usr/bin/python3` are, while a virtualenv in your home is not. On macOS, use a compiled worker instead (see 4.1).
