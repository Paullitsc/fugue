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
//
// Phase 4 adds two room-strand-guarded responsibilities alongside the
// Sync-handshake ones above, kept STRUCTURALLY separate from
// crdt::Document/OpBuffer (see the "awareness never touches Document
// state" acceptance criterion in plans/phase-4-presence-persistence.md):
//   - Awareness relay (broadcastAwarenessOnStrand): pure frame forwarding
//     between room members plus a little Session-local bookkeeping
//     (Session::lastAwarenessClock, for the disconnect-null below) -- never
//     reads or writes Room::doc/buf.
//   - Persistence (Room::writer, a crdt::storage::Writer): READS
//     Room::doc via its public accessors (items()/stateVector()) to build
//     a snapshot, exactly the way any other caller of crdt/storage.h does;
//     it does not touch awareness state at all.

#include "awareness.h"
#include "document.h"
#include "op_buffer.h"
#include "protocol.h"
#include "storage.h"
#include "suggestion.h"

#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/steady_timer.hpp>
#include <asio/strand.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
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

// Each room's persistence (Room::writer) is flushed to disk on this
// interval, in addition to whatever save/quit-triggered flushes clients of
// crdt/storage.h do on their own side -- see the durability trade-off note
// in crdt/storage.h: not per-op, a bounded window of unwritten edits is the
// accepted cost.
inline constexpr std::chrono::seconds kRoomFlushInterval{5};

class RelayServer {
public:
    // `dataDir` is where every room's `<docName>.snapshot`/`.oplog` files
    // live (see crdt/storage.h) -- one room's files are
    // `dataDir / docName`. Defaults to the current working directory so
    // existing call sites (tests, relay_server_main.cpp without an
    // explicit flag) keep working unchanged; relay_server_main.cpp exposes
    // it as `--data-dir` so a real demo/deployment doesn't litter whatever
    // directory it happens to be launched from.
    explicit RelayServer(asio::io_context& ctx, std::filesystem::path dataDir = ".");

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
        std::string reason;          // set when !ok.
        std::string roomInfo;        // set when ok.
        std::uint8_t colorIndex = 0; // set when ok -- see Welcome::colorIndex.
    };
    asio::awaitable<JoinOutcome> joinRoomOnStrand(std::shared_ptr<Room> room,
                                                  std::shared_ptr<Session> session);
    // Removes `session` from the room and, if it had ever broadcast any
    // awareness state, injects a synthesized `state=null` entry for its
    // clientId to whoever's left (faster-than-timeout cursor removal --
    // this is documented as OUR extension beyond the OVERVIEW.md schema in
    // docs/WIRE_FORMAT.md). Purely session/member-list + awareness-frame
    // bookkeeping; does not touch room->doc.
    asio::awaitable<void> leaveRoomOnStrand(std::shared_ptr<Room> room,
                                            std::shared_ptr<Session> session);
    struct SyncReply {
        std::vector<crdt::Op> missingFromClient; // -> SyncStep2 to send back.
        crdt::StateVector serverStateVector;     // -> our own SyncStep1 to send back.
    };
    asio::awaitable<SyncReply> handleSyncStep1OnStrand(std::shared_ptr<Room> room,
                                                       crdt::StateVector clientStateVector);
    // Applies `ops` to the room document, persists them (Room::writer,
    // buffered -- see crdt/storage.h), and broadcasts an Update to every
    // OTHER member. A member whose bounded outbound queue is already full
    // gets its socket force-closed (backpressure policy: drop a slow
    // reader rather than stall the room -- see docs/WIRE_FORMAT.md).
    asio::awaitable<void> applyAndBroadcastOnStrand(std::shared_ptr<Room> room,
                                                    std::shared_ptr<Session> from,
                                                    std::vector<crdt::Op> ops);
    // Relays an Awareness frame to every OTHER room member (same
    // backpressure policy as above) and records the sender's own newest
    // clock (Session::lastAwarenessClock) for leaveRoomOnStrand's
    // disconnect-null message. Never touches room->doc/buf.
    asio::awaitable<void> broadcastAwarenessOnStrand(std::shared_ptr<Room> room,
                                                     std::shared_ptr<Session> from,
                                                     AwarenessMessage msg);
    // Phase 5: relays a Suggestion-protocol message (Propose/Withdraw/
    // Resolved) to every OTHER room member -- same relay-only, no-persist,
    // no-Document-touch pattern as broadcastAwarenessOnStrand (see
    // net/suggestion.h's own file comment on why suggestions are ephemeral
    // like presence, not CRDT state).
    asio::awaitable<void> broadcastSuggestionOnStrand(std::shared_ptr<Room> room,
                                                      std::shared_ptr<Session> from,
                                                      SuggestionMessage msg);
    // Sends `frame` to every member of `room` except `except` (nullptr =
    // no exclusion), force-closing the socket of anyone whose outbound
    // queue is already full rather than blocking the rest of the room.
    // Shared by applyAndBroadcastOnStrand, broadcastAwarenessOnStrand, and
    // the disconnect-null send in leaveRoomOnStrand. Synchronous (not a
    // coroutine): try_send never blocks, and closing a socket doesn't
    // require awaiting anything either.
    void broadcastFrameOnStrand(const std::shared_ptr<Room>& room,
                                const std::shared_ptr<Session>& except,
                                const std::vector<std::byte>& frame);

    // Periodically flushes a room's persistence writer (kRoomFlushInterval)
    // for the room's entire lifetime -- spawned once, onto room->strand, at
    // room-creation time. Ends (via the caught exception) when the timer is
    // cancelled/errors, e.g. server shutdown.
    asio::awaitable<void> roomFlushLoop(std::shared_ptr<Room> room);

    asio::io_context& ctx_;
    std::filesystem::path dataDir_;
    asio::strand<asio::any_io_executor> registryStrand_;
    std::unordered_map<std::string, std::shared_ptr<Room>> rooms_; // registryStrand_-guarded.
    std::optional<asio::ip::tcp::acceptor> acceptor_;
};

// Blocking helper for a real server process (see relay_server_main.cpp):
// builds its own io_context, binds a RelayServer to `port`/`dataDir`, and
// runs `numThreads` OS threads calling io_context::run() (default > 1
// deliberately, so the strand discipline above is exercised by genuine
// concurrent execution -- the whole point of building this under TSan).
// Never returns under normal operation.
void runRelayServerBlocking(std::uint16_t port,
                            unsigned numThreads = 2,
                            std::filesystem::path dataDir = ".");

} // namespace net
