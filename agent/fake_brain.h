#pragma once

// FakeBrain: the deterministic IBrain implementation that ships first and
// stays forever as the thing all automated tests/demos use
// (plans/phase-5-ai-agent.md 5.4) -- never requires an API key, never makes
// a network call. All protocol/anchoring/accept-reject logic in this phase
// is tested against FakeBrain, never LlmBrain.

#include "brain.h"

#include <vector>

namespace agent {

// Deterministic rules, all visibly reproducible for a demo/test (see
// fake_brain.cpp for the exact list): fixed-table typo fixes ("teh"->"the"
// and similar), doubled-word collapsing ("the the" -> "the"), flagging TODO
// lines missing a colon, and completing a truncated "Lorem ipsum" phrase.
// Purely a function of the CURRENT DocView -- no internal state, no memory
// of prior calls -- so calling propose() repeatedly on an unchanged document
// always returns the same proposals (idempotent), and an already-fixed
// occurrence naturally stops appearing (self-correcting): the runner
// (agent/runner.h) is what decides which of these are new vs. already
// outstanding vs. no-longer-present (and therefore withdrawable).
class FakeBrain : public IBrain {
public:
    std::vector<Proposal> propose(const DocView& view) override;
};

} // namespace agent
