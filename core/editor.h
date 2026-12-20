/* The editor's shared state: one global `E`, the open buffers, panes, panels and
   the co-editing link. main.c owns it; the other files in core/ that work on
   the whole editor (collab.c, ...) reach it through here. */
#ifndef FORGE_EDITOR_H
#define FORGE_EDITOR_H

#include "buffer.h"
#include "completion.h"
#include "config.h"
#include "explorer.h"
#include "findbar.h"
#include "forgescript.h"
#include "git.h"
#include "ipc.h"
#include "loclist.h"
#include "lsp.h"
#include "macro.h"
#include "palette.h"
#include "panes.h"
#include "plugin.h"
#include "prompt.h"
#include "recovery.h"
#include "render.h"
#include "theme.h"
#include "ui.h"
#include "undo.h"
#include <stdbool.h>
#include <time.h>

/* ── Multi-buffer entry (one per open file) ─────────────────── */

#define MAX_BUFFERS 32
#define MAX_LSP_SESSIONS 8

typedef struct {
  LSPClient *client;
  char server[128];
  char root[1024];
} LspSession;

typedef struct {
  Buffer    *buf;
  char       filepath[1024];
  char       file_uri[LSP_MAX_URI];
  int        cx, cy;
  bool       modified;
  UndoStack  undo;
  GitState   git;
  int        lsp_session;
  bool       lsp_did_open_sent;
  bool       lsp_dirty;
  struct timespec lsp_last_edit;
  FileStamp  disk_stamp;        /* file on disk when last loaded/saved   */
  uint64_t   swap_revision;     /* Buffer revision last written to swap  */
  bool       swap_written;      /* a swap file exists for this buffer    */
  bool       check_recovery;    /* look for a swap file once, on open    */
  bool       recovered_view;    /* scratch buffer showing a swap file    */
  bool       crlf;              /* file uses CRLF; buffer holds LF        */
  char       scratch_title[48]; /* tab name for an unnamed buffer         */
} BufferEntry;

typedef struct {
  /* ── Multi-buffer ────────────────────────────────────────── */
  BufferEntry buffers[MAX_BUFFERS];
  int buffer_count;
  int active_buf;
  LspSession lsp_sessions[MAX_LSP_SESSIONS];
  int lsp_session_count;

  /* ── Active buffer shortcuts (point into buffers[active_buf]) */
  Buffer *buf;
  const char *filepath;
  char file_uri[LSP_MAX_URI];
  int cx, cy;
  bool modified;
  UndoStack undo;
  GitState git;

  /* ── Shared state ────────────────────────────────────────── */
  RenderState render;
  UIRegistry ui;
  /* Editor panes: a tree of splits (panes.c). `render`/`ui` always draw the
     pane that has the keyboard; xr[id]/xui[id] draw the others. */
  RenderState xr[PANES_MAX];
  UIRegistry xui[PANES_MAX];
  PaneTree panes;
  bool split_view;            /* more than one pane */
  bool pane_zoom;             /* only the active pane is shown */
  int active_pane;            /* pane id */
  int pane_buffer[PANES_MAX];
  int pane_scroll_row[PANES_MAX];
  int pane_scroll_col[PANES_MAX];
  int terminal_cols;
  ForgeConfig cfg;
  ForgeTheme theme;
  LSPClient *lsp;
  CompletionState completion;
  PaletteState palette;
  PluginHost plugins;
  ForgeScriptVM scripts;
  IPCBridge ipc;

  bool running;
  int  term_rows;
  Prompt prompt;
  struct timespec last_disk_check;
  bool quit_after_save;      /* Save-all from the quit prompt is in progress */
  bool show_hover;
  char hover_text[4096];
  int hover_row, hover_col;

  int config_inotify_fd;
  int config_watch_fd;
  bool lsp_did_open_sent;
  bool refs_panel_visible;
  int  refs_selected_idx;

  /* LSP time-based debounce: sync buffer after 300ms of idle */
  bool lsp_dirty;                /* buffer changed since last sync? */
  struct timespec lsp_last_edit; /* timestamp of last edit */

  /* Guild panel */
  bool guild_panel_visible;
  char guild_chat_input[512];
  int guild_chat_input_len;
  int guild_ipc_timer; /* countdown for IPC reconnect */
  char guild_name[128];
  char guild_handle[64];
  char guild_last_event[256];
  int guild_peer_count;
  int guild_status_timer;

  /* Parsed peer handles from GUILD_STATUS_RESP */
  #define MAX_GUILD_PEERS 32
  char guild_peer_handles[32][64];
  char guild_peer_files[32][128];
  bool guild_peer_online[32];
  bool guild_peer_away[32];
  /* Files in the guild's shared pool (newest first), from GUILD_STATUS_RESP */
  #define GUILD_SHARED_MAX 32
  struct { char name[128]; char from[64]; long long size, time; } guild_shared[GUILD_SHARED_MAX];
  int guild_shared_count;
  int guild_shared_selected;
  int guild_shared_row, guild_shared_first, guild_shared_shown; /* where the list was drawn */
  /* "Away": no keypress for [guild] away_after seconds; forge-net tells the peers */
  bool guild_away_sent;
  struct timespec guild_last_input;
  #define GUILD_CHAT_LOG 12
  struct { char from[64]; char text[192]; bool dm; } guild_chat[GUILD_CHAT_LOG];
  int guild_chat_count;
  int guild_peer_handle_count;

  /* The latest ping received: a box with Jump / Chat / Collab / Dismiss.
     `from` stays set after the box is dismissed, for the palette commands. */
  struct {
    bool visible;
    char from[64];
    char file[512];
    char branch[128];
    char diag[512];
    char context[2048];
    int line, context_start;
    int btn_row, btn_col[4], btn_w[4]; /* where the buttons were drawn */
  } ping;

  /* Find / replace bar (Ctrl+F / Ctrl+H) */
  FindBar find;
  size_t find_origin;   /* cursor offset when the query last changed */
  LocList results;      /* project search results panel */
  Macro macro;          /* keyboard macro (Alt+Q record, Alt+P play) */
  Explorer explorer;    /* file tree dock widget (Alt+E) */
  LocList problems;     /* diagnostics dock widget (Alt+D) */
  struct { bool visible; int selected, scroll; } undo_panel; /* Alt+U */
  struct { char owner[64]; char text[96]; } plugin_status[8];
  int plugin_status_count;
  struct {
    char owner[64];
    char title[PLUGIN_WIDGET_LINE];
    char lines[PLUGIN_WIDGET_MAX_LINES][PLUGIN_WIDGET_LINE];
    int count;
  } plugin_panel;
  bool sig_visible;     /* signature help popup */
  LSPSignatureHelp sig;
  int sig_line;
  char focus[32];       /* dock widget with the keyboard; "" = editor */
  int goal_col;         /* display column kept by Up/Down; -1 = none */
  bool soft_wrap;       /* [editor] wrap, toggled with Alt+Z */
  GitFileStatus *git_status;   /* explorer colors (refreshed while shown) */
  int git_status_count;
  struct timespec git_status_time;
  char project_query[512];

  /* Collaboration state */
  char *collab_snapshot;      /* our buffer text at :collab time (the host)  */
  bool collab_active;
  bool collab_hosting;        /* we started it; others joined us             */
  bool collab_requested;      /* someone invited us and we have not answered */
  bool collab_joining;        /* we accepted; the document is on its way    */
  int  collab_session_id;
  char collab_peer[64];       /* the host (when joining) or the first guest  */
  struct CollabPerson {       /* everyone else in the session                */
    char name[64];
    int  line, col;
    bool known, has_color;
    unsigned char rgb[3];
  } collab_people[8];
  int  collab_people_count;
  /* The link to forge-net while co-editing (see net/src/editsync.rs): our
     edits are numbered; the daemon's edits to us are numbered too. While any
     of ours is unanswered, theirs wait here, because the daemon rewrites
     them to fit once it has seen ours. */
  long long collab_sent, collab_acked;   /* our edits sent / answered      */
  long long collab_seen;                 /* last remote edit we applied    */
  int  collab_unreported;                /* applied but not yet told       */
  time_t collab_pending_since;           /* when the oldest unanswered edit left */
  struct CollabHeld {
    long long id;
    int pos, len;
    bool ins;
    char *text;
    char origin[64];
  } *collab_held;
  int  collab_held_count, collab_held_cap;
  Buffer *collab_buf;         /* the buffer being co-edited (or requested)   */
  int  collab_sent_line, collab_sent_col;  /* last cursor sent to the peer */
  struct timespec collab_cursor_sent;
  bool collab_ipc_was_connected;

  /* Multi-cursor */
  int extra_cx[16], extra_cy[16];
  int extra_cursor_count;

  /* Visual selection */
  bool selection_active;
  int  anchor_cx, anchor_cy;
} EditorState;

extern EditorState E;

/* Kinds of the one-line modal prompt (E.prompt.kind). */
enum {
  PK_NONE = 0,
  PK_QUIT,              /* unsaved buffers on quit                 */
  PK_SAVE_AS,           /* text: path for the active buffer        */
  PK_SAVE_AS_OVERWRITE, /* confirm replacing an existing file      */
  PK_SAVE_CONFLICT,     /* file changed on disk since it was read  */
  PK_DISK_CHANGED,      /* changed on disk while we have edits     */
  PK_DISK_DELETED,      /* file vanished from disk                 */
  PK_RECOVER,           /* swap file found on open                 */
  PK_CLOSE_BUFFER,      /* closing a modified buffer               */
  PK_KIND_COUNT_STEP0,
  PK_PROJECT_SEARCH,    /* text: pattern for project-wide search   */
  PK_MACRO_TIMES,       /* text: replay count                      */
  PK_GIT_COMMIT,        /* text: commit message                    */
  PK_GIT_NEW_BRANCH,    /* text: name of a branch to create        */
  PK_INVITE_ACCEPT,     /* text: a guild invite code               */
  PK_EX_NEW_FILE,       /* text: new file name (explorer)          */
  PK_EX_NEW_DIR,        /* text: new folder name                   */
  PK_EX_RENAME,         /* text: new name                          */
  PK_EX_DELETE,         /* confirm deleting a file or folder       */
  PK_MOVE_PANEL,        /* choice: dock side for a panel           */
  PK_RENAME,            /* text: new symbol name                   */
  PK_RENAME_CONFIRM,    /* choice: apply the previewed rename      */
  PK_PING_REPLY,        /* text: direct message to whoever pinged  */
};


/* Shared helpers that live in main.c */
void get_time(struct timespec *ts);          /* CLOCK_MONOTONIC */
long ms_since(struct timespec *since);
void mark_modified(void);                    /* the active buffer was edited */
void mark_extras_redraw(void);               /* repaint every other pane */
void gutter_invalidate(void);
void save_active_buffer(void);               /* active state -> its BufferEntry */
void load_buffer(int idx);                   /* make buffer idx the active one */
int add_buffer(Buffer *buf, const char *path);   /* index, or -1 when full */
void cmd_save(void *ctx);
void cmd_guild_ping(void *ctx);
void cmd_guild_share(void *ctx);
void invite_accept_submit(const char *code);
bool ipc_send_kv(const char *type, ...);     /* ("TYPE", "key", "value", ..., NULL) */
unsigned char *base64_decode_bytes(const char *input, size_t *out_len);
extern EditorContext *g_plugin_ctx;

/* Buffers, focus and cursor helpers that other editor files call */
void switch_buffer(int idx);
void results_close(void);
bool replace_active_text(const char *text, size_t len);
char *read_text_normalized(const char *path, size_t *len, bool *crlf);
void project_root(char *out, size_t cap);
const char *path_basename(const char *p);
void open_file_at_path(const char *path);
void lsp_flush_active_buffer(void);
int line_byte_col_from_lsp_utf16(Buffer *b, int row, int utf16_col);
bool indent_with_spaces(void);
int indent_width(void);
bool goto_location(const char *root, const char *path, int line, int col);
Rect editor_content_rect(void);              /* area left for the editor panes */
void get_word_at_cursor(char *word, int max_len);
void focus_panel(const char *id);
bool focus_is(const char *id);
void focus_editor(void);
int cursor_lsp_utf16_col(void);
void clamp_cx(int *cx, int cy);

#endif
