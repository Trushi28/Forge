#include "ipc.h"
#include "compat.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef _WIN32
#include "win_proc.h"
#include <windows.h>
#include <io.h>
#else
#include <sys/socket.h>
#include <sys/un.h>
#endif

/* Messages are length-prefixed: [4 bytes big-endian length][JSON] */

void ipc_socket_path(char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;

    const char *config_home = getenv("XDG_CONFIG_HOME");
    if (config_home && forge_path_is_abs(config_home)) {
        int n = snprintf(out, out_sz, "%s/forge/net/forge-net.sock", config_home);
        if (n < 0 || (size_t)n >= out_sz) out[0] = '\0';
        return;
    }

    const char *home = getenv("HOME");
    int n;
    if (home && home[0])
        n = snprintf(out, out_sz, "%s/.config/forge/net/forge-net.sock", home);
    else
        n = snprintf(out, out_sz, "/tmp/forge-net/forge-net.sock");
    if (n < 0 || (size_t)n >= out_sz) out[0] = '\0';
}

void ipc_init(IPCBridge *ipc) {
    ipc->fd = -1;
    ipc->connected = false;
    ipc->read_cap = IPC_READ_BUF_INIT;
    ipc->read_buf = malloc((size_t)ipc->read_cap);
    ipc->read_len = 0;
    ipc->net_pid = -1;
    ipc->reconnect_timer = 0;
    ipc->spawn_failures = 0;
}

void ipc_pipe_name(char *out, size_t out_sz) {
    /* Windows has no Unix sockets for tokio, so forge-net listens on a named
       pipe instead, one per config folder, like the socket: the name is a
       hash of the socket path (lowercase, forward slashes). net/src/main.rs
       computes the same. */
    char path[1100];
    ipc_socket_path(path, sizeof(path));
    unsigned long long h = 0xcbf29ce484222325ULL;   /* FNV-1a 64 */
    for (const char *p = path; *p; p++) {
        unsigned char c = (unsigned char)(*p == '\\' ? '/' : tolower((unsigned char)*p));
        h ^= c;
        h *= 0x100000001b3ULL;
    }
    snprintf(out, out_sz, "\\\\.\\pipe\\forge-net-%016llx", h);
}

#ifdef _WIN32
/* The user a process runs as, as a SID copied into out. */
static bool process_user(HANDLE process, BYTE *out, DWORD cap) {
    HANDLE token;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return false;
    BYTE buf[256];
    DWORD len = 0;
    bool ok = GetTokenInformation(token, TokenUser, buf, sizeof buf, &len);
    CloseHandle(token);
    if (!ok) return false;
    PSID sid = ((TOKEN_USER *)buf)->User.Sid;
    DWORD sid_len = GetLengthSid(sid);
    return sid_len <= cap && CopySid(cap, out, sid);
}

/* Only talk to a forge-net run by this same user: anyone can create a pipe
   with this name first. */
static bool server_is_ours(HANDLE pipe) {
    ULONG pid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &pid)) return false;
    HANDLE server = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!server) return false;
    BYTE theirs[SECURITY_MAX_SID_SIZE], mine[SECURITY_MAX_SID_SIZE];
    bool same = process_user(server, theirs, sizeof theirs) &&
                process_user(GetCurrentProcess(), mine, sizeof mine) && EqualSid(theirs, mine);
    CloseHandle(server);
    return same;
}

bool ipc_connect(IPCBridge *ipc) {
    if (ipc->connected) return true;
    char name[128];
    ipc_pipe_name(name, sizeof(name));
    HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                           SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY && WaitNamedPipeA(name, 200))
        h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                        SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    if (!server_is_ours(h)) {
        fprintf(stderr, "forge: %s belongs to another user; not connecting\n", name);
        CloseHandle(h);
        return false;
    }
    int fd = _open_osfhandle((intptr_t)h, _O_BINARY);
    if (fd < 0) { CloseHandle(h); return false; }
    ipc->fd = fd;
    ipc->connected = true;
    ipc->read_len = 0;
    ipc->reconnect_timer = 0;
    ipc->spawn_failures = 0;
    return true;
}
#else
bool ipc_connect(IPCBridge *ipc) {
    if (ipc->connected) return true;

#ifdef FORGE_HAVE_SOCK_CLOEXEC
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
#else
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) { close(fd); return false; }
#endif
#ifdef SO_NOSIGPIPE
    /* macOS and the BSDs have no MSG_NOSIGNAL; this does the same per socket. */
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    char path[sizeof(addr.sun_path) + 64];
    ipc_socket_path(path, sizeof(path));
    size_t path_len = strlen(path);
    if (path_len == 0 || path_len >= sizeof(addr.sun_path)) { close(fd); return false; }
    memcpy(addr.sun_path, path, path_len + 1);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return false;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    ipc->fd = fd;
    ipc->connected = true;
    ipc->read_len = 0;
    ipc->reconnect_timer = 0;
    ipc->spawn_failures = 0;
    return true;
}
#endif

void ipc_disconnect(IPCBridge *ipc) {
    if (ipc->fd >= 0) {
        close(ipc->fd);
        ipc->fd = -1;
    }
    ipc->connected = false;
    ipc->read_len = 0;
}

/* Write everything; the fd is non-blocking, so wait for POLLOUT on EAGAIN.
   MSG_NOSIGNAL: a dead peer must not kill the editor with SIGPIPE. */
static bool send_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
#ifdef _WIN32
    while (len > 0) {                           /* a pipe write: blocks, no SIGPIPE */
        int n = write(fd, p, len > 65536 ? 65536 : (unsigned)len);
        if (n <= 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
#endif
    while (len > 0) {
#ifdef FORGE_HAVE_MSG_NOSIGNAL
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
#else
        ssize_t n = send(fd, p, len, 0);   /* SO_NOSIGPIPE, and SIGPIPE is ignored */
#endif
        if (n > 0) { p += n; len -= (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            if (poll(&pfd, 1, 2000) <= 0) return false;
            continue;
        }
        return false;
    }
    return true;
}

bool ipc_send(IPCBridge *ipc, const char *json, int len) {
    if (!ipc->connected || ipc->fd < 0) return false;
    if (len <= 0 || len > IPC_MAX_MSG_SZ) return false;   /* forge-net would drop us */

    unsigned char header[4] = {
        (unsigned char)((len >> 24) & 0xFF), (unsigned char)((len >> 16) & 0xFF),
        (unsigned char)((len >>  8) & 0xFF), (unsigned char)( len        & 0xFF)
    };
    if (!send_all(ipc->fd, header, 4) || !send_all(ipc->fd, json, (size_t)len)) {
        ipc_disconnect(ipc);          /* stream is now desynchronised */
        return false;
    }
    return true;
}

static int frame_len(const IPCBridge *ipc, int pos) {
    return ((unsigned char)ipc->read_buf[pos]     << 24) |
           ((unsigned char)ipc->read_buf[pos + 1] << 16) |
           ((unsigned char)ipc->read_buf[pos + 2] <<  8) |
           ((unsigned char)ipc->read_buf[pos + 3]);
}

int ipc_poll(IPCBridge *ipc) {
    if (!ipc->connected || ipc->fd < 0) return 0;

    /* Drain the socket (previously one 64 KB read per frame, and a message
       larger than the buffer could never complete → permanent stall). */
    for (;;) {
        if (ipc->read_len == ipc->read_cap) {
            int max_cap = IPC_MAX_MSG_SZ + 4;
            if (ipc->read_cap >= max_cap) break;           /* full: parse first */
            int ncap = ipc->read_cap * 2 > max_cap ? max_cap : ipc->read_cap * 2;
            char *nb = realloc(ipc->read_buf, (size_t)ncap);
            if (!nb) { ipc_disconnect(ipc); return 0; }
            ipc->read_buf = nb;
            ipc->read_cap = ncap;
        }
#ifdef _WIN32
        int ready = win_fd_readable(ipc->fd);  /* read() on a pipe would block */
        if (ready < 0) { ipc_disconnect(ipc); return 0; }
        if (ready == 0) break;
#endif
        ssize_t n = read(ipc->fd, ipc->read_buf + ipc->read_len,
                         (size_t)(ipc->read_cap - ipc->read_len));
        if (n > 0) { ipc->read_len += (int)n; continue; }
        if (n == 0) { ipc_disconnect(ipc); return 0; }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        ipc_disconnect(ipc);
        return 0;
    }

    int messages = 0, pos = 0;
    while (pos + 4 <= ipc->read_len) {
        int msg_len = frame_len(ipc, pos);
        if (msg_len <= 0 || msg_len > IPC_MAX_MSG_SZ) {
            ipc_disconnect(ipc);        /* corrupt stream: reconnect to resync */
            return 0;
        }
        if (pos + 4 + msg_len > ipc->read_len) break;
        messages++;
        pos += 4 + msg_len;
    }
    return messages;
}

char *ipc_read_message(IPCBridge *ipc) {
    if (ipc->read_len < 4) return NULL;

    int msg_len = frame_len(ipc, 0);
    if (msg_len <= 0 || msg_len > IPC_MAX_MSG_SZ) {
        ipc_disconnect(ipc);
        return NULL;
    }
    if (4 + msg_len > ipc->read_len) return NULL;   /* incomplete */

    char *msg = malloc((size_t)msg_len + 1);
    if (!msg) return NULL;
    memcpy(msg, ipc->read_buf + 4, (size_t)msg_len);
    msg[msg_len] = '\0';

    int consumed = 4 + msg_len;
    int remaining = ipc->read_len - consumed;
    if (remaining > 0)
        memmove(ipc->read_buf, ipc->read_buf + consumed, (size_t)remaining);
    ipc->read_len = remaining;
    return msg;
}

/* ══════════════════════════════════════════════════════════════
   Spawn forge-net
   ══════════════════════════════════════════════════════════════ */

static bool exe_exists(const char *p) { return access(p, X_OK) == 0; }

static void find_net_binary(char *out, size_t sz) {
    const char *env = getenv("FORGE_DIR");
    char exe[1024] = "", dir[1024] = "";
    if (forge_exe_path(exe, sizeof(exe))) {
        char *slash = strrchr(exe, '/');
        if (slash) { *slash = '\0'; snprintf(dir, sizeof(dir), "%s", exe); }
    }
    const char *roots[] = { env, dir[0] ? dir : NULL, "." };
#ifdef _WIN32
    const char *rels[]  = { "forge-net.exe", "net/target/release/forge-net.exe",
                            "net/target/debug/forge-net.exe" };
#else
    const char *rels[]  = { "forge-net", "net/target/release/forge-net",
                            "net/target/debug/forge-net" };
#endif
    for (size_t r = 0; r < 3; r++) {
        if (!roots[r]) continue;
        for (size_t i = 0; i < 3; i++) {
            snprintf(out, sz, "%s/%s", roots[r], rels[i]);
            if (exe_exists(out)) return;
        }
    }
    snprintf(out, sz, "forge-net");           /* fall back to $PATH */
}

bool ipc_spawn_net(IPCBridge *ipc) {
    if (ipc->net_pid > 0) {
        int status;
        pid_t r = waitpid(ipc->net_pid, &status, WNOHANG);
        if (r == 0) return true;               /* still running */
        ipc->net_pid = -1;                     /* exited: reaped */
        ipc->spawn_failures++;
    }
    if (ipc->spawn_failures >= 3) return false; /* not installed / crash-looping */

    char net_path[1100];
    find_net_binary(net_path, sizeof(net_path));

#ifdef _WIN32
    {
        const char *config = getenv("XDG_CONFIG_HOME");
        char log_path[1100];
        snprintf(log_path, sizeof(log_path), "%s/forge", config && config[0] ? config : ".");
        mkdir(log_path, 0700);                 /* first run: nothing made it yet */
        snprintf(log_path, sizeof(log_path), "%s/forge/forge-net.log", config && config[0] ? config : ".");
        int log = _open(log_path, _O_WRONLY | _O_CREAT | _O_APPEND | _O_BINARY | _O_NOINHERIT, 0600);
        const char *argv[] = {net_path, NULL};
        pid_t pid = win_spawn(argv, NULL, NULL, -1, log, log, WIN_SPAWN_DETACHED);
        if (log >= 0) close(log);
        if (pid > 0) { ipc->net_pid = pid; return true; }
        return false;
    }
#endif
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        const char *home = getenv("HOME");
        char log_path[512];
        if (home) snprintf(log_path, sizeof(log_path), "%s/.config/forge/forge-net.log", home);
        else      snprintf(log_path, sizeof(log_path), "/tmp/forge-net.log");
        if (!freopen(log_path, "a", stdout)) freopen("/dev/null", "w", stdout);
        if (!freopen(log_path, "a", stderr)) freopen("/dev/null", "w", stderr);
        execlp(net_path, "forge-net", (char *)NULL);
        _exit(127);
    } else if (pid > 0) {
        ipc->net_pid = pid;
        return true;
    }
    return false;
}

bool ipc_try_connect(IPCBridge *ipc) {
    if (ipc->connected) return true;

    if (ipc->reconnect_timer > 0) { ipc->reconnect_timer--; return false; }

    /* 1. Someone (a previous run, or the user) may already have forge-net up:
          never spawn a second instance over a live socket. */
    if (ipc_connect(ipc)) return true;

    /* 2. Nobody home: (re)spawn, then retry shortly.  A frame is ~100 ms
          (input timeout), so 5 frames ≈ 0.5 s, 20 frames ≈ 2 s. */
    if (ipc_spawn_net(ipc)) {
        ipc->reconnect_timer = 5;
        return false;
    }
    ipc->reconnect_timer = 100;                /* spawn disabled: poll rarely */
    return false;
}

void ipc_free(IPCBridge *ipc) {
    ipc_disconnect(ipc);
    free(ipc->read_buf);
    ipc->read_buf = NULL;
    ipc->read_cap = 0;

    if (ipc->net_pid > 0) {
        kill(ipc->net_pid, SIGTERM);
        usleep(100000);
        int status;
        if (waitpid(ipc->net_pid, &status, WNOHANG) == 0) {
            kill(ipc->net_pid, SIGKILL);
            waitpid(ipc->net_pid, &status, 0);
        }
        ipc->net_pid = -1;
    }
}
