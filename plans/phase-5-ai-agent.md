# Phase 5 — AI Participant as a CRDT Replica (2–3 weeks)

**Goal:** an agent process that joins a session as **just another replica** — own agent id, presence cursor, and color — and proposes edits as **tracked suggestions** humans accept or reject. Deterministic fake brain first (tests/demos), LLM brain behind the same interface. This is the zeitgeist feature; because the agent is just another replica, CRDT convergence guarantees apply for free.
**Depends on:** Phase 3 (transport); Phase 4 (presence makes it shine).
**Modules:** `agent/`, small additions to `net/` (Suggestion messages) and `editor/` (review UI).
**Read first:** `plans/OVERVIEW.md`; known-hard caveat: LLM → clean CRDT ops is genuinely difficult (Moment devlog: agents "struggle" with serialized CRDT ops) — hence the suggestion model, not autonomous co-editing.

## Design (settled)
- **Suggestion model, not direct edits (default).** The agent NEVER mutates the document uninvited. It sends a Suggestion; a human accepts → *the human's client* applies the replacement as its own local ops → normal Update broadcast; the accepting client then broadcasts Resolved. (A `--yolo` direct-edit demo mode can exist for the GIF, clearly labeled.)
- **Suggestions are Id-anchored:** `{suggestionId, agentClientId, anchorStart: Id, anchorEnd: Id, replacement: string, rationale: string}` — anchors are CRDT char Ids (same trick as cursors), so suggestions survive concurrent edits; if an anchor dies (range substantially deleted), the suggestion auto-invalidates.
- **Transport:** topType 3 messages, relayed like awareness: `Propose`, `Withdraw`, `Resolved{accepted|rejected}`. Ephemeral (not persisted, not CRDT state — like presence; state it in docs).
- **Brain interface:** `struct IBrain { virtual std::vector<Proposal> propose(const DocView&) = 0; }` — `FakeBrain` (deterministic rules) and `LlmBrain` both implement it. All protocol/anchoring logic is brain-agnostic and tested against FakeBrain.

## Tasks

### 5.1 Agent runner (`agent/`)
- Headless client reusing `net/` client lib + `crdt/` Document + awareness: connects with `--name "Claude (agent)"`, gets agent id + reserved color, maintains presence (its cursor parks at the range it's currently "reading"/proposing — great demo detail).
- Loop: observe document (debounced — react ~2 s after edits settle, not per keystroke) → ask brain → send Propose; withdraw/refresh proposals when the underlying text changes.

### 5.2 Suggestion protocol (`net/`)
- Encode/decode + relay of topType-3 messages (server: broadcast to room, like awareness). Fuzz the decoder. Invalidation rule implemented client-side (anchor liveness check on apply).
- Race handling: accept is applied against the accepting client's *current* state — resolve anchors at accept time; if the range changed meaningfully since proposal (anchors dead or text between anchors ≠ text at proposal time), reject-with-stale instead of applying blindly. Test this race explicitly.

### 5.3 Editor review UI (`editor/`)
- Render active suggestions: underline/highlight the anchored range in the agent's color; a suggestion panel (or status-bar cycle) showing replacement + rationale; keys: next/prev suggestion, `a` accept, `r` reject.
- Accept path: `localDelete(range) + localInsert(replacement)` on the human's Document, broadcast Resolved.

### 5.4 FakeBrain (deterministic — ships first, stays forever)
- Rules: fix common typos from a fixed table ("teh"→"the", doubled words), flag TODO lines, suggest completing "Lorem ipsum" — anything deterministic and visible in a demo.
- All integration tests + the recorded demo GIF use FakeBrain (reproducible). Loopback test: 2 humans + agent, propose/accept/concurrent-edit races, everything converges.

### 5.5 LlmBrain
- **Load the `claude-api` skill before implementing this task** (model choice, request shape, streaming — decide then, not from memory).
- HTTP client for the Anthropic Messages API (libcurl via vcpkg — fine to add for `agent/` only; keep it out of core). API key from env var; never logged; graceful no-key degradation to FakeBrain.
- Prompt shape: document text (or window around recent edits) → ask for minimal targeted improvements as structured `{before_excerpt, replacement, rationale}` items → map excerpts back to Id anchors by search near recent-edit positions; drop unmappable proposals (the honest failure mode).
- Budget/limits: cap proposals per minute; cap document size sent (window it); config flags for both.

## Acceptance criteria (Definition of Done)
- [ ] Agent joins, shows as named colored presence, proposes via FakeBrain; human accepts → all replicas (incl. a third observer) converge — automated loopback test green (ASan/UBSan/TSan).
- [ ] Stale-suggestion race test green (concurrent edit inside proposed range → invalidation, no blind apply).
- [ ] Editor review UX usable: see, cycle, accept, reject; rejected/withdrawn suggestions disappear everywhere.
- [ ] LlmBrain works end-to-end at least in a manual demo (with key), degrades cleanly without one; excerpt→anchor mapping drops rather than misapplies.
- [ ] Demo recorded: agent cursor moves, proposes, human accepts, text integrates.
- [ ] STATUS.md Phase 5 boxes checked.

## Pitfalls
- Do NOT let the agent apply edits on acceptance from its own process — the accepting human's client applies (avoids double-apply and races; the agent may be gone).
- LLM excerpt matching will fail on repeated text — match nearest to the agent's observation window, and when ambiguous, drop.
- Debounce: an agent reacting per keystroke is both annoying and floods the room.
- Keep FakeBrain the default everywhere automated; never make CI depend on an API key.

**Resume unlock:** "Integrated an AI participant as a first-class CRDT replica that proposes tracked-edit suggestions with Id-anchored ranges, accepted/rejected by humans, with a deterministic agent for reproducible tests."
