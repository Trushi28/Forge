#include "forgescript.h"
#include "compat.h"
#include "plugin.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>

/* Forward declaration — defined in plugin.c */
extern void forge_notify(const char *message);

static void fs_copy(char *dst, size_t dstsz, const char *src) {
    if (!dst || dstsz == 0) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= dstsz) n = dstsz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* ══════════════════════════════════════════════════════════════
   ForgeScript — Lexer, Parser, Compiler, and VM

   ~1000 lines of C implementing a tiny scripting language for
   editor plugins. Scripts define event handlers (on save, on
   keypress, etc.) that are compiled to bytecode and executed
   in a sandboxed stack VM.
   ══════════════════════════════════════════════════════════════ */

/* ── Lexer ─────────────────────────────────────────────────── */

typedef struct {
    const char *src;
    int         pos;
    int         len;
    int         line;
} FSLexer;

static void lexer_init(FSLexer *lex, const char *src) {
    lex->src = src;
    lex->pos = 0;
    lex->len = (int)strlen(src);
    lex->line = 1;
}

static void skip_whitespace(FSLexer *lex) {
    while (lex->pos < lex->len) {
        char c = lex->src[lex->pos];
        if (c == '\n') { lex->line++; lex->pos++; }
        else if (c == ' ' || c == '\t' || c == '\r') { lex->pos++; }
        else if (c == '/' && lex->pos + 1 < lex->len &&
                 lex->src[lex->pos + 1] == '/') {
            /* Line comment */
            while (lex->pos < lex->len && lex->src[lex->pos] != '\n')
                lex->pos++;
        }
        else break;
    }
}

static FSToken next_token(FSLexer *lex) {
    FSToken tok = { .type = FS_TOK_EOF, .value = "", .line = lex->line };

    skip_whitespace(lex);
    if (lex->pos >= lex->len) return tok;

    char c = lex->src[lex->pos];
    tok.line = lex->line;

    /* Single-char tokens */
    switch (c) {
        case '{': tok.type = FS_TOK_LBRACE;  tok.value[0] = c; tok.value[1] = 0; lex->pos++; return tok;
        case '}': tok.type = FS_TOK_RBRACE;  tok.value[0] = c; tok.value[1] = 0; lex->pos++; return tok;
        case '(': tok.type = FS_TOK_LPAREN;  tok.value[0] = c; tok.value[1] = 0; lex->pos++; return tok;
        case ')': tok.type = FS_TOK_RPAREN;  tok.value[0] = c; tok.value[1] = 0; lex->pos++; return tok;
        case '.': tok.type = FS_TOK_DOT;     tok.value[0] = c; tok.value[1] = 0; lex->pos++; return tok;
        case '+': tok.type = FS_TOK_PLUS;    tok.value[0] = c; tok.value[1] = 0; lex->pos++; return tok;
        case '=': tok.type = FS_TOK_EQUALS;  tok.value[0] = c; tok.value[1] = 0; lex->pos++; return tok;
    }

    /* String literal */
    if (c == '"') {
        tok.type = FS_TOK_STRING;
        lex->pos++;  /* skip opening quote */
        int vi = 0;
        while (lex->pos < lex->len && lex->src[lex->pos] != '"' &&
               vi < (int)sizeof(tok.value) - 1) {
            if (lex->src[lex->pos] == '\\' && lex->pos + 1 < lex->len) {
                lex->pos++;
                switch (lex->src[lex->pos]) {
                    case 'n':  tok.value[vi++] = '\n'; break;
                    case 't':  tok.value[vi++] = '\t'; break;
                    case '\\': tok.value[vi++] = '\\'; break;
                    case '"':  tok.value[vi++] = '"';  break;
                    default:   tok.value[vi++] = lex->src[lex->pos]; break;
                }
            } else {
                tok.value[vi++] = lex->src[lex->pos];
            }
            lex->pos++;
        }
        tok.value[vi] = '\0';
        if (lex->pos < lex->len) lex->pos++;  /* skip closing quote */
        return tok;
    }

    /* Number */
    if (isdigit((unsigned char)c)) {
        tok.type = FS_TOK_NUMBER;
        int vi = 0;
        while (lex->pos < lex->len && isdigit((unsigned char)lex->src[lex->pos])
               && vi < (int)sizeof(tok.value) - 1) {
            tok.value[vi++] = lex->src[lex->pos++];
        }
        tok.value[vi] = '\0';
        return tok;
    }

    /* Identifier / keyword */
    if (isalpha((unsigned char)c) || c == '_' || c == '$') {
        int vi = 0;
        while (lex->pos < lex->len &&
               (isalnum((unsigned char)lex->src[lex->pos]) ||
                lex->src[lex->pos] == '_' || lex->src[lex->pos] == '+' ||
                lex->src[lex->pos] == '$') &&
               vi < (int)sizeof(tok.value) - 1) {
            tok.value[vi++] = lex->src[lex->pos++];
        }
        tok.value[vi] = '\0';

        /* Keyword matching */
        if (strcmp(tok.value, "on") == 0)         tok.type = FS_TOK_ON;
        else if (strcmp(tok.value, "save") == 0)   tok.type = FS_TOK_SAVE;
        else if (strcmp(tok.value, "open") == 0)   tok.type = FS_TOK_OPEN;
        else if (strcmp(tok.value, "close") == 0)  tok.type = FS_TOK_CLOSE;
        else if (strcmp(tok.value, "keypress") == 0) tok.type = FS_TOK_KEYPRESS;
        else if (strcmp(tok.value, "widget") == 0) tok.type = FS_TOK_WIDGET;
        else if (strcmp(tok.value, "command") == 0) tok.type = FS_TOK_COMMAND;
        else if (strcmp(tok.value, "in") == 0)     tok.type = FS_TOK_IN;
        else if (strcmp(tok.value, "run") == 0)    tok.type = FS_TOK_RUN;
        else if (strcmp(tok.value, "notify") == 0) tok.type = FS_TOK_NOTIFY;
        else if (strcmp(tok.value, "wrap") == 0)   tok.type = FS_TOK_WRAP;
        else if (strcmp(tok.value, "selection") == 0) tok.type = FS_TOK_SELECTION;
        else if (strcmp(tok.value, "with") == 0)   tok.type = FS_TOK_WITH;
        else if (strcmp(tok.value, "and") == 0)    tok.type = FS_TOK_AND;
        else if (strcmp(tok.value, "text") == 0)   tok.type = FS_TOK_TEXT;
        else if (strcmp(tok.value, "on_focus") == 0) tok.type = FS_TOK_ON_FOCUS;
        else if (strcmp(tok.value, "on_key") == 0) tok.type = FS_TOK_ON_KEY;
        else tok.type = FS_TOK_IDENT;
        return tok;
    }

    /* Unknown character */
    tok.type = FS_TOK_ERROR;
    tok.value[0] = c;
    tok.value[1] = '\0';
    lex->pos++;
    return tok;
}

/* ── Compiler ──────────────────────────────────────────────── */

typedef struct {
    FSLexer  *lex;
    FSScript *sc;
    char     *err;        /* ForgeScriptVM.last_error */
    size_t    err_cap;
    bool      in_widget;  /* 'text' is only meaningful inside a widget */
} FSCompiler;

static bool compile_error(FSCompiler *c, int line, const char *fmt, const char *arg) {
    if (c->err && c->err[0] == '\0') {
        const char *base = strrchr(c->sc->filepath, '/');
        char msg[160];
        snprintf(msg, sizeof(msg), fmt, arg ? arg : "");
        snprintf(c->err, c->err_cap, "%s:%d: %s",
                 base ? base + 1 : c->sc->filepath, line, msg);
    }
    return false;
}

static int add_constant(FSScript *sc, const char *str) {
    for (int i = 0; i < sc->const_count; i++) {
        if (strcmp(sc->constants[i], str) == 0)
            return i;
    }
    if (sc->const_count >= FS_MAX_CONSTANTS) return -1;
    fs_copy(sc->constants[sc->const_count], sizeof(sc->constants[0]), str);
    return sc->const_count++;
}

static bool emit(FSCompiler *c, FSOpCode op, int arg, int line) {
    FSScript *sc = c->sc;
    if (arg < 0) return compile_error(c, line, "too many constants%s", "");
    if (sc->code_len >= FS_MAX_BYTECODE)
        return compile_error(c, line, "script is too long%s", "");
    sc->code[sc->code_len].op = op;
    sc->code[sc->code_len].arg = arg;
    sc->code_len++;
    return true;
}

/* Names a script can read from the editor. */
static bool context_name(const char *name) {
    static const char *const names[] = {"line", "word", "language", "cursor",
                                        "lineno", NULL};
    for (int i = 0; names[i]; i++)
        if (strcmp(name, names[i]) == 0) return true;
    return false;
}

static bool compile_value(FSCompiler *c, FSToken tok) {
    switch (tok.type) {
        case FS_TOK_STRING:
        case FS_TOK_NUMBER:
            return emit(c, FS_OP_PUSH_STR, add_constant(c->sc, tok.value), tok.line);
        case FS_TOK_IDENT:
            if (strcmp(tok.value, "file") == 0 || strcmp(tok.value, "$file") == 0)
                return emit(c, FS_OP_GET_FILE, 0, tok.line);
            if (context_name(tok.value))
                return emit(c, FS_OP_GET_CTX, add_constant(c->sc, tok.value), tok.line);
            return emit(c, FS_OP_GET_VAR, add_constant(c->sc, tok.value), tok.line);
        case FS_TOK_SELECTION:
            return emit(c, FS_OP_GET_SELECTION, 0, tok.line);
        default:
            return compile_error(c, tok.line, "expected a value, found '%s'", tok.value);
    }
}

static FSToken peek_token(FSLexer *lex) {
    int pos = lex->pos, line = lex->line;
    FSToken tok = next_token(lex);
    lex->pos = pos;
    lex->line = line;
    return tok;
}

static bool compile_expression(FSCompiler *c) {
    if (!compile_value(c, next_token(c->lex))) return false;
    while (peek_token(c->lex).type == FS_TOK_PLUS) {
        (void)next_token(c->lex);
        FSToken rhs = next_token(c->lex);
        if (!compile_value(c, rhs) || !emit(c, FS_OP_CONCAT, 0, rhs.line)) return false;
    }
    return true;
}

static bool expect(FSCompiler *c, FSTokenType type, const char *what) {
    FSToken tok = next_token(c->lex);
    if (tok.type == type) return true;
    char msg[80];
    snprintf(msg, sizeof(msg), "expected %s, found '%%s'", what);
    return compile_error(c, tok.line, msg, tok.type == FS_TOK_EOF ? "end of file" : tok.value);
}

/* Parse and compile a handler body: { stmt stmt ... } */
static bool compile_body(FSCompiler *c) {
    if (!expect(c, FS_TOK_LBRACE, "'{'")) return false;
    for (;;) {
        FSToken tok = next_token(c->lex);
        if (tok.type == FS_TOK_RBRACE) break;
        if (tok.type == FS_TOK_EOF)
            return compile_error(c, tok.line, "missing '}'%s", "");
        FSOpCode op = FS_OP_NOP;
        switch (tok.type) {
            case FS_TOK_RUN:    op = FS_OP_CALL_RUN; break;
            case FS_TOK_NOTIFY: op = FS_OP_CALL_NOTIFY; break;
            case FS_TOK_OPEN:   op = FS_OP_CALL_OPEN; break;
            case FS_TOK_TEXT:
                if (!c->in_widget)
                    return compile_error(c, tok.line, "'text' is only allowed inside a widget%s", "");
                op = FS_OP_WIDGET_TEXT;
                break;
            case FS_TOK_WRAP:
                /* wrap selection with <expr> and <expr> */
                if (!expect(c, FS_TOK_SELECTION, "'selection'") ||
                    !expect(c, FS_TOK_WITH, "'with'") || !compile_expression(c) ||
                    !expect(c, FS_TOK_AND, "'and'") || !compile_expression(c) ||
                    !emit(c, FS_OP_CALL_WRAP, 0, tok.line))
                    return false;
                continue;
            case FS_TOK_IDENT:
                if (strcmp(tok.value, "insert") == 0) { op = FS_OP_CALL_INSERT; break; }
                if (strcmp(tok.value, "status") == 0) { op = FS_OP_CALL_STATUS; break; }
                if (strcmp(tok.value, "goto") == 0)   { op = FS_OP_CALL_GOTO; break; }
                if (strcmp(tok.value, "replace") == 0) {
                    /* replace selection with <expr>  |  replace <expr> */
                    if (peek_token(c->lex).type == FS_TOK_SELECTION) {
                        (void)next_token(c->lex);
                        if (!expect(c, FS_TOK_WITH, "'with'")) return false;
                    }
                    op = FS_OP_CALL_REPLACE;
                    break;
                }
                if (peek_token(c->lex).type == FS_TOK_EQUALS) {
                    (void)next_token(c->lex);
                    if (!compile_expression(c)) return false;
                    if (!emit(c, FS_OP_SET_VAR, add_constant(c->sc, tok.value), tok.line))
                        return false;
                    continue;
                }
                return compile_error(c, tok.line, "unknown statement '%s'", tok.value);
            default:
                return compile_error(c, tok.line, "unexpected '%s'", tok.value);
        }
        if (!compile_expression(c) || !emit(c, op, 0, tok.line)) return false;
    }
    return emit(c, FS_OP_HALT, 0, c->lex->line);
}

/* Compile one script file into bytecode. */
static bool compile_script(FSScript *sc, const char *src, char *err, size_t err_cap) {
    FSLexer lex;
    lexer_init(&lex, src);
    FSCompiler c = {.lex = &lex, .sc = sc, .err = err, .err_cap = err_cap};

    sc->code_len = 0;
    sc->const_count = 0;
    sc->handler_count = 0;
    sc->var_count = 0;

    for (;;) {
        FSToken tok = next_token(&lex);
        if (tok.type == FS_TOK_EOF) break;
        if (sc->handler_count >= FS_MAX_HANDLERS)
            return compile_error(&c, tok.line, "more than 16 blocks in one script%s", "");
        FSHandler *h = &sc->handlers[sc->handler_count];
        memset(h, 0, sizeof(*h));
        c.in_widget = false;

        if (tok.type == FS_TOK_ON) {
            FSToken event = next_token(&lex);
            switch (event.type) {
                case FS_TOK_SAVE:  h->event = FS_EVENT_SAVE; break;
                case FS_TOK_OPEN:  h->event = FS_EVENT_OPEN; break;
                case FS_TOK_CLOSE: h->event = FS_EVENT_CLOSE; break;
                case FS_TOK_KEYPRESS: h->event = FS_EVENT_KEYPRESS; break;
                case FS_TOK_IDENT:
                    if (strcmp(event.value, "focus") == 0) { h->event = FS_EVENT_FOCUS; break; }
                    /* fallthrough */
                default:
                    return compile_error(&c, event.line,
                                         "unknown event '%s' (save, open, close, focus, keypress)",
                                         event.value);
            }
        } else if (tok.type == FS_TOK_ON_FOCUS) {
            h->event = FS_EVENT_FOCUS;
        } else if (tok.type == FS_TOK_ON_KEY) {
            h->event = FS_EVENT_KEY;
        } else if (tok.type == FS_TOK_COMMAND || tok.type == FS_TOK_WIDGET) {
            FSToken title = next_token(&lex);
            if (title.type != FS_TOK_STRING || !title.value[0])
                return compile_error(&c, title.line, "expected a quoted title, found '%s'",
                                     title.value);
            fs_copy(h->key_combo, sizeof(h->key_combo), title.value);
            h->event = tok.type == FS_TOK_COMMAND ? FS_EVENT_COMMAND : FS_EVENT_WIDGET;
            if (tok.type == FS_TOK_WIDGET) {
                c.in_widget = true;
                if (peek_token(&lex).type == FS_TOK_IN) {
                    (void)next_token(&lex);
                    FSToken where = next_token(&lex);
                    if (strcmp(where.value, "status") == 0) h->in_status = true;
                    else if (strcmp(where.value, "panel") != 0)
                        return compile_error(&c, where.line,
                                             "widgets go 'in panel' or 'in status', not '%s'",
                                             where.value);
                }
            }
        } else {
            return compile_error(&c, tok.line,
                                 "expected 'on', 'on_key', 'on_focus', 'command' or 'widget', found '%s'",
                                 tok.value);
        }

        if (h->event == FS_EVENT_KEYPRESS || h->event == FS_EVENT_KEY) {
            FSToken key = next_token(&lex);
            if (key.type != FS_TOK_IDENT && key.type != FS_TOK_STRING)
                return compile_error(&c, key.line, "expected a key such as Ctrl+B, found '%s'",
                                     key.value);
            fs_copy(h->key_combo, sizeof(h->key_combo), key.value);
        }

        h->code_start = sc->code_len;
        if (!compile_body(&c)) return false;
        h->code_len = sc->code_len - h->code_start;
        sc->handler_count++;
    }
    return true;
}

/* ── VM execution ──────────────────────────────────────────── */

static const char *script_name(const FSScript *sc) {
    const char *base = strrchr(sc->filepath, '/');
    return base ? base + 1 : sc->filepath;
}

static void handler_owner(ForgeScriptVM *vm, char *out, size_t cap) {
    snprintf(out, cap, "script:%s#%d",
             script_name(&vm->scripts[vm->current_script]), vm->current_handler);
}

static bool pop(FSScript *sc, char **value) {
    if (sc->sp <= 0) return false;
    *value = sc->stack[--sc->sp];
    return true;
}

static void vm_exec(ForgeScriptVM *vm, FSScript *sc, int start, int len) {
    sc->sp = 0;
    char *v = NULL;
    const FSHost *host = &vm->host;

    for (int ip = start; ip < start + len && ip < sc->code_len; ip++) {
        FSInstruction *inst = &sc->code[ip];

        switch (inst->op) {
            case FS_OP_PUSH_STR:
                if (sc->sp < FS_MAX_STACK)
                    fs_copy(sc->stack[sc->sp++], sizeof(sc->stack[0]),
                            sc->constants[inst->arg]);
                break;

            case FS_OP_PUSH_NUM:
                if (sc->sp < FS_MAX_STACK) {
                    snprintf(sc->stack[sc->sp], sizeof(sc->stack[0]), "%d", inst->arg);
                    sc->sp++;
                }
                break;

            case FS_OP_CALL_RUN:
                if (pop(sc, &v)) {
                    if (vm->allow_shell)
                        plugin_run_hook(v, vm->current_filepath[0] ? vm->current_filepath : NULL);
                    else
                        forge_notify("ForgeScript shell permission is disabled");
                }
                break;

            case FS_OP_CALL_NOTIFY:
                if (pop(sc, &v)) forge_notify(v);
                break;

            case FS_OP_CALL_INSERT:
                if (pop(sc, &v) && v[0] && host->insert) host->insert(host->ctx, v);
                break;

            case FS_OP_CALL_REPLACE:
                if (pop(sc, &v) && host->replace_selection)
                    host->replace_selection(host->ctx, v);
                break;

            case FS_OP_CALL_STATUS:
                if (pop(sc, &v) && host->set_status) {
                    char owner[160];
                    handler_owner(vm, owner, sizeof(owner));
                    host->set_status(host->ctx, owner, v);
                }
                break;

            case FS_OP_CALL_OPEN:
                if (pop(sc, &v) && host->open_file && !host->open_file(host->ctx, v)) {
                    char msg[300];
                    snprintf(msg, sizeof(msg), "%s: cannot open %s",
                             script_name(sc), v);
                    forge_notify(msg);
                }
                break;

            case FS_OP_CALL_GOTO:
                if (pop(sc, &v) && host->goto_line) {
                    long line = strtol(v, NULL, 10);
                    if (line >= 1 && line <= 100000000) host->goto_line(host->ctx, (int)line);
                }
                break;

            case FS_OP_WIDGET_TEXT:
                if (pop(sc, &v) && vm->widget_count < FS_WIDGET_LINES) {
                    /* one widget line per text line */
                    char *p = v;
                    while (p && vm->widget_count < FS_WIDGET_LINES) {
                        char *nl = strchr(p, '\n');
                        size_t n = nl ? (size_t)(nl - p) : strlen(p);
                        if (n >= FS_WIDGET_LINE) n = FS_WIDGET_LINE - 1;
                        char *row = vm->widget_lines[vm->widget_count++];
                        memcpy(row, p, n);
                        row[n] = '\0';
                        for (char *q = row; *q; q++)
                            if ((unsigned char)*q < 0x20 || (unsigned char)*q == 0x7f) *q = ' ';
                        p = nl ? nl + 1 : NULL;
                    }
                }
                break;

            case FS_OP_CALL_WRAP:
                /* Pop suffix, then prefix */
                if (sc->sp >= 2) {
                    sc->sp -= 2;
                    if (vm->wrap_selection && vm->current_selection[0])
                        vm->wrap_selection(vm->wrap_selection_ctx,
                                           sc->stack[sc->sp], sc->stack[sc->sp + 1]);
                }
                break;

            case FS_OP_CONCAT:
                if (sc->sp >= 2) {
                    sc->sp--;
                    char tmp[256];
                    snprintf(tmp, sizeof(tmp), "%s%s", sc->stack[sc->sp - 1], sc->stack[sc->sp]);
                    fs_copy(sc->stack[sc->sp - 1], sizeof(sc->stack[0]), tmp);
                }
                break;

            case FS_OP_SET_VAR:
                if (pop(sc, &v)) {
                    const char *name = sc->constants[inst->arg];
                    int vi = -1;
                    for (int i = 0; i < sc->var_count; i++)
                        if (strcmp(sc->var_names[i], name) == 0) { vi = i; break; }
                    if (vi < 0 && sc->var_count < FS_MAX_VARS) {
                        vi = sc->var_count++;
                        fs_copy(sc->var_names[vi], sizeof(sc->var_names[0]), name);
                    }
                    if (vi >= 0) fs_copy(sc->var_values[vi], sizeof(sc->var_values[0]), v);
                }
                break;

            case FS_OP_GET_VAR:
                if (sc->sp < FS_MAX_STACK) {
                    const char *name = sc->constants[inst->arg];
                    sc->stack[sc->sp][0] = '\0';
                    for (int i = 0; i < sc->var_count; i++)
                        if (strcmp(sc->var_names[i], name) == 0) {
                            fs_copy(sc->stack[sc->sp], sizeof(sc->stack[0]), sc->var_values[i]);
                            break;
                        }
                    sc->sp++;
                }
                break;

            case FS_OP_GET_CTX:
                if (sc->sp < FS_MAX_STACK) {
                    sc->stack[sc->sp][0] = '\0';
                    if (host->read)
                        (void)host->read(host->ctx, sc->constants[inst->arg],
                                         sc->stack[sc->sp], sizeof(sc->stack[0]));
                    sc->sp++;
                }
                break;

            case FS_OP_GET_FILE:
                if (sc->sp < FS_MAX_STACK)
                    fs_copy(sc->stack[sc->sp++], sizeof(sc->stack[0]), vm->current_filepath);
                break;

            case FS_OP_GET_SELECTION:
                if (sc->sp < FS_MAX_STACK)
                    fs_copy(sc->stack[sc->sp++], sizeof(sc->stack[0]), vm->current_selection);
                break;

            case FS_OP_HALT:
                return;

            case FS_OP_NOP:
                break;
        }
    }
}

static void run_handler(ForgeScriptVM *vm, int script, int handler) {
    FSScript *sc = &vm->scripts[script];
    FSHandler *h = &sc->handlers[handler];
    vm->current_script = script;
    vm->current_handler = handler;
    vm->widget_count = 0;
    vm_exec(vm, sc, h->code_start, h->code_len);
    vm->executed_handlers++;
    if (h->event == FS_EVENT_WIDGET && vm->host.widget) {
        char owner[160];
        handler_owner(vm, owner, sizeof(owner));
        vm->host.widget(vm->host.ctx, owner, h->key_combo,
                        (const char (*)[FS_WIDGET_LINE])vm->widget_lines,
                        vm->widget_count, h->in_status);
    }
}

/* ── Public API ────────────────────────────────────────────── */

void fs_vm_init(ForgeScriptVM *vm) {
    memset(vm, 0, sizeof(*vm));
    vm->initialized = true;
}

void fs_vm_set_shell_enabled(ForgeScriptVM *vm, bool enabled) {
    if (vm) vm->allow_shell = enabled;
}

void fs_vm_set_wrap_callback(ForgeScriptVM *vm,
                             void (*callback)(void *, const char *, const char *),
                             void *ctx) {
    if (!vm) return;
    vm->wrap_selection = callback;
    vm->wrap_selection_ctx = ctx;
}

void fs_vm_free(ForgeScriptVM *vm) {
    vm->script_count = 0;
    vm->initialized = false;
}

void fs_vm_set_context(ForgeScriptVM *vm, const char *filepath,
                       const char *selection) {
    if (!vm) return;
    fs_copy(vm->current_filepath, sizeof(vm->current_filepath), filepath);
    fs_copy(vm->current_selection, sizeof(vm->current_selection), selection);
}

bool fs_vm_load_script(ForgeScriptVM *vm, const char *path) {
    if (!vm || !vm->initialized || !path) return false;
    /* Loading a directory again only picks up new files; a slot whose file
       was deleted is reused when it comes back. */
    int slot = vm->script_count;
    for (int i = 0; i < vm->script_count; i++) {
        if (strcmp(vm->scripts[i].filepath, path) != 0) continue;
        if (vm->scripts[i].loaded) return true;
        slot = i;
        break;
    }
    if (slot >= FS_MAX_SCRIPTS) return false;

    /* Read file */
    FILE *f = fopen(path, "r");
    if (!f) return false;

    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);

    if (sz <= 0 || sz > 64 * 1024) {
        fclose(f);
        return false;
    }

    char *src = malloc((size_t)sz + 1);
    size_t got = fread(src, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) {
        free(src);
        vm->failed_loads++;
        return false;
    }
    src[got] = '\0';

    /* Compile */
    FSScript *sc = &vm->scripts[slot];
    memset(sc, 0, sizeof(*sc));
    fs_copy(sc->filepath, sizeof(sc->filepath), path);

    struct stat st;
    if (stat(path, &st) == 0) {
        sc->mtime = st.st_mtime;
        sc->mtime_ns = FORGE_ST_MTIM(st).tv_nsec;
    }

    vm->last_error[0] = '\0';
    if (!compile_script(sc, src, vm->last_error, sizeof(vm->last_error))) {
        free(src);
        vm->failed_loads++;
        return false;
    }

    sc->loaded = true;
    if (slot == vm->script_count) vm->script_count++;
    free(src);
    return true;
}

int fs_vm_load_dir(ForgeScriptVM *vm, const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return 0;

    int loaded = 0;
    struct dirent *entry;

    while ((entry = readdir(d)) != NULL) {
        const char *dot = strrchr(entry->d_name, '.');
        if (!dot || strcmp(dot, ".fs") != 0) continue;

        char full_path[1024];
        snprintf(full_path, sizeof(full_path), "%s/%s", dir, entry->d_name);

        if (fs_vm_load_script(vm, full_path))
            loaded++;
    }

    closedir(d);
    return loaded;
}

int fs_vm_hot_reload(ForgeScriptVM *vm) {
    if (!vm || !vm->initialized) return 0;

    int reloaded = 0;
    for (int i = 0; i < vm->script_count; i++) {
        FSScript *sc = &vm->scripts[i];
        if (!sc->loaded) continue;

        struct stat st;
        if (stat(sc->filepath, &st) != 0) {     /* deleted: unload */
            sc->loaded = false;
            sc->handler_count = 0;
            reloaded++;
            continue;
        }
        if (st.st_mtime == sc->mtime && FORGE_ST_MTIM(st).tv_nsec == sc->mtime_ns) continue;

        /* File changed — reload */
        char path[512];
        fs_copy(path, sizeof(path), sc->filepath);

        FILE *f = fopen(path, "r");
        if (!f) continue;

        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        rewind(f);
        if (sz <= 0 || sz > 64 * 1024) {
            fclose(f);
            continue;
        }

        char *src = malloc((size_t)sz + 1);
        if (!src) {
            fclose(f);
            continue;
        }
        size_t got = fread(src, 1, (size_t)sz, f);
        fclose(f);
        if (got != (size_t)sz) {
            free(src);
            continue;
        }
        src[got] = '\0';

        memset(sc, 0, sizeof(*sc));
        fs_copy(sc->filepath, sizeof(sc->filepath), path);
        sc->mtime = st.st_mtime;
        sc->mtime_ns = FORGE_ST_MTIM(st).tv_nsec;

        vm->last_error[0] = '\0';
        if (compile_script(sc, src, vm->last_error, sizeof(vm->last_error))) {
            sc->loaded = true;
            reloaded++;
        } else {
            vm->failed_loads++;
            /* keep the path so a fixed file is picked up again */
            sc->handler_count = 0;
            sc->code_len = 0;
            sc->loaded = true;
        }
        free(src);
    }

    return reloaded;
}

void fs_vm_set_host(ForgeScriptVM *vm, const FSHost *host) {
    if (vm && host) vm->host = *host;
}

void fs_vm_refresh_widgets(ForgeScriptVM *vm) {
    if (!vm || !vm->initialized) return;
    for (int i = 0; i < vm->script_count; i++) {
        FSScript *sc = &vm->scripts[i];
        if (!sc->loaded) continue;
        for (int j = 0; j < sc->handler_count; j++)
            if (sc->handlers[j].event == FS_EVENT_WIDGET) run_handler(vm, i, j);
    }
}

void fs_vm_fire_event(ForgeScriptVM *vm, FSEventType event,
                      const char *filepath) {
    if (!vm || !vm->initialized) return;
    fs_vm_set_context(vm, filepath, NULL);

    for (int i = 0; i < vm->script_count; i++) {
        FSScript *sc = &vm->scripts[i];
        if (!sc->loaded) continue;
        for (int j = 0; j < sc->handler_count; j++)
            if (sc->handlers[j].event == event) run_handler(vm, i, j);
    }
    fs_vm_refresh_widgets(vm);
}

static bool fire_key_handlers(ForgeScriptVM *vm, FSEventType event, const char *key_combo) {
    if (!vm || !vm->initialized || !key_combo) return false;
    bool handled = false;
    for (int i = 0; i < vm->script_count; i++) {
        FSScript *sc = &vm->scripts[i];
        if (!sc->loaded) continue;
        for (int j = 0; j < sc->handler_count; j++) {
            if (sc->handlers[j].event == event &&
                strcmp(sc->handlers[j].key_combo, key_combo) == 0) {
                run_handler(vm, i, j);
                handled = true;
            }
        }
    }
    return handled;
}

bool fs_vm_fire_keypress(ForgeScriptVM *vm, const char *key_combo) {
    return fire_key_handlers(vm, FS_EVENT_KEYPRESS, key_combo);
}

bool fs_vm_fire_key(ForgeScriptVM *vm, const char *key_combo) {
    return fire_key_handlers(vm, FS_EVENT_KEY, key_combo);
}

/* Commands are numbered across all scripts in load order. */
static bool find_command(const ForgeScriptVM *vm, int index, int *script, int *handler) {
    int n = 0;
    for (int i = 0; vm && i < vm->script_count; i++) {
        const FSScript *sc = &vm->scripts[i];
        if (!sc->loaded) continue;
        for (int j = 0; j < sc->handler_count; j++) {
            if (sc->handlers[j].event != FS_EVENT_COMMAND) continue;
            if (n++ == index) {
                if (script) *script = i;
                if (handler) *handler = j;
                return true;
            }
        }
    }
    return false;
}

int fs_vm_command_count(const ForgeScriptVM *vm) {
    int n = 0;
    while (find_command(vm, n, NULL, NULL)) n++;
    return n;
}

const char *fs_vm_command_title(const ForgeScriptVM *vm, int index) {
    int i, j;
    if (!find_command(vm, index, &i, &j)) return NULL;
    return vm->scripts[i].handlers[j].key_combo;
}

bool fs_vm_run_command(ForgeScriptVM *vm, int index) {
    int i, j;
    if (!vm || !vm->initialized || !find_command(vm, index, &i, &j)) return false;
    run_handler(vm, i, j);
    fs_vm_refresh_widgets(vm);
    return true;
}
