# Interview crib sheet

Answers I can actually defend, backed by this repo — not generic CRDT
theory. File/line references point at the real implementation; `plans/STATUS.md`'s
Log section has the full dated history this sheet pulls from.

## 1. CRDT vs. OT

Both solve the same problem — merge concurrent edits from multiple sites
without a central lock — but differ in *when* correctness has to be proven.

- **OT (Operational Transformation)** ships a *transform function*
  `T(op_a, op_b)` that rewrites one concurrent op against another so both
  sites converge. Correctness is a property of that function over *every
  pair* of concurrent op types, and the classic result (Ellis & Gibbs 1989,
  refined for decades since) is that naive transform functions are wrong in
  subtle ways under 3+ concurrent sites (TP2 puzzle) — Google Wave/Docs-era
  OT engines are notoriously hard to get right and mostly rely on a central
  server to linearize ops before transforming, which weakens the
  fully-peer-to-peer story.
- **CRDTs** push the guarantee into the *data structure*: every op carries
  a globally unique id and a merge rule that's commutative, associative,
  and idempotent by construction. Any two replicas that have seen the same
  *set* of ops converge to the same state regardless of delivery order —
  no transform step, no central sequencer required. The cost is embedded
  metadata (tombstones, unique ids) that OT doesn't need.

This project's `crdt::Document`/`BlockDocument` (`crdt/document.h`,
`crdt/block_document.h`) is a from-scratch YATA-style sequence CRDT: every
character gets a unique `Id{agent, seq}` and an `integrate()` rule that's
proven-by-testing commutative — see §2.

**Why CRDT for this project specifically:** offline-first editing
(`editor --offline`, `crdt/storage.h`) and a relay server that's a genuinely
dumb pipe (it hosts a headless replica, not a transform authority) were
both requirements from day one (`plans/OVERVIEW.md`). Both fall out of a
CRDT almost for free; both would need real engineering with OT.

## 2. Convergence intuition (not "provably correct")

The honest claim this project makes, everywhere (`plans/OVERVIEW.md`'s
own convention): **"verified by extensive randomized property testing,"
never "provably correct."** CRDT papers have had real peer-reviewed bugs
(the YATA paper's own conflict-resolution rule needed a correction people
found on implementation, matching the interleaving-anomaly discussion in
§4) — claiming a proof invites exactly that kind of embarrassment.

What actually gives confidence:

- **Unique, totally-ordered ids.** Every character gets `Id{agent, seq}`,
  unique because `seq` is a per-agent monotonic clock and no two agents
  share an id space. `integrate()`'s conflict-resolution scan (YATA/RGA/
  Fugue, see §4) produces a **total order** over concurrent inserts at the
  same position using those ids as the tiebreak, so "the same set of ops,
  any two replicas" always resolves to one specific order, not "a"
  consistent order picked arbitrarily per replica.
- **Idempotence.** `applyRemote()` checks `isCovered(stateVector, id)`
  before doing anything — an already-applied op is a silent no-op. Property
  4 (`tests/crdt_properties.cpp`, `propIdempotence`) redelivers random
  already-applied ops 1-3 extra times per trial and asserts the document
  never changes.
- **Commutativity under adversarial delivery.** `crdt::OpBuffer`
  (`crdt/op_buffer.h`) defers an op whose causal dependency (its
  `originLeft`/`originRight`, or the prior op from the same author) hasn't
  landed yet, and drains it once that dependency arrives. This means
  delivery order can be genuinely arbitrary (not just "network reordering
  within a session") and the result is still correct. Property 1
  (`propConvergence`) generates 2-5 replicas, random concurrent edit
  scripts, and delivers the full combined op set to each replica in an
  **independently shuffled order** — then asserts every replica's final
  `text()` is byte-identical.
- **Real scale.** The largest local run of this property suite: RapidCheck
  `max_success=200000` across the 10 `rc::prop` bodies (4 properties x
  {naive, block} backends + 2 differential naive-vs-block properties) —
  2,000,000 generated trials, N=2-5 replicas, scripts up to 40 ops each,
  plus ~2,000 more from the fixed-count interleaving-anomaly test cases —
  **zero divergence**, in 44-85s wall-clock on this machine, depending on
  background load (`bench/run_all.sh`
  reproduces this exact run; see the README's Verification section for the
  as-run numbers).

## 3. State vectors and delta sync

A `crdt::StateVector` is `unordered_map<AgentId, seq>` — "the highest
*contiguous* seq I've seen from each agent" (`crdt/types.h`). It's the
sequence-CRDT analogue of a vector clock, specialized for exactly one
question delta sync needs answered: **"what have you not seen yet?"**

`Document::diffSince(StateVector sv)` walks the append-only op log and
returns every op not covered by `sv` — that's the entire delta-sync
mechanism, no separate "diff algorithm." The wire protocol
(`docs/WIRE_FORMAT.md` §5) is the y-protocols-style handshake:

```
client -> server: SyncStep1{clientStateVector}
server -> client: SyncStep2{server.diffSince(clientSV)}   -- what client is missing
server -> client: SyncStep1{serverStateVector}             -- sent right after SyncStep2
client -> server: SyncStep2{client.diffSince(serverSV)}    -- what server is missing
```

The **second `SyncStep1`** (server's own, right after its `SyncStep2`) is
the easy-to-omit step — without it the client never learns what the
*server* is missing and offline edits made by the client would never flow
back up. `net/relay_server.cpp` has a comment at that exact call site
flagging it, because the phase plan calls omitting it out by name as "the
classic bug here."

A subtlety worth having ready: **deletes advance the deleting replica's
own state-vector entry**, not the original author's — `DeleteOp` carries
its own fresh `opId` from the deleter's clock (`docs/WIRE_FORMAT.md` §3).
This is why `crdt::Snapshot` has to persist the state vector explicitly
rather than recompute it from `items` alone (a `DeleteOp` never creates a
new `Item`, so the "max seq seen per agent" you'd naively derive from item
ids silently under-counts every agent that has ever deleted someone else's
character) — a real gap found and fixed during Phase 4
(`crdt/storage.cpp`).

## 4. The interleaving anomaly

Kleppmann, Halpin, van der Linde, "Interleaving anomalies in collaborative
text editors" (PaPoC 2019): if two people concurrently type two different
words at the same position, a naive list CRDT can merge them
**character-by-character interleaved** ("HWeolrllod" instead of
"HelloWorld"/"WorldHello") — technically convergent (every replica gets
the *same* garbage), but unusable.

This project has a targeted regression test for exactly this
(`tests/crdt_properties.cpp`, "interleaving anomaly" test cases), covering
**two different origin shapes**:

- **Forward/append** (`buildForwardChain`): each char's `originLeft` is the
  previous char from the same agent — ordinary sequential typing. All
  three algorithms this project implements (YataMod, RGA, Fugue) stay
  non-interleaved here, verified over 200 shuffled-delivery trials each.
- **Backward/prepend** (`buildBackwardChain`): each char's `originRight`
  is the previous char, `originLeft` is always the doc start — a user who
  keeps re-anchoring at a fixed point and inserting just after it. This is
  where it gets interesting: **YATA and Fugue stay non-interleaved (300
  trials), but RGA can and does interleave** — there's a dedicated test,
  `"interleaving anomaly (backward/prepend pattern): RGA CAN interleave --
  documented weakness, not a bug"`, that reliably reproduces it with a
  fixed seed and asserts the interleaved result while also asserting the
  buffer still fully converges (still a valid CRDT — just an ugly one).

**Why doubly non-interleaving is impossible with 3+ sites:** "doubly
non-interleaving" means *both* insertion directions (growing left-to-right
and right-to-left from a shared anchor) stay contiguous, for *every*
possible concurrent script. Fugue's whole contribution (arXiv:2305.00583)
is proving you can't get this from a single global tiebreak rule once a
third concurrent site is in play — the ordering that keeps site A's
left-growing run contiguous can force site B's right-growing run apart,
because the tiebreak has to pick ONE consistent total order and a third
site's ops can straddle both other sites' anchors in a way that makes the
two non-interleaving goals mutually exclusive. Fugue gets *maximal*
non-interleaving (provably as good as any single-tiebreak rule can do), not
perfect — which is exactly why this project's own backward-chain test
still only asserts YATA/Fugue (not RGA) stay clean, and doesn't claim
either is interleaving-proof in general.

**Why the tiebreak matters (a concrete "what breaks" example, since the
phase plan asks for one):** the RGA-interleaves test above is literally
that example — RGA's single-sided (`originLeft`-only) integrate scan
doesn't look at `originRight` the way YATA/Fugue do, so under the backward
origin shape it can't tell "these two runs were typed by different agents
who each meant to stay contiguous" from "these characters happen to
compare adjacently" — it interleaves them while still producing a valid,
convergent (if unusable) merge.

## 5. Tombstones, memory, and Eg-walker as future work

Deleting a character never removes its `Item`/`Block` — it flips
`deleted = true` and stays forever, because a later-arriving concurrent op
might still reference that character's id as an origin. `text()` filters
tombstones out via `std::views::filter`, but they're permanent metadata
weight.

**Block/run-length compression is this project's actual fix, measured, not
theoretical:** `BlockDocument` groups a contiguous same-origin run of
characters into one `Block` node instead of one `Item` per character.
Local sequential typing extends the current block in place. Measured
full-trace result (see README's benchmark table for the exact as-run
numbers): item/block count drops ~2.2x (182,315 naive items -> 83,287
blocks) and bytes/char drops ~1.5x — smaller than the item-count win
because the still-uncompressed append-only op log is shared overhead that
dampens the memory number specifically, which is itself a good "here's
what I'd optimize next" talking point (the op log format wasn't the
target of Stage C, but it's a real next lever).

**Eg-walker (Gentle & Kleppmann, EuroSys 2025)** is the specific "what I'd
do next" this project cites, not a vague gesture at "more optimization":
it replays the *causal graph* of ops (not a persistent per-character
tombstone structure) to reconstruct state, giving an order-of-magnitude
memory and cold-load-time win over item/block-based storage for very large
documents/histories, at the cost of a fundamentally different
architecture (event-sourcing-style replay instead of an always-materialized
item list) — worth naming specifically because it directly targets the
tombstone-accumulation cost this section describes, not a generic
"could be faster" hand-wave.

## 6. Coroutines vs. event loops, strands, and what TSan actually caught

**Coroutines vs. a hand-rolled event loop / callback pyramid:** `net/`
uses standalone-Asio C++20 coroutines (`co_spawn`/`awaitable<T>`/
`co_await`) so a connection's logic reads top-to-bottom (`readFrame` ->
`decodeFrameContents` -> apply -> loop) instead of being split across
callback continuations. `co_await` suspends the coroutine and returns
control to the `io_context`'s executor at each async point (a socket read,
a timer) without blocking a thread; the executor resumes it when the
awaited operation completes. This is strictly a readability/maintainability
win over callbacks for THIS project's scale — Asio still runs the same
underlying reactor (epoll on Linux, kqueue on macOS) either way.

**Why per-connection/per-room strands avoid locks:** each relay-server room
and each client connection does its actual state mutation
(`crdt::Document`/`OpBuffer`) on one `asio::strand` — a strand guarantees
its posted work items never run concurrently with each other, even across
multiple `io_context` threads, so `Document` (which does its own
synchronization) never needs a mutex. `net::Client` goes further: it never
touches `Document` from its network thread at all — remote ops are handed
to the UI thread through a queue, so the *only* thread that ever calls into
`Document` is the UI thread.

**A real, dated list of what TSan/ASan actually caught across this
project** (from `plans/STATUS.md`'s Log — this is much stronger material
than reciting sanitizer theory):

- **Phase 2 (ASan/UBSan, the counting allocator):** the benchmark's custom
  memory-counting allocator assumed `alignof(std::max_align_t)` for its
  header size; on this toolchain (AppleClang/macOS arm64) that reports 8
  while `operator new` actually guarantees 16-byte alignment, and UBSan
  caught the resulting misaligned-constructor call immediately. Fixed by
  using `__STDCPP_DEFAULT_NEW_ALIGNMENT__` instead of
  `alignof(std::max_align_t)`.
- **Phase 3 (TSan):** a coroutine-lambda use-after-free and a
  `Client::stop()` shutdown-ordering bug, both fixed before merge (the
  interrupted session that started Phase 3 had already found and fixed
  these; this project's orchestrating session verified TSan stayed clean
  across a from-scratch rebuild rather than trusting that at face value).
- **Phase 4 (TSan): a real race, root-caused to NOT be this project's
  bug** — a from-scratch TSan rebuild of `net/persistence_integration_test.cpp`
  hit a data race roughly 1 run in 12 under artificial concurrent load.
  Both racing stack traces traced entirely into
  `asio::detail::kqueue_reactor` internals (descriptor allocation in
  `register_descriptor` racing the event-dispatch loop in `run()`) — never
  touching this project's own `net::`/`crdt::`/`editor::` code at any
  frame. Matched to a known, externally-documented upstream issue
  (boostorg/beast#1142, "ThreadSanitizer reports data race when using a
  thread pool for io_context"). Confirmed non-blocking two ways: (1) this
  project's CI `tsan` job runs on `ubuntu-latest`, which uses asio's
  `epoll_reactor`, not `kqueue_reactor` — the exact code path never
  executes there; (2) in every local reproduction, all assertions still
  passed regardless of whether the race fired. **Deliberately not "fixed"**
  by reducing thread count or adding sleeps, which would have quietly
  reduced real TSan coverage on the other tests sharing that harness for a
  problem that isn't in this project's code — documented instead, matching
  the project's "honest claims only" convention. This is exactly the
  interview-worthy skill: distinguishing a real bug from sanitizer noise
  by reading the actual stack traces and cross-checking against what CI
  actually exercises, not by assuming either "sanitizers are always right
  about my code" or "this is probably fine."
- **Phase 5:** the TSan matrix reproduced the *exact same, already-documented*
  Phase 4 finding again (same test, same stack signature) — confirmed as a
  recurrence, not a new issue, and specifically checked that zero findings
  touched Phase 5's own new code before concluding that.
- **Two bugs found by actually running the built binaries, not by
  `ctest`** (Phase 5): (a) `ftxui::Color` values declared as namespace-scope
  `const` globals crashed with `EXC_BAD_ACCESS` inside
  `ftxui::Terminal::Quirks::SetColorSupport` — a static-initialization-order
  fiasco (construction order across translation units before `main()` is
  unspecified, and `ftxui::Color`'s constructor transitively touches
  `ftxui::Terminal` state); fixed with the standard remedy, function-local
  statics instead of namespace-scope globals. (b) `AgentRunner` never
  actually broadcast its own presence despite the plan asking for it —
  caught by checking a human client's peer list during a real demo and
  noticing the agent was invisible, not by any automated test.

**Takeaway for an interview:** sanitizers are a real, load-bearing part of
this project's CI (dedicated `tsan` job, `asan-ubsan` preset), but the
skill that actually matters is triage — reading the stack trace, checking
whether it touches this project's own code, and checking whether the CI
matrix's actual reactor backend even exercises the path, before deciding
whether a finding blocks a merge.

## 7. Network partitions and reconnect

`net::Client::connectionLoop` retries indefinitely with exponential
backoff (starts at 0.5s, doubles per failure, capped at 30s, ~25% jitter,
resets to 0.5s on any successful connection). Every reconnection re-runs
the **entire** `Hello`/`Welcome` + `SyncStep1`/`SyncStep2` handshake from
scratch — there is no "resume" concept. Correctness comes entirely from
`diffSince()` against whatever state vector each side currently has, which
is why a partition of any length is safe: the state vector, not elapsed
time or a session token, is what "catches up" means.

While offline, editing continues completely normally — `Document` doesn't
know or care whether a `net::Client` is attached, and the client's
outbound-queue `try_send` calls just no-op when disconnected (`net/client.cpp`).
`bench/demos/partition.sh`/`partition.tape` (Phase 6) script this
end-to-end against real binaries: connect, converge, kill the relay
(simulated partition), edit independently on both sides while the status
bar shows `[offline: reconnecting in N.Ns]` with visibly growing backoff,
restart the relay, both reconnect and converge to byte-identical text —
the same scenario `plans/STATUS.md`'s Phase 3 log describes running
manually, now a reproducible recorded GIF (`docs/demos/partition.gif`).

## 8. Why presence and suggestions are deliberately NOT CRDT state

Both `net::AwarenessTable` (cursors/selections/names, Phase 4) and
`net::SuggestionTable` (AI proposals, Phase 5) are **per-client
last-write-wins registers**, not CRDT state, and both say so explicitly in
their own file-header comments (`net/awareness.h`, `net/suggestion.h`).

The reasoning is the same in both cases: a CRDT is the right tool when you
need to **merge divergent history** — reconcile edits that happened
independently while offline. Presence and suggestions have no history to
merge; they're **current-value** state ("where is this cursor right now,"
"is this suggestion still pending") where an old value is simply
irrelevant once a newer one arrives, not something to be combined with it.
Concretely:

- **Awareness**: `{clientId, clock, state}` — an incoming update REPLACES
  whatever was stored for that client iff its `clock` is strictly newer
  (LWW, not merge). No delta sync exists (§3's diffSince has no analogue
  here) because there's nothing to reconcile — a fresh full-state
  broadcast on every change is both simpler and correct, since presence
  is expected to be ephemeral and self-correcting (a dropped frame is
  fixed by the next cursor move or the 15s heartbeat, not retried).
  30s idle timeout removes a stale entry entirely.
- **Suggestions**: `Propose`/`Withdraw`/`Resolved` are a **single-current-
  lifecycle** state machine (proposed -> withdrawn-or-resolved), not an
  append-only log every replica must agree on — accepting one applies a
  perfectly ordinary CRDT edit (`erase` + `insert` on the accepting
  human's own `Document`, broadcasting as a normal `Sync Update`), so CRDT
  convergence guarantees apply to the *result* "for free" without the
  proposal mechanism itself needing to be CRDT state.

Using a CRDT for either would add real complexity (unique ids, tombstones,
merge rules) to solve a problem neither actually has — a good concrete
example of "the fanciest tool isn't always the right one," which is itself
a fine thing to say out loud in an interview.
