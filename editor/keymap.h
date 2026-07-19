#pragma once

#include <ftxui/component/event.hpp>
#include <optional>
#include <vector>

namespace editor {

// Closed set of non-printable actions the editor responds to. Printable
// character input is handled separately (via Event::is_character()) since
// it isn't practical to enumerate every character in a table.
enum class Action {
    kBackspace,
    kDelete,
    kMoveLeft,
    kMoveRight,
    kMoveUp,
    kMoveDown,
    kHome,
    kEnd,
    kPageUp,
    kPageDown,
    kNewline,
    kSave,
    kQuit,
    // Phase 5: AI-suggestion review. Bound to Ctrl-modified keys rather
    // than the plan's literal bare "a"/"r" (plans/phase-5-ai-agent.md
    // 5.3's suggested keys) -- this is a plain-text editor where every
    // printable character, including 'a' and 'r', is itself meaningful
    // input (see OnEvent's is_character() fallback), so binding bare
    // letters to actions would silently swallow ordinary typing the
    // instant any suggestion was active. Ctrl-modified keys follow this
    // project's own existing convention (Ctrl-S save, Ctrl-Q quit) instead.
    // See docs/WIRE_FORMAT.md and the phase's final report for this
    // documented deviation.
    kSuggestionNext,
    kSuggestionPrev,
    kSuggestionAccept,
    kSuggestionReject,
};

struct KeyBinding {
    ftxui::Event event;
    Action action;
};

// The default keymap: Event -> Action. Adding a binding (Phase 4/5) means
// adding a row here, not another branch in an if-chain.
const std::vector<KeyBinding>& default_keymap();

// Looks up `event` in `keymap`, returning the bound Action if any.
std::optional<Action> lookup_action(const std::vector<KeyBinding>& keymap,
                                    const ftxui::Event& event);

} // namespace editor
