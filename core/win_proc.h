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

/* Put a process started elsewhere (the worker sandbox) under waitpid() and
   kill(): process and job are HANDLEs, and the table closes them. */
pid_t win_child_adopt(void *process, unsigned long pid, void *job);

/* The worker sandbox (win_sandbox.c): an AppContainer in a job object. */
bool win_sandbox_probe(char *err, size_t cap);
pid_t win_sandbox_spawn(const char *worker, int in_fd, int out_fd);
void win_sandbox_release(pid_t pid);

/* The full path of a program on PATH ("cl" finds cl.exe); false if none. */
bool win_find_program(const char *name, char *out, size_t cap);

/* Bytes written to a pipe and not read yet, asked through its read end
   (read_fd); -1 if the pipe cannot say. */
long win_pipe_queued(int read_fd);

/* 1 if a read() on fd would not block, 0 if not, -1 at end of file. */
int win_fd_readable(int fd);

#endif
#endif
