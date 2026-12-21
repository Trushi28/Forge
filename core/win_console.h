#ifndef FORGE_WIN_CONSOLE_H
#define FORGE_WIN_CONSOLE_H
/* The Windows console as a VT terminal; see win_console.c. */
#ifdef _WIN32
#include <stdbool.h>

bool win_console_raw(void);                 /* false if not a console, or one without VT sequences */
const char *win_console_error(void);        /* why win_console_raw() returned false */
void win_console_restore(void);
/* Up to n bytes of input; 0 after timeout_ms with nothing typed. */
int  win_console_read(void *out, int n, int timeout_ms);
bool win_console_input_ready(int timeout_ms);
bool win_console_size(int *rows, int *cols);
bool win_console_take_resize(void);         /* true once after each size change */

#endif
#endif
