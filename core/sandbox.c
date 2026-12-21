/* Worker plugin sandboxes: see sandbox.h. */
#include "sandbox.h"
#include "compat.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(_WIN32)
/* ── Windows: an AppContainer in a job object (core/win_sandbox.c) ── */
#include "win_proc.h"

static int g_available = -1;     /* -1: not probed yet */
static char g_win_error[200];

bool sandbox_available(void) {
    if (g_available < 0) g_available = win_sandbox_probe(g_win_error, sizeof g_win_error);
    return g_available != 0;
}

const char *sandbox_name(void) { return "AppContainer"; }

const char *sandbox_summary(void) {
    return "AppContainer sandbox - no network, no access to your files, only a private temp folder";
}

const char *sandbox_unavailable_reason(void) {
    static char msg[320];
    snprintf(msg, sizeof msg, "Worker plugins not started: the AppContainer sandbox could not start%s%s%s",
             g_win_error[0] ? " (" : "", g_win_error, g_win_error[0] ? ")" : "");
    return msg;
}

pid_t sandbox_spawn(const char *path, int stdin_fd, int stdout_fd) {
    return win_sandbox_spawn(path, stdin_fd, stdout_fd);
}

void sandbox_release(pid_t pid) { win_sandbox_release(pid); }

#else
/* ── Shared by the POSIX backends ────────────────────────────── */

/* In the child, before exec: the limits, the two pipes as stdin/stdout, and
   nothing else open but stderr. Only async-signal-safe calls (the child of a
   threaded or sanitized parent must not allocate). */
static void child_prepare(int stdin_fd, int stdout_fd) {
    struct rlimit cpu_limit = {30, 30};
    struct rlimit memory_limit = {512u * 1024u * 1024u, 512u * 1024u * 1024u};
    struct rlimit fd_limit = {32, 32};
    struct rlimit core_limit = {0, 0};
    (void)setrlimit(RLIMIT_CPU, &cpu_limit);
    (void)setrlimit(RLIMIT_AS, &memory_limit);
    (void)setrlimit(RLIMIT_NOFILE, &fd_limit);
    (void)setrlimit(RLIMIT_CORE, &core_limit);
    if (stdin_fd != STDIN_FILENO) (void)dup2(stdin_fd, STDIN_FILENO);
    if (stdout_fd != STDOUT_FILENO) (void)dup2(stdout_fd, STDOUT_FILENO);
    long max_fd = sysconf(_SC_OPEN_MAX);
    if (max_fd < 0 || max_fd > 65536) max_fd = 65536;
    for (int fd = STDERR_FILENO + 1; fd < max_fd; fd++) close(fd);
}

/* Run argv[0] (an absolute path) with `argv` and `envp` after
   child_prepare. Returns the pid, or -1. */
static pid_t spawn_prepared(const char *const *argv, const char *const *envp,
                            int stdin_fd, int stdout_fd) {
    pid_t pid = fork();
    if (pid == 0) {
        child_prepare(stdin_fd, stdout_fd);
        execve(argv[0], (char *const *)argv, (char *const *)envp);
        _exit(127);
    }
    return pid;
}

/* Why the probe failed: the first line the sandbox tool printed, or how it
   ended. Shown in the "not started" message. */
static char g_probe_error[200];

/* Run a probe command with stdin/stdout on /dev/null; true if it exited 0.
   Its stderr is kept (first line) for g_probe_error. */
static bool probe_ok(const char *const *argv, const char *const *envp) {
    g_probe_error[0] = '\0';
    int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null_fd < 0) return false;
    int err[2];
    if (forge_pipe_cloexec(err) != 0) { close(null_fd); return false; }
    pid_t pid = fork();
    if (pid == 0) {
        (void)dup2(err[1], STDERR_FILENO);
        child_prepare(null_fd, null_fd);
        execve(argv[0], (char *const *)argv, (char *const *)envp);
        _exit(127);
    }
    close(null_fd);
    close(err[1]);
    if (pid < 0) { close(err[0]); return false; }
    char buf[sizeof(g_probe_error)];
    size_t got = 0;
    for (;;) {
        ssize_t n = read(err[0], buf + got, sizeof(buf) - 1 - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
        if (got == sizeof(buf) - 1) {           /* enough; drain the rest */
            char sink[256];
            while ((n = read(err[0], sink, sizeof(sink))) > 0 || (n < 0 && errno == EINTR)) {}
            break;
        }
    }
    close(err[0]);
    buf[got] = '\0';
    buf[strcspn(buf, "\r\n")] = '\0';
    for (char *c = buf; *c; c++) if ((unsigned char)*c < 0x20) *c = ' ';
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (!ok) {
        if (buf[0]) snprintf(g_probe_error, sizeof(g_probe_error), "%s", buf);
        else if (WIFSIGNALED(status))
            snprintf(g_probe_error, sizeof(g_probe_error), "the probe was killed by signal %d", WTERMSIG(status));
        else if (WIFEXITED(status))
            snprintf(g_probe_error, sizeof(g_probe_error), "the probe exited with status %d", WEXITSTATUS(status));
    }
    return ok;
}

/* "<base>" or "<base> (<why>)" */
static const char *with_probe_error(const char *base) {
    static char msg[400];
    if (!g_probe_error[0]) return base;
    snprintf(msg, sizeof(msg), "%s (%s)", base, g_probe_error);
    return msg;
}

static int g_available = -1;     /* -1: not probed yet */

#if defined(__linux__)
/* ── Linux: Bubblewrap ───────────────────────────────────────── */

/* Top-level runtime paths differ between distributions: Arch has /lib64 ->
   usr/lib, Debian and Ubuntu have /lib64 -> usr/lib64, and some systems have
   a real /lib. The ELF interpreter is found through /lib64, so the sandbox
   must reproduce the host's layout rather than assume one. */
#define SANDBOX_MAX_ARGS 64

static void sandbox_add_compat_path(const char **argv, int *n, char (*store)[PATH_MAX],
                                    int *used, const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0 || *used >= 8 || *n > SANDBOX_MAX_ARGS - 4) return;
    if (S_ISLNK(st.st_mode)) {
        ssize_t len = readlink(path, store[*used], PATH_MAX - 1);
        if (len <= 0) return;
        store[*used][len] = '\0';
        argv[(*n)++] = "--symlink";
        argv[(*n)++] = store[(*used)++];
        argv[(*n)++] = path;
    } else if (S_ISDIR(st.st_mode)) {
        argv[(*n)++] = "--ro-bind";
        argv[(*n)++] = path;
        argv[(*n)++] = path;
    }
}

/* The argument vector is built in the parent, before fork(): the child runs
   under resource limits (and, in sanitizer builds, cannot allocate), so it
   must do nothing but exec. */
typedef struct {
    const char *argv[SANDBOX_MAX_ARGS + 32];
    char links[8][PATH_MAX];
} SandboxArgs;

/* Describe a worker run with a private mount, PID, IPC, UTS and network
   namespace. Only the system runtime is readable; /tmp is the sole writable
   location. */
static void sandbox_args_build(SandboxArgs *sa, const char *path) {
    const char **argv = sa->argv;
    char (*links)[PATH_MAX] = sa->links;
    int used = 0, n = 0;
    argv[n++] = "bwrap";
    argv[n++] = "--unshare-all";
    argv[n++] = "--die-with-parent";
    argv[n++] = "--new-session";
    argv[n++] = "--ro-bind"; argv[n++] = "/usr"; argv[n++] = "/usr";
    sandbox_add_compat_path(argv, &n, links, &used, "/lib");
    sandbox_add_compat_path(argv, &n, links, &used, "/lib64");
    sandbox_add_compat_path(argv, &n, links, &used, "/bin");
    sandbox_add_compat_path(argv, &n, links, &used, "/sbin");
    argv[n++] = "--ro-bind"; argv[n++] = "/etc"; argv[n++] = "/etc";
    argv[n++] = "--proc"; argv[n++] = "/proc";
    argv[n++] = "--dev"; argv[n++] = "/dev";
    argv[n++] = "--tmpfs"; argv[n++] = "/tmp";
    argv[n++] = "--dir"; argv[n++] = "/plugin";
    argv[n++] = "--ro-bind"; argv[n++] = path; argv[n++] = "/plugin/worker";
    argv[n++] = "--chdir"; argv[n++] = "/tmp";
    argv[n++] = "--clearenv";
    argv[n++] = "--setenv"; argv[n++] = "HOME"; argv[n++] = "/tmp";
    argv[n++] = "--setenv"; argv[n++] = "TMPDIR"; argv[n++] = "/tmp";
    argv[n++] = "--setenv"; argv[n++] = "PATH"; argv[n++] = "/usr/bin:/bin";
    argv[n++] = "--";
    argv[n++] = "/plugin/worker";
    argv[n] = NULL;
}

static const char *const g_bwrap_env[] = {NULL};

/* bwrap is looked up once, on PATH, so the editor can exec it by path. */
static char g_bwrap_path[PATH_MAX];

static bool find_bwrap(void) {
    if (g_bwrap_path[0]) return true;
    const char *path = getenv("PATH");
    if (!path || !*path) path = "/usr/bin:/bin";
    const char *p = path;
    while (*p) {
        const char *end = strchr(p, ':');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len > 0 && len < sizeof(g_bwrap_path) - 6) {
            char candidate[PATH_MAX];
            snprintf(candidate, sizeof(candidate), "%.*s/bwrap", (int)len, p);
            if (access(candidate, X_OK) == 0) {
                snprintf(g_bwrap_path, sizeof(g_bwrap_path), "%s", candidate);
                return true;
            }
        }
        if (!end) break;
        p = end + 1;
    }
    return false;
}

bool sandbox_available(void) {
    if (g_available >= 0) return g_available != 0;
    g_available = 0;
    if (access("/usr/bin/true", X_OK) != 0 || !find_bwrap()) return false;
    static SandboxArgs probe_args;
    sandbox_args_build(&probe_args, "/usr/bin/true");
    probe_args.argv[0] = g_bwrap_path;
    g_available = probe_ok(probe_args.argv, g_bwrap_env);
    return g_available != 0;
}

const char *sandbox_name(void) { return "Bubblewrap"; }

const char *sandbox_summary(void) {
    return "Bubblewrap sandbox - no network, no access to your home or project, only a private empty /tmp";
}

const char *sandbox_unavailable_reason(void) {
    if (!g_bwrap_path[0] && g_available == 0)
        return "Worker plugins not started: they need Bubblewrap (bwrap), which is not installed";
    return with_probe_error("Worker plugins not started: they need Bubblewrap (bwrap) and user namespaces");
}

pid_t sandbox_spawn(const char *path, int stdin_fd, int stdout_fd) {
    if (!sandbox_available()) return -1;
    static SandboxArgs worker_args;      /* built before fork(), see above */
    sandbox_args_build(&worker_args, path);
    worker_args.argv[0] = g_bwrap_path;
    return spawn_prepared(worker_args.argv, g_bwrap_env, stdin_fd, stdout_fd);
}

void sandbox_release(pid_t pid) { (void)pid; }   /* bwrap's /tmp is a tmpfs */

#elif defined(__APPLE__)
/* ── macOS: Seatbelt ─────────────────────────────────────────── */
/* sandbox-exec applies the profile below and then runs the worker in place
   (no extra process). Apple marks sandbox-exec deprecated, but it ships with
   every macOS and is what Chrome, Bazel and others rely on. Paths are passed
   as -D parameters, never pasted into the profile text. RLIMIT_AS is not
   enforced by macOS, so the memory limit is weaker here than on Linux. */
#include <ftw.h>

#define SANDBOX_EXEC "/usr/bin/sandbox-exec"

static const char SEATBELT_PROFILE[] =
    "(version 1)\n"
    "(deny default)\n"
    /* the worker itself, and system programs (as /usr is visible on Linux) */
    "(allow process-exec (literal (param \"WORKER\")) (subpath \"/usr/bin\") (subpath \"/bin\"))\n"
    "(allow file-read* (literal (param \"WORKER\")) (subpath \"/usr/bin\") (subpath \"/bin\"))\n"
    /* its private temp folder */
    "(allow file-read* file-write* (subpath (param \"TMP\")))\n"
    /* what the dynamic loader and the C library need */
    "(allow file-read-metadata)\n"
    /* /usr/bin/true reads it at start-up (macOS CI denial log); it lists
       only the names of the top-level folders */
    "(allow file-read-data (literal \"/\"))\n"
    "(allow file-read*\n"
    "  (subpath \"/usr/lib\") (subpath \"/usr/share\") (subpath \"/System/Library\")\n"
    "  (subpath \"/System/Cryptexes\") (subpath \"/System/Volumes/Preboot/Cryptexes\")\n"
    "  (subpath \"/Library/Apple/System/Library\") (subpath \"/private/var/db/dyld\")\n"
    "  (subpath \"/private/var/db/timezone\") (literal \"/private/etc/localtime\")\n"
    "  (literal \"/dev/null\") (literal \"/dev/zero\") (literal \"/dev/random\") (literal \"/dev/urandom\"))\n"
    "(allow file-write-data (literal \"/dev/null\"))\n"
    "(allow sysctl-read)\n";
    /* Not allowed (deny default): network, process-fork, IPC and mach
       services, and every other file. */

/* Each running worker's temp folder, removed once it has been waited for. */
#define SEATBELT_MAX 64
static struct { pid_t pid; char dir[PATH_MAX]; } g_tmp[SEATBELT_MAX];

/* A fresh folder in the user's private temp area (resolved: Seatbelt
   compares real paths, and /tmp is really /private/tmp). */
static bool make_temp_dir(char *out, size_t cap) {
    char base[PATH_MAX] = "";
    size_t n = confstr(_CS_DARWIN_USER_TEMP_DIR, base, sizeof(base));
    if (n == 0 || n > sizeof(base)) snprintf(base, sizeof(base), "/tmp");
    char tmpl[PATH_MAX + 32];
    snprintf(tmpl, sizeof(tmpl), "%s/forge-worker-XXXXXX", base);
    if (!mkdtemp(tmpl)) return false;
    if (!realpath(tmpl, out)) { rmdir(tmpl); return false; }
    (void)cap;
    return true;
}

static int remove_entry(const char *path, const struct stat *st, int flag, struct FTW *ftw) {
    (void)st; (void)flag; (void)ftw;
    (void)remove(path);   /* best effort: keep going */
    return 0;
}

static void remove_tree(const char *dir) {
    if (dir[0]) nftw(dir, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
}

/* Built before fork(): the child only execs. */
typedef struct {
    char tmp_param[PATH_MAX + 8], worker_param[PATH_MAX + 8];
    char home_env[PATH_MAX + 8], tmpdir_env[PATH_MAX + 16];
    const char *argv[12];
    const char *envp[4];
} SeatbeltArgs;

static void seatbelt_args_build(SeatbeltArgs *a, const char *tmp, const char *worker) {
    snprintf(a->tmp_param, sizeof(a->tmp_param), "TMP=%s", tmp);
    snprintf(a->worker_param, sizeof(a->worker_param), "WORKER=%s", worker);
    snprintf(a->home_env, sizeof(a->home_env), "HOME=%s", tmp);
    snprintf(a->tmpdir_env, sizeof(a->tmpdir_env), "TMPDIR=%s/", tmp);
    int n = 0;
    a->argv[n++] = SANDBOX_EXEC;
    a->argv[n++] = "-D"; a->argv[n++] = a->tmp_param;
    a->argv[n++] = "-D"; a->argv[n++] = a->worker_param;
    a->argv[n++] = "-p"; a->argv[n++] = SEATBELT_PROFILE;
    a->argv[n++] = worker;
    a->argv[n] = NULL;
    a->envp[0] = a->home_env;
    a->envp[1] = a->tmpdir_env;
    a->envp[2] = "PATH=/usr/bin:/bin";
    a->envp[3] = NULL;
}

bool sandbox_available(void) {
    if (g_available >= 0) return g_available != 0;
    g_available = 0;
    if (access(SANDBOX_EXEC, X_OK) != 0 || access("/usr/bin/true", X_OK) != 0) return false;
    char tmp[PATH_MAX];
    if (!make_temp_dir(tmp, sizeof(tmp))) return false;
    static SeatbeltArgs probe;
    seatbelt_args_build(&probe, tmp, "/usr/bin/true");
    g_available = probe_ok(probe.argv, probe.envp);
    remove_tree(tmp);
    return g_available != 0;
}

const char *sandbox_name(void) { return "Seatbelt"; }

const char *sandbox_summary(void) {
    return "Seatbelt sandbox - no network, no access to your home or project, only a private temp folder";
}

const char *sandbox_unavailable_reason(void) {
    return with_probe_error("Worker plugins not started: the Seatbelt sandbox (sandbox-exec) could not start");
}

pid_t sandbox_spawn(const char *path, int stdin_fd, int stdout_fd) {
    if (!sandbox_available()) return -1;
    int slot = -1;
    for (int i = 0; i < SEATBELT_MAX && slot < 0; i++)
        if (g_tmp[i].pid == 0) slot = i;
    if (slot < 0) return -1;
    char tmp[PATH_MAX];
    if (!make_temp_dir(tmp, sizeof(tmp))) return -1;
    static SeatbeltArgs args;
    seatbelt_args_build(&args, tmp, path);
    pid_t pid = spawn_prepared(args.argv, args.envp, stdin_fd, stdout_fd);
    if (pid <= 0) {
        remove_tree(tmp);
        return -1;
    }
    g_tmp[slot].pid = pid;
    snprintf(g_tmp[slot].dir, sizeof(g_tmp[slot].dir), "%s", tmp);
    return pid;
}

void sandbox_release(pid_t pid) {
    for (int i = 0; pid > 0 && i < SEATBELT_MAX; i++) {
        if (g_tmp[i].pid != pid) continue;
        remove_tree(g_tmp[i].dir);
        g_tmp[i].pid = 0;
        g_tmp[i].dir[0] = '\0';
    }
}

#else
/* ── No sandbox for this system: workers do not run ──────────── */

bool sandbox_available(void) { return false; }
const char *sandbox_name(void) { return NULL; }
const char *sandbox_summary(void) { return "no sandbox on this system - workers do not run"; }
const char *sandbox_unavailable_reason(void) {
    return "Worker plugins not started: there is no worker sandbox for this system yet";
}
pid_t sandbox_spawn(const char *path, int stdin_fd, int stdout_fd) {
    (void)path; (void)stdin_fd; (void)stdout_fd;
    (void)spawn_prepared; (void)probe_ok; (void)g_available; (void)with_probe_error;
    return -1;
}
void sandbox_release(pid_t pid) { (void)pid; }
#endif
#endif /* !_WIN32 */
