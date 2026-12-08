// net.hpp — the few socket calls m65display needs (IPv6 UDP, POSIX).
#pragma once

#include <netinet/in.h>

#include <cstddef>
#include <cstdint>
#include <string>

#include "m65display/m65display.hpp"

namespace m65display::net {

constexpr uint16_t PORT = 4510;

/** Milliseconds from a steady clock. */
long long nowMs();
void sleepMs(int ms);

/** An open IPv6 UDP socket, closed when destroyed. */
class Socket {
public:
    Socket();  ///< unbound (the system picks a port on first send)
    ~Socket();
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    int fd() const { return fd_; }
    void sendTo(const sockaddr_in6& to, const void* bytes, size_t len);
    /** Receive one datagram within timeoutMs; -1 if none came. */
    int receive(uint8_t* buf, size_t cap, sockaddr_in6* from, int timeoutMs);
    /** Multicast leaves through this interface. */
    void setMulticastInterface(unsigned scopeId);

private:
    int fd_ = -1;
};

/** The target's address, port 4510. Throws Error. */
sockaddr_in6 resolve(const Target& target);
/** ff02::1 (all nodes) on the target's interface, port 4510. */
sockaddr_in6 allNodes(unsigned scopeId);
bool sameHost(const sockaddr_in6& a, const sockaddr_in6& b);
std::string toString(const sockaddr_in6& a);

} // namespace m65display::net
