#pragma once

#include <cstdint>

namespace net {

// Runs an in-process echo server on an OS-assigned loopback port and a
// client that connects, sends "ping", and asserts "ping" comes back.
// Proves the Asio C++20 coroutine transport end-to-end. Returns true on
// success. Real server/client modes are built out starting Phase 3.
bool self_test();

// Blocking echo server on the given port. Never returns under normal
// operation (Ctrl-C to stop).
void run_server(uint16_t port);

// Connects to host:port, sends "ping", prints what comes back, and returns.
// Exit code reflects whether the reply matched.
bool run_client(const char* host, uint16_t port);

} // namespace net
