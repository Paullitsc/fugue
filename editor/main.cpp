#include "crdt_text.h"
#include "editor_component.h"
#include "editor_state.h"
#include "file_io.h"
#include "network_bridge.h"
#include "storage.h"
#include "text_buffer.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ftxui/component/event.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

struct NetworkArgs {
    bool collab = false;  // true if --connect OR --offline was given (CrdtText-backed mode).
    bool connect = false; // true only if --connect was given (actually start a net::Client).
    std::string host;
    std::uint16_t port = 0;
    std::string doc_name;
    std::string client_name;
};

void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage:\n"
                 "  %s [filename]\n"
                 "  %s [filename] --connect HOST:PORT [--doc DOCNAME] [--as CLIENTNAME]\n"
                 "  %s [filename] --offline [--doc DOCNAME]\n",
                 argv0,
                 argv0,
                 argv0);
}

// Parses argv[1..] into an (optional, positional) filename plus optional
// networking flags. Returns false (caller should print usage and exit) on
// a malformed invocation. Deliberately simple hand-rolled parsing,
// consistent with the rest of this project's small CLI entry points (e.g.
// net/echo_main.cpp) rather than pulling in an args-parsing dependency.
//
// `--offline` (Phase 4) runs the SAME CrdtText-backed, locally-persisted
// code path as `--connect` (see run_collab below) but never constructs a
// net::Client at all -- useful on its own (a CRDT-backed, persisted
// document with no server involved) and as the other half of the "edit
// offline -> close -> reopen -> reconnect -> converge" story: start with
// `--offline`, edit, quit; later runs with `--connect --doc SAMENAME`
// pick up right where that session left off and sync up. Deliberately
// does NOT rename/replace the existing --connect/--doc/--as flags (kept
// working exactly as Phase 3 shipped them) -- only additive.
bool parse_args(int argc, char** argv, std::string& filename, NetworkArgs& net) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--connect") {
            if (i + 1 >= argc)
                return false;
            const std::string host_port = argv[++i];
            const auto colon = host_port.rfind(':');
            if (colon == std::string::npos || colon == 0 || colon + 1 >= host_port.size())
                return false;
            net.host = host_port.substr(0, colon);
            net.port = static_cast<std::uint16_t>(std::atoi(host_port.c_str() + colon + 1));
            net.connect = true;
            net.collab = true;
        } else if (arg == "--offline") {
            net.collab = true;
        } else if (arg == "--doc") {
            if (i + 1 >= argc)
                return false;
            net.doc_name = argv[++i];
        } else if (arg == "--as") {
            if (i + 1 >= argc)
                return false;
            net.client_name = argv[++i];
        } else if (filename.empty() && !arg.empty() && arg[0] != '-') {
            filename = arg;
        } else {
            return false;
        }
    }
    return true;
}

std::string default_client_name() {
    if (const char* user = std::getenv("USER"); user != nullptr && *user != '\0') {
        return user;
    }
    if (const char* user = std::getenv("LOGNAME"); user != nullptr && *user != '\0') {
        return user;
    }
    return "anonymous";
}

// Standalone mode: unchanged from Phase 1 -- opens `filename` off disk
// into a GapBufferText and runs the editor with no networking whatsoever,
// no CRDT, and no Phase 4 persistence (that's all scoped to collab mode
// below; plain GapBufferText has no Op/Document concept to persist that
// way, and this mode already has its own plain-file save/load via
// Ctrl-S/file_io). This is what "editor runs standalone (no server
// reachable) and behaves as a normal offline editor" means for the plain
// `editor <file>` invocation with no --connect/--offline given at all.
int run_standalone(const std::string& filename, ftxui::ScreenInteractive& screen) {
    const editor::LoadResult loaded = editor::load_file(filename);

    auto text_buffer = loaded.refused_binary
                           ? std::make_unique<editor::GapBufferText>()
                           : std::make_unique<editor::GapBufferText>(loaded.content);

    editor::EditorState state(std::move(text_buffer), filename);
    if (loaded.refused_binary) {
        state.set_status_message("Refused to open binary file (contains NUL byte): " + filename);
    } else if (!loaded.existed) {
        state.set_status_message("New file: " + filename);
    }

    auto app = editor::make_editor_component(state, screen);
    screen.Loop(app);
    return 0;
}

// Local-first persistence is flushed on save/quit and on this interval --
// NOT per keystroke (see crdt/storage.h's durability trade-off note: a
// bounded window of unwritten edits is the accepted cost of not fsyncing
// constantly). Polled at a much finer granularity so Ctrl-Q's shutdown
// doesn't have to wait out a full interval for the flusher thread to
// notice and stop.
constexpr std::chrono::milliseconds kPersistFlushInterval{5000};
constexpr std::chrono::milliseconds kPersistFlushPollGranularity{100};

// Collab mode (Phase 3's `--connect`, Phase 4's `--offline`): CrdtText is
// the document source instead of GapBufferText, and the document is
// local-first persisted (crdt/storage.h) keyed by the DOCUMENT name
// (net.doc_name), not the display `filename` (Ctrl-S's plain-text export
// target) -- the whole point of keying by doc name is that the same
// collaborative document, addressed by name, persists and can be
// (re)joined regardless of which local file path happens to be given on
// the command line. Content is NOT loaded from `filename` on startup even
// if it happens to already exist as a plain text file -- joining/resuming
// a collaborative document is a different operation from opening a local
// file into one (unchanged from Phase 3's original design note here);
// initial content comes from crdt::storage::load() and/or, if connecting,
// the sync handshake. If `--connect`ed and the server is unreachable (or
// ever becomes so), editing continues fully locally -- net::Client's
// reconnect loop keeps retrying with backoff in the background regardless
// (`--offline` simply skips ever constructing a net::Client at all).
int run_collab(const std::string& filename,
               const NetworkArgs& net,
               ftxui::ScreenInteractive& screen) {
    const crdt::AgentId agent_id = editor::generate_random_agent_id();
    crdt::storage::LoadResult loaded = crdt::storage::load(net.doc_name, agent_id);
    for (const std::string& warning : loaded.warnings) {
        std::fprintf(stderr, "[editor] persistence warning: %s\n", warning.c_str());
    }
    const bool restored_content = !loaded.document.text().empty();

    auto crdt_text_owned = std::make_unique<editor::CrdtText>(std::move(loaded.document));
    editor::CrdtText& crdt_text = *crdt_text_owned;

    editor::EditorState state(std::move(crdt_text_owned), filename);

    std::string initial_status;
    if (restored_content) {
        initial_status = "Restored '" + net.doc_name + "' from disk";
    }
    if (net.connect) {
        if (!initial_status.empty()) {
            initial_status += "; ";
        }
        initial_status += "joining as '" + net.client_name + "'...";
    }
    if (!initial_status.empty()) {
        state.set_status_message(initial_status);
    }
    state.set_connection_status(net.connect ? "offline" : "");

    // Local-first persistence writer, shared by every source of new ops
    // this session: local edits (below) and, when connecting, remote ones
    // too (NetworkBridge::on_document_changed). `persisted_sv` tracks
    // what's already been handed to the writer so persist_new_ops() only
    // ever appends what's genuinely new -- see crdt::storage::Writer's own
    // doc comment: it buffers in memory until flush()/compact() actually
    // touch disk, so calling this liberally (after every local/remote
    // change) is cheap.
    crdt::storage::Writer writer(net.doc_name, crdt_text.document());
    crdt::StateVector persisted_sv = crdt_text.document().stateVector();
    auto persist_new_ops = [&] {
        std::vector<crdt::Op> new_ops = crdt_text.document().diffSince(persisted_sv);
        if (!new_ops.empty()) {
            writer.append(new_ops);
            persisted_sv = crdt_text.document().stateVector();
        }
    };

    std::optional<editor::NetworkBridge> bridge;
    if (net.connect) {
        bridge.emplace(crdt_text, state, screen);
        bridge->on_document_changed = persist_new_ops;
        bridge->connect(net.host, net.port, net.doc_name, net.client_name);
    }

    // Periodic persistence flush: a small background thread that wakes at
    // a fine granularity (for responsive shutdown below) and, once per
    // kPersistFlushInterval, hops onto the UI thread (screen.Post, same
    // mechanism net::Client already uses for its own UI-thread callbacks)
    // to call writer.flush() -- Document/Writer must never be touched
    // off the UI thread, same rule net::Client's own file-level comment
    // establishes for Document.
    std::atomic<bool> flusher_running{true};
    std::thread flusher_thread([&] {
        auto next_flush = std::chrono::steady_clock::now() + kPersistFlushInterval;
        while (flusher_running.load()) {
            std::this_thread::sleep_for(kPersistFlushPollGranularity);
            if (!flusher_running.load()) {
                break;
            }
            if (std::chrono::steady_clock::now() < next_flush) {
                continue;
            }
            next_flush = std::chrono::steady_clock::now() + kPersistFlushInterval;
            screen.Post([&] { writer.flush(); });
            screen.PostEvent(ftxui::Event::Custom);
        }
    });

    editor::EditorHooks hooks;
    hooks.on_local_edit = [&] {
        if (bridge) {
            bridge->flush_local_edits();
        }
        persist_new_ops();
    };
    hooks.on_cursor_move = [&] {
        if (bridge) {
            bridge->note_local_cursor_moved();
        }
    };
    // Ctrl-S: in addition to the plain-text export save_file() already
    // does, give a clean, minimal on-disk footprint right now rather than
    // waiting for the next periodic flush or the size-ratio compaction
    // threshold.
    hooks.on_save = [&] { writer.compact(); };

    editor::PresenceSource presence;
    editor::SuggestionSource suggestions;
    if (bridge) {
        presence.document = &crdt_text.document();
        presence.awareness = &bridge->awareness();
        presence.selfClientId = bridge->selfClientId();

        suggestions.document = &crdt_text.document();
        suggestions.suggestions = &bridge->suggestions();
        // bridge->accept_suggestion/reject_suggestion already do the right
        // thing (see network_bridge.h) -- these lambdas just forward.
        suggestions.onAccept = [&](net::SuggestionId id) { return bridge->accept_suggestion(id); };
        suggestions.onReject = [&](net::SuggestionId id) { bridge->reject_suggestion(id); };
    }

    auto app =
        editor::make_editor_component(state, screen, std::move(hooks), presence, suggestions);
    screen.Loop(app);

    flusher_running = false;
    flusher_thread.join();
    persist_new_ops(); // catch anything from a callback right at shutdown.
    writer.flush();    // final flush on quit -- see crdt/storage.h's durability trade-off note.

    return 0;
}

} // namespace

// Editor entry point -- see plans/phase-1-editor.md (standalone),
// plans/phase-3-network.md (networked mode), and
// plans/phase-4-presence-persistence.md (--offline, persistence, presence).
// Opens the file named on argv[1] (or starts an untitled empty buffer if
// none is given), runs the FTXUI event loop, and exits when the user
// quits (Ctrl-Q). Add `--connect HOST:PORT` to join a live collaborative
// session, or `--offline` for a CRDT-backed, locally-persisted document
// with no server at all, instead of a plain local file (see usage()
// above).
int main(int argc, char** argv) {
    std::string filename;
    NetworkArgs net;
    if (!parse_args(argc, argv, filename, net)) {
        usage(argv[0]);
        return 2;
    }
    if (filename.empty()) {
        filename = "untitled.txt";
    }
    if (net.collab && net.doc_name.empty()) {
        net.doc_name = filename;
    }
    if (net.connect && net.client_name.empty()) {
        net.client_name = default_client_name();
    }

    auto screen = ftxui::ScreenInteractive::Fullscreen();
    return net.collab ? run_collab(filename, net, screen) : run_standalone(filename, screen);
}
