// UDP sockets on Windows and Linux. Only for .cpp files: it brings in the system headers.
#pragma once
#include <mutex>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
using SockLen = int;
inline void NetInit() {
    static std::once_flag once;
    std::call_once(once, [] { WSADATA d; WSAStartup(MAKEWORD(2, 2), &d); });
}
inline void SetNonBlocking(SOCKET s) {
    BOOL off = FALSE; DWORD ret = 0;   // ICMP port-unreachable must not kill the socket (WSAECONNRESET on recvfrom)
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof(off), nullptr, 0, &ret, nullptr, nullptr);
    u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
}
#else   // Linux: the relay (deploy/relay/Dockerfile) and the tests
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using SOCKET = int;
using SockLen = socklen_t;
constexpr SOCKET INVALID_SOCKET = -1;
inline void NetInit() {}
inline int closesocket(SOCKET s) { return close(s); }
inline void SetNonBlocking(SOCKET s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
#endif
