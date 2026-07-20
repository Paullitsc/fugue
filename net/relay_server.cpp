#include "relay_server.h"

#include "framing.h"

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <cstdio>
#include <thread>
#include <vector>

using asio::awaitable;
using asio::co_spawn;
using asio::use_awaitable;
using asio::ip::tcp;

namespace net {

namespace {
// Bounded per-session outbound queue. A member whose queue is already this
// full when we try to broadcast into it gets dropped (socket force-closed)
// rather than letting one slow reader stall broadcasts to the rest of the
// room -- see docs/WIRE_FORMAT.md "Backpressure."
constexpr std::size_t kOutboxCapacity = 256;
} // namespace

struct RelayServer::Session : std::enable_shared_from_this<Session> {
    Session(tcp::socket sock,
            asio::strand<asio::any_io_executor> strand,
            asio::any_io_executor channelEx)
        : socket(std::move(sock)), connStrand(std::move(strand)),
          outbox(channelEx, kOutboxCapacity) {}

    tcp::socket socket;
    asio::strand<asio::any_io_executor> connStrand;
    asio::experimental::concurrent_channel<void(std::error_code, std::vector<std::byte>)> outbox;

    std::shared_ptr<Room> room;
    crdt::AgentId agentId = 0;
    std::string clientName;
    std::string docName;
    std::uint8_t colorIndex = 0; // set in joinRoomOnStrand; echoed in Welcome.
    // Newest clock this session has broadcast for ITS OWN clientId (0 if
    // it never has). Only ever read/written on room->strand, same as
    // everything else Session-shaped that room code touches. Used to mint
    // a strictly-newer clock for the synthesized disconnect-null entry in
    // leaveRoomOnStrand -- see docs/WIRE_FORMAT.md.
    std::uint64_t lastAwarenessClock = 0;
};

struct RelayServer::Room {
    Room(asio::strand<asio::any_io_executor> s,
         crdt::Document initialDoc,
         std::filesystem::path storagePath)
        : strand(std::move(s)), doc(std::move(initialDoc)), buf(doc), flushTimer(strand),
          writer(std::move(storagePath), doc) {}

    asio::strand<asio::any_io_executor> strand;
    crdt::Document doc;
    crdt::OpBuffer buf;
    std::vector<std::shared_ptr<Session>> members;    // strand-guarded.
    std::unordered_set<crdt::AgentId> activeAgentIds; // strand-guarded.
    std::string docName;
    asio::steady_timer flushTimer; // roomFlushLoop's wait handle -- strand-guarded.
    crdt::storage::Writer writer;  // Phase 4 persistence -- strand-guarded, reads doc only.
};

RelayServer::RelayServer(asio::io_context& ctx, std::filesystem::path dataDir)
    : ctx_(ctx), dataDir_(std::move(dataDir)),
      registryStrand_(asio::make_strand(asio::any_io_executor(ctx.get_executor()))) {}

std::uint16_t RelayServer::start(std::uint16_t port) {
    acceptor_.emplace(ctx_, tcp::endpoint(tcp::v4(), port));
    const std::uint16_t boundPort = acceptor_->local_endpoint().port();
    co_spawn(ctx_, acceptLoop(), asio::detached);
    return boundPort;
}

void RelayServer::stop() {
    asio::post(ctx_, [this] {
        if (acceptor_) {
            std::error_code ec;
            acceptor_->close(ec);
        }
    });
}

awaitable<void> RelayServer::acceptLoop() {
    try {
        for (;;) {
            tcp::socket socket = co_await acceptor_->async_accept(use_awaitable);
            auto connStrand = asio::make_strand(asio::any_io_executor(ctx_.get_executor()));
            auto channelEx = asio::any_io_executor(ctx_.get_executor());
            auto session =
                std::make_shared<Session>(std::move(socket), std::move(connStrand), channelEx);
            co_spawn(session->connStrand, runSession(session), asio::detached);
        }
    } catch (const std::exception&) {
        // Acceptor closed (stop()) or a transient accept error -- either
        // way, the accept loop just ends; existing sessions are unaffected.
    }
}

awaitable<void> RelayServer::sessionWriter(std::shared_ptr<Session> session) {
    try {
        for (;;) {
            std::vector<std::byte> frame = co_await session->outbox.async_receive(use_awaitable);
            co_await asio::async_write(session->socket, asio::buffer(frame), use_awaitable);
        }
    } catch (const std::exception&) {
        // Outbox closed, or the write itself failed -- either way the
        // connection is done for; force the socket closed so the reader
        // side (runSession's readFrame loop) unblocks too.
        std::error_code ec;
        session->socket.close(ec);
    }
}

awaitable<void> RelayServer::runSession(std::shared_ptr<Session> session) {
    co_spawn(session->connStrand, sessionWriter(session), asio::detached);

    bool joined = false;
    try {
        // ---- Handshake: expect Hello first. ----
        auto firstFrame = co_await readFrame(session->socket);
        if (!firstFrame) {
            std::fprintf(stderr,
                         "[relay] handshake failed: malformed frame (%s)\n",
                         std::string(toString(firstFrame.error())).c_str());
            session->outbox.close();
            co_return;
        }
        auto* control = std::get_if<ControlMessage>(&*firstFrame);
        auto* hello = control ? std::get_if<Hello>(control) : nullptr;
        if (!hello) {
            std::fprintf(stderr, "[relay] handshake failed: expected Hello first\n");
            session->outbox.close();
            co_return;
        }
        if (hello->protocolVersion != kProtocolVersion) {
            co_await writeFrame(
                session->socket,
                TopType::Control,
                encodeControl(ControlMessage{Reject{.reason = "unsupported protocol version"}}));
            session->outbox.close();
            co_return;
        }
        if (hello->docName.empty()) {
            co_await writeFrame(
                session->socket,
                TopType::Control,
                encodeControl(ControlMessage{Reject{.reason = "docName must not be empty"}}));
            session->outbox.close();
            co_return;
        }
        if (hello->agentId == kServerAgentId) {
            co_await writeFrame(
                session->socket,
                TopType::Control,
                encodeControl(ControlMessage{Reject{.reason = "agent id 0 is reserved"}}));
            session->outbox.close();
            co_return;
        }

        session->clientName = hello->clientName;
        session->docName = hello->docName;
        session->agentId = hello->agentId;

        auto room = co_await findOrCreateRoom(hello->docName);
        session->room = room;

        JoinOutcome outcome =
            co_await co_spawn(room->strand, joinRoomOnStrand(room, session), use_awaitable);
        if (!outcome.ok) {
            co_await writeFrame(session->socket,
                                TopType::Control,
                                encodeControl(ControlMessage{Reject{.reason = outcome.reason}}));
            session->outbox.close();
            co_return;
        }
        joined = true;

        co_await writeFrame(
            session->socket,
            TopType::Control,
            encodeControl(ControlMessage{Welcome{.agentId = session->agentId,
                                                 .roomInfo = outcome.roomInfo,
                                                 .colorIndex = outcome.colorIndex}}));

        std::fprintf(stderr,
                     "[relay] join: doc=%s agent=%llu name=%s (%s)\n",
                     session->docName.c_str(),
                     static_cast<unsigned long long>(session->agentId),
                     session->clientName.c_str(),
                     outcome.roomInfo.c_str());

        // ---- Message pump. ----
        for (;;) {
            auto frame = co_await readFrame(session->socket);
            if (!frame) {
                std::fprintf(stderr,
                             "[relay] agent %llu: malformed frame (%s), dropping\n",
                             static_cast<unsigned long long>(session->agentId),
                             std::string(toString(frame.error())).c_str());
                break;
            }

            if (auto* sync = std::get_if<SyncMessage>(&*frame)) {
                if (auto* step1 = std::get_if<SyncStep1>(sync)) {
                    // Server must answer with BOTH its own diff for the
                    // client (SyncStep2) AND its own SyncStep1 -- omitting
                    // the latter means offline client edits would never
                    // get pulled back by the client's own follow-up
                    // SyncStep2, since the client would never learn what
                    // the server is missing.
                    SyncReply reply =
                        co_await co_spawn(room->strand,
                                          handleSyncStep1OnStrand(room, step1->stateVector),
                                          use_awaitable);
                    co_await writeFrame(
                        session->socket,
                        TopType::Sync,
                        encodeSync(SyncMessage{SyncStep2{.ops = reply.missingFromClient}}));
                    co_await writeFrame(
                        session->socket,
                        TopType::Sync,
                        encodeSync(SyncMessage{SyncStep1{.stateVector = reply.serverStateVector}}));
                } else if (auto* step2 = std::get_if<SyncStep2>(sync)) {
                    co_await co_spawn(room->strand,
                                      applyAndBroadcastOnStrand(room, session, step2->ops),
                                      use_awaitable);
                } else if (auto* update = std::get_if<Update>(sync)) {
                    co_await co_spawn(room->strand,
                                      applyAndBroadcastOnStrand(room, session, update->ops),
                                      use_awaitable);
                }
            } else if (auto* awareness = std::get_if<AwarenessMessage>(&*frame)) {
                co_await co_spawn(room->strand,
                                  broadcastAwarenessOnStrand(room, session, *awareness),
                                  use_awaitable);
            } else if (auto* suggestion = std::get_if<SuggestionMessage>(&*frame)) {
                co_await co_spawn(room->strand,
                                  broadcastSuggestionOnStrand(room, session, *suggestion),
                                  use_awaitable);
            }
            // A repeated Control message after handshake is silently
            // ignored rather than treated as a protocol violation.
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[relay] session error: %s\n", e.what());
    }

    if (joined) {
        co_await co_spawn(
            session->room->strand, leaveRoomOnStrand(session->room, session), use_awaitable);
        std::fprintf(stderr,
                     "[relay] leave: doc=%s agent=%llu name=%s\n",
                     session->docName.c_str(),
                     static_cast<unsigned long long>(session->agentId),
                     session->clientName.c_str());
    }
    session->outbox.close();
    std::error_code ec;
    session->socket.close(ec);
}

awaitable<std::shared_ptr<RelayServer::Room>> RelayServer::findOrCreateRoom(std::string docName) {
    co_return co_await co_spawn(
        registryStrand_,
        [this, docName]() -> awaitable<std::shared_ptr<Room>> {
            auto it = rooms_.find(docName);
            if (it != rooms_.end())
                co_return it->second;

            // Local-first persistence, server side (Phase 4): same
            // mechanism a client uses, per docName -- load whatever's on
            // disk from a previous run (or start empty, the normal case
            // for a genuinely new document) BEFORE the room is usable.
            // Synchronous file I/O on the registry strand -- fine here
            // (this only runs once, at a room's first join, not per
            // message) even though it's a departure from this codebase's
            // otherwise-all-coroutine style; crdt/storage.h has no async
            // variant and this project didn't build one (see
            // docs/WIRE_FORMAT.md's persistence section).
            const std::filesystem::path storagePath = dataDir_ / docName;
            crdt::storage::LoadResult loaded = crdt::storage::load(storagePath, kServerAgentId);
            for (const std::string& warning : loaded.warnings) {
                std::fprintf(stderr,
                             "[relay] doc=%s: persistence warning: %s\n",
                             docName.c_str(),
                             warning.c_str());
            }

            auto room = std::make_shared<Room>(
                asio::make_strand(asio::any_io_executor(ctx_.get_executor())),
                std::move(loaded.document),
                storagePath);
            room->docName = docName;
            rooms_.emplace(docName, room);
            std::fprintf(stderr,
                         "[relay] room created: %s (%zu op(s) replayed from persistence)\n",
                         docName.c_str(),
                         loaded.opsReplayed);

            co_spawn(room->strand, roomFlushLoop(room), asio::detached);
            co_return room;
        },
        use_awaitable);
}

awaitable<RelayServer::JoinOutcome>
RelayServer::joinRoomOnStrand(std::shared_ptr<Room> room, std::shared_ptr<Session> session) {
    if (room->activeAgentIds.contains(session->agentId)) {
        co_return JoinOutcome{
            .ok = false,
            .reason = "agent id already active in this room (astronomically unlikely random-id "
                      "collision, or a duplicate connection) -- reconnect will pick a new one",
        };
    }
    // Presence color, round-robin over the palette by JOIN POSITION (not
    // agent id -- agent ids are random 64-bit values, not sequential; see
    // docs/WIRE_FORMAT.md "Agent id assignment"). The palette's actual
    // colors live in editor/palette.h, kept out of net/ since color is a
    // rendering concern -- this is just an index.
    const auto colorIndex = static_cast<std::uint8_t>(room->members.size() % kAwarenessPaletteSize);
    session->colorIndex = colorIndex;

    room->activeAgentIds.insert(session->agentId);
    room->members.push_back(session);
    co_return JoinOutcome{
        .ok = true,
        .roomInfo = std::to_string(room->members.size()) + " member(s)",
        .colorIndex = colorIndex,
    };
}

awaitable<void> RelayServer::leaveRoomOnStrand(std::shared_ptr<Room> room,
                                               std::shared_ptr<Session> session) {
    room->activeAgentIds.erase(session->agentId);
    std::erase(room->members, session);

    // Faster-than-timeout cursor removal: only if this session ever
    // actually broadcast an awareness entry (lastAwarenessClock > 0 --
    // sending nothing is common for a very short-lived connection, and
    // there's nothing useful to null out in that case). The clock must be
    // STRICTLY newer than anything this clientId has sent so peers' LWW
    // merge doesn't discard it as stale.
    if (session->lastAwarenessClock > 0) {
        const AwarenessMessage nullMsg{
            .entries = {AwarenessEntry{.clientId = session->agentId,
                                       .clock = session->lastAwarenessClock + 1,
                                       .state = std::nullopt}}};
        const std::vector<std::byte> body = encodeAwareness(nullMsg);
        const std::vector<std::byte> frame = encodeFrame(TopType::Awareness, body);
        // `session` already removed from room->members above, so no
        // exclusion is needed -- it wouldn't receive its own departure
        // notice anyway even if it were still connected.
        broadcastFrameOnStrand(room, /*except=*/nullptr, frame);
    }
    co_return;
}

awaitable<RelayServer::SyncReply>
RelayServer::handleSyncStep1OnStrand(std::shared_ptr<Room> room,
                                     crdt::StateVector clientStateVector) {
    co_return SyncReply{
        .missingFromClient = room->doc.diffSince(clientStateVector),
        .serverStateVector = room->doc.stateVector(),
    };
}

void RelayServer::broadcastFrameOnStrand(const std::shared_ptr<Room>& room,
                                         const std::shared_ptr<Session>& except,
                                         const std::vector<std::byte>& frame) {
    std::vector<std::shared_ptr<Session>> toDrop;
    for (auto& member : room->members) {
        if (member == except)
            continue;
        if (!member->outbox.try_send(std::error_code{}, frame))
            toDrop.push_back(member);
    }
    for (auto& member : toDrop) {
        std::fprintf(stderr,
                     "[relay] dropping agent %llu: outbound queue overflow (backpressure)\n",
                     static_cast<unsigned long long>(member->agentId));
        std::error_code ec;
        member->socket.close(ec);
    }
}

awaitable<void> RelayServer::applyAndBroadcastOnStrand(std::shared_ptr<Room> room,
                                                       std::shared_ptr<Session> from,
                                                       std::vector<crdt::Op> ops) {
    for (const crdt::Op& op : ops)
        room->buf.apply(op);
    if (ops.empty())
        co_return;

    // Phase 4 persistence: buffered here, actually written to disk by
    // room->writer.flush() -- either roomFlushLoop's periodic timer or
    // (for a client's own persistence, mirrored in editor/) a save/quit
    // trigger. Never touches awareness state.
    room->writer.append(ops);

    const std::vector<std::byte> body = encodeSync(SyncMessage{Update{.ops = ops}});
    const std::vector<std::byte> frame = encodeFrame(TopType::Sync, body);
    broadcastFrameOnStrand(room, from, frame);

    std::fprintf(stderr,
                 "[relay] doc=%s: relayed %zu op(s) from agent %llu to %zu member(s)\n",
                 room->docName.c_str(),
                 ops.size(),
                 static_cast<unsigned long long>(from->agentId),
                 room->members.size() > 0 ? room->members.size() - 1 : 0);
    co_return;
}

awaitable<void> RelayServer::broadcastAwarenessOnStrand(std::shared_ptr<Room> room,
                                                        std::shared_ptr<Session> from,
                                                        AwarenessMessage msg) {
    // Bookkeeping only (Session::lastAwarenessClock, for
    // leaveRoomOnStrand's disconnect-null) -- deliberately no room->doc/buf
    // access anywhere in this function, the whole point of keeping
    // awareness structurally apart from the CRDT (see this file's header
    // comment and the phase's "awareness never touches Document state"
    // acceptance criterion).
    for (const AwarenessEntry& entry : msg.entries) {
        if (entry.clientId == from->agentId && entry.clock > from->lastAwarenessClock)
            from->lastAwarenessClock = entry.clock;
    }
    if (msg.entries.empty())
        co_return;

    const std::vector<std::byte> body = encodeAwareness(msg);
    const std::vector<std::byte> frame = encodeFrame(TopType::Awareness, body);
    broadcastFrameOnStrand(room, from, frame);
    co_return;
}

awaitable<void> RelayServer::broadcastSuggestionOnStrand(std::shared_ptr<Room> room,
                                                         std::shared_ptr<Session> from,
                                                         SuggestionMessage msg) {
    // Pure relay, no bookkeeping, no room->doc/buf access -- unlike
    // Awareness there is no disconnect-time synthesized message to prepare
    // for (a departed agent's still-active suggestions simply remain in
    // every OTHER peer's SuggestionTable until explicitly resolved/
    // rejected by a human, or forever otherwise -- a documented limitation,
    // see docs/WIRE_FORMAT.md).
    const std::vector<std::byte> body = encodeSuggestion(msg);
    const std::vector<std::byte> frame = encodeFrame(TopType::Suggestion, body);
    broadcastFrameOnStrand(room, from, frame);
    co_return;
}

awaitable<void> RelayServer::roomFlushLoop(std::shared_ptr<Room> room) {
    try {
        for (;;) {
            room->flushTimer.expires_after(kRoomFlushInterval);
            co_await room->flushTimer.async_wait(use_awaitable);
            room->writer.flush();
        }
    } catch (const std::exception&) {
        // Timer cancelled/errored -- normally server shutdown (ctx_.stop()
        // unwinds every pending async operation, including this wait).
        // Nothing further to clean up: the room and its Writer are kept
        // alive by `room` (a shared_ptr capture) and rooms_ respectively,
        // neither of which this loop owns.
    }
}

void runRelayServerBlocking(std::uint16_t port,
                            unsigned numThreads,
                            std::filesystem::path dataDir) {
    asio::io_context ctx;
    RelayServer server(ctx, std::move(dataDir));
    const std::uint16_t boundPort = server.start(port);
    std::fprintf(stderr, "[relay] listening on port %u\n", boundPort);

    // Keeps ctx.run() from returning early if, transiently, there's no
    // outstanding async work (there always is here -- the accept loop --
    // but this is cheap insurance and standard practice for a long-lived
    // server).
    auto workGuard = asio::make_work_guard(ctx);

    std::vector<std::thread> threads;
    const unsigned extra = numThreads > 0 ? numThreads - 1 : 0;
    threads.reserve(extra);
    for (unsigned i = 0; i < extra; ++i)
        threads.emplace_back([&ctx] { ctx.run(); });
    ctx.run();
    for (auto& t : threads)
        t.join();
}

} // namespace net
