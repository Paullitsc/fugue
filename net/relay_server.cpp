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
};

struct RelayServer::Room {
    explicit Room(asio::strand<asio::any_io_executor> s)
        : strand(std::move(s)), doc(kServerAgentId), buf(doc) {}

    asio::strand<asio::any_io_executor> strand;
    crdt::Document doc;
    crdt::OpBuffer buf;
    std::vector<std::shared_ptr<Session>> members;    // strand-guarded.
    std::unordered_set<crdt::AgentId> activeAgentIds; // strand-guarded.
    std::string docName;
};

RelayServer::RelayServer(asio::io_context& ctx)
    : ctx_(ctx), registryStrand_(asio::make_strand(asio::any_io_executor(ctx.get_executor()))) {}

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

        co_await writeFrame(session->socket,
                            TopType::Control,
                            encodeControl(ControlMessage{Welcome{.agentId = session->agentId,
                                                                 .roomInfo = outcome.roomInfo}}));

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
            }
            // A repeated Control message after handshake, or a
            // RawReserved body (Awareness/Suggestion -- reserved,
            // unimplemented until Phase 4/5): silently ignored rather than
            // treated as a protocol violation, so a future peer that
            // starts sending them doesn't get disconnected by an older
            // server build.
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
            auto room = std::make_shared<Room>(
                asio::make_strand(asio::any_io_executor(ctx_.get_executor())));
            room->docName = docName;
            rooms_.emplace(docName, room);
            std::fprintf(stderr, "[relay] room created: %s\n", docName.c_str());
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
    room->activeAgentIds.insert(session->agentId);
    room->members.push_back(session);
    co_return JoinOutcome{
        .ok = true,
        .roomInfo = std::to_string(room->members.size()) + " member(s)",
    };
}

awaitable<void> RelayServer::leaveRoomOnStrand(std::shared_ptr<Room> room,
                                               std::shared_ptr<Session> session) {
    room->activeAgentIds.erase(session->agentId);
    std::erase(room->members, session);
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

awaitable<void> RelayServer::applyAndBroadcastOnStrand(std::shared_ptr<Room> room,
                                                       std::shared_ptr<Session> from,
                                                       std::vector<crdt::Op> ops) {
    for (const crdt::Op& op : ops)
        room->buf.apply(op);
    if (ops.empty())
        co_return;

    const std::vector<std::byte> body = encodeSync(SyncMessage{Update{.ops = ops}});
    const std::vector<std::byte> frame = encodeFrame(TopType::Sync, body);

    std::vector<std::shared_ptr<Session>> toDrop;
    for (auto& member : room->members) {
        if (member == from)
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
    std::fprintf(stderr,
                 "[relay] doc=%s: relayed %zu op(s) from agent %llu to %zu member(s)\n",
                 room->docName.c_str(),
                 ops.size(),
                 static_cast<unsigned long long>(from->agentId),
                 room->members.size() > 0 ? room->members.size() - 1 : 0);
    co_return;
}

void runRelayServerBlocking(std::uint16_t port, unsigned numThreads) {
    asio::io_context ctx;
    RelayServer server(ctx);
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
