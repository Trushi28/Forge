# Contributing

## Build and checks

Build the C editor with `make`. Use `make WITH_GIT=0` to check the build without
libgit2, or `make WITH_GIT=1` when its development headers are installed.

Run the relevant checks before opening a change:

```sh
make test
make fuzz
(cd net && cargo test && cargo clippy --all-targets)
```

Changes to co-editing also run the three-editor test (needs `tmux`, `./forge` and
`net/target/release/forge-net`): `python3 tests/e2e_guild3.py`. The plugin sandbox
tests print `SKIP` when Bubblewrap can't start; CI treats that as a failure, so
run them somewhere it works.

## Where things are

`core/main.c` is the main loop, input handling and buffers. The rest of the
editor-wide code lives next to it and shares the global `E` through
`core/editor.h`: `collab.c` (co-editing state and the edit link), `guildui.c`
(Guild commands, messages from `forge-net` and the panel), `lspui.c` (language
server features and the Problems panel), `netjson.c` (small JSON helpers).
Files that use `E` are listed in `EDITOR_ONLY` in the Makefile and stay out of
the unit-test link; code that doesn't need `E` should not include `editor.h`.

Keep changes focused on one subsystem when possible. For C changes, preserve
the public header/API contract and add regression coverage for behavior changes.
For Rust protocol changes, update both the serde message types and the C-side
IPC consumer, and cover malformed or out-of-order input.

## Product and security notes

`README.md` is the source of truth for what is implemented. Update it whenever
a feature moves between implemented, experimental, and planned status, and keep
its key table in sync with `core/main.c`.

Guild networking and native plugins cross trust boundaries. Do not describe
in-process native plugins as sandboxed, and do not treat LAN discovery as peer
authentication. Changes to identity, trust, encryption, or wire formats need
explicit migration behavior and focused tests.
