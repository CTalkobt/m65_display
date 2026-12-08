// net.cpp — IPv6 UDP sockets and link-local addresses.
#include "net.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>

namespace m65display::net {

long long nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void sleepMs(int ms) {
    if (ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
}

Socket::Socket() {
    fd_ = ::socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd_ < 0) {
        throw Error(std::string("socket: ") + std::strerror(errno));
    }
    ::fcntl(fd_, F_SETFL, ::fcntl(fd_, F_GETFL, 0) | O_NONBLOCK);
}

Socket::~Socket() {
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

void Socket::sendTo(const sockaddr_in6& to, const void* bytes, size_t len) {
    for (int tries = 0; tries < 100; ++tries) {
        ssize_t n = ::sendto(fd_, bytes, len, 0, reinterpret_cast<const sockaddr*>(&to), sizeof to);
        if (n == static_cast<ssize_t>(len)) {
            return;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS)) {
            pollfd p{fd_, POLLOUT, 0};
            ::poll(&p, 1, 5);
            continue;
        }
        throw Error(std::string("sendto ") + toString(to) + ": " + std::strerror(errno));
    }
    throw Error("sendto " + toString(to) + ": the socket stays busy");
}

int Socket::receive(uint8_t* buf, size_t cap, sockaddr_in6* from, int timeoutMs) {
    long long until = nowMs() + (timeoutMs > 0 ? timeoutMs : 0);
    for (;;) {
        socklen_t fromLen = sizeof *from;
        ssize_t n = ::recvfrom(fd_, buf, cap, 0, reinterpret_cast<sockaddr*>(from), &fromLen);
        if (n >= 0) {
            return static_cast<int>(n);
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            throw Error(std::string("recvfrom: ") + std::strerror(errno));
        }
        long long left = until - nowMs();
        if (left <= 0) {
            return -1;
        }
        pollfd p{fd_, POLLIN, 0};
        ::poll(&p, 1, static_cast<int>(left));
    }
}

void Socket::setMulticastInterface(unsigned scopeId) {
    ::setsockopt(fd_, IPPROTO_IPV6, IPV6_MULTICAST_IF, &scopeId, sizeof scopeId);
}

sockaddr_in6 resolve(const Target& target) {
    sockaddr_in6 a{};
    a.sin6_family = AF_INET6;
    a.sin6_port = htons(PORT);
    if (::inet_pton(AF_INET6, target.address.c_str(), &a.sin6_addr) != 1) {
        throw Error("not an IPv6 address: " + target.address);
    }
    a.sin6_scope_id = ::if_nametoindex(target.interface.c_str());
    if (a.sin6_scope_id == 0) {
        throw Error("no such network interface: " + target.interface);
    }
    return a;
}

sockaddr_in6 allNodes(unsigned scopeId) {
    sockaddr_in6 a{};
    a.sin6_family = AF_INET6;
    a.sin6_port = htons(PORT);
    ::inet_pton(AF_INET6, "ff02::1", &a.sin6_addr);
    a.sin6_scope_id = scopeId;
    return a;
}

bool sameHost(const sockaddr_in6& a, const sockaddr_in6& b) {
    return std::memcmp(&a.sin6_addr, &b.sin6_addr, sizeof a.sin6_addr) == 0;
}

std::string toString(const sockaddr_in6& a) {
    char text[INET6_ADDRSTRLEN] = "?";
    ::inet_ntop(AF_INET6, &a.sin6_addr, text, sizeof text);
    char ifname[IF_NAMESIZE] = "";
    std::string s = text;
    if (a.sin6_scope_id && ::if_indextoname(a.sin6_scope_id, ifname)) {
        s += std::string("%") + ifname;
    }
    return s;
}

} // namespace m65display::net
