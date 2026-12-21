CC      = gcc
CFLAGS  = -Wall -Wextra -std=c11 -O2 -Wno-unused-result -Wno-format-truncation \
          -Wno-missing-field-initializers -D_GNU_SOURCE
SRCDIR  = core
BUILDDIR = build
TESTDIR = tests
TARGET  = forge
PREFIX  ?= /usr/local
DESTDIR ?=

# ── Windows (MinGW-w64: MSYS2's MINGW64/UCRT64 shells, or a cross compiler
#    such as `make CC=x86_64-w64-mingw32-gcc`) ──────────────────────────
# core/win/ supplies the POSIX pieces Forge uses; the win_*.c files hold the
# console, process and named-pipe code. On a cross build the host's
# pkg-config would describe Linux libraries, so the optional ones are off
# unless you set WITH_GIT=1 etc. with a Windows pkg-config.
TARGET_MACHINE := $(shell $(CC) -dumpmachine 2>/dev/null)
ifneq ($(findstring mingw,$(TARGET_MACHINE)),)
  WINDOWS = 1
  TARGET = forge.exe
  EXE = .exe
  # Objects of their own, so a Linux build in build/ never leaks into the link.
  BUILDDIR = build-windows
  CFLAGS += -Icore/win/include -include core/win/posix.h -D_WIN32_WINNT=0x0A00 \
            -Wno-unknown-pragmas
  WIN_SRCS = $(SRCDIR)/win_posix.c $(SRCDIR)/win_console.c $(SRCDIR)/win_sandbox.c
  WIN_TEST_SRCS = $(TESTDIR)/win_net.c
  # -static: one self-contained forge.exe. --stack: 8 MiB like Linux (the
  # default 1 MiB is too small for some of the editor's larger locals).
  WIN_LIBS = -lws2_32 -ladvapi32 -luser32 -luserenv -lole32 -static -Wl,--stack,8388608
  DL_LIBS =
  EXPORT_LDFLAGS =
  ifneq ($(shell uname -s),$(filter MINGW% MSYS%,$(shell uname -s)))
    WITH_GIT ?= 0
    WITH_UTF8PROC ?= 0
    WITH_TREE_SITTER ?= 0
    # `make test` runs the Windows test binary through Wine when cross-building.
    TEST_RUNNER ?= wine
  endif
else
  DL_LIBS = -ldl
endif

# ── macOS ─────────────────────────────────────────────────────
# Xcode's command line tools provide cc/make; Homebrew provides pkg-config,
# libgit2, utf8proc and tree-sitter (`brew install pkg-config libgit2
# utf8proc tree-sitter`), and Homebrew's pkg-config already knows its prefix.
# Worker plugins run under Seatbelt (/usr/bin/sandbox-exec, see core/sandbox.c).
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
  CC = cc
  CFLAGS += -D_DARWIN_C_SOURCE -Wno-unknown-warning-option
  NATIVE_PLUGIN_LDFLAGS = -undefined dynamic_lookup
  LEAK_CHECK = 0          # LeakSanitizer is not supported on macOS
else
  NATIVE_PLUGIN_LDFLAGS =
  LEAK_CHECK = 1
endif

# ── Optional libgit2 support ──────────────────────────────────
# Auto-detected with pkg-config (needs the libgit2 *headers*: libgit2-dev /
# libgit2-devel; on Arch just `libgit2`).  Override with:
#   make WITH_GIT=1   force on      make WITH_GIT=0   force off
# Without libgit2 the editor works fine — git features (diff gutter, blame,
# timeline) are simply disabled.
ifeq ($(origin WITH_GIT),undefined)
  ifneq ($(shell pkg-config --exists libgit2 2>/dev/null && echo yes),)
    WITH_GIT = 1
  endif
endif
ifeq ($(WITH_GIT),1)
  CFLAGS += -DHAS_LIBGIT2 $(shell pkg-config --cflags libgit2 2>/dev/null)
  GIT_LDFLAGS = $(or $(shell pkg-config --libs libgit2 2>/dev/null),-lgit2)
else
  GIT_LDFLAGS =
endif

# Use utf8proc for complete grapheme boundaries when installed. The built-in
# Unicode fallback keeps the editor buildable without this optional library.
ifneq ($(WITH_UTF8PROC),0)
ifneq ($(shell pkg-config --exists libutf8proc 2>/dev/null && echo yes),)
  CFLAGS += -DHAS_UTF8PROC $(shell pkg-config --cflags libutf8proc 2>/dev/null)
  UTF8PROC_LDFLAGS = $(shell pkg-config --libs libutf8proc 2>/dev/null)
endif
endif

# Optional tree-sitter C grammar. Other languages retain the built-in tokenizer.
ifneq ($(WITH_TREE_SITTER),0)
ifneq ($(shell pkg-config --exists tree-sitter tree-sitter-c 2>/dev/null && echo yes),)
  CFLAGS += -DHAS_TREE_SITTER_C $(shell pkg-config --cflags tree-sitter tree-sitter-c 2>/dev/null)
  TREE_SITTER_LDFLAGS = $(shell pkg-config --libs tree-sitter tree-sitter-c 2>/dev/null)
endif
endif

# Extra flags from the command line, kept alongside the ones above:
#   make EXTRA_CFLAGS=-DFORGE_FORCE_PORTABLE
CFLAGS += $(EXTRA_CFLAGS)

SRCS = $(SRCDIR)/arena.c      \
       $(SRCDIR)/panes.c      \
       $(SRCDIR)/pluginmgr.c  \
       $(SRCDIR)/session.c    \
       $(SRCDIR)/netjson.c    \
       $(SRCDIR)/collab.c     \
       $(SRCDIR)/guildui.c    \
       $(SRCDIR)/lspui.c      \
       $(SRCDIR)/clipboard.c  \
       $(SRCDIR)/syntax.c     \
       $(SRCDIR)/utf8.c       \
       $(SRCDIR)/buffer.c     \
       $(SRCDIR)/config.c     \
       $(SRCDIR)/theme.c      \
       $(SRCDIR)/input.c      \
       $(SRCDIR)/ui.c         \
       $(SRCDIR)/render.c     \
       $(SRCDIR)/lsp.c        \
       $(SRCDIR)/completion.c \
       $(SRCDIR)/palette.c    \
       $(SRCDIR)/undo.c       \
       $(SRCDIR)/git.c        \
       $(SRCDIR)/plugin.c     \
       $(SRCDIR)/sandbox.c    \
       $(SRCDIR)/forgescript.c \
       $(SRCDIR)/ipc.c        \
       $(SRCDIR)/globals.c    \
       $(SRCDIR)/prompt.c     \
       $(SRCDIR)/recovery.c   \
       $(SRCDIR)/lang.c       \
       $(SRCDIR)/textops.c    \
       $(SRCDIR)/findbar.c    \
       $(SRCDIR)/loclist.c    \
       $(SRCDIR)/macro.c      \
       $(SRCDIR)/wrap.c       \
       $(SRCDIR)/layout.c     \
       $(SRCDIR)/explorer.c   \
       $(SRCDIR)/lspedit.c    \
       $(SRCDIR)/setup.c      \
       $(SRCDIR)/registry.c   \
       $(SRCDIR)/main.c \
       $(WIN_SRCS)

OBJS = $(patsubst $(SRCDIR)/%.c,$(BUILDDIR)/%.o,$(SRCS))

# Files that work on the whole editor (they need main.c's global state) stay out of the tests
EDITOR_ONLY = $(SRCDIR)/main.c $(SRCDIR)/collab.c $(SRCDIR)/guildui.c $(SRCDIR)/lspui.c

# Objects needed for tests (everything except those)
TEST_OBJS = $(filter-out $(patsubst $(SRCDIR)/%.c,$(BUILDDIR)/%.o,$(EDITOR_ONLY)),$(OBJS))

.PHONY: portable-test all clean debug net plugins test fuzz gittest bench install uninstall FORCE

all: $(BUILDDIR) $(TARGET)

$(BUILDDIR):
	mkdir -p $(BUILDDIR)

# Native .so plugins (allow_legacy_native) call forge_* functions that live
# in the forge binary, so it has to export its symbols to them.
EXPORT_LDFLAGS ?= -rdynamic

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(GIT_LDFLAGS) $(UTF8PROC_LDFLAGS) $(TREE_SITTER_LDFLAGS) $(DL_LIBS) $(WIN_LIBS) $(EXPORT_LDFLAGS)

# Rebuild every object when the compiler flags change (e.g. libgit2 toggled).
# Without this, `make` after installing libgit2 said "Nothing to be done" and
# kept the no-op git.o stub.  Header dependencies are tracked with -MMD, so an
# edited .h (e.g. buffer.h's struct) also rebuilds its users.
$(BUILDDIR)/.flags: FORCE | $(BUILDDIR)
	@echo '$(CC) $(CFLAGS) $(GIT_LDFLAGS) $(UTF8PROC_LDFLAGS) $(TREE_SITTER_LDFLAGS)' | cmp -s - $@ || echo '$(CC) $(CFLAGS) $(GIT_LDFLAGS) $(UTF8PROC_LDFLAGS) $(TREE_SITTER_LDFLAGS)' > $@

FORCE:

$(BUILDDIR)/%.o: $(SRCDIR)/%.c $(BUILDDIR)/.flags | $(BUILDDIR)
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

-include $(OBJS:.o=.d)

# ── Rust net crate ────────────────────────────────────────────
net:
	cd net && cargo build

# ── Plugins ───────────────────────────────────────────────────
# Bundled worker plugins; copy the .forge-plugin files into
# ~/.config/forge/plugins/ (or use ./forge plugin build <file.c>).
plugins: $(BUILDDIR)
	$(CC) -std=c11 -O2 -Wall -Wextra -o $(BUILDDIR)/autopairs.forge-plugin plugins/autopairs.c
	$(CC) -std=c11 -O2 -Wall -Wextra -o $(BUILDDIR)/statusbar.forge-plugin plugins/statusbar.c
	$(CC) -std=c11 -O2 -Wall -Wextra -o $(BUILDDIR)/hello_worker.forge-plugin plugins/hello_worker.c
	@# installable packages: forge plugin install build/packages/<name>
	@for p in autopairs statusbar hello_worker; do \
	  n=$$(sed -n 's/^name = "\(.*\)"/\1/p' plugins/manifests/$$p.toml); \
	  mkdir -p $(BUILDDIR)/packages/$$n && \
	  cp plugins/manifests/$$p.toml $(BUILDDIR)/packages/$$n/forge-plugin.toml && \
	  cp $(BUILDDIR)/$$p.forge-plugin $(BUILDDIR)/packages/$$n/; \
	done

# ── Install ───────────────────────────────────────────────────
#   make install                      to /usr/local
#   make install PREFIX=/usr DESTDIR=/tmp/pkg    for packagers
# forge-net (collaboration) is installed next to forge when cargo is there to
# build it (or net/target/release/forge-net already exists); forge finds it next
# to itself. The bundled plugins go to share/forge/plugins/<name>, ready for
# `forge plugin install <that folder>`.
install: all plugins
	@if command -v cargo >/dev/null 2>&1; then (cd net && cargo build --release); fi
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/share/forge/plugins \
	  $(DESTDIR)$(PREFIX)/share/doc/forge
	install -m 755 $(TARGET) $(DESTDIR)$(PREFIX)/bin/forge
	@if [ -x net/target/release/forge-net ]; then \
	  install -m 755 net/target/release/forge-net $(DESTDIR)$(PREFIX)/bin/forge-net; \
	else echo "note: forge-net not installed (no cargo; Guild is off until you build net/)"; fi
	cp -r $(BUILDDIR)/packages/. $(DESTDIR)$(PREFIX)/share/forge/plugins/
	install -m 644 README.md SECURITY.md CHANGELOG.md $(DESTDIR)$(PREFIX)/share/doc/forge/

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/forge $(DESTDIR)$(PREFIX)/bin/forge-net
	rm -rf $(DESTDIR)$(PREFIX)/share/forge $(DESTDIR)$(PREFIX)/share/doc/forge

# ── Test suite ────────────────────────────────────────────────
test: $(BUILDDIR) $(TEST_OBJS)
	$(CC) $(CFLAGS) -o $(BUILDDIR)/test_forge$(EXE) $(TESTDIR)/test_main.c $(WIN_TEST_SRCS) $(TEST_OBJS) $(GIT_LDFLAGS) $(UTF8PROC_LDFLAGS) $(TREE_SITTER_LDFLAGS) $(DL_LIBS) $(WIN_LIBS) $(EXPORT_LDFLAGS)
	@echo "════════════════════════════════════════════════"
	@echo "  Running Forge C core tests"
	@echo "════════════════════════════════════════════════"
	@$(TEST_RUNNER) $(BUILDDIR)/test_forge$(EXE)

# The same tests with the non-Linux code paths (no inotify, pipe2,
# /proc/self, MSG_NOSIGNAL or SOCK_CLOEXEC), so they are checked on Linux too.
portable-test:
	$(MAKE) clean
	$(MAKE) test EXTRA_CFLAGS=-DFORGE_FORCE_PORTABLE
	$(MAKE) clean

# ── Sanitizer tests: piece-tree differential fuzz, IPC framing, LSP JSON parser
SAN = -std=c11 -D_GNU_SOURCE -g -fsanitize=address,undefined
fuzz: $(BUILDDIR)
	$(CC) $(SAN) -o $(BUILDDIR)/fuzz $(TESTDIR)/test_buffer_fuzz.c \
	    $(SRCDIR)/buffer.c $(SRCDIR)/arena.c $(SRCDIR)/globals.c
	$(BUILDDIR)/fuzz
	$(CC) $(SAN) -o $(BUILDDIR)/ipc_test $(TESTDIR)/test_ipc.c $(SRCDIR)/ipc.c -lpthread
	$(BUILDDIR)/ipc_test
	$(CC) $(SAN) -o $(BUILDDIR)/lsp_json_test $(TESTDIR)/test_lsp_json.c
	$(BUILDDIR)/lsp_json_test
	$(CC) $(SAN) -o $(BUILDDIR)/palette_test $(TESTDIR)/test_palette_render.c \
	    $(SRCDIR)/palette.c $(SRCDIR)/theme.c
	$(BUILDDIR)/palette_test
	$(CC) $(SAN) $(filter -D% -I%,$(CFLAGS)) -o $(BUILDDIR)/test_forge_san \
	    $(TESTDIR)/test_main.c $(filter-out $(EDITOR_ONLY),$(SRCS)) \
	    $(GIT_LDFLAGS) $(UTF8PROC_LDFLAGS) $(TREE_SITTER_LDFLAGS) $(DL_LIBS) $(WIN_LIBS) $(EXPORT_LDFLAGS)
	ASAN_OPTIONS=detect_leaks=$(LEAK_CHECK) $(BUILDDIR)/test_forge_san
	$(CC) $(SAN) $(filter -D% -I%,$(CFLAGS)) -o $(BUILDDIR)/syntax_inc_test \
	    $(TESTDIR)/test_syntax_incremental.c $(SRCDIR)/syntax.c $(TREE_SITTER_LDFLAGS)
	$(BUILDDIR)/syntax_inc_test

# ── Startup and typing latency in a pseudo-terminal (needs python3)
bench: $(TARGET)
	python3 $(TESTDIR)/bench_startup.py

# ── libgit2 integration test (skips itself when libgit2 is off)
gittest: $(BUILDDIR)
	$(CC) $(CFLAGS) -o $(BUILDDIR)/git_test $(TESTDIR)/test_git.c $(SRCDIR)/git.c $(GIT_LDFLAGS)
	$(BUILDDIR)/git_test

# ── Debug build ───────────────────────────────────────────────
debug: CFLAGS = -Wall -Wextra -std=c11 -g -DDEBUG -Wno-unused-result -Wno-format-truncation -D_GNU_SOURCE
debug: $(BUILDDIR) $(TARGET)

clean:
	rm -rf $(BUILDDIR) $(TARGET)
	rm -f $(SRCDIR)/*.o
