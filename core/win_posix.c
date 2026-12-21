/* win_posix.c: the Windows side of core/win/posix.h and core/win_proc.h.
   Built only for Windows (see the Makefile). */
#ifdef _WIN32
#include "win_proc.h"
#include <windows.h>
#include <ctype.h>
#include <poll.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <dlfcn.h>

/* Files open in binary mode, as on POSIX: text mode would turn \r\n into
   \n behind the code's back (sizes from ftell() stop matching what fread()
   returns) and write \r\n into files the user saved with \n. */
#ifdef _MSC_VER
/* MSVC has no constructor attribute: an entry in the C runtime's table of
   start-up functions does the same. /include keeps the linker from
   dropping it. */
static void binary_files(void) { _set_fmode(_O_BINARY); }
#pragma section(".CRT$XCU", read)
__declspec(allocate(".CRT$XCU")) void (*forge_win_binary_files)(void) = binary_files;
#pragma comment(linker, "/include:forge_win_binary_files")
#else
__attribute__((constructor)) static void binary_files(void) { _fmode = _O_BINARY; }
#endif

/* ── Paths ──────────────────────────────────────────────────── */

char *realpath(const char *path, char *resolved) {
    if (!path || !path[0]) { errno = ENOENT; return NULL; }
    char full[PATH_MAX];
    if (!_fullpath(full, path, sizeof(full))) { errno = ENAMETOOLONG; return NULL; }
    DWORD attr = GetFileAttributesA(full);
    if (attr == INVALID_FILE_ATTRIBUTES) { errno = ENOENT; return NULL; }
    /* One spelling for one file: forward slashes, no trailing slash. */
    for (char *p = full; *p; p++) if (*p == '\\') *p = '/';
    size_t n = strlen(full);
    while (n > 3 && full[n - 1] == '/') full[--n] = '\0';
    if (!resolved) return _strdup(full);
    memcpy(resolved, full, n + 1);
    return resolved;
}

#undef rename
int forge_rename(const char *from, const char *to) {
    if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 0;
    DWORD e = GetLastError();
    errno = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? ENOENT
          : e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION ? EACCES : EIO;
    return -1;
}

int mkstemps(char *tmpl, int suffix_len) {
    size_t len = strlen(tmpl);
    if (suffix_len < 0 || len < (size_t)suffix_len + 6) { errno = EINVAL; return -1; }
    char *x = tmpl + len - suffix_len - 6;
    static const char chars[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (int attempt = 0; attempt < 100; attempt++) {
        unsigned long long r = GetTickCount64() ^ ((unsigned long long)GetCurrentProcessId() << 20) ^
                               ((unsigned long long)attempt * 2654435761u) ^ (uintptr_t)tmpl;
        for (int i = 0; i < 6; i++) { x[i] = chars[r % 36]; r /= 36; r ^= (unsigned)rand(); }
        int fd = _open(tmpl, _O_RDWR | _O_CREAT | _O_EXCL | _O_BINARY | _O_NOINHERIT, 0600);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    return -1;
}

int forge_win_mkstemp(char *tmpl) { return mkstemps(tmpl, 0); }

char *forge_win_mkdtemp(char *tmpl) {
    size_t len = strlen(tmpl);
    if (len < 6 || strcmp(tmpl + len - 6, "XXXXXX") != 0) { errno = EINVAL; return NULL; }
    char *x = tmpl + len - 6;
    static const char chars[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (int attempt = 0; attempt < 100; attempt++) {
        unsigned long long r = GetTickCount64() ^ ((unsigned long long)GetCurrentProcessId() << 20) ^
                               ((unsigned long long)attempt * 2654435761u) ^ (uintptr_t)tmpl;
        for (int i = 0; i < 6; i++) { x[i] = chars[r % 36]; r /= 36; r ^= (unsigned)rand(); }
        if (_mkdir(tmpl) == 0) return tmpl;
        if (errno != EEXIST) return NULL;
    }
    return NULL;
}

/* POSIX dirname(), in place: "a/b/" -> "a", "/a" -> "/", "a" -> ".",
   "C:/a" -> "C:/", "C:a" -> "C:". Both slashes separate. */
char *forge_win_dirname(char *path) {
    static char dot[] = ".";
    if (!path || !path[0]) return dot;
    char *start = path;
    if (((path[0] | 32) >= 'a' && (path[0] | 32) <= 'z') && path[1] == ':') start = path + 2;
#define SEP(c) ((c) == '/' || (c) == '\\')
    char *end = path + strlen(path);
    while (end > start + 1 && SEP(end[-1])) end--;           /* trailing slashes */
    while (end > start && !SEP(end[-1])) end--;              /* the last name */
    if (end == start) {                                      /* no slash left */
        if (start == path) return dot;
        *start = '\0';                                       /* "C:a" -> "C:" */
        return path;
    }
    while (end > start + 1 && SEP(end[-1])) end--;           /* slashes before it */
    *end = '\0';
#undef SEP
    return path;
}

/* ── Clocks and sleeping ────────────────────────────────────── */

int forge_win_clock_gettime(int clock_id, struct timespec *ts) {
    if (!ts) { errno = EINVAL; return -1; }
    if (clock_id == 1) {                                     /* CLOCK_MONOTONIC */
        static LARGE_INTEGER freq;
        LARGE_INTEGER now;
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&now);
        ts->tv_sec = (time_t)(now.QuadPart / freq.QuadPart);
        ts->tv_nsec = (long)((now.QuadPart % freq.QuadPart) * 1000000000LL / freq.QuadPart);
        return 0;
    }
    if (clock_id == 0) {                                     /* CLOCK_REALTIME */
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        unsigned long long t = ((unsigned long long)ft.dwHighDateTime << 32 | ft.dwLowDateTime) -
                               116444736000000000ULL;        /* 1601 -> 1970, in 100 ns */
        ts->tv_sec = (time_t)(t / 10000000ULL);
        ts->tv_nsec = (long)(t % 10000000ULL) * 100;
        return 0;
    }
    errno = EINVAL;
    return -1;
}

int forge_win_nanosleep(const struct timespec *req, struct timespec *rem) {
    if (!req || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L || req->tv_sec < 0) {
        errno = EINVAL;
        return -1;
    }
    unsigned long long ms = (unsigned long long)req->tv_sec * 1000u +
                            (unsigned long long)(req->tv_nsec + 999999L) / 1000000L;
    while (ms > 0) {
        DWORD step = ms > 0x7fffffffULL ? 0x7fffffff : (DWORD)ms;
        Sleep(step);
        ms -= step;
    }
    if (rem) { rem->tv_sec = 0; rem->tv_nsec = 0; }
    return 0;
}

int forge_win_usleep(unsigned int usec) {
    Sleep((usec + 999u) / 1000u);
    return 0;
}

/* ── Folders ────────────────────────────────────────────────── */

struct forge_win_dir {
    HANDLE find;
    bool first;                  /* the entry FindFirstFile returned is unread */
    WIN32_FIND_DATAA data;
    struct forge_win_dirent entry;
};

forge_win_DIR *forge_win_opendir(const char *path) {
    if (!path || !path[0]) { errno = ENOENT; return NULL; }
    char pattern[MAX_PATH + 4];
    size_t n = strlen(path);
    if (n + 3 > sizeof pattern) { errno = ENAMETOOLONG; return NULL; }
    memcpy(pattern, path, n);
    if (path[n - 1] != '/' && path[n - 1] != '\\') pattern[n++] = '/';
    pattern[n++] = '*';
    pattern[n] = '\0';
    forge_win_DIR *d = calloc(1, sizeof *d);
    if (!d) { errno = ENOMEM; return NULL; }
    d->find = FindFirstFileA(pattern, &d->data);
    if (d->find == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        free(d);
        errno = e == ERROR_DIRECTORY ? ENOTDIR : e == ERROR_ACCESS_DENIED ? EACCES : ENOENT;
        return NULL;
    }
    d->first = true;
    return d;
}

struct forge_win_dirent *forge_win_readdir(forge_win_DIR *d) {
    if (!d) { errno = EBADF; return NULL; }
    if (!d->first && !FindNextFileA(d->find, &d->data)) return NULL;   /* the end */
    d->first = false;
    snprintf(d->entry.d_name, sizeof d->entry.d_name, "%s", d->data.cFileName);
    return &d->entry;
}

int forge_win_closedir(forge_win_DIR *d) {
    if (!d) { errno = EBADF; return -1; }
    FindClose(d->find);
    free(d);
    return 0;
}

int fcntl(int fd, int cmd, ...) {
    (void)fd;
    if (cmd == F_GETFL || cmd == F_GETFD) return 0;
    return 0;     /* O_NONBLOCK: reads go through poll() first; FD_CLOEXEC: _O_NOINHERIT */
}

/* ── Strings, environment, time ──────────────────────────────── */

int setenv(const char *name, const char *value, int overwrite) {
    if (!name || !name[0] || strchr(name, '=')) { errno = EINVAL; return -1; }
    if (!overwrite && getenv(name)) return 0;
    return _putenv_s(name, value ? value : "") == 0 ? 0 : -1;
}

int unsetenv(const char *name) { return _putenv_s(name, "") == 0 ? 0 : -1; }

ssize_t getline(char **line, size_t *cap, FILE *f) {
    if (!line || !cap || !f) { errno = EINVAL; return -1; }
    if (!*line || *cap == 0) { *cap = 128; *line = malloc(*cap); if (!*line) return -1; }
    size_t n = 0;
    int c;
    while ((c = fgetc(f)) != EOF) {
        if (n + 2 > *cap) {
            size_t ncap = *cap * 2;
            char *grown = realloc(*line, ncap);
            if (!grown) return -1;
            *line = grown; *cap = ncap;
        }
        (*line)[n++] = (char)c;
        if (c == '\n') break;
    }
    if (n == 0 && c == EOF) return -1;
    (*line)[n] = '\0';
    return (ssize_t)n;
}

char *strndup(const char *s, size_t n) {
    size_t len = strnlen(s, n);
    char *out = malloc(len + 1);
    if (!out) return NULL;
    memcpy(out, s, len);
    out[len] = '\0';
    return out;
}

char *strcasestr(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    if (!nl) return (char *)hay;
    for (; *hay; hay++)
        if (!_strnicmp(hay, needle, nl)) return (char *)hay;
    return NULL;
}

void *memmem(const void *hay, size_t hlen, const void *needle, size_t nlen) {
    if (nlen == 0) return (void *)hay;
    if (hlen < nlen) return NULL;
    const char *h = hay;
    for (size_t i = 0; i + nlen <= hlen; i++)
        if (h[i] == *(const char *)needle && !memcmp(h + i, needle, nlen)) return (void *)(h + i);
    return NULL;
}

struct tm *forge_localtime_r(const time_t *t, struct tm *out) {
    return localtime_s(out, t) == 0 ? out : NULL;
}
struct tm *forge_gmtime_r(const time_t *t, struct tm *out) {
    return gmtime_s(out, t) == 0 ? out : NULL;
}

/* ── Memory and libraries ────────────────────────────────────── */

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    (void)addr; (void)prot; (void)off;
    if (fd != -1 || !(flags & MAP_ANONYMOUS)) { errno = ENOSYS; return MAP_FAILED; }
    void *p = VirtualAlloc(NULL, len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    return p ? p : MAP_FAILED;
}

int munmap(void *addr, size_t len) { (void)len; return VirtualFree(addr, 0, MEM_RELEASE) ? 0 : -1; }

static char g_dlerror[256];
void *dlopen(const char *path, int flags) {
    (void)flags;
    HMODULE h = LoadLibraryA(path);
    if (!h) snprintf(g_dlerror, sizeof g_dlerror, "LoadLibrary failed (error %lu)", GetLastError());
    return h;
}
void *dlsym(void *handle, const char *name) { return (void *)GetProcAddress((HMODULE)handle, name); }
int dlclose(void *handle) { return FreeLibrary((HMODULE)handle) ? 0 : -1; }
const char *dlerror(void) { return g_dlerror[0] ? g_dlerror : "unknown error"; }

/* ── Processes ──────────────────────────────────────────────── */

#define MAX_CHILDREN 64
static struct { pid_t pid; HANDLE process, job; } g_children[MAX_CHILDREN];

static int child_slot(pid_t pid) {
    for (int i = 0; i < MAX_CHILDREN; i++)
        if (g_children[i].pid == pid && pid != 0) return i;
    return -1;
}

static void child_forget(int i) {
    CloseHandle(g_children[i].process);
    if (g_children[i].job) CloseHandle(g_children[i].job);
    memset(&g_children[i], 0, sizeof(g_children[i]));
}

/* Quote one argument the way the C runtime splits a command line. */
static bool append_arg(char *out, size_t cap, size_t *len, const char *arg) {
    bool quote = !arg[0] || strpbrk(arg, " \t\"") != NULL;
    size_t n = *len;
#define PUT(c) do { if (n + 1 >= cap) return false; out[n++] = (c); } while (0)
    if (n) PUT(' ');
    if (quote) PUT('"');
    for (const char *p = arg;; p++) {
        size_t slashes = 0;
        while (*p == '\\') { slashes++; p++; }
        if (!*p) {
            for (size_t i = 0; i < (quote ? slashes * 2 : slashes); i++) PUT('\\');
            break;
        }
        if (*p == '"') {
            for (size_t i = 0; i < slashes * 2 + 1; i++) PUT('\\');
            PUT('"');
        } else {
            for (size_t i = 0; i < slashes; i++) PUT('\\');
            PUT(*p);
        }
    }
    if (quote) PUT('"');
#undef PUT
    out[n] = '\0';
    *len = n;
    return true;
}

static HANDLE inheritable(int fd, DWORD std, HANDLE nul) {
    HANDLE src = fd >= 0 ? (HANDLE)_get_osfhandle(fd) : nul;
    if (src == INVALID_HANDLE_VALUE || !src) return NULL;
    (void)std;
    HANDLE dup = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), src, GetCurrentProcess(), &dup, 0, TRUE,
                         DUPLICATE_SAME_ACCESS))
        return NULL;
    return dup;
}

static pid_t spawn_cmdline(char *cmdline, const char *cwd, const char *const env[],
                           int in_fd, int out_fd, int err_fd, unsigned flags);

pid_t win_spawn(const char *const argv[], const char *cwd, const char *const env[],
                int in_fd, int out_fd, int err_fd, unsigned flags) {
    if (!argv || !argv[0]) { errno = EINVAL; return -1; }
    static char cmdline[32768];
    size_t len = 0;
    cmdline[0] = '\0';
    for (int i = 0; argv[i]; i++)
        if (!append_arg(cmdline, sizeof cmdline, &len, argv[i])) { errno = E2BIG; return -1; }
    return spawn_cmdline(cmdline, cwd, env, in_fd, out_fd, err_fd, flags);
}

static pid_t spawn_cmdline(char *cmdline, const char *cwd, const char *const env[],
                           int in_fd, int out_fd, int err_fd, unsigned flags) {

    int slot = child_slot(0);
    for (int i = 0; slot < 0 && i < MAX_CHILDREN; i++) if (!g_children[i].pid) slot = i;
    if (slot < 0 && !(flags & WIN_SPAWN_DETACHED)) { errno = EAGAIN; return -1; }

    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE nul = CreateFileA("NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa, OPEN_EXISTING, 0, NULL);
    HANDLE h[3] = {inheritable(in_fd, STD_INPUT_HANDLE, nul),
                   inheritable(out_fd, STD_OUTPUT_HANDLE, nul),
                   inheritable(err_fd, STD_ERROR_HANDLE, nul)};

    /* Only these three handles reach the child, not every inheritable one. */
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = malloc(attr_size);
    HANDLE list[3];
    int count = 0;
    for (int i = 0; i < 3; i++) {
        bool seen = false;
        for (int k = 0; k < count; k++) seen |= list[k] == h[i];
        if (h[i] && !seen) list[count++] = h[i];
    }
    bool ok = attrs && InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) &&
              UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list,
                                        (SIZE_T)count * sizeof(HANDLE), NULL, NULL);

    /* Extra environment: set it in ours for the call, then put it back. */
    char *saved[16] = {0};
    char names[16][128];
    int env_count = 0;
    for (int i = 0; env && env[i] && env_count < 16; i++) {
        const char *eq = strchr(env[i], '=');
        if (!eq || eq == env[i] || (size_t)(eq - env[i]) >= sizeof names[0]) continue;
        memcpy(names[env_count], env[i], (size_t)(eq - env[i]));
        names[env_count][eq - env[i]] = '\0';
        const char *old = getenv(names[env_count]);
        saved[env_count] = old ? _strdup(old) : NULL;
        SetEnvironmentVariableA(names[env_count], eq + 1);
        env_count++;
    }

    STARTUPINFOEXA si;
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = h[0];
    si.StartupInfo.hStdOutput = h[1];
    si.StartupInfo.hStdError = h[2];
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    DWORD create = EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED;
    if (!(flags & WIN_SPAWN_CONSOLE)) create |= CREATE_NO_WINDOW;   /* keep the editor's screen clean */
    if (flags & WIN_SPAWN_DETACHED) create |= CREATE_NEW_PROCESS_GROUP;
    if (ok)
        ok = CreateProcessA(NULL, cmdline, NULL, NULL, TRUE, create, NULL,
                            cwd && cwd[0] ? cwd : NULL, &si.StartupInfo, &pi);
    DWORD err = ok ? 0 : GetLastError();

    for (int i = 0; i < env_count; i++) {
        SetEnvironmentVariableA(names[i], saved[i]);
        free(saved[i]);
    }
    if (attrs) { DeleteProcThreadAttributeList(attrs); free(attrs); }
    for (int i = 0; i < 3; i++) if (h[i]) CloseHandle(h[i]);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        errno = err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND ? ENOENT : EACCES;
        return -1;
    }

    /* A job holds the child and what it starts, so kill(-pid) ends them all. */
    HANDLE job = NULL;
    if (!(flags & WIN_SPAWN_DETACHED)) {
        job = CreateJobObjectA(NULL, NULL);
        if (job && !AssignProcessToJobObject(job, pi.hProcess)) { CloseHandle(job); job = NULL; }
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    if (slot < 0) {                                    /* detached and the table is full */
        CloseHandle(pi.hProcess);
        return (pid_t)pi.dwProcessId;
    }
    g_children[slot].pid = (pid_t)pi.dwProcessId;
    g_children[slot].process = pi.hProcess;
    g_children[slot].job = job;
    return (pid_t)pi.dwProcessId;
}

pid_t win_child_adopt(void *process, unsigned long pid, void *job) {
    for (int i = 0; i < MAX_CHILDREN; i++) {
        if (g_children[i].pid) continue;
        g_children[i].pid = (pid_t)pid;
        g_children[i].process = (HANDLE)process;
        g_children[i].job = (HANDLE)job;
        return (pid_t)pid;
    }
    errno = EAGAIN;
    return -1;
}

pid_t win_spawn_shell(const char *command, const char *cwd, const char *const env[],
                      int in_fd, int out_fd, int err_fd, unsigned flags) {
    /* cmd.exe reads its command line itself, not with the C runtime's
       quoting rules: with /s it drops the outer quotes and runs the rest as
       typed, so the command goes in verbatim. */
    const char *comspec = getenv("ComSpec");
    static char cmdline[32768];
    int n = snprintf(cmdline, sizeof cmdline, "\"%s\" /d /s /c \"%s\"",
                     comspec && comspec[0] ? comspec : "cmd.exe", command);
    if (n < 0 || (size_t)n >= sizeof cmdline) { errno = E2BIG; return -1; }
    return spawn_cmdline(cmdline, cwd, env, in_fd, out_fd, err_fd, flags);
}

pid_t waitpid(pid_t pid, int *status, int options) {
    DWORD wait = (options & WNOHANG) ? 0 : INFINITE;
    if (pid == -1) {
        for (int i = 0; i < MAX_CHILDREN; i++) {
            if (!g_children[i].pid) continue;
            if (WaitForSingleObject(g_children[i].process, 0) == WAIT_OBJECT_0) {
                DWORD code = 0;
                GetExitCodeProcess(g_children[i].process, &code);
                pid_t done = g_children[i].pid;
                if (status) *status = (int)((code & 0xff) << 8);
                child_forget(i);
                return done;
            }
        }
        if (wait == 0) return 0;
        errno = ECHILD;
        return -1;
    }
    int i = child_slot(pid < 0 ? -pid : pid);
    if (i < 0) { errno = ECHILD; return -1; }
    DWORD r = WaitForSingleObject(g_children[i].process, wait);
    if (r == WAIT_TIMEOUT) return 0;
    DWORD code = 0;
    GetExitCodeProcess(g_children[i].process, &code);
    if (status) *status = (int)((code & 0xff) << 8);
    pid_t done = g_children[i].pid;
    child_forget(i);
    return done;
}

int kill(pid_t pid, int sig) {
    bool group = pid < 0;
    int i = child_slot(group ? -pid : pid);
    if (i < 0) {
        if (sig == 0) {
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)(group ? -pid : pid));
            if (!h) { errno = ESRCH; return -1; }
            DWORD code = 0;
            bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
            CloseHandle(h);
            if (!alive) { errno = ESRCH; return -1; }
            return 0;
        }
        errno = ESRCH;
        return -1;
    }
    if (sig == 0)
        return WaitForSingleObject(g_children[i].process, 0) == WAIT_TIMEOUT ? 0 : (errno = ESRCH, -1);
    UINT code = 128u + (UINT)sig;
    if (group && g_children[i].job) TerminateJobObject(g_children[i].job, code);
    else TerminateProcess(g_children[i].process, code);
    return 0;
}

/* ── Where things live ──────────────────────────────────────── */

static void default_env(const char *name, const char *from) {
    const char *have = getenv(name);
    if (have && have[0]) return;
    const char *v = getenv(from);
    if (!v || !v[0]) return;
    char buf[PATH_MAX];
    snprintf(buf, sizeof buf, "%s", v);
    for (char *p = buf; *p; p++) if (*p == '\\') *p = '/';
    _putenv_s(name, buf);
}

void win_env_defaults(void) {
    /* Forge's paths are XDG-style; on Windows they land in the usual folders:
       config in %APPDATA%\forge, cache and state in %LOCALAPPDATA%\forge.
       Set them yourself to move them. forge-net inherits the same values. */
    default_env("XDG_CONFIG_HOME", "APPDATA");
    default_env("XDG_CACHE_HOME", "LOCALAPPDATA");
    default_env("XDG_STATE_HOME", "LOCALAPPDATA");
    default_env("HOME", "USERPROFILE");
}

bool win_find_program(const char *name, char *out, size_t cap) {
    if (!name || !out || cap == 0) return false;
    char buf[MAX_PATH];
    DWORD n = SearchPathA(NULL, name, ".exe", (DWORD)sizeof buf, buf, NULL);
    if (n == 0 || n >= sizeof buf || strlen(buf) >= cap) return false;
    snprintf(out, cap, "%s", buf);
    return true;
}

/* ── poll() ─────────────────────────────────────────────────── */

long win_pipe_queued(int read_fd) {
    HANDLE h = (HANDLE)_get_osfhandle(read_fd);
    DWORD avail = 0;
    if (h == INVALID_HANDLE_VALUE || !PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) return -1;
    return (long)avail;
}

int win_fd_readable(int fd) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    switch (GetFileType(h)) {
    case FILE_TYPE_PIPE: {
        DWORD avail = 0;
        if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) return -1;   /* closed: EOF */
        return avail > 0;
    }
    case FILE_TYPE_CHAR:
        return WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
    default:
        return 1;
    }
}

int poll(struct pollfd *fds, nfds_t n, int timeout_ms) {
    ULONGLONG start = GetTickCount64();
    for (;;) {
        int ready = 0;
        for (nfds_t i = 0; i < n; i++) {
            fds[i].revents = 0;
            if (fds[i].fd < 0) continue;
            int r = win_fd_readable(fds[i].fd);
            if (r < 0) {
                HANDLE h = (HANDLE)_get_osfhandle(fds[i].fd);
                fds[i].revents = h == INVALID_HANDLE_VALUE ? POLLNVAL : (short)(POLLHUP | (fds[i].events & POLLIN));
            } else {
                if (r > 0 && (fds[i].events & POLLIN)) fds[i].revents |= POLLIN;
                if (fds[i].events & POLLOUT) fds[i].revents |= POLLOUT;   /* writes block briefly at worst */
            }
            if (fds[i].revents) ready++;
        }
        if (ready || timeout_ms == 0) return ready;
        if (timeout_ms > 0 && GetTickCount64() - start >= (ULONGLONG)timeout_ms) return 0;
        Sleep(2);
    }
}

#endif /* _WIN32 */
