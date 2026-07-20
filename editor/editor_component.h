#pragma once

#include "awareness.h"
#include "document.h"
#include "editor_state.h"
#include "suggestion.h"

#include <cstdint>
#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <functional>

namespace editor {

// Hooks into local-input-driven actions, all no-ops by default (standalone
// mode, `editor <file>` with no networking, passes an entirely default-
// constructed EditorHooks -- byte-for-byte the same behavior as before
// these existed).
struct EditorHooks {
    // Called synchronously right after every state-mutating action caused
    // by a local keystroke (typed characters, Enter, Backspace, Delete) --
    // networked mode passes `[&]{ bridge.flush_local_edits(); }` here so
    // every local edit's op(s) get sent out immediately.
    std::function<void()> on_local_edit;

    // Phase 4: called synchronously after ANY action that moves the
    // cursor -- a strict superset of on_local_edit's trigger set (every
    // edit moves the cursor, but plain navigation like arrow keys/Home/
    // End/PageUp/PageDown does too, with no content change at all).
    // Networked mode passes `[&]{ bridge.note_local_cursor_moved(); }`;
    // net::Client::sendAwareness rate-limits internally, so calling this
    // on every single keystroke is intentional and safe, not something
    // this component needs to throttle itself.
    std::function<void()> on_cursor_move;

    // Phase 4: called after a successful Ctrl-S save (in addition to the
    // plain-text file_io save this component always does) -- networked/
    // offline mode passes `[&]{ writer.compact(); }` (or a flush) here so
    // "save" also means "persist the CRDT snapshot+oplog now," not just
    // export the current text to `state.filename()`.
    std::function<void()> on_save;
};

// Phase 4: where remote cursors/selections are resolved from, for
// rendering. All-null/zero (the default) means "no presence to render" --
// standalone mode's default-constructed PresenceSource is a complete
// no-op, same principle as EditorHooks above. `document` and `awareness`
// are read-only, non-owning pointers; both must outlive every OnRender()
// call (owned by NetworkBridge/CrdtText in main.cpp for the process's
// lifetime, same lifetime contract as EditorState itself already has).
struct PresenceSource {
    const crdt::Document* document = nullptr;
    const net::AwarenessTable* awareness = nullptr;
    crdt::AgentId selfClientId = 0; // skip this id when rendering (it's our own).
};

// Phase 5: where active AI-participant suggestions are read from, for
// rendering, and where accept/reject actions are sent. All-null/unset (the
// default) means "no suggestions to review" -- standalone mode's default-
// constructed SuggestionSource is a complete no-op, same principle as
// PresenceSource. `document` and `suggestions` are read-only, non-owning
// pointers that must outlive every OnRender() call (owned by
// NetworkBridge/CrdtText in main.cpp, same lifetime contract as
// PresenceSource's own pointers).
struct SuggestionSource {
    const crdt::Document* document = nullptr;
    const net::SuggestionTable* suggestions = nullptr;

    // Attempts to accept the given suggestion (see
    // NetworkBridge::accept_suggestion): returns true iff the Document was
    // actually mutated (the component then treats this exactly like any
    // other local edit -- see EditorHooks::on_local_edit), false if the
    // suggestion had gone stale (rejected instead, per the "reject-with-
    // stale" rule) or was already gone.
    std::function<bool(net::SuggestionId)> onAccept;
    // Rejects the given suggestion outright (see
    // NetworkBridge::reject_suggestion). No return value: a reject never
    // mutates the Document, so there's nothing for the component to flush.
    std::function<void(net::SuggestionId)> onReject;
};

// Builds the top-level editor Component: a scrolling text viewport over
// `state` plus a status bar, with typing/navigation/save/quit wired
// through the keymap table (see keymap.h). Ctrl-S saves `state.filename()`
// via file_io; Ctrl-Q quits, prompting first if there are unsaved changes.
// Ctrl-N/Ctrl-P cycle the focused suggestion (see keymap.h's Action enum
// comment for why not the plan's literal bare "a"/"r"); Ctrl-A accepts,
// Ctrl-R rejects it.
//
// `state` is taken BY REFERENCE (not moved in) and must outlive the
// returned Component: Phase 3's NetworkBridge (editor/network_bridge.h)
// also holds a reference to the SAME EditorState instance (to apply
// remote-edit cursor adjustments and connection-status updates), so the
// object needs one stable owner -- the caller's stack frame in main() --
// rather than being moved into the Component's own storage.
ftxui::Component make_editor_component(EditorState& state,
                                       ftxui::ScreenInteractive& screen,
                                       EditorHooks hooks = {},
                                       PresenceSource presence = {},
                                       SuggestionSource suggestions = {});

} // namespace editor
