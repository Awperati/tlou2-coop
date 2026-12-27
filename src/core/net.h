// UDP sockets on Windows and Linux. Only for .cpp files: it brings in the system headers.
#pragma once
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>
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
// Address and mask (network order) of every network card that is up, without loopback.
inline std::vector<std::pair<uint32_t, uint32_t>> NetCards(SOCKET s) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    INTERFACE_INFO cards[32]; DWORD got = 0;
    if (WSAIoctl(s, SIO_GET_INTERFACE_LIST, nullptr, 0, cards, sizeof(cards), &got, nullptr, nullptr) != 0) return out;
    for (DWORD i = 0; i < got / sizeof(cards[0]); ++i)
        if (uint32_t ip = cards[i].iiAddress.AddressIn.sin_addr.s_addr; ip && (cards[i].iiFlags & IFF_UP) && !(cards[i].iiFlags & IFF_LOOPBACK))
            out.push_back({ip, cards[i].iiNetmask.AddressIn.sin_addr.s_addr});
    return out;
}
#else   // Linux: the relay (deploy/relay/Dockerfile) and the tests
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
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
inline std::vector<std::pair<uint32_t, uint32_t>> NetCards(SOCKET) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (ifaddrs* c = list; c; c = c->ifa_next)
        if (c->ifa_addr && c->ifa_netmask && c->ifa_addr->sa_family == AF_INET && (c->ifa_flags & IFF_UP) && !(c->ifa_flags & IFF_LOOPBACK))
            out.push_back({reinterpret_cast<sockaddr_in*>(c->ifa_addr)->sin_addr.s_addr, reinterpret_cast<sockaddr_in*>(c->ifa_netmask)->sin_addr.s_addr});
    freeifaddrs(list);
    return out;
}
#endif
