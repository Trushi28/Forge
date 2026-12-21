/* win_net.c: the Winsock side of test_sandbox_blocks_escapes (see
   tests/test_features.c), in a file of its own because <winsock2.h> clashes
   with the poll() shim the tests use. Linked into Windows test builds only. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <string.h>

long long test_net_listen(int *port);
void test_net_close(long long s);

long long test_net_listen(int *port) {
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return -1;
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7f000001);
    int alen = (int)sizeof(addr);
    if (bind(s, (struct sockaddr *)&addr, (int)sizeof(addr)) != 0 || listen(s, 1) != 0 ||
        getsockname(s, (struct sockaddr *)&addr, &alen) != 0) {
        closesocket(s);
        return -1;
    }
    *port = ntohs(addr.sin_port);
    return (long long)s;
}

void test_net_close(long long s) {
    closesocket((SOCKET)s);
    WSACleanup();
}
#endif
