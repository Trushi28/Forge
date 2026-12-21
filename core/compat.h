#ifndef FORGE_COMPAT_H
#define FORGE_COMPAT_H
/* What differs between Linux and the other Unixes Forge builds on (macOS,
   the BSDs). Code outside this file asks FORGE_HAVE_* instead of naming an
   operating system.

   Build with -DFORGE_FORCE_PORTABLE on Linux to take the non-Linux paths
   anyway: `make portable-test` does, so they are tested on every run, not
   only on a Mac. */

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/stat.h>
#include <unistd.h>

/* printf-style format checking where the compiler has it (GCC, clang). */
#if defined(__GNUC__) || defined(__clang__)
#define FORGE_PRINTF(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define FORGE_PRINTF(fmt, args)
#endif

#if defined(__linux__) && !defined(FORGE_FORCE_PORTABLE)
#define FORGE_HAVE_INOTIFY 1      /* config hot reload without polling */
#define FORGE_HAVE_PIPE2 1
#define FORGE_HAVE_PROC_SELF 1    /* /proc/self/exe */
#define FORGE_HAVE_MSG_NOSIGNAL 1
#define FORGE_HAVE_SOCK_CLOEXEC 1
#endif

#if defined(_WIN32)
#include <time.h>
/* Windows' struct stat has whole seconds only. */
#define FORGE_ST_MTIM(st) ((struct timespec){(st).st_mtime, 0})
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <stdint.h>
/* struct stat spells the nanosecond times st_mtimespec on macOS. */
#define FORGE_ST_MTIM(st) ((st).st_mtimespec)
#endif
#if !defined(_WIN32) && !defined(__APPLE__)
#define FORGE_ST_MTIM(st) ((st).st_mtim)
#endif

/* An absolute path: "/x", and on Windows also "C:/x", "C:\\x" and "\\\\server". */
static inline bool forge_path_is_abs(const char *p) {
    if (!p || !p[0]) return false;
    if (p[0] == '/') return true;
#ifdef _WIN32
    if (p[0] == '\\') return true;
    if (((p[0] | 32) >= 'a' && (p[0] | 32) <= 'z') && p[1] == ':' && (p[2] == '/' || p[2] == '\\'))
        return true;
#endif
    return false;
}

/* pipe() with close-on-exec set on both ends. */
static inline int forge_pipe_cloexec(int fds[2]) {
#ifdef FORGE_HAVE_PIPE2
    return pipe2(fds, O_CLOEXEC);
#else
    if (pipe(fds) != 0) return -1;
    if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    return 0;
#endif
}

/* The running executable's path; false if the system cannot say. */
static inline bool forge_exe_path(char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
#if defined(FORGE_HAVE_PROC_SELF)
    ssize_t n = readlink("/proc/self/exe", out, cap - 1);
    if (n <= 0) return false;
    out[n] = '\0';
    return true;
#elif defined(_WIN32)
    char *self = NULL;
    if (_get_pgmptr(&self) != 0 || !self || strlen(self) >= cap) return false;
    snprintf(out, cap, "%s", self);
    for (char *p = out; *p; p++) if (*p == '\\') *p = '/';
    return true;
#elif defined(__APPLE__)
    uint32_t size = (uint32_t)cap;
    return _NSGetExecutablePath(out, &size) == 0;
#else
    return false;   /* callers fall back to FORGE_DIR, the current folder and $PATH */
#endif
}

#endif
