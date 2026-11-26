#pragma once

#include <netinet/in.h>

#include <cstdint>
#include <string>

namespace mistercast {

struct UdpRoute {
    sockaddr_in local{};
    sockaddr_in peer{};
    std::string adapter;
    unsigned interfaceIndex{};
};

int openRoutedUdp(const std::string& host, std::uint16_t port,
                  const std::string& selectedAdapter, UdpRoute& route, std::string& error,
                  const UdpRoute* mediaRoute = nullptr);
int openBoundUdp(UdpRoute& route, std::string& error);
std::string udpAdapterError(int fd, const UdpRoute& route);
std::string udpEndpoint(const sockaddr_in& endpoint);
std::string udpSocketError(const std::string& operation, const std::string& adapter, int code);

} // namespace mistercast
