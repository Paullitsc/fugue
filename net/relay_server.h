#pragma once

// Headless multi-room relay server. See plans/phase-3-network.md section
// 3.2 and docs/WIRE_FORMAT.md for the protocol this implements.
//
// Concurrency model (the part TSan actually checks): the server runs its
// io_context on 1+ OS threads. Every connection's read/write coroutines run
// on that connection's own strand. Each room's crdt::Document + OpBuffer +
// member list is touched ONLY from that room's own strand -- any session
// coroutine that needs to read or mutate room state dispatches the work
// onto room->strand via `co_await asio::co_spawn(room->strand, ..., use_awaitable)`
// and the calling coroutine transparently resumes back on its own
// (connection) strand afterward. A separate, single "registry" strand
// guards the docName -> Room map itself (only touched at first-join time).

#include "protocol.h"

#include "document.h"
#include "op_buffer.h"

#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/strand.hpp>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace net {

// Reserved for the server's own headless replica in each room -- no client
// may claim this id (see docs/WIRE_FORMAT.md "Agent id assignment").
inline constexpr crdt::AgentId kServerAgentId = 0;

class RelayServer {
public:
    explicit RelayServer(asio::io_context& ctx);

    RelayServer(const RelayServer&) = delete;
    RelayServer& operator=(const RelayServer&) = delete;

    // Binds a TCP acceptor to `port` (0 = OS-assigned) and starts the
    // accept loop as a detached coroutine on ctx_. Returns the bound port.
    std::uint16_t start(std::uint16_t port = 0);

    // Stops accepting new connections. Existing sessions are unaffected --
    // full teardown for tests is the standard asio pattern: stop the
    // io_context (ctx.stop()) and join whatever threads were running
    // ctx.run(); destroying the (now-idle) RelayServer/session objects
    // afterward is safe without any further coordination.
    void stop();

private:
    struct Room;
    struct Session;

    asio::awaitable<void> acceptLoop(); // reads/uses acceptor_ directly.
    asio::awaitable<void> runSession(std::shared_ptr<Session> session);
    asio::awaitable<void> sessionWriter(std::shared_ptr<Session> session);

    // Dispatched onto registryStrand_.
    asio::awaitable<std::shared_ptr<Room>> findOrCreateRoom(std::string docName);

    // Everything below is dispatched onto a specific room's strand by the
    // caller (see runSession) -- these are never called directly off-strand.
    struct JoinOutcome {
        bool ok = false;
        std::string reason;   // set when !ok.
        std::string roomInfo; // set when ok.
    };
    asio::awaitable<JoinOutcome> joinRoomOnStrand(std::shared_ptr<Room> room,
                                                   std::shared_ptr<Session> session);
    asio::awaitable<void> leaveRoomOnStrand(std::shared_ptr<Room> room,
                                             std::shared_ptr<Session> session);
    struct SyncReply {
        std::vector<crdt::Op> missingFromClient; // -> SyncStep2 to send back.
        crdt::StateVector serverStateVector;      // -> our own SyncStep1 to send back.
    };
    asio::awaitable<SyncReply> handleSyncStep1OnStrand(std::shared_ptr<Room> room,
                                                        crdt::StateVector clientStateVector);
    // Applies `ops` to the room document and broadcasts an Update to every
    // OTHER member. A member whose bounded outbound queue is already full
    // gets its socket force-closed (backpressure policy: drop a slow
    // reader rather than stall the room -- see docs/WIRE_FORMAT.md).
    asio::awaitable<void> applyAndBroadcastOnStrand(std::shared_ptr<Room> room,
                                                     std::shared_ptr<Session> from,
                                                     std::vector<crdt::Op> ops);

    asio::io_context& ctx_;
    asio::strand<asio::any_io_executor> registryStrand_;
    std::unordered_map<std::string, std::shared_ptr<Room>> rooms_; // registryStrand_-guarded.
    std::optional<asio::ip::tcp::acceptor> acceptor_;
};

// Blocking helper for a real server process (see relay_server_main.cpp):
// builds its own io_context, binds a RelayServer to `port`, and runs
// `numThreads` OS threads calling io_context::run() (default > 1
// deliberately, so the strand discipline above is exercised by genuine
// concurrent execution -- the whole point of building this under TSan).
// Never returns under normal operation.
void runRelayServerBlocking(std::uint16_t port, unsigned numThreads = 2);

} // namespace net
