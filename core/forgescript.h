#ifndef FORGE_SCRIPT_H
#define FORGE_SCRIPT_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

/* ══════════════════════════════════════════════════════════════
   ForgeScript — a tiny DSL for editor plugins

   ForgeScript is a minimal scripting language for Forge editor
   plugins. Scripts are compiled to bytecode and executed in a
   sandboxed stack VM.

   Example script:
     on save {
         run "prettier $file"
         notify "formatted!"
     }

     on keypress Ctrl+B {
         wrap selection with "**" and "**"
     }
   ══════════════════════════════════════════════════════════════ */

/* ── Token types ───────────────────────────────────────────── */

typedef enum {
    FS_TOK_EOF,
    FS_TOK_ON,           /* 'on' */
    FS_TOK_SAVE,         /* 'save' */
    FS_TOK_OPEN,         /* 'open' */
    FS_TOK_CLOSE,        /* 'close' */
    FS_TOK_KEYPRESS,     /* 'keypress' */
    FS_TOK_WIDGET,       /* 'widget' */
    FS_TOK_COMMAND,      /* 'command' */
    FS_TOK_IN,           /* 'in' */
    FS_TOK_RUN,          /* 'run' */
    FS_TOK_NOTIFY,       /* 'notify' */
    FS_TOK_WRAP,         /* 'wrap' */
    FS_TOK_SELECTION,    /* 'selection' */
    FS_TOK_WITH,         /* 'with' */
    FS_TOK_AND,          /* 'and' */
    FS_TOK_TEXT,         /* 'text' */
    FS_TOK_ON_FOCUS,     /* 'on_focus' */
    FS_TOK_ON_KEY,       /* 'on_key' */
    FS_TOK_LBRACE,       /* '{' */
    FS_TOK_RBRACE,       /* '}' */
    FS_TOK_STRING,       /* "..." */
    FS_TOK_NUMBER,       /* 123 */
    FS_TOK_IDENT,        /* identifier */
    FS_TOK_DOT,          /* '.' */
    FS_TOK_LPAREN,       /* '(' */
    FS_TOK_RPAREN,       /* ')' */
    FS_TOK_PLUS,         /* '+' */
    FS_TOK_EQUALS,       /* '=' */
    FS_TOK_ERROR
} FSTokenType;

typedef struct {
    FSTokenType type;
    char        value[256];
    int         line;
} FSToken;

/* ── Bytecode opcodes ──────────────────────────────────────── */

typedef enum {
    FS_OP_NOP,
    FS_OP_PUSH_STR,      /* push string constant */
    FS_OP_PUSH_NUM,      /* push number constant */
    FS_OP_CALL_RUN,      /* call run(str) */
    FS_OP_CALL_NOTIFY,   /* call notify(str) */
    FS_OP_CALL_INSERT,   /* call insert(str) */
    FS_OP_CALL_WRAP,     /* call wrap(prefix, suffix) */
    FS_OP_GET_SELECTION, /* push current selection */
    FS_OP_GET_FILE,      /* push current file path */
    FS_OP_CONCAT,        /* concat top two strings */
    FS_OP_SET_VAR,       /* store to variable */
    FS_OP_GET_VAR,       /* load from variable */
    FS_OP_GET_CTX,       /* push editor value named by constant arg */
    FS_OP_CALL_REPLACE,  /* replace selection with str */
    FS_OP_CALL_STATUS,   /* set this handler's status bar segment */
    FS_OP_CALL_OPEN,     /* open a project file */
    FS_OP_CALL_GOTO,     /* move the cursor to a line */
    FS_OP_WIDGET_TEXT,   /* append a line to the widget being drawn */
    FS_OP_HALT           /* end execution */
} FSOpCode;

#define FS_MAX_BYTECODE  4096
#define FS_MAX_CONSTANTS 256
#define FS_MAX_STACK     64
#define FS_MAX_VARS      32
#define FS_MAX_HANDLERS  16
#define FS_MAX_SCRIPTS   32
#define FS_WIDGET_LINE   160
#define FS_WIDGET_LINES  40

typedef struct {
    FSOpCode op;
    int      arg;        /* index into constants or var table */
} FSInstruction;

/* ── Event handler ─────────────────────────────────────────── */

typedef enum {
    FS_EVENT_SAVE,
    FS_EVENT_OPEN,
    FS_EVENT_CLOSE,
    FS_EVENT_KEYPRESS,   /* 'on keypress K': only while text is selected */
    FS_EVENT_FOCUS,      /* another buffer became active */
    FS_EVENT_KEY,        /* 'on_key K': always */
    FS_EVENT_COMMAND,    /* 'command "Title"': a Ctrl+P palette entry */
    FS_EVENT_WIDGET      /* 'widget "Title" [in panel|status]': redrawn on change */
} FSEventType;

typedef struct {
    FSEventType    event;
    char           key_combo[96]; /* key combo, or command / widget title */
    bool           in_status;     /* widget drawn into the status bar */
    int            code_start;    /* index into bytecode array */
    int            code_len;      /* number of instructions */
} FSHandler;

/* ── Script state ──────────────────────────────────────────── */

typedef struct {
    /* Bytecode program */
    FSInstruction  code[FS_MAX_BYTECODE];
    int            code_len;

    /* String constant pool */
    char           constants[FS_MAX_CONSTANTS][256];
    int            const_count;

    /* Event handlers */
    FSHandler      handlers[FS_MAX_HANDLERS];
    int            handler_count;

    /* Runtime stack */
    char           stack[FS_MAX_STACK][256];
    int            sp;

    /* Variables */
    char           var_names[FS_MAX_VARS][64];
    char           var_values[FS_MAX_VARS][256];
    int            var_count;

    /* Source info */
    char           filepath[512];
    bool           loaded;
    time_t         mtime;         /* for hot-reload detection */
    long           mtime_ns;
} FSScript;

/* ── Editor actions available to scripts ───────────────────── */

typedef struct {
    void *ctx;
    void (*insert)(void *ctx, const char *text);
    void (*replace_selection)(void *ctx, const char *text);
    /* owner identifies the script handler; "" text clears the segment */
    void (*set_status)(void *ctx, const char *owner, const char *text);
    bool (*open_file)(void *ctx, const char *path);
    void (*goto_line)(void *ctx, int line);
    void (*widget)(void *ctx, const char *owner, const char *title,
                   const char (*lines)[FS_WIDGET_LINE], int count, bool in_status);
    /* what: "line", "word", "language", "cursor", "lineno", "text" */
    bool (*read)(void *ctx, const char *what, char *out, size_t cap);
} FSHost;

/* ── VM instance (holds all loaded scripts) ────────────────── */

typedef struct {
    FSScript   scripts[FS_MAX_SCRIPTS];
    int        script_count;
    bool       initialized;
    bool       allow_shell;
    char       current_filepath[512];
    char       current_selection[256];
    unsigned   executed_handlers;
    unsigned   failed_loads;
    void (*wrap_selection)(void *ctx, const char *prefix, const char *suffix);
    void *wrap_selection_ctx;
    FSHost     host;
    char       last_error[256];     /* most recent compile error, with file:line */
    /* Widget being drawn by the running handler */
    char       widget_lines[FS_WIDGET_LINES][FS_WIDGET_LINE];
    int        widget_count;
    int        current_script;       /* index during execution, for owner names */
    int        current_handler;
} ForgeScriptVM;

/* ── Public API ────────────────────────────────────────────── */

/* Initialize the VM */
void fs_vm_init(ForgeScriptVM *vm);
void fs_vm_set_shell_enabled(ForgeScriptVM *vm, bool enabled);
void fs_vm_set_wrap_callback(ForgeScriptVM *vm,
                             void (*callback)(void *, const char *, const char *),
                             void *ctx);

/* Free the VM and all scripts */
void fs_vm_free(ForgeScriptVM *vm);

/* Load a script from file. Returns true on success. */
bool fs_vm_load_script(ForgeScriptVM *vm, const char *path);

/* Load all .fs scripts from a directory */
int  fs_vm_load_dir(ForgeScriptVM *vm, const char *dir);

/* Check for modified scripts and hot-reload them */
int  fs_vm_hot_reload(ForgeScriptVM *vm);

/* Set runtime context exposed to scripts as file / selection */
void fs_vm_set_context(ForgeScriptVM *vm, const char *filepath,
                       const char *selection);

/* Fire an event: runs all handlers across all loaded scripts */
void fs_vm_fire_event(ForgeScriptVM *vm, FSEventType event,
                      const char *filepath);

/* Fire a keypress event with key combo string ('on keypress' handlers;
   the caller only does this while text is selected) */
bool fs_vm_fire_keypress(ForgeScriptVM *vm, const char *key_combo);
/* 'on_key' handlers, which run with or without a selection */
bool fs_vm_fire_key(ForgeScriptVM *vm, const char *key_combo);

void fs_vm_set_host(ForgeScriptVM *vm, const FSHost *host);

/* 'command' blocks, listed for the command palette */
int         fs_vm_command_count(const ForgeScriptVM *vm);
const char *fs_vm_command_title(const ForgeScriptVM *vm, int index);
bool        fs_vm_run_command(ForgeScriptVM *vm, int index);

/* Re-run every 'widget' block (on events and when the cursor moves) */
void fs_vm_refresh_widgets(ForgeScriptVM *vm);

#endif /* FORGE_SCRIPT_H */
