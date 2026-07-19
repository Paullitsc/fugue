#include "keymap.h"

#include <algorithm>

namespace editor {

const std::vector<KeyBinding>& default_keymap() {
    static const std::vector<KeyBinding> table = {
        {ftxui::Event::Backspace, Action::kBackspace},
        {ftxui::Event::Delete, Action::kDelete},
        {ftxui::Event::ArrowLeft, Action::kMoveLeft},
        {ftxui::Event::ArrowRight, Action::kMoveRight},
        {ftxui::Event::ArrowUp, Action::kMoveUp},
        {ftxui::Event::ArrowDown, Action::kMoveDown},
        {ftxui::Event::Home, Action::kHome},
        {ftxui::Event::End, Action::kEnd},
        {ftxui::Event::PageUp, Action::kPageUp},
        {ftxui::Event::PageDown, Action::kPageDown},
        {ftxui::Event::Return, Action::kNewline},
        {ftxui::Event::CtrlS, Action::kSave},
        {ftxui::Event::CtrlQ, Action::kQuit},
        // Phase 5: cycle/accept/reject AI suggestions -- see keymap.h's
        // Action enum comment for why these are Ctrl-modified rather than
        // the plan's literal bare-letter sketch.
        {ftxui::Event::CtrlN, Action::kSuggestionNext},
        {ftxui::Event::CtrlP, Action::kSuggestionPrev},
        {ftxui::Event::CtrlA, Action::kSuggestionAccept},
        {ftxui::Event::CtrlR, Action::kSuggestionReject},
    };
    return table;
}

std::optional<Action> lookup_action(const std::vector<KeyBinding>& keymap,
                                    const ftxui::Event& event) {
    const auto it = std::find_if(keymap.begin(), keymap.end(), [&](const KeyBinding& binding) {
        return binding.event == event;
    });
    if (it == keymap.end()) {
        return std::nullopt;
    }
    return it->action;
}

} // namespace editor
