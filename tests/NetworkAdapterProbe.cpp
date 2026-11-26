#include "stream/GroovyMister.h"

#include <iostream>

int main(int argc, char** argv)
{
    if (argc != 3) return 2;
    std::string error;
    mistercast::GroovyMister transport;
    if (!transport.connect(argv[1], false, mistercast::kDefaultModeline, error,
                           mistercast::GroovyMister::kDefaultPort, argv[2])) {
        std::cerr << error << '\n';
        return 1;
    }
    const auto& route = transport.route();
    std::cout << mistercast::udpEndpoint(route.local) << " -> "
              << mistercast::udpEndpoint(route.peer) << '\n';
}
