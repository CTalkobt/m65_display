// discover.cpp — find MEGA65s by their "mega65" announcement, and Target.
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>
#include <set>

#include "m65display/m65display.hpp"
#include "net.hpp"

namespace m65display {

std::string Target::toString() const {
    return address + "%" + interface;
}

Target Target::parse(const std::string& text) {
    auto pct = text.find('%');
    if (pct == std::string::npos || pct == 0 || pct + 1 == text.size()) {
        throw Error("expected address%interface (e.g. fe80::1234:56ff:fe78:9abc%eth0), got: " + text);
    }
    Target t{text.substr(0, pct), text.substr(pct + 1)};
    net::resolve(t);  // validates both parts
    return t;
}

namespace {

/** Indexes of the up interfaces with an IPv6 link-local address. */
std::set<unsigned> linkLocalInterfaces() {
    std::set<unsigned> out;
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) {
        return out;
    }
    for (ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET6 || !(i->ifa_flags & IFF_UP)) {
            continue;
        }
        auto* a = reinterpret_cast<sockaddr_in6*>(i->ifa_addr);
        if (IN6_IS_ADDR_LINKLOCAL(&a->sin6_addr)) {
            out.insert(a->sin6_scope_id ? a->sin6_scope_id : ::if_nametoindex(i->ifa_name));
        }
    }
    ::freeifaddrs(list);
    return out;
}

} // namespace

std::vector<Target> discover(int timeoutMs, bool firstOnly) {
    std::vector<Target> found;
    std::vector<int> fds;
    for (unsigned scope : linkLocalInterfaces()) {
        int fd = ::socket(AF_INET6, SOCK_DGRAM, 0);
        if (fd < 0) {
            continue;
        }
        int on = 1;
        ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof on);
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on);
        ipv6_mreq m{};
        ::inet_pton(AF_INET6, "ff02::1", &m.ipv6mr_multiaddr);
        m.ipv6mr_interface = scope;
        ::setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &m, sizeof m);
        // Each socket only hears its own interface.
        char name[IF_NAMESIZE] = "";
        if (::if_indextoname(scope, name)) {
            ::setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, name, std::strlen(name));
        }
        sockaddr_in6 any{};
        any.sin6_family = AF_INET6;
        any.sin6_port = htons(net::PORT);
        any.sin6_addr = in6addr_any;
        if (::bind(fd, reinterpret_cast<sockaddr*>(&any), sizeof any) != 0) {
            ::close(fd);
            continue;
        }
        fds.push_back(fd);
    }
    if (fds.empty()) {
        throw Error("no network interface with an IPv6 link-local address (discovery needs IPv6)");
    }

    long long until = net::nowMs() + timeoutMs;
    while (net::nowMs() < until && !(firstOnly && !found.empty())) {
        std::vector<pollfd> polls;
        for (int fd : fds) {
            polls.push_back({fd, POLLIN, 0});
        }
        int left = static_cast<int>(until - net::nowMs());
        if (::poll(polls.data(), polls.size(), left > 0 ? left : 0) <= 0) {
            continue;
        }
        for (auto& p : polls) {
            if (!(p.revents & POLLIN)) {
                continue;
            }
            uint8_t buf[2048];
            sockaddr_in6 from{};
            socklen_t len = sizeof from;
            ssize_t n = ::recvfrom(p.fd, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &len);
            if (n != 6 || std::memcmp(buf, "mega65", 6) != 0) {
                continue;
            }
            char text[INET6_ADDRSTRLEN];
            char ifname[IF_NAMESIZE] = "";
            ::inet_ntop(AF_INET6, &from.sin6_addr, text, sizeof text);
            ::if_indextoname(from.sin6_scope_id, ifname);
            Target t{text, ifname};
            bool seen = false;
            for (auto& f : found) {
                seen = seen || (f.address == t.address && f.interface == t.interface);
            }
            if (!seen) {
                found.push_back(t);
            }
        }
    }
    for (int fd : fds) {
        ::close(fd);
    }
    return found;
}

} // namespace m65display
