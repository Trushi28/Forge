#ifndef FORGE_LSP_H
#define FORGE_LSP_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

/* ── Completion item ────────────────────────────────────────── */

#define LSP_MAX_COMPLETIONS   128
#define LSP_MAX_DIAGNOSTICS   256
#define LSP_MAX_LABEL         128
#define LSP_MAX_DETAIL        256
#define LSP_MAX_URI           512

typedef enum {
    LSP_KIND_TEXT         = 1,
    LSP_KIND_METHOD       = 2,
    LSP_KIND_FUNCTION     = 3,
    LSP_KIND_CONSTRUCTOR  = 4,
    LSP_KIND_FIELD        = 5,
    LSP_KIND_VARIABLE     = 6,
    LSP_KIND_CLASS        = 7,
    LSP_KIND_INTERFACE    = 8,
    LSP_KIND_MODULE       = 9,
    LSP_KIND_PROPERTY     = 10,
    LSP_KIND_KEYWORD      = 14,
    LSP_KIND_SNIPPET      = 15,
    LSP_KIND_STRUCT       = 22,
    LSP_KIND_ENUM         = 13,
    LSP_KIND_CONSTANT     = 21,
    LSP_KIND_TYPE_PARAM   = 25
} LSPCompletionKind;

typedef struct {
    char  label[LSP_MAX_LABEL];
    char  insert_text[LSP_MAX_LABEL];
    char  detail[LSP_MAX_DETAIL];
    int   kind;
} LSPCompletionItem;

/* ── Diagnostic ─────────────────────────────────────────────── */

typedef enum {
    LSP_DIAG_ERROR   = 1,
    LSP_DIAG_WARNING = 2,
    LSP_DIAG_INFO    = 3,
    LSP_DIAG_HINT    = 4
} LSPDiagSeverity;

typedef struct {
    int   start_line, start_col;
    int   end_line,   end_col;
    int   severity;
    char  message[LSP_MAX_DETAIL];
} LSPDiagnostic;

/* ── Hover result ───────────────────────────────────────────── */

typedef struct {
    char contents[4096];
    bool valid;
} LSPHoverResult;

/* ── Definition result ──────────────────────────────────────── */

typedef struct {
    char uri[LSP_MAX_URI];
    int  line, col;
    bool valid;
} LSPDefinitionResult;

/* ── References result ──────────────────────────────────────── */

#define LSP_MAX_REFERENCES 128

typedef struct {
    char uri[LSP_MAX_URI];
    int  line, col;
} LSPReferenceLocation;

typedef struct {
    LSPReferenceLocation locations[LSP_MAX_REFERENCES];
    int count;
    bool valid;
} LSPReferencesResult;

/* ── Workspace edits (rename, formatting, code actions, applyEdit) ── */

/* One text edit. Positions are LSP positions: 0-based line and UTF-16
   code-unit column. new_text is heap-allocated. */
typedef struct {
    char  uri[LSP_MAX_URI];
    int   start_line, start_col;
    int   end_line, end_col;
    char *new_text;
} LSPTextEdit;

typedef struct {
    LSPTextEdit *edits;
    int          count, cap;
    bool         unsupported;   /* had file create/rename/delete operations */
} LSPWorkspaceEdit;

void lsp_workspace_edit_free(LSPWorkspaceEdit *we);
/* Distinct URIs touched, in first-seen order; returns how many (<= max). */
int  lsp_workspace_edit_files(const LSPWorkspaceEdit *we, const char **out, int max);

/* ── Signature help ─────────────────────────────────────────── */

typedef struct {
    char label[512];
    int  param_start, param_end;   /* byte range of the active parameter, -1 if none */
    int  signature_count, active_signature;
    char doc[512];
    bool valid;
} LSPSignatureHelp;

/* ── Code actions ───────────────────────────────────────────── */

#define LSP_MAX_CODE_ACTIONS 32

typedef struct {
    char             title[160];
    char             kind[64];
    bool             preferred;
    LSPWorkspaceEdit edit;
    char            *command_json;   /* Command object to execute, or NULL */
} LSPCodeAction;

/* ── Document symbols ───────────────────────────────────────── */

#define LSP_MAX_SYMBOLS 512

typedef struct {
    char name[128];
    char detail[96];
    int  kind;          /* LSP SymbolKind */
    int  line, col;     /* selection start (UTF-16 column) */
    int  depth;         /* nesting level for hierarchical results */
} LSPSymbol;

/* ── Workspace symbols (palette '#') ────────────────────────── */

#define LSP_MAX_WSYMBOLS 200

typedef struct {
    char name[128];
    char container[96];
    char uri[LSP_MAX_URI];
    int  kind;
    int  line, col;     /* start (UTF-16 column); 0,0 if the server sent no range */
} LSPWorkspaceSymbol;

/* ── Server capabilities (from the initialize result) ───────── */

typedef struct {
    bool rename, formatting, signature_help, code_actions, document_symbols;
    bool workspace_symbols;
    char signature_triggers[16];   /* e.g. "(," */
} LSPServerCaps;

/* ── Pending response types ─────────────────────────────────── */

typedef enum {
    LSP_RESP_NONE,
    LSP_RESP_COMPLETION,
    LSP_RESP_HOVER,
    LSP_RESP_DEFINITION,
    LSP_RESP_REFERENCES,
    LSP_RESP_INITIALIZE,
    LSP_RESP_RENAME,
    LSP_RESP_FORMATTING,
    LSP_RESP_SIGNATURE,
    LSP_RESP_CODE_ACTIONS,
    LSP_RESP_SYMBOLS,
    LSP_RESP_WORKSPACE_SYMBOLS,
    LSP_RESP_EXECUTE,
    LSP_RESP_SHUTDOWN
} LSPResponseType;

/* Diagnostics are kept per document so switching tabs, or a server that
   publishes for several files, never shows another file's problems. */
typedef struct {
    char           uri[LSP_MAX_URI];
    LSPDiagnostic *items;
    char         **raw;     /* original JSON of each diagnostic (for code actions) */
    int            count;
} LSPDiagSet;

#define LSP_MAX_DIAG_FILES 64

typedef struct {
    int             id;
    LSPResponseType type;
} LSPPendingRequest;

#define LSP_MAX_PENDING 32
#define LSP_MAX_FRAME_SIZE (16 * 1024 * 1024)
#define LSP_MAX_HEADER_SIZE 8192

/* ── LSP Client ─────────────────────────────────────────────── */

typedef struct LSPClient {
    pid_t  child_pid;
    int    stdin_fd;     /* write requests to server */
    int    stdout_fd;    /* read responses from server */

    int    next_id;
    bool   initialized;
    bool   running;

    char   server_name[64];
    char   root_uri[LSP_MAX_URI];

    /* Pending requests */
    LSPPendingRequest pending[LSP_MAX_PENDING];
    int               pending_count;

    /* Read buffer for partial messages */
    char  *read_buf;
    int    read_len;
    int    read_cap;

    /* Last results (polled by main loop) */
    LSPCompletionItem  completions[LSP_MAX_COMPLETIONS];
    int                completion_count;
    bool               completion_ready;

    LSPDiagnostic      diagnostics[LSP_MAX_DIAGNOSTICS];
    int                diagnostic_count;
    bool               diagnostics_ready;

    LSPHoverResult     hover;
    bool               hover_ready;

    LSPDefinitionResult definition;
    bool                definition_ready;

    LSPReferencesResult references;
    bool                references_ready;

    LSPServerCaps       caps;

    /* Per-document diagnostics; diagnostics_uri names the last publish. */
    LSPDiagSet          diag_sets[LSP_MAX_DIAG_FILES];
    int                 diag_set_count;
    char                diagnostics_uri[LSP_MAX_URI];
    unsigned            diag_generation;   /* bumps on every publish */

    LSPWorkspaceEdit    rename_edit;
    bool                rename_ready;

    LSPWorkspaceEdit    format_edit;
    char                format_uri[LSP_MAX_URI];
    bool                format_ready;

    LSPSignatureHelp    signature;
    bool                signature_ready;

    LSPCodeAction       actions[LSP_MAX_CODE_ACTIONS];
    int                 action_count;
    bool                actions_ready;

    LSPSymbol           symbols[LSP_MAX_SYMBOLS];
    int                 symbol_count;
    bool                symbols_ready;

    /* Workspace symbols: only the reply to the newest request is kept */
    LSPWorkspaceSymbol *wsymbols;          /* LSP_MAX_WSYMBOLS, allocated on first use */
    int                 wsymbol_count;
    int                 wsymbols_request;  /* id of the newest request */
    bool                wsymbols_ready;

    /* workspace/applyEdit request from the server: apply, then answer with
       lsp_reply_apply_edit(). */
    LSPWorkspaceEdit    apply_edit;
    char                apply_edit_label[128];
    char                apply_edit_id[64];   /* raw JSON id to echo */
    bool                apply_edit_ready;

    /* Last error response (e.g. "cannot rename this symbol") */
    char                last_error[256];
    bool                error_ready;
} LSPClient;

/* ── Public API ─────────────────────────────────────────────── */

/* Start an LSP server process. Returns NULL on failure. */
LSPClient *lsp_start(const char *server_cmd, const char *root_path);

/* Stop the LSP server */
void lsp_stop(LSPClient *c);

/* Send notifications */
void lsp_send_did_open(LSPClient *c, const char *uri,
                       const char *language_id, const char *text);
void lsp_send_did_change(LSPClient *c, const char *uri,
                         const char *full_text);
void lsp_send_did_close(LSPClient *c, const char *uri);

/* Send requests (responses come via lsp_poll) */
void lsp_request_completion(LSPClient *c, const char *uri,
                            int line, int col);
void lsp_request_hover(LSPClient *c, const char *uri,
                       int line, int col);
void lsp_request_definition(LSPClient *c, const char *uri,
                            int line, int col);
void lsp_request_references(LSPClient *c, const char *uri,
                            int line, int col);

/* Rename the symbol at (line, col) to new_name -> rename_edit / rename_ready */
void lsp_request_rename(LSPClient *c, const char *uri, int line, int col,
                        const char *new_name);
/* Whole-document formatting -> format_edit / format_ready */
void lsp_request_formatting(LSPClient *c, const char *uri, int tab_size,
                            bool insert_spaces);
/* Signature help at (line, col) -> signature / signature_ready */
void lsp_request_signature_help(LSPClient *c, const char *uri, int line, int col);
/* Code actions for a range, passing the diagnostics that overlap it */
void lsp_request_code_actions(LSPClient *c, const char *uri, int start_line,
                              int start_col, int end_line, int end_col);
/* Document outline -> symbols / symbols_ready */
void lsp_request_document_symbols(LSPClient *c, const char *uri);
/* Symbols in the whole project matching `query` -> wsymbols / wsymbols_ready */
void lsp_request_workspace_symbols(LSPClient *c, const char *query);
/* Run a code action's command (workspace/executeCommand). */
void lsp_execute_command(LSPClient *c, const char *command_json);
/* Answer the pending workspace/applyEdit request. */
void lsp_reply_apply_edit(LSPClient *c, bool applied, const char *reason);
void lsp_send_did_save(LSPClient *c, const char *uri);

/* Diagnostics stored for a document (NULL/0 when none). */
const LSPDiagnostic *lsp_diagnostics_for(const LSPClient *c, const char *uri, int *count);

/* file:// URI -> path, with %XX decoding. Returns false for other schemes. */
bool lsp_uri_to_path(const char *uri, char *path, size_t path_sz);

/* Non-blocking poll: read and parse any available responses.
   Sets completion_ready / hover_ready / etc. flags. */
void lsp_poll(LSPClient *c);

/* Auto-detect a language server for a file extension.
   Returns server command or NULL. */
const char *lsp_detect_server(const char *filepath);

/* Convert a file path to a file:// URI */
void lsp_path_to_uri(const char *path, char *uri, size_t uri_sz);

/* Get language ID from file extension */
const char *lsp_language_id(const char *filepath);

#endif
