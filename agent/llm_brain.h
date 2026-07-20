#pragma once

// LlmBrain: an IBrain backed by the real Anthropic Messages API
// (plans/phase-5-ai-agent.md 5.5). HTTP via libcurl, JSON via nlohmann-json
// -- both scoped to agent/'s own CMakeLists.txt only (crdt/net/editor never
// see these dependencies). Model choice, request/response shape, and
// structured-output usage were taken from the `claude-api` skill at
// implementation time (per the plan's explicit "decide then, not from
// memory" instruction), not from training-data recall.
//
// NEVER required for automated tests: every protocol/anchoring/accept-reject
// test in this project runs against FakeBrain exclusively (fake_brain.h).
// LlmBrain exists to be exercised manually, with a real API key, for the
// live demo -- see makeBrain() below for the no-key-degrades-to-FakeBrain
// selection logic that IS unit tested (agent/llm_brain_test.cpp), without
// ever making a network call.

#include "brain.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace agent {

struct LlmConfig {
    // ALWAYS an explicit model id, never a guess -- claude-opus-4-8 per the
    // claude-api skill's stated default ("ALWAYS use claude-opus-4-8 unless
    // the user explicitly names a different model"). Configurable so a
    // deployment can pin a different model without a code change.
    std::string model = "claude-opus-4-8";
    // Document-size budget (plan 5.5's "cap document size sent (window
    // it)"): if the document's visible text exceeds this many bytes, only
    // the LAST maxDocumentChars bytes are sent to the API -- a simple
    // recency proxy (typing activity is usually near the end of a live
    // document) rather than a true "distance from the most recent edit"
    // window, which would need extra position-tracking plumbing this phase
    // doesn't otherwise need; see llm_brain.cpp's mapExcerptToAnchors for
    // how the SAME window also biases excerpt-matching, per the plan's "map
    // excerpts back to Id anchors by searching near the agent's recent-
    // observation window" instruction.
    std::size_t maxDocumentChars = 6000;
    std::size_t maxOutputTokens = 2048;
    std::chrono::seconds requestTimeout{30};
    // Never logged, never written to disk, never included in any error
    // message (see llm_brain.cpp) -- read once at construction, not re-read
    // from the environment on every request.
    std::string apiKey;
};

// Calls POST https://api.anthropic.com/v1/messages with structured outputs
// (output_config.format: json_schema) constraining the response to
// `{"proposals": [{"before_excerpt", "replacement", "rationale"}, ...]}` --
// avoids fragile free-text parsing entirely. See llm_brain.cpp for the exact
// request/response handling, including stop_reason=="refusal" handling and
// the drop-don't-guess excerpt-to-anchor mapping.
class LlmBrain : public IBrain {
public:
    explicit LlmBrain(LlmConfig config);

    std::vector<Proposal> propose(const DocView& view) override;

private:
    LlmConfig config_;
};

// Brain-selection factory (plan 5.5's required "graceful no-key degradation
// to FakeBrain," tested without any network access): if `apiKey` is
// non-empty, returns an LlmBrain configured to use it; otherwise returns
// `fallback` unchanged -- the caller decides fallback's lifetime (typically
// a FakeBrain owned by main()/the test for the whole process). Reading the
// actual ANTHROPIC_API_KEY environment variable is the CALLER's job (see
// agent/main.cpp), not this function's -- keeping the env-var read at the
// one real call site makes the selection logic itself trivially testable
// with an injected string, real or empty, with no environment mutation
// needed in tests.
[[nodiscard]] std::unique_ptr<IBrain> makeBrain(std::string apiKey, LlmConfig config = {});

} // namespace agent
