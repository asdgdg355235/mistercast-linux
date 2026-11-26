#include "net/UdpSocket.h"

#include <arpa/inet.h>
#include <net/if.h>
#include <netdb.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

namespace mistercast {
namespace {

struct Socket {
    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP);
    ~Socket() { if (fd >= 0) ::close(fd); }

    int release()
    {
        const int result = fd;
        fd = -1;
        return result;
    }
};

bool readLocal(int fd, UdpRoute& route, std::string& error)
{
    socklen_t length = sizeof(route.local);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&route.local), &length) == 0)
        return true;
    error = udpSocketError("Unable to read UDP local endpoint", route.adapter, errno);
    return false;
}

bool bindDevice(int fd, const UdpRoute& route, std::string& error)
{
    if (route.adapter.empty()) return true;
    const auto length = static_cast<socklen_t>(route.adapter.size() + 1);
    if (::setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, route.adapter.c_str(), length) < 0) {
        error = udpSocketError("Unable to bind UDP socket to " + route.adapter, {}, errno);
        return false;
    }

    char name[IF_NAMESIZE]{};
    socklen_t size = sizeof(name);
    if (::getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, name, &size) < 0) {
        error = udpSocketError("Unable to verify UDP binding on " + route.adapter, route.adapter, errno);
        return false;
    }
    if (name != route.adapter || ::if_nametoindex(name) != route.interfaceIndex) {
        error = "UDP socket binding does not match network adapter " + route.adapter;
        return false;
    }
    return true;
}

bool bindLocal(int fd, const UdpRoute& route, std::string& error)
{
    auto local = route.local;
    local.sin_port = 0;
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == 0)
        return true;
    error = udpSocketError("Unable to bind UDP socket to " + udpEndpoint(local), route.adapter, errno);
    return false;
}

} // namespace

std::string udpEndpoint(const sockaddr_in& endpoint)
{
    char address[INET_ADDRSTRLEN]{};
    ::inet_ntop(AF_INET, &endpoint.sin_addr, address, sizeof(address));
    return std::string(address) + ":" + std::to_string(ntohs(endpoint.sin_port));
}

std::string udpSocketError(const std::string& operation, const std::string& adapter, int code)
{
    auto error = operation + ": " + std::strerror(code);
    if (!adapter.empty() && (code == EACCES || code == EPERM))
        error += " (check socket permissions, firewall rules and VPN policy)";
    return error;
}

std::string udpAdapterError(int fd, const UdpRoute& route)
{
    if (route.adapter.empty()) return {};
    const auto missing = "Network adapter " + route.adapter + " is unavailable";
    if (route.adapter.size() >= IF_NAMESIZE || route.adapter.find('\0') != std::string::npos ||
        route.interfaceIndex == 0 || ::if_nametoindex(route.adapter.c_str()) != route.interfaceIndex)
        return missing;

    ifreq flags{};
    std::memcpy(flags.ifr_name, route.adapter.c_str(), route.adapter.size() + 1);
    if (::ioctl(fd, SIOCGIFFLAGS, &flags) < 0) {
        if (errno == ENODEV) return missing;
        return udpSocketError("Unable to read network adapter state for " + route.adapter, route.adapter, errno);
    }
    if (!(flags.ifr_flags & IFF_UP)) return "Network adapter " + route.adapter + " is down";
    if (!(flags.ifr_flags & IFF_RUNNING)) return "Network adapter " + route.adapter + " has no active link";

    // Linux SIOCGIFCONF lists IPv4 addresses, including secondary addresses.
    ifconf size{};
    if (::ioctl(fd, SIOCGIFCONF, &size) < 0)
        return udpSocketError("Unable to enumerate IPv4 addresses", route.adapter, errno);
    std::vector<ifreq> addresses(size.ifc_len / sizeof(ifreq) + 8);
    ifconf list{};
    for (;;) {
        list.ifc_len = static_cast<int>(addresses.size() * sizeof(ifreq));
        list.ifc_req = addresses.data();
        if (::ioctl(fd, SIOCGIFCONF, &list) < 0)
            return udpSocketError("Unable to enumerate IPv4 addresses", route.adapter, errno);
        if (static_cast<std::size_t>(list.ifc_len) < addresses.size() * sizeof(ifreq)) break;
        addresses.resize(addresses.size() * 2);
    }

    for (int i = 0; i < list.ifc_len / static_cast<int>(sizeof(ifreq)); ++i) {
        const auto& entry = addresses[i];
        const std::string_view name(entry.ifr_name, strnlen(entry.ifr_name, IF_NAMESIZE));
        if (name.substr(0, name.find(':')) != route.adapter || entry.ifr_addr.sa_family != AF_INET)
            continue;
        sockaddr_in address{};
        std::memcpy(&address, &entry.ifr_addr, sizeof(address));
        if (address.sin_addr.s_addr != INADDR_ANY &&
            (route.local.sin_addr.s_addr == INADDR_ANY ||
             route.local.sin_addr.s_addr == address.sin_addr.s_addr))
            return {};
    }

    return "Network adapter " + route.adapter +
        (route.local.sin_addr.s_addr == INADDR_ANY
            ? " has no usable IPv4 address"
            : " no longer owns the UDP source address " + udpEndpoint(route.local));
}

int openRoutedUdp(const std::string& host, std::uint16_t port,
                  const std::string& selectedAdapter, UdpRoute& route, std::string& error,
                  const UdpRoute* mediaRoute)
{
    route = {};
    route.adapter = mediaRoute ? mediaRoute->adapter : selectedAdapter;
    const auto& adapter = route.adapter;
    if (!adapter.empty()) {
        route.interfaceIndex = mediaRoute ? mediaRoute->interfaceIndex : ::if_nametoindex(adapter.c_str());
        Socket probe;
        if (probe.fd < 0) {
            error = udpSocketError("Unable to create UDP socket", adapter, errno);
            return -1;
        }
        error = udpAdapterError(probe.fd, route);
        if (!error.empty()) return -1;
    }

    const auto connectPeer = [&](const sockaddr_in& peer) {
        Socket socket;
        if (socket.fd < 0) {
            error = udpSocketError("Unable to create UDP socket", adapter, errno);
            return -1;
        }
        route.peer = peer;
        route.local = mediaRoute ? mediaRoute->local : sockaddr_in{};
        if (!bindDevice(socket.fd, route, error) ||
            (mediaRoute && !bindLocal(socket.fd, route, error))) return -1;

        // A device-bound UDP connect runs Linux policy routing and picks the
        // source IPv4 for this destination. No probe datagram is sent.
        if (::connect(socket.fd, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer)) < 0) {
            const auto operation = adapter.empty() ? "Unable to connect UDP socket" :
                "No usable route to " + udpEndpoint(peer) + " through " + adapter;
            error = udpSocketError(operation, adapter, errno);
            return -1;
        }
        if (!readLocal(socket.fd, route, error)) return -1;
        if (!adapter.empty()) {
            const auto validationError = udpAdapterError(socket.fd, route);
            if (!validationError.empty()) {
                error = "No usable route to " + udpEndpoint(peer) + " through " + adapter +
                    " (" + validationError + ")";
                return -1;
            }
        }
        error.clear();
        return socket.release();
    };

    if (mediaRoute) {
        auto peer = mediaRoute->peer;
        peer.sin_port = htons(port);
        return connectPeer(peer);
    }

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    addrinfo* addresses = nullptr;
    const int result = ::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &addresses);
    if (result != 0) {
        error = "Unable to resolve MiSTer host " + host + ": " + gai_strerror(result);
        return -1;
    }
    const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> resolved(addresses, freeaddrinfo);
    error = "No IPv4 address found for MiSTer host " + host;
    for (auto* address = addresses; address; address = address->ai_next) {
        sockaddr_in peer{};
        std::memcpy(&peer, address->ai_addr, sizeof(peer));
        const int fd = connectPeer(peer);
        if (fd >= 0) return fd;
    }
    return -1;
}

int openBoundUdp(UdpRoute& route, std::string& error)
{
    Socket socket;
    if (socket.fd < 0) {
        error = udpSocketError("Unable to create controller UDP socket", route.adapter, errno);
        return -1;
    }
    if (!bindDevice(socket.fd, route, error) || !bindLocal(socket.fd, route, error) ||
        !readLocal(socket.fd, route, error)) return -1;
    error = udpAdapterError(socket.fd, route);
    return error.empty() ? socket.release() : -1;
}

} // namespace mistercast
