#pragma once

#include "editor_state.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <functional>

namespace editor {

// Builds the top-level editor Component: a scrolling text viewport over
// `state` plus a status bar, with typing/navigation/save/quit wired
// through the keymap table (see keymap.h). Ctrl-S saves `state.filename()`
// via file_io; Ctrl-Q quits, prompting first if there are unsaved changes.
//
// `state` is taken BY REFERENCE (not moved in) and must outlive the
// returned Component: Phase 3's NetworkBridge (editor/network_bridge.h)
// also holds a reference to the SAME EditorState instance (to apply
// remote-edit cursor adjustments and connection-status updates), so the
// object needs one stable owner -- the caller's stack frame in main() --
// rather than being moved into the Component's own storage.
//
// `on_local_edit`, if set, is called synchronously right after every
// state-mutating action caused by a local keystroke (typed characters,
// Enter, Backspace, Delete) -- Phase 3's networked mode passes
// `[&]{ bridge.flush_local_edits(); }` here so every local edit's op(s)
// get sent out immediately; standalone mode leaves it empty (the default)
// and this is a complete no-op, preserving Phase 1 behavior exactly.
ftxui::Component make_editor_component(EditorState& state,
                                       ftxui::ScreenInteractive& screen,
                                       std::function<void()> on_local_edit = {});

} // namespace editor
