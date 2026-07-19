#include "relay_server.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

int main(int argc, char** argv) {
    if (argc < 2 || argc > 4) {
        std::fprintf(stderr, "usage: %s <port> [--data-dir DIR]\n", argv[0]);
        return 2;
    }
    const auto port = static_cast<uint16_t>(std::atoi(argv[1]));

    std::filesystem::path dataDir = "."; // per-room <docName>.snapshot/.oplog live here.
    if (argc == 4) {
        if (std::strcmp(argv[2], "--data-dir") != 0) {
            std::fprintf(stderr, "usage: %s <port> [--data-dir DIR]\n", argv[0]);
            return 2;
        }
        dataDir = argv[3];
    } else if (argc == 3) {
        std::fprintf(stderr, "usage: %s <port> [--data-dir DIR]\n", argv[0]);
        return 2;
    }

    net::runRelayServerBlocking(port, /*numThreads=*/2, std::move(dataDir));
    return 0;
}
