#pragma once

// Winsock -> сокеты POSIX (для PcNet.cpp на Android/Linux)
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <cstdint>

typedef int SOCKET;
typedef unsigned long u_long;
typedef struct in_addr IN_ADDR;

#define INVALID_SOCKET (-1)
#define SD_SEND SHUT_WR
#define SD_RECEIVE SHUT_RD
#define SD_BOTH SHUT_RDWR
#define SOCKET_ERROR (-1)
#define WSAEWOULDBLOCK EWOULDBLOCK
#define WSAEINPROGRESS EINPROGRESS
#define WSAECONNRESET ECONNRESET
#define MAKEWORD(a, b) ((uint16_t)(((uint8_t)(a)) | ((uint16_t)((uint8_t)(b))) << 8))

struct WSADATA { int unused; };

inline int WSAStartup(uint16_t, WSADATA*) { return 0; }
inline int WSACleanup() { return 0; }
inline int WSAGetLastError() { return errno; }
inline int closesocket(SOCKET s) { return close(s); }

inline int ioctlsocket(SOCKET s, long cmd, u_long* arg)
{
    if (cmd == (long)FIONBIO)
    {
        int flags = fcntl(s, F_GETFL, 0);
        return fcntl(s, F_SETFL, *arg ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
    }

    int v = (int)*arg;
    int r = ioctl(s, cmd, &v);
    *arg = (u_long)v;
    return r;
}
