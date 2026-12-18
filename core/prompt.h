#ifndef FORGE_PROMPT_H
#define FORGE_PROMPT_H

#include "theme.h"
#include <stdbool.h>

/* A one-line modal bar drawn just above the status bar. It is either a
   choice prompt ("Save all / Discard / Cancel") answered with one key, or a
   text prompt ("Save as: ___") edited in place and confirmed with Enter. */

#define PROMPT_MAX_CHOICES 6
#define PROMPT_INPUT_MAX 1024

typedef enum {
    PROMPT_RESULT_NONE = 0,   /* key consumed, prompt still open        */
    PROMPT_RESULT_CHOICE,     /* a choice was picked: see prompt.choice */
    PROMPT_RESULT_SUBMIT,     /* text prompt confirmed: see prompt.input */
    PROMPT_RESULT_CANCEL,     /* Esc / Ctrl+C / Ctrl+G                    */
} PromptResult;

typedef struct {
    char key;                 /* lower-case accelerator, e.g. 's'      */
    char label[48];           /* "Save all"                             */
} PromptChoice;

typedef struct {
    bool active;
    bool text_mode;
    int  kind;                /* caller-defined meaning                */
    int  target;              /* caller-defined (e.g. buffer index)    */
    char message[512];
    PromptChoice choices[PROMPT_MAX_CHOICES];
    int  choice_count;
    char choice;              /* last picked accelerator               */
    char input[PROMPT_INPUT_MAX];
    int  input_len;           /* bytes                                  */
    int  cursor;              /* byte offset into input                 */
} Prompt;

void prompt_close(Prompt *p);

/* Shared single-line text editing (UTF-8, grapheme aware) used by the
   prompt and the find bar. */
#define FIELD_IGNORED 0   /* not an editing key                        */
#define FIELD_CHANGED 1   /* text changed                               */
#define FIELD_MOVED   2   /* consumed, only the cursor moved (or no-op) */
int prompt_edit_field(char *buf, int cap, int *len, int *cursor, int key);

/* choices: "s:Save all|d:Discard|c:Cancel" */
void prompt_open_choice(Prompt *p, int kind, int target, const char *message,
                        const char *choices);
void prompt_open_text(Prompt *p, int kind, int target, const char *label,
                      const char *initial);

PromptResult prompt_handle_key(Prompt *p, int key);

/* Draw at screen row `row` (1-based) across `width` columns. */
void prompt_render(const Prompt *p, const ForgeTheme *t, int row, int width);

#endif
