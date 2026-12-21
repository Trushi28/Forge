# Forge on Windows (preview)

Forge builds natively on Windows with MSVC, the compiler of Visual Studio,
the way Neovim does. The result is a single `forge.exe` with the C runtime
linked in. Nothing else needs installing.

## Trying it without building anything

Every CI run on the `windows` branch builds Forge with MSVC, runs the tests,
and keeps the result for 30 days:

1. Open the repository on GitHub, then **Actions**, then the latest **CI**
   run on the `windows` branch (green).
2. At the bottom of the run's page, under **Artifacts**, download
   `forge-windows-x64`. It is a zip.
3. Unzip it anywhere. It holds `forge.exe`, `forge-net.exe` (for Guild),
   this file and the README.
4. Open **Windows Terminal** in that folder and run `.\forge.exe somefile.txt`.

You need Windows 10 1809 or later. Project search uses `rg`
(`winget install BurntSushi.ripgrep.MSVC`) or `grep` if one is on `PATH`.
Configuration goes in `%APPDATA%\forge\config.toml`.

## Building it yourself

Install **Visual Studio 2022 Build Tools** (free) with the *Desktop
development with C++* workload; it brings `cl`, CMake and Ninja. Then, in a
**Developer PowerShell for VS 2022**:

```powershell
cmake -S . -B build-msvc -G Ninja
cmake --build build-msvc
ctest --test-dir build-msvc --output-on-failure
```

`build-msvc\forge.exe` is the editor. For Guild, install Rust
(`winget install Rustlang.Rustup`), run `cargo build --release` in `net\`, and
copy `net\target\release\forge-net.exe` next to `forge.exe`.

MinGW-w64 works too: `make` in an MSYS2 *MINGW64* shell. The Makefile is
also the build for Linux and macOS.

## What is different on Windows

- `[hooks]` commands and `[lang.*]` formatters run through `cmd.exe`, so
  write them in its syntax.
- `forge plugin build` compiles with `cl` (from a Developer PowerShell) or
  `gcc`, whichever is on `PATH`.
- Not there yet: worker plugins (their sandbox, an AppContainer, is the next
  step), native `.so` plugins and regex search.

## Checklist for a first try

CI runs the unit tests on Windows but cannot look at the screen. These are
the things only a person at a Windows machine can check. Note anything that
looks wrong, with a screenshot if you can.

**Windows Terminal**

- [ ] `forge.exe README.md` opens: colours, line numbers, the status bar,
      box-drawing characters and `—` look right (no `â€”`, no stray `[48;2;…`)
- [ ] Typing, Backspace, Enter, Tab, the arrow keys, Home/End, PgUp/PgDn
- [ ] Ctrl+S saves; reopen the file and the change is there
- [ ] Ctrl+Z / Ctrl+Y undo and redo
- [ ] Resize the window: the screen redraws to the new size
- [ ] The mouse: clicking moves the cursor, the wheel scrolls
- [ ] Copy in Forge, paste in Notepad, and the other way round
- [ ] Ctrl+P finds a file; project search finds text (needs `rg` or `grep`)
- [ ] A file with a non-ASCII name and non-ASCII text (`é`, `界`) opens and saves
- [ ] Quitting leaves the terminal as it was (cursor visible, colours reset)

**The classic console** (run `conhost.exe` and then `forge.exe` in it)

- [ ] The first five checks above

**Guild** (with `forge-net.exe` next to `forge.exe`)

- [ ] Starting a Guild session on Windows and joining it from Linux, and the
      other way round; edits show up on both sides

**Plugin build** (only with Build Tools installed, in a Developer PowerShell)

- [ ] `forge.exe plugin build plugins\hello_worker.c hello.forge-plugin` prints
      `built worker`, and leaves no `.obj` file behind
