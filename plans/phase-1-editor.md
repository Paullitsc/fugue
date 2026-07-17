# Phase 1 — Single-User Editor Core (1–2 weeks)

**Goal:** a usable single-user terminal text editor: open a file, edit it, save it. The text store is a **gap buffer** behind a small interface; in Phase 3 the CRDT `Document` replaces it as the source of truth (rendered text is then materialized from the CRDT).
**Depends on:** Phase 0. **Runs in parallel with:** Phase 2 (no shared code — do not touch `crdt/`).
**Modules:** `editor/` only.
**Read first:** `plans/OVERVIEW.md`.

## Design decisions (settled)
- **Gap buffer, not rope/piece table.** Dramatically simpler (a rope is ~2,000 lines in Xi), fastest for typical localized edits, and it's a stepping stone — the CRDT becomes the real store later. README (Phase 6) notes piece table/rope as the scale-up path for huge files.
- **ASCII/UTF-8-bytes first.** Store bytes; treat the buffer as byte-indexed. Full grapheme-aware editing is out of scope; FTXUI handles UTF-8 display width at render. Don't build a Unicode segmentation engine.
- **Editor state is separate from the buffer:** cursor, viewport top line, dirty flag, filename live in an `EditorState`, not inside the gap buffer.

## Tasks

### 1.1 Gap buffer (`editor/gap_buffer.{h,cpp}`)
- `std::vector<char>` with a gap; ops: `insert(size_t pos, std::string_view)`, `erase(size_t pos, size_t len)`, `size()`, `at(size_t)`, `str()` (materialize), `move_gap(pos)` internal.
- Amortized O(1) at the gap; O(n) gap moves on far jumps — fine.
- Unit tests (Catch2): empty buffer, insert at 0/middle/end, erase across the gap, gap growth, byte-exact `str()` after random op sequences vs. a `std::string` reference model. This reference-model test pattern previews Phase 2's property tests — write it well.

### 1.2 TextBuffer interface (`editor/text_buffer.h`)
- Minimal abstract interface the TUI edits through: `insert`, `erase`, `size`, `str`, plus `line_count()` / `line(size_t)` helpers (or a line-index utility over `str()` — fine at this scale, note the cost).
- `GapBufferText` implements it now; `CrdtText` implements it in Phase 3. Keep the interface tiny so the swap is honest.

### 1.3 TUI (`editor/`, FTXUI)
- Layout: text area + status bar (filename, dirty `*`, cursor line:col, mode messages).
- Custom `ftxui::ComponentBase`: render visible lines from viewport top; draw cursor via inverted cell; vertical scrolling keeps cursor in view; horizontal scroll or line truncation (pick truncation, simpler).
- Event handling: printable chars insert; Backspace/Delete; arrows; Home/End; PageUp/PageDown; Ctrl-S save; Ctrl-Q quit (prompt if dirty). Keep a keymap table, not a giant if-chain — Phase 4/5 add bindings.

### 1.4 File I/O
- Open path from argv; missing file = empty buffer with that name. Save = write full buffer atomically (write temp + rename). Refuse binary (NUL check) with a status-bar message rather than corrupting.

## Acceptance criteria (Definition of Done)
- [ ] Gap buffer unit tests green, including randomized reference-model test, under ASan/UBSan.
- [ ] Dogfood: open `plans/phase-1-editor.md` in the editor, edit, save, verify with `git diff` — no corruption, cursor/scrolling feel right.
- [ ] 200+ line file scrolls smoothly; typing latency imperceptible.
- [ ] No FTXUI drawing glitches on resize (test terminal resize).
- [ ] STATUS.md Phase 1 boxes checked.

## Pitfalls
- Byte vs. column confusion once multi-byte UTF-8 appears in a file: rendering may misalign the cursor. Acceptable for now; keep cursor math in one place (`EditorState`) so the fix is local.
- Don't implement undo — it's a CRDT research topic later, and single-user undo would be thrown away.
- Don't optimize rendering; FTXUI full-redraw is fine at terminal sizes.

**Resume unlock:** "Built a terminal text editor with a gap-buffer core."
