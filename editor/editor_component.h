#pragma once

#include "editor_state.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>

namespace editor {

// Builds the top-level editor Component: a scrolling text viewport over
// `state` plus a status bar, with typing/navigation/save/quit wired
// through the keymap table (see keymap.h). Ctrl-S saves `state.filename()`
// via file_io; Ctrl-Q quits, prompting first if there are unsaved changes.
ftxui::Component make_editor_component(EditorState state, ftxui::ScreenInteractive& screen);

} // namespace editor
