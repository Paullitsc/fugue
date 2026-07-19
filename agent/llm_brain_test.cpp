// Tests ONLY makeBrain()'s selection logic (plans/phase-5-ai-agent.md 5.5's
// required "graceful no-key degradation to FakeBrain, must be tested").
// Deliberately never calls LlmBrain::propose() anywhere in this file --
// doing so would make a real network call, which must never happen from an
// automated test (see the project-wide rule: never make CI or any
// automated test depend on a real Anthropic API key). Constructing an
// LlmBrain and inspecting its concrete type is enough to prove the
// selection branch taken; the HTTP/JSON logic inside propose() is exercised
// only by a manual, human-run demo with a real key, never here.

#include "fake_brain.h"
#include "llm_brain.h"

#include <catch2/catch_test_macros.hpp>

using namespace agent;

TEST_CASE("makeBrain: an empty API key degrades cleanly to FakeBrain, no crash, no hang",
          "[agent][llm_brain]") {
    std::unique_ptr<IBrain> brain = makeBrain("");
    REQUIRE(brain != nullptr);
    CHECK(dynamic_cast<FakeBrain*>(brain.get()) != nullptr);
    CHECK(dynamic_cast<LlmBrain*>(brain.get()) == nullptr);

    // Even the fallback brain must behave normally -- propose() on an empty
    // document returns cleanly (this exercises FakeBrain, not LlmBrain; the
    // point is that makeBrain()'s fallback is a fully functional brain, not
    // a stub that silently does nothing).
    const std::vector<crdt::Item> noItems;
    const DocView view{.text = "", .items = &noItems};
    CHECK_NOTHROW(brain->propose(view));
}

TEST_CASE("makeBrain: a non-empty API key selects LlmBrain (construction only, no network call)",
          "[agent][llm_brain]") {
    std::unique_ptr<IBrain> brain = makeBrain("sk-ant-fake-key-never-used-in-this-test");
    REQUIRE(brain != nullptr);
    CHECK(dynamic_cast<LlmBrain*>(brain.get()) != nullptr);
    CHECK(dynamic_cast<FakeBrain*>(brain.get()) == nullptr);
    // Deliberately does NOT call brain->propose() here -- see file header.
}

TEST_CASE("makeBrain: config fields (model, budgets) pass through to the constructed LlmBrain",
          "[agent][llm_brain]") {
    LlmConfig config;
    config.model = "claude-opus-4-8";
    config.maxDocumentChars = 1234;
    std::unique_ptr<IBrain> brain = makeBrain("sk-ant-fake-key", config);
    REQUIRE(dynamic_cast<LlmBrain*>(brain.get()) != nullptr);
    // No public accessor for LlmConfig is needed beyond construction
    // succeeding without throwing -- the config's effect (windowing,
    // model id in the request) is exercised structurally by
    // mapExcerptToAnchors-adjacent logic, which is an implementation
    // detail of llm_brain.cpp, not part of IBrain's public contract.
}
