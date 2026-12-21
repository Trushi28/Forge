/* <libgen.h> for MSVC: dirname() only. Forge never calls basename(), and
   uses that word as a variable and field name, so it is left alone. */
#ifndef FORGE_MSVC_LIBGEN_H
#define FORGE_MSVC_LIBGEN_H
#define dirname forge_win_dirname
#endif
