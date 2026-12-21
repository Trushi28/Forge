/* <unistd.h> for MSVC, which has none: the types and constants Forge uses.
   The functions are in <io.h>, <direct.h> and <process.h> under their POSIX
   names, or in core/win/posix.h. Only on an MSVC build's include path. */
#ifndef FORGE_MSVC_UNISTD_H
#define FORGE_MSVC_UNISTD_H
#include <direct.h>
#include <io.h>
#include <process.h>
#include <stdint.h>
#include <sys/types.h>

typedef intptr_t ssize_t;
typedef int pid_t;
typedef unsigned short mode_t;

#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

#define F_OK 0
#define W_OK 2
#define R_OK 4
#endif
