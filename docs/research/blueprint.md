# Project Blueprint: A CRDT-Powered Collaborative Terminal Text Editor in Modern C++

## TL;DR
- **Build a YATA/RGA-style block-based sequence CRDT from scratch in C++20**, wrapped in a TUI editor (FTXUI) over a standalone-Asio coroutine transport, benchmarked against Kleppmann's 259,778-op automerge-perf trace. This hits the sweet spot of correctness, tractable implementation, and genuinely impressive performance for an undergrad with no prior C++ portfolio.
- **Build 3 differentiating features, mention 3 as stretch goals.** Build: (1) local-first persistence + offline reconnect via state-vector delta sync, (2) ephemeral presence/awareness (remote cursors/colors) modeled explicitly as non-CRDT last-write-wins state, and (3) an "AI participant" that joins the session as just another CRDT replica proposing edits. Mention as stretch: E2E encryption (libsodium), time-travel/history scrubbing, and git-like document branching.
- **The resume story is "distributed systems + systems C++," not "another editor."** Lead with quantified metrics (ops/sec on the standard trace, bytes/character of CRDT metadata, N-replica randomized convergence tests) and be ready to defend CRDT convergence intuition, Lamport clocks/version vectors, coroutines vs. event loops, and network-partition behavior in interviews.

## Key Findings

**1. Algorithm choice.** For a from-scratch C++ implementation, the winning choice is a **YATA-style list CRDT (the algorithm behind Yjs) implemented with block/run-length compression**, which is behaviorally interchangeable with **RGA** (Automerge's algorithm). Joseph Gentle's `reference-crdts` project proves these share nearly all their code — the only real difference is the `integrate()` function that decides insertion order among concurrent inserts. Both are far simpler to get correct than the newer **Eg-walker/event-graph-walker** (Diamond Types, Loro) approach, which is more memory-efficient but substantially more complex. Position-based schemes (**Logoot/LSEQ**) avoid tombstones but suffer unbounded identifier growth; **WOOT** is historically important but slow (O(n³) in the original) and superseded. **Fugue/FugueMax** (Weidner & Kleppmann) is the current research frontier for *maximal non-interleaving* and is a strong, tractable choice if the student wants to showcase awareness of the interleaving anomaly.

**2. The interleaving anomaly is the single most impressive concept to demonstrate.** When two users concurrently insert text at the same position, many algorithms interleave the characters — per Kleppmann, Gomes, Mulligan & Beresford's "Interleaving anomalies in collaborative text editors" (PaPoC 2019), concurrently inserted text "may be randomly interleaved on a character-by-character basis, resulting in an unreadable jumble of letters." Per Weidner, Gentle & Kleppmann (arXiv:2305.00583), "Fugue [is] the first algorithm that guarantees maximal non-interleaving, our new correctness property for replicated lists." Being able to write a test that exhibits interleaving in a naive implementation and then fix it is a standout portfolio moment.

**3. Modern C++ stack is well-supported.** FTXUI is the clear TUI choice for a modern C++ (React-style, header-first, CMake-friendly) project. Standalone Asio with C++20 coroutines (`co_await`/`awaitable`) is the pragmatic, impressive transport. Hand-rolled binary framing teaches the most and is most defensible in interviews; keep Protobuf/FlatBuffers as an optional comparison. Catch2 or GoogleTest plus RapidCheck (property-based) and libFuzzer/FuzzTest for convergence testing, Google Benchmark for perf, CMake presets + vcpkg + sanitizers (ASan/UBSan/TSan) + GitHub Actions.

**4. The benchmark is standardized.** The `automerge-perf` editing trace — the character-by-character trace of the LaTeX source of Kleppmann & Beresford's "A Conflict-Free Replicated JSON Datatype" (IEEE TPDS 28(10):2733–2746, 2017) — is *the* de-facto CRDT benchmark, used by Yjs, Automerge, Diamond Types, and Loro. Per the automerge/automerge-perf README it contains 259,778 single-character edits (182,315 insertions + 77,463 deletions) yielding a final document of "104,852 ASCII characters (= 182,315 – 77,463)." Reporting your ops/sec and bytes/char on this exact trace makes your numbers directly comparable to published libraries.

## Details

### 1. CRDT Deep Dive

**The problem space.** Collaborative text editing algorithms fall in two families. Operational Transformation (OT) is what Google Docs uses; it is fast in the steady state but "slow to merge files that have diverged substantially due to offline editing" and notoriously hard to prove correct. CRDTs structure data so concurrent operations are commutative and can be applied in any order without transformation, but historically "are slow to load and consume a lot of memory." The Eg-walker paper (Gentle & Kleppmann, EuroSys 2025) is a hybrid that gets the best of both.

**Unique IDs, Lamport clocks, tombstones.** Every character (or run of characters) inserted gets a globally unique ID that is a tuple `(replicaID, clock)` — a per-replica monotonically increasing counter, i.e. a Lamport timestamp. This lets any position in the document be named unambiguously regardless of concurrent edits. Deletes don't physically remove the item; they set an `isDeleted` flag, leaving a **tombstone**, because other replicas may still reference that position. Tombstone accumulation is the central memory cost of sequence CRDTs.

**The core item struct** (following josephg/reference-crdts, which is the cleanest teaching model):
```cpp
struct Id { uint64_t agent; uint64_t seq; };   // (replicaID, Lamport clock)

struct Item {
    char     content;        // or a run of chars in the optimized version
    Id       id;
    std::optional<Id> originLeft;   // left neighbor at insertion time (YATA "parent")
    std::optional<Id> originRight;  // right neighbor at insertion time (YATA only)
    bool     isDeleted = false;     // tombstone flag
};
```
The document is a document-ordered list of `Item`s. The `integrate()` function scans to find where a new item belongs among concurrent inserts. In Yjs/YATA, conflict resolution uses `originLeft`/`originRight` plus client-id tiebreak; in RGA it uses a single global sequence number with a right-shift rule. Bartosz Sypytkowski's Yrs deep-dive is the best implementer's reference for this.

**Interleaving.** In a text CRDT the *left origin* of an element is the element directly to its left at insertion time; this relation forms a "left-origin tree" (a.k.a. timestamped insertion tree / causal tree). If two users each type a run of characters concurrently at the same spot, a naive algorithm can weave the two runs together character-by-character. Fugue's *maximal non-interleaving* first resolves forward interleaving via `leftOrigin`, then backward via `rightOrigin`; the Fugue paper proves that a *doubly* non-interleaving CRDT is impossible when there are more than two sites (Appendix B).

**Memory-efficiency: block/run-length compression.** The killer optimization used by both Yjs and Loro: represent multiple consecutively-inserted characters as one **block** (a run), storing one CRDT node per run instead of per character. When a new insert lands inside a block, you *split* the block into two and rewire neighbor pointers. Because users typically type runs of adjacent characters, this collapses metadata dramatically. Yjs stores each block as a doubly-linked list node with `{id ≈ Lamport timestamp, originLeft, originRight, left, right}` where origins are neighbors *at insertion time* and left/right are *current* neighbors. This is the difference between "a lot of metadata per character" and a production-grade CRDT.

**The Eg-walker frontier.** Eg-walker (Diamond Types, adapted by Loro) stores the *event graph* (a DAG of original changes) rather than a fully-tombstoned CRDT state, replaying/transforming events to reconstruct document order. It "consumes an order of magnitude less memory in the steady state, and loading a document from disk is orders of magnitude faster" than existing CRDTs, while matching CRDT merge performance in the worst case. It's the state of the art but is the *wrong* first project — build YATA/RGA first, then optionally discuss Eg-walker as "what I'd do next."

**Recommendation.** Implement a **YATA-style list CRDT with block compression**, structured so that swapping the `integrate()` function lets you also demonstrate RGA behavior (a great interview talking point). Optionally implement Fugue's tie-break to claim maximal non-interleaving. Cite: Kleppmann's Eg-walker page and arXiv:2409.14252; Weidner & Kleppmann's Fugue (arXiv:2305.00583); josephg's "CRDTs go brrr" and reference-crdts; Yjs docs/INTERNALS and Sypytkowski's Yrs articles; crdt.tech.

### 2. Creative, Forward-Looking Features

Ranked by (recruiter impressiveness ÷ implementation cost):

**TIER 1 — BUILD THESE (best ratio):**

- **(A) Local-first persistence + offline reconnect via state-vector delta sync.** This directly implements the Ink & Switch "local-first" ideals (Kleppmann, Wiggins, van Hardenberg, McGranaghan, 2019): no spinners, offline as a normal state, collaboration without conflict, longevity. Persist the CRDT operation log/state to disk; on reconnect, exchange **state vectors** and send only the missing operations. This is the feature that turns "a chat toy" into "a distributed system." The Yjs sync protocol is the concrete model to follow: a two-step handshake where each peer sends `SyncStep1` (its state vector — a map from `clientID` to the highest clock/seq number seen, i.e. `Y.encodeStateVector(doc)`), and the other replies with `SyncStep2` containing exactly the updates the peer is missing, computed via `Y.encodeStateAsUpdate(doc, receivedStateVector)`. Subsequent edits propagate as `Update` messages (`Y.applyUpdate`). Per the Yjs docs, "Yjs internally maintains a state vector that denotes the next expected clock from each client." Per the y-protocols spec, the three message-type constants are `messageYjsSyncStep1 = 0`, `messageYjsSyncStep2 = 1`, `messageYjsUpdate = 2`; in a client–server setup the client initiates and the server only ever replies (never initiates), which keeps the server reactive. Medium cost, very high payoff.

- **(B) Presence / awareness (remote cursors, selections, per-user colors) as explicitly ephemeral non-CRDT state.** This is a subtle systems-design point interviewers love: presence should NOT go through the CRDT. Model it as the Yjs awareness protocol does — a per-client last-write-wins register where, per the y-protocols README, "an awareness state is an increasing clock attached to a schemaless json object. Whenever the client changes its local state, it increases the clock and propagates its own awareness state to all peers... [and the receiver] overwrites the client's state if the received state is newer." Use a heartbeat/timeout so stale clients are dropped: per the Yjs y-protocols docs (`outdatedTimeout = 30000`), "If a client doesn't receive updates from a remote peer for 30 seconds, it marks the remote client as offline... If the state is null, the client is marked as offline" (the common ~15s re-broadcast interval is a provider default, not part of the spec). Note there is no state-vector delta exchange for awareness — full entries are sent, which is fine because presence states are tiny. Low cost, high payoff, and demonstrates you understand *when not to use your fancy data structure*.

- **(C) An "AI participant" that joins as just another CRDT replica.** This is the single most differentiating, zeitgeist-aligned feature. Instead of a bolted-on chat sidebar, spawn an agent peer with its own `replicaID` that connects to the session and proposes edits — ideally as *suggestions* (tracked edits the humans accept/reject) with its own presence cursor and color. This mirrors exactly where the industry is going: Zed's "humans and AI" collaboration, Cursor, and the emerging pattern documented by Electric SQL ("AI agents as CRDT peers — building collaborative AI with Yjs," April 2026) and a 2026 CHI paper, "Collaborative Document Editing with Multiple Users and AI Agents," where the agent "appears as a named cursor or avatar" and "proposes changes as tracked edits or comments, which humans can accept, reject, or modify." Because your agent is *just another replica*, the CRDT convergence guarantees apply for free — a beautiful systems story. Cost is medium (an API call to an LLM + a mapping from suggested text to CRDT ops); you can even do a deterministic "fake agent" first for the demo and testing.

**TIER 2 — MENTION AS STRETCH GOALS:**

- **(D) End-to-end encryption of edits (libsodium).** Encrypt operation payloads client-side so a relay server never sees plaintext — ties to the local-first "security and privacy by default" ideal. Low-to-medium cost (libsodium `crypto_secretbox`), strong differentiator, but orthogonal to the core CRDT work, so it's a good "if time permits."

- **(E) Time-travel / history scrubbing through the edit DAG.** Because you already store the operation log, you can replay to any version-vector snapshot and let the user scrub through history — exactly what Loro markets as "Fast Time Travel Through History." Medium cost; great demo, but needs a solid CRDT core first.

- **(F) Git-like branching/merging of documents, or CRDT undo.** Branching maps naturally onto the event DAG (and note Zed's 2026 "DeltaDB" CRDT version-control system as a real-world reference point). **Undo is famously hard in CRDTs** — global undo has counterintuitive semantics and naive counter-based schemes break under concurrent undo/redo; the literature (Yu, André & Ignat's selective undo, DAIS 2015; Brattli & Yu on replicated registers, arXiv:2404.11308) shows local undo is the pragmatic target. Present undo as a "here's why it's hard" discussion piece rather than a build item.

**Rejected as too costly/off-core:** QUIC transport (see §3), full P2P NAT traversal with WebRTC (huge complexity for a CLI; a relay is the pragmatic choice), and terminal-session-sharing à la tmux/Teleport (different problem — that's streaming a PTY, not collaborative editing).

### 3. Concrete Modern C++ Stack

**TUI: FTXUI.** Choose **FTXUI** (Arthur Sonzogni). It's a modern C++ library with a functional, React-inspired API, UTF-8 and full-width char support, mouse/keyboard nav, and trivial CMake/FetchContent integration — ideal for someone coming from full-stack TS who will find the declarative component model familiar. **notcurses** is more powerful (pixel-accurate rendering, blitters) but is a C library with a steeper API and is overkill for a text editor. **ncurses** is the venerable baseline but its ancient C API and terminfo model add friction with little upside for a portfolio piece. Recommendation: FTXUI, and mention you evaluated notcurses/ncurses.

**Transport: standalone Asio + C++20 coroutines.** Use **standalone Asio** (not the whole of Boost) with C++20 coroutine support: `co_spawn`, `awaitable<T>`, `use_awaitable`, and `co_await socket.async_read_some(...)`. This lets you "implement asynchronous logic in a synchronous manner" and is the single best way to showcase coroutines on a resume. Building directly on **io_uring** is more impressive-sounding but Linux-only and far more error-prone; Asio already uses io_uring/epoll under the hood. **Boost.Asio** is identical API-wise but pulls in Boost — standalone Asio keeps the dependency graph clean. Use **TCP**, not QUIC (see below). A newer option worth a mention is Corosio (C++ Alliance, coroutine-native, beta as of March 2026), but it's not yet mature — Asio is the safe, industry-standard pick.

**QUIC verdict: not worth it — use TCP.** QUIC (via Microsoft's MsQuic or Cloudflare's quiche) gives you multiplexed streams, built-in TLS 1.3, and better loss recovery, and MsQuic outperforms alternatives under packet loss (by "at least 50%" over Quinn in one arXiv study of loss/reorder conditions). But for a text editor whose bottleneck is human typing speed (sub-1ms local edits are already plenty fast), QUIC adds large integration complexity for negligible benefit, and studies show a *tuned* TCP is very competitive with QUIC except in lossy networks. Ship TCP; mention QUIC as a "future transport" you evaluated and rejected with reasoning — that judgment call is itself a good interview signal.

**Serialization: hand-rolled binary, with a documented wire format.** For learning value and interview defensibility, **hand-roll a compact binary protocol** (varint-encoded IDs and clocks, length-prefixed frames, a message-type byte). This teaches you framing, endianness, and forward-compat — and mirrors what Yjs (lib0 varint encoding) and Automerge (columnar encoding) actually do. Evaluate the alternatives explicitly in your README: **Protobuf** (needs deserialization into native objects, schema evolution via field numbers), **FlatBuffers** (zero-copy access, native-size ints, larger payloads due to alignment), **Cap'n Proto** (zero-copy, more complex encoding, less flexible — no optional fields). FlatBuffers/Cap'n Proto's zero-copy is genuinely useful for CRDT ops, so if you want a "compare hand-rolled vs. library" section, benchmark against FlatBuffers.

**Testing: Catch2/GoogleTest + RapidCheck + libFuzzer + Google Benchmark.** Unit tests in **Catch2** (lighter, header-only, pleasant) or **GoogleTest** (industry-standard, pairs with FuzzTest). For CRDT correctness, **property-based testing with RapidCheck** is the centerpiece: generate random concurrent operation sequences across N replicas, apply them in random orders, and assert all replicas converge to identical state. This is exactly how the Eg-walker authors validated their implementations ("randomised property testing... checking that our implementations converge to the same result"). Add **libFuzzer** or Google's **FuzzTest** (coverage-guided) for the deserializer. **Google Benchmark** for perf on the automerge-perf trace. (Note RapidCheck's relative immaturity vs. Python's Hypothesis; it's still the best C++ option.)

**Build/tooling.** CMake with **presets** (`CMakePresets.json`), dependencies via **vcpkg** (best manifest experience for a beginner) or FetchContent for header-only libs; `clang-format` + `clang-tidy`; sanitizer build types (ASan, UBSan, and critically **TSan** for the async/threaded transport); **GitHub Actions** CI matrix across GCC/Clang and Debug/Release+sanitizers.

**C++20/23 features to showcase:** coroutines (transport), **concepts** (constrain a `Crdt`/`Serializable` concept), **ranges** (document iteration, filtering tombstones with `std::views::filter`), `std::expected` (C++23, for parse/apply error handling without exceptions), `std::span` (buffer views), designated initializers, `std::format`. Treat **modules** as optional/experimental — toolchain support is still uneven and will fight you in CI; mention you're aware of them.

### 4. Implementation Roadmap

**Phase 0 — Repo & tooling skeleton (½–1 week).** CMake presets, vcpkg manifest, FTXUI + Asio + Catch2 + RapidCheck wired via FetchContent/vcpkg, clang-format/tidy configs, GitHub Actions CI with an ASan/UBSan job, a hello-world TUI window and a hello-world echo coroutine server. *Milestone:* green CI on Linux+macOS. *Resume unlock:* "Set up a reproducible CMake/vcpkg build with a multi-compiler CI matrix and ASan/UBSan/TSan."

**Phase 1 — Single-user editor core (1–2 weeks).** Implement the text buffer and basic editing (insert, delete, cursor movement, file open/save) in the TUI. **Data-structure decision:** start with a **gap buffer** — it is dramatically simpler than a rope/piece-table, its code is "a fraction" of a rope's (~2,000 lines for Xi's rope), and it's the fastest structure for typical localized edits; a 200-line file will outperform a rope on every op. Note in your README that a **piece table** (à la VS Code's piece-tree, itself descended from the 1998 "Data Structures for Text Sequences" paper) or a **rope** is the scale-up path for very large files. Crucially, your *rendered* text will ultimately be materialized from the CRDT, so the buffer is a stepping stone. *Milestone:* usable single-user TUI editor. *Resume unlock:* "Built a terminal text editor with a gap-buffer core."

**Phase 2 — CRDT core as a pure, standalone library (3–4 weeks; the heart of the project).** Implement the YATA/RGA list CRDT as a header + `.cpp` with **zero dependency on the TUI or network** — this separation is itself an architecture talking point. Public API sketch:
```cpp
class Document {
public:
    explicit Document(AgentId agent);
    // local ops return the op to broadcast
    Op localInsert(size_t index, std::string_view text);
    Op localDelete(size_t index, size_t len);
    // remote ops are idempotent + commutative
    void applyRemote(const Op& op);
    std::string text() const;                 // materialize, skipping tombstones
    StateVector stateVector() const;          // clientID -> highest clock
    std::vector<Op> diffSince(const StateVector& sv) const; // delta for sync
};
```
Add block/run-length compression *after* the naive per-char version passes tests (optimize second). *Testing (the crown jewel):* RapidCheck property tests — spin up N in-memory replicas, generate random concurrent insert/delete ops, deliver them in randomized/adversarial orders, and assert (a) all replicas converge to byte-identical `text()`, (b) convergence is order-independent, (c) idempotent re-delivery is a no-op. Add a targeted test that reproduces the interleaving anomaly. *Milestone:* thousands of randomized N-replica trials passing. *Resume unlock:* "Implemented a sequence CRDT verified by property-based tests across N concurrent replicas with millions of randomized operations; achieved byte-identical convergence."

**Phase 3 — Networking & sync protocol (2–3 weeks).** Asio coroutine transport over TCP with a lightweight **relay server** (star topology: simplest, avoids NAT traversal). Implement: a handshake, **state-vector-based delta sync** (`SyncStep1`→`SyncStep2`→live `Update` stream), reconnect logic, and out-of-order op buffering (stash ops whose causal dependencies haven't arrived, reintegrate when deps land — exactly how Yjs handles it). Hand-rolled binary framing. Multiplex the two sub-protocols under a top-level message-type byte (`Sync = 0`, `Awareness = 1`), following the y-protocols framing. *Milestone:* two terminals on different machines editing one document live; kill the network, keep editing offline, reconnect and converge. *Resume unlock:* "Designed a state-vector delta-sync protocol with reconnect and offline convergence over Asio C++20 coroutines."

**Phase 4 — Presence + polish (1–2 weeks).** Awareness protocol (separate from CRDT): remote cursors, selections, per-user names/colors, with heartbeat + 30s timeout. Render remote cursors in FTXUI with distinct colors. Persist CRDT state to disk (local-first). *Milestone:* you see collaborators' colored cursors move in real time; closing a client removes its cursor after timeout. *Resume unlock:* "Added an ephemeral presence layer (LWW + heartbeat) decoupled from document state."

**Phase 5 — Stretch (open-ended).** AI participant as a replica; then optionally libsodium E2E encryption, time-travel scrubbing, or a branching demo.

**Suggested module structure:**
```
/crdt        # pure library: Item, Id, Document, StateVector, Op  (no I/O)
/editor      # TUI, gap buffer, key handling, rendering (FTXUI)
/net         # Asio coroutines, framing, sync + awareness protocols
/agent       # AI participant peer
/tests       # Catch2 unit + RapidCheck property + fuzz targets
/bench       # Google Benchmark; automerge-perf trace runner
```

**Total:** roughly 10–15 weeks part-time to a strong Phase-4 deliverable.

### 5. Benchmarking & Evidence

**Use the standard trace.** Download the `automerge-perf` editing trace (`edit-by-index` / `editing-trace.js`): 259,778 single-character operations (182,315 insertions + 77,463 deletions), final document 104,852 chars. This is the trace Yjs, Automerge, Diamond Types, and Loro all report against, so your numbers are directly comparable.

**What to measure:**
- **Ops/sec (local replay):** time to apply the full trace on one replica. For reference points, per Joseph Gentle (Hacker News, Jan 2023) Automerge 2.0 replays "this entire editing trace (of 260000 keystrokes)... down to 600ms... automerge is similar in performance to yjs." A naive per-char C++ CRDT will be slower — as a cautionary baseline, the automerge-perf README notes Automerge.Text per-char replay "starts reasonably fast, but gradually grinds to a halt," running out of memory after ~235,000 operations. Block compression is what closes this gap. Report as ops/sec and total wall-clock.
- **Memory per character:** peak RSS (or an instrumented allocator) ÷ final char count. This is where block compression shines — report bytes/char before and after the optimization to show the win.
- **Sync payload size:** bytes exchanged in `SyncStep2` for a given divergence, and average `Update` message size per keystroke.
- **Convergence test scale:** N replicas × M random ops × K random deliveries, all converging — report the largest scale you tested.
- **Baselines:** a plain `std::string`/array replay is the upper bound on speed — per the automerge-perf README, this baseline "takes about 5-6 seconds to run on Martin's laptop [in JS]. That gives us an idea of how fast things could be." Optionally cite the published Yjs/Automerge (~600ms) numbers as reference points.

**How to present in the README:** a results table (algorithm | ops/sec | bytes/char | peak mem), before/after block-compression bars, a **flamegraph** (perf + FlameGraph or `hotspot`) of the hot `integrate()` path, and a Google Benchmark chart. A two-machine editing GIF at the top.

### 6. How to Pitch It

**Example resume bullets (quantified):**
- "Built a collaborative terminal text editor in C++20 using a from-scratch sequence CRDT (YATA/RGA), verified by property-based tests achieving byte-identical convergence across N replicas over millions of randomized concurrent operations."
- "Replayed the 259,778-operation automerge-perf benchmark trace at [X] ops/sec using block/run-length compression that cut CRDT metadata to [Y] bytes/character — a [Z]× memory reduction over the naive per-character representation."
- "Designed a state-vector delta-sync protocol with offline reconnection and causal out-of-order buffering over standalone Asio C++20 coroutines, enabling conflict-free multi-machine editing across network partitions."
- "Integrated an AI participant as a first-class CRDT replica that proposes tracked-edit suggestions, plus an ephemeral presence layer (last-write-wins + heartbeat) for remote cursors decoupled from document state."

**Likely interview questions & topics to master:**
- *Why CRDT over OT?* Commutativity vs. transformation; offline merging; P2P without a central server; the difficulty of proving OT correct.
- *Convergence intuition/proof.* Why your ops are commutative/associative/idempotent; the strong list specification (Attiya et al., PODC 2016); how unique IDs + a total order guarantee identical final state.
- *Vector clocks vs. Lamport clocks vs. state vectors.* What each tracks; how your state vector (clientID→clock) drives delta sync.
- *The interleaving anomaly.* What it is, why it happens, how Fugue's left/right-origin tie-break mitigates it, and why doubly non-interleaving is impossible with 3+ sites.
- *Tombstones & memory.* Why deletes leave tombstones; how block compression and (as future work) Eg-walker attack the memory cost.
- *Coroutines & event loops.* How `co_await` suspends and returns control to the executor; why single-threaded-per-strand avoids locks; where TSan matters.
- *Network partitions.* What happens on disconnect, how reconnect + delta sync restores convergence, out-of-order/causal buffering.
- *Presence design.* Why presence is deliberately *not* a CRDT.

**Demo assets:** a terminal GIF (asciinema → agg, or `vhs`) showing two panes on two machines editing simultaneously with colored remote cursors; a short clip of disconnect→offline-edit→reconnect→converge; and the AI participant proposing an edit. Put the GIF and the benchmark table at the very top of the README.

## Recommendations

1. **Start now with Phases 0–2; treat the pure CRDT library + its property tests as the deliverable that must not be compromised.** If you build nothing else impressive, N-replica randomized convergence testing alone clears the bar for most internships. Threshold to proceed: thousands of randomized trials passing with zero divergence.
2. **Build the block-compression optimization only after the naive version is correct**, and keep both so you can report the before/after memory win. Threshold: naive version passes all property tests first.
3. **Ship TCP + a relay server, not QUIC or P2P/WebRTC.** Revisit QUIC only if you finish everything else and want a transport-swap demo. Threshold to reconsider P2P: you have a working relay and specifically want to discuss NAT traversal in interviews.
4. **Build features A (local-first/offline sync), B (presence), and C (AI participant); defer D/E/F.** These three maximize the distributed-systems + AI-zeitgeist story per unit effort. Promote a stretch feature only after Phase 4 is solid.
5. **Instrument against the automerge-perf trace early** so every optimization has a number attached. If your ops/sec is within ~5–10× of Yjs/Automerge's ~600ms on the same trace in C++, that is a genuinely strong result to headline.
6. **Write the README as a technical narrative** (algorithm choice + why, architecture diagram, benchmark table, GIF, "what I'd do next: Eg-walker"). The write-up is half the portfolio value.

## Caveats
- **Correctness claims require evidence.** CRDT convergence bugs are subtle; even published OT/CRDT papers have contained incorrect proofs (as discussed regarding the YATA paper's peer review on Hacker News). Do not claim "provably correct" — claim "verified by extensive randomized property testing," which is what the professionals claim.
- **Performance numbers depend heavily on implementation, not just algorithm.** As implementers note, RGA vs. YATA performance differences in practice come down to implementation (flat arrays, block runs) far more than the algorithm — josephg found his reference RGA "about 10x faster than the real automerge... 30x more memory-efficient," attributing much of the gap to implementation details rather than the algorithm. Report your methodology honestly; don't over-claim vs. hand-optimized Rust libraries.
- **The AI-participant feature is genuinely hard to make feel good.** Mapping LLM output to clean CRDT ops is nontrivial; the Moment devlog documents that "collaborative editing with AI is really, really hard" and that agents "struggle" with JSON-serialized OT/CRDT ops, which is why Moment lets agents edit plain Markdown files instead. Scope it as "agent proposes suggestions" with a deterministic fake-agent fallback for demos/tests, not full autonomous co-editing.
- **Undo is a research-grade problem in CRDTs** — keep it firmly in the "discussion, not deliverable" category.
- **Awareness terminology is inconsistent across Yjs docs** (variously called a "CRDT" and a "simple algorithm"); describe it precisely as a per-client last-write-wins register with a monotonic clock, distinct from the document's YATA CRDT and lacking state-vector delta sync.
- **Module/toolchain bleeding edge:** C++20 modules and some C++23 library features (`std::expected`) have uneven compiler support; pin known-good compiler versions in CI to avoid churn.
- **Some sourcing is from implementer blogs and secondary explainers** (Sypytkowski, josephg, community wikis) rather than peer-reviewed papers; these are high-quality and authoritative for implementation detail but are not formal specifications. Verify the exact Yjs wire-protocol message formats against the current y-protocols `PROTOCOL.md`/source before finalizing your own.