#ifndef FORGE_SANDBOX_H
#define FORGE_SANDBOX_H
/* The sandbox worker plugins run in. One backend per system:
     Linux    Bubblewrap (bwrap): private mount, PID, IPC, UTS and network
              namespaces, the system runtime read-only, a private /tmp.
     macOS    Seatbelt (sandbox-exec with a deny-by-default profile).
   Everywhere: no network, the worker's own file readable, one private
   writable temp folder, and limits of 30 s CPU, 512 MiB of memory, 32 open
   files and no core dumps. Where no backend exists, workers do not run. */

#include <stdbool.h>
#include <sys/types.h>

/* Whether workers can run here (probed once). */
bool sandbox_available(void);

/* The backend's name ("Bubblewrap", "Seatbelt"), or NULL if there is none. */
const char *sandbox_name(void);

/* One line for `forge plugin info`: what a worker can and cannot do. */
const char *sandbox_summary(void);

/* Why workers do not run here, for the status bar (when !sandbox_available). */
const char *sandbox_unavailable_reason(void);

/* Start the worker at `path` (absolute, resolved) in the sandbox, with
   stdin_fd and stdout_fd as its standard input and output. Every other
   descriptor is closed in the child. Returns its pid, or -1. */
pid_t sandbox_spawn(const char *path, int stdin_fd, int stdout_fd);

/* The worker started as `pid` has been waited for: free what the backend
   kept for it (macOS: its temp folder). Safe to call for any pid. */
void sandbox_release(pid_t pid);

#endif
