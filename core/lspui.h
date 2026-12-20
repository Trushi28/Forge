#ifndef FORGE_LSPUI_H
#define FORGE_LSPUI_H

#include "layout.h"
#include "buffer.h"
#include "lsp.h"
#include "prompt.h"
#include <stdbool.h>
#include <stddef.h>

void render_references_panel(Rect rc);
void render_hover(void);
bool lsp_usable(const char *feature, bool supported);
int buffer_index_of(const Buffer *b);
int buffer_index_for_real_path(const char *path);
bool apply_workspace_edit(const LSPWorkspaceEdit *we, char *msg, size_t msg_cap);
void rename_finish(void);
void cmd_rename_symbol(void *ctx);
void rename_submit(const char *name);
void rename_preview(void);
void rename_confirm(PromptResult res);
bool lsp_try_format(void);
void code_action_chosen(int index, void *ctx);
void cmd_code_actions(void *ctx);
const char *symbol_kind_name(int kind);
void symbol_chosen(int index, void *ctx);
void palette_symbols_requested(void);
void cmd_goto_symbol(void *ctx);
/* Palette '#': search the project's symbols as you type (call every loop pass). */
void workspace_symbols_tick(void);
void cmd_goto_workspace_symbol(void *ctx);
void signature_hide(void);
void cmd_signature_help(void *ctx);
void signature_after_typing(int key);
void render_signature_popup(void);
void lsp_update_diagnostics(void);
void goto_diagnostic(int dir);
void cmd_next_problem(void *ctx);
void cmd_prev_problem(void *ctx);
void problems_refresh(bool force);
void problems_open_selected(void);
void cmd_toggle_problems(void *ctx);
bool handle_problems_key(int key);

void lsp_process_feature_results(void);   /* answers from the server, every loop */

#endif
