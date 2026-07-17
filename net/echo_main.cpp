#include "echo.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage:\n"
                 "  %s --self-test\n"
                 "  %s server <port>\n"
                 "  %s client <host> <port>\n",
                 argv0,
                 argv0,
                 argv0);
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "--self-test") == 0) {
        bool ok = net::self_test();
        std::printf(ok ? "self-test: ok\n" : "self-test: FAILED\n");
        return ok ? 0 : 1;
    }
    if (argc == 3 && std::strcmp(argv[1], "server") == 0) {
        net::run_server(static_cast<uint16_t>(std::atoi(argv[2])));
        return 0;
    }
    if (argc == 4 && std::strcmp(argv[1], "client") == 0) {
        bool ok = net::run_client(argv[2], static_cast<uint16_t>(std::atoi(argv[3])));
        return ok ? 0 : 1;
    }
    usage(argv[0]);
    return 2;
}
