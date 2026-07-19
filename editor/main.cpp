#include "crdt_text.h"
#include "editor_component.h"
#include "editor_state.h"
#include "file_io.h"
#include "network_bridge.h"
#include "text_buffer.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ftxui/component/screen_interactive.hpp>
#include <memory>
#include <string>

namespace {

struct NetworkArgs {
    bool enabled = false;
    std::string host;
    std::uint16_t port = 0;
    std::string doc_name;
    std::string client_name;
};

void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage:\n"
                 "  %s [filename]\n"
                 "  %s [filename] --connect HOST:PORT [--doc DOCNAME] [--as CLIENTNAME]\n",
                 argv0,
                 argv0);
}

// Parses argv[1..] into an (optional, positional) filename plus optional
// networking flags. Returns false (caller should print usage and exit) on
// a malformed invocation. Deliberately simple hand-rolled parsing,
// consistent with the rest of this project's small CLI entry points (e.g.
// net/echo_main.cpp) rather than pulling in an args-parsing dependency.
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
            net.enabled = true;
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
// into a GapBufferText and runs the editor with no networking whatsoever.
// This is what "editor runs standalone (no server reachable) and behaves
// as a normal offline editor" means for the plain `editor <file>`
// invocation with no --connect given at all (as opposed to networked mode
// simply not being CONNECTED right now -- see run_networked below for
// that case).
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

// Networked mode: CrdtText is the document source instead of GapBufferText.
// Content is NOT loaded from `filename` on startup -- joining a shared
// document is not the same operation as opening a local file into one, so
// the CrdtText starts empty and its real content arrives via the sync
// handshake once (if) a connection succeeds. `filename` is still used for
// Ctrl-S / status-bar display. If the server is unreachable at startup (or
// ever), editing continues fully locally -- this is the local-first
// behavior; net::Client's reconnect loop keeps retrying with backoff in
// the background regardless.
int run_networked(const std::string& filename,
                  const NetworkArgs& net,
                  ftxui::ScreenInteractive& screen) {
    const crdt::AgentId agent_id = editor::generate_random_agent_id();
    auto crdt_text_owned = std::make_unique<editor::CrdtText>(agent_id);
    editor::CrdtText& crdt_text = *crdt_text_owned;

    editor::EditorState state(std::move(crdt_text_owned), filename);
    state.set_status_message("Joining '" + net.doc_name + "' as '" + net.client_name + "'...");
    state.set_connection_status("offline");

    editor::NetworkBridge bridge(crdt_text, state, screen);
    bridge.connect(net.host, net.port, net.doc_name, net.client_name);

    auto app =
        editor::make_editor_component(state, screen, [&bridge] { bridge.flush_local_edits(); });
    screen.Loop(app);
    return 0;
}

} // namespace

// Editor entry point -- see plans/phase-1-editor.md (standalone) and
// plans/phase-3-network.md (networked mode). Opens the file named on
// argv[1] (or starts an untitled empty buffer if none is given), runs the
// FTXUI event loop, and exits when the user quits (Ctrl-Q). Add
// `--connect HOST:PORT` to join a live collaborative session instead of a
// plain local file (see usage() above).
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
    if (net.enabled && net.doc_name.empty()) {
        net.doc_name = filename;
    }
    if (net.enabled && net.client_name.empty()) {
        net.client_name = default_client_name();
    }

    auto screen = ftxui::ScreenInteractive::Fullscreen();
    return net.enabled ? run_networked(filename, net, screen) : run_standalone(filename, screen);
}
