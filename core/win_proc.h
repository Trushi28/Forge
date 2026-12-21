#ifndef FORGE_WIN_PROC_H
#define FORGE_WIN_PROC_H
/* Starting programs on Windows, where there is no fork(). The result works
   with waitpid() and kill() from core/win/posix.h. */
#ifdef _WIN32
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#define WIN_SPAWN_DETACHED 1u    /* not tracked as a group; outlives a kill(-pid) */
#define WIN_SPAWN_CONSOLE  2u    /* share our console (command-line use), else none */

/* Start argv[0] (looked up like CreateProcess does, then on PATH via the
   shell's rules for .exe) with in/out/err as its standard handles: CRT fds,
   or -1 for NUL. env adds or replaces "NAME=VALUE" entries. Returns the pid,
   or -1 with errno set. */
pid_t win_spawn(const char *const argv[], const char *cwd, const char *const env[],
                int in_fd, int out_fd, int err_fd, unsigned flags);

/* The same through cmd.exe /c, for hooks and other shell commands. */
pid_t win_spawn_shell(const char *command, const char *cwd, const char *const env[],
                      int in_fd, int out_fd, int err_fd, unsigned flags);

/* Point XDG_CONFIG_HOME, XDG_CACHE_HOME, XDG_STATE_HOME and HOME at the
   Windows folders when they are not set. Call first in main(). */
void win_env_defaults(void);

/* The full path of a program on PATH ("cl" finds cl.exe); false if none. */
bool win_find_program(const char *name, char *out, size_t cap);

/* 1 if a read() on fd would not block, 0 if not, -1 at end of file. */
int win_fd_readable(int fd);

#endif
#endif
