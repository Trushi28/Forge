/* posix.h: the POSIX pieces Forge uses, on top of MinGW-w64 and Win32.
 *
 * Force-included into every C file of a Windows build (-include in the
 * Makefile), so the editor's code keeps its POSIX spelling. It deliberately
 * does not include <windows.h>: that header defines macros (DELETE, IN, OUT,
 * KEY_*, ...) that collide with editor names. Win32 calls live in the
 * win_*.c files.
 *
 * What maps well is here: paths, environment, time, pipes, fds, waitpid()
 * and kill() over process handles, poll() over pipes and sockets. What does
 * not map (fork, termios) has real Windows code at the few places that use
 * it; see win_posix.c and win_console.c.
 *
 * Two compilers: MinGW-w64 (gcc) and MSVC (cl). MinGW's runtime has some
 * POSIX functions of its own that MSVC's lacks; win_posix.c implements
 * those as forge_win_*() for both, and an MSVC build calls them by their
 * POSIX names (the end of this file, and the headers in core/win/msvc/). */
#ifndef FORGE_WIN_POSIX_H
#define FORGE_WIN_POSIX_H
#ifdef _WIN32

#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Files and paths ─────────────────────────────────────────── */
#define mkdir(path, mode) _mkdir(path)
#define lstat stat                        /* no symlinks to tell apart */
#ifndef S_ISLNK
#define S_ISLNK(m) 0
#endif
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC _O_NOINHERIT
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0                     /* opening a folder fails; callers cope */
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0x4000                 /* accepted by fcntl() and ignored */
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0                      /* no symlinks to refuse */
#endif
#ifndef X_OK
#define X_OK 0                            /* Windows has no execute bit */
#endif
static inline int fsync(int fd) { return _commit(fd); }
static inline int fchmod(int fd, int mode) { (void)fd; (void)mode; return 0; }
static inline int symlink(const char *a, const char *b) { (void)a; (void)b; errno = ENOSYS; return -1; }
static inline ssize_t readlink(const char *p, char *b, size_t n) { (void)p; (void)b; (void)n; errno = EINVAL; return -1; }
char *realpath(const char *path, char *resolved);   /* NULL if it does not exist */
/* rename() that replaces an existing target, as POSIX does (the C runtime's
   refuses), and is flushed to disk before it returns: Forge saves by writing
   a temporary file and renaming it over the original. */
int forge_rename(const char *from, const char *to);
#define rename(from, to) forge_rename(from, to)
int mkstemps(char *tmpl, int suffix_len);

/* ── fcntl ──────────────────────────────────────────────────── */
#ifndef F_GETFD
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define FD_CLOEXEC 1
#endif
int fcntl(int fd, int cmd, ...);
/* A pipe whose ends are not inherited by child processes. */
static inline int pipe(int fds[2]) { return _pipe(fds, 65536, _O_BINARY | _O_NOINHERIT); }

/* ── Strings, environment, time ──────────────────────────────── */
int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);
ssize_t getline(char **line, size_t *cap, FILE *f);
char *strndup(const char *s, size_t n);
char *strcasestr(const char *hay, const char *needle);
void *memmem(const void *hay, size_t hlen, const void *needle, size_t nlen);
#ifndef localtime_r
struct tm *forge_localtime_r(const time_t *t, struct tm *out);
struct tm *forge_gmtime_r(const time_t *t, struct tm *out);
#define localtime_r forge_localtime_r
#define gmtime_r forge_gmtime_r
#endif

/* ── Users ──────────────────────────────────────────────────── */
typedef int forge_uid_t;
static inline forge_uid_t getuid(void) { return 0; }

/* ── Processes and signals ───────────────────────────────────── */
#ifndef SIGKILL
#define SIGKILL 9
#endif
#ifndef SIGHUP
#define SIGHUP 1
#endif
#ifndef SIGPIPE
#define SIGPIPE 13
#endif
#ifndef SIGWINCH
#define SIGWINCH 28
#endif
#ifndef SIGCHLD
#define SIGCHLD 17
#endif
typedef int sigset_t_forge;
struct sigaction {
    void (*sa_handler)(int);
    sigset_t_forge sa_mask;
    int sa_flags;
};
static inline int sigemptyset(sigset_t_forge *s) { *s = 0; return 0; }
static inline int sigaction(int sig, const struct sigaction *a, struct sigaction *old) {
    (void)sig; (void)a;
    if (old) memset(old, 0, sizeof(*old));
    return 0;                             /* SIGPIPE does not exist: nothing to do */
}
/* signal() for the signals Windows lacks is a no-op. */
static inline void (*forge_signal(int sig, void (*h)(int)))(int) {
    if (sig == SIGHUP || sig == SIGPIPE || sig == SIGWINCH || sig == SIGCHLD) return NULL;
    return signal(sig, h);
}
#define signal forge_signal

static inline pid_t setsid(void) { return 0; }
static inline int setpgid(pid_t a, pid_t b) { (void)a; (void)b; return 0; }
/* kill(pid) ends a process started through win_spawn(); kill(-pid) ends it
   and everything it started (its job object). Signal 0 tests it is alive. */
int kill(pid_t pid, int sig);

/* There is no fork(). The places users need (LSP, hooks, search, plugin
   build, forge-net, the registry) use win_spawn() instead; the rest, like
   the Bubblewrap sandbox, fail here and stay off. */
static inline pid_t fork(void) { errno = ENOSYS; return -1; }
#ifndef _SC_OPEN_MAX
#define _SC_OPEN_MAX 4
static inline long sysconf(int name) { (void)name; return 2048; }
#endif

/* ── What MinGW's runtime has and MSVC's does not ─────────────── */
int forge_win_clock_gettime(int clock_id, struct timespec *ts);   /* MONOTONIC, REALTIME */
int forge_win_nanosleep(const struct timespec *req, struct timespec *rem);
int forge_win_usleep(unsigned int usec);
int forge_win_mkstemp(char *tmpl);
char *forge_win_mkdtemp(char *tmpl);
char *forge_win_dirname(char *path);       /* POSIX dirname(): '/' or '\\', "C:" kept */
struct forge_win_dirent { char d_name[1024]; };
typedef struct forge_win_dir forge_win_DIR;
forge_win_DIR *forge_win_opendir(const char *path);
struct forge_win_dirent *forge_win_readdir(forge_win_DIR *dir);   /* "." and ".." too */
int forge_win_closedir(forge_win_DIR *dir);

#ifdef _MSC_VER
#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1
#endif
typedef int clockid_t;
#define clock_gettime forge_win_clock_gettime
#define nanosleep forge_win_nanosleep
#define usleep forge_win_usleep
#define mkstemp forge_win_mkstemp
#define mkdtemp forge_win_mkdtemp
#define strtok_r strtok_s                 /* same arguments */
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#define popen _popen
#define pclose _pclose
#endif

#ifdef __cplusplus
}
#endif

#endif /* _WIN32 */
#endif
