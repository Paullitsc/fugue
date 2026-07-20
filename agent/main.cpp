// AI participant peer -- Phase 5 (plans/phase-5-ai-agent.md). Headless
// process: joins a room as just another CRDT replica (no TUI at all -- see
// agent/runner.h) and proposes tracked-edit suggestions a human reviews in
// the editor. FakeBrain by default; set ANTHROPIC_API_KEY to use LlmBrain
// instead (see agent/llm_brain.h's makeBrain()).

#include "fake_brain.h"
#include "llm_brain.h"
#include "runner.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

namespace {

struct Args {
    std::string host;
    std::uint16_t port = 0;
    std::string docName;
    std::string clientName = "Claude (agent)";
    bool forceFake = false; // --brain fake: use FakeBrain even if a key is set (demo determinism).
    bool ok = false;
};

void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s --connect HOST:PORT --doc DOCNAME [--as NAME] [--brain fake|llm]\n"
                 "\n"
                 "  Joins DOCNAME on the relay server at HOST:PORT as an AI participant.\n"
                 "  Uses LlmBrain (real Anthropic API calls) if ANTHROPIC_API_KEY is set in\n"
                 "  the environment, otherwise falls back to the deterministic FakeBrain.\n"
                 "  --brain fake forces FakeBrain regardless of ANTHROPIC_API_KEY (useful for\n"
                 "  reproducible demos even with a key present).\n",
                 argv0);
}

Args parseArgs(int argc, char** argv) {
    Args args;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--connect") {
            if (i + 1 >= argc)
                return args;
            const std::string hostPort = argv[++i];
            const auto colon = hostPort.rfind(':');
            if (colon == std::string::npos || colon == 0 || colon + 1 >= hostPort.size())
                return args;
            args.host = hostPort.substr(0, colon);
            args.port = static_cast<std::uint16_t>(std::atoi(hostPort.c_str() + colon + 1));
        } else if (arg == "--doc") {
            if (i + 1 >= argc)
                return args;
            args.docName = argv[++i];
        } else if (arg == "--as") {
            if (i + 1 >= argc)
                return args;
            args.clientName = argv[++i];
        } else if (arg == "--brain") {
            if (i + 1 >= argc)
                return args;
            const std::string brain = argv[++i];
            if (brain == "fake") {
                args.forceFake = true;
            } else if (brain != "llm") {
                return args;
            }
        } else {
            return args;
        }
    }
    args.ok = !args.host.empty() && args.port != 0 && !args.docName.empty();
    return args;
}

} // namespace

int main(int argc, char** argv) {
    const Args args = parseArgs(argc, argv);
    if (!args.ok) {
        usage(argv[0]);
        return 2;
    }

    std::unique_ptr<agent::IBrain> brain;
    if (args.forceFake) {
        brain = std::make_unique<agent::FakeBrain>();
        std::fprintf(stderr, "[agent] using FakeBrain (--brain fake)\n");
    } else {
        const char* apiKey = std::getenv("ANTHROPIC_API_KEY");
        brain = agent::makeBrain(apiKey != nullptr ? std::string(apiKey) : std::string());
        std::fprintf(stderr,
                     "[agent] using %s\n",
                     (apiKey != nullptr && *apiKey != '\0')
                         ? "LlmBrain"
                         : "FakeBrain (no ANTHROPIC_API_KEY set)");
    }

    const crdt::AgentId agentId = agent::generateAgentId();
    agent::RunnerConfig config;
    config.clientName = args.clientName;
    agent::AgentRunner runner(*brain, agentId, config);

    std::fprintf(stderr,
                 "[agent] connecting to %s:%u as \"%s\" (doc=%s, agentId=%llu)\n",
                 args.host.c_str(),
                 args.port,
                 args.clientName.c_str(),
                 args.docName.c_str(),
                 static_cast<unsigned long long>(agentId));
    runner.connect(args.host, args.port, args.docName);

    // Simple blocking poll loop -- no FTXUI, no io_context of our own to
    // run: net::Client owns its own io thread internally, this loop just
    // periodically drains what it posted and checks the debounce timer.
    // Runs until the process is killed (Ctrl-C / tmux kill-session for the
    // demo); there is no interactive "quit" concept for a headless peer.
    for (;;) {
        runner.drain();
        runner.maybeRepropose();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}
