/* poll() for Windows: pipes (PeekNamedPipe), the console and files. See win_posix.c. */
#ifndef FORGE_WIN_POLL_H
#define FORGE_WIN_POLL_H
#define POLLIN   0x001
#define POLLPRI  0x002
#define POLLOUT  0x004
#define POLLERR  0x008
#define POLLHUP  0x010
#define POLLNVAL 0x020
struct pollfd { int fd; short events; short revents; };
typedef unsigned long nfds_t;
int poll(struct pollfd *fds, nfds_t n, int timeout_ms);
#endif
