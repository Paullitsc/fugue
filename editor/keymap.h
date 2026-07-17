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
