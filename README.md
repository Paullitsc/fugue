# crdt-edit

A collaborative terminal text editor in C++20/23, backed by a **from-scratch
YATA-style sequence CRDT** (with swappable RGA/Fugue conflict resolution),
synced over a **standalone-Asio C++20-coroutine transport** with
**state-vector delta sync**, offline editing with guaranteed convergence on
reconnect, an **ephemeral presence layer** for remote colored cursors, and an
**AI participant that joins as just another CRDT replica**, proposing
tracked-edit suggestions a human can accept or reject.

![Two editor clients live-typing with colored named cursors, synced through a real relay server](docs/demos/hero.gif)

Built across six phases (single-user editor, pure CRDT library, networking,
presence/persistence, AI participant, this benchmarking/write-up pass) —
`plans/STATUS.md` has the full dated build log. The non-negotiable core is
the pure CRDT library, verified by millions of randomized property-test
trials with zero divergence.

| Configuration | ops/sec | wall-clock | bytes/char | peak mem |
|---|---|---|---|---|
| **Block-compressed replay** (259,778 ops) | **~864k** | **301 ms** | **407.5** | **42.7 MB** |
| Naive per-char replay (259,778 ops) | ~6.7k | 38.6 s | 600.0 | 62.9 MB |
| `std::string` baseline (no CRDT metadata) | ~3.5M | 74.6 ms | — | — |

Block compression is **~128x faster** than the naive per-char CRDT and cuts
metadata **~1.5x** bytes/char (item count drops **2.2x**, 182,315 → 83,287
blocks). `std::string` is still ~4x faster than the block CRDT and ~511x
faster than naive — expected, and reported honestly rather than buried; see
[Benchmarks](#benchmarks) for full methodology, the remote-apply numbers, and
why this project doesn't claim to have beaten Yjs/Automerge's own ~600ms
reference number on the same trace.

## Contents

- [Why CRDT over OT](#why-crdt-over-ot)
- [Algorithm](#algorithm)
- [Architecture](#architecture)
- [Verification](#verification)
- [Benchmarks](#benchmarks)
- [Evaluated and rejected](#evaluated-and-rejected)
- [What I'd do next](#what-id-do-next)
- [Build, run, demo](#build-run-demo)
- [Resume bullets](#resume-bullets)

## Why CRDT over OT

Operational Transformation ships a *transform function* that rewrites one
concurrent operation against another so every site converges — correctness
is a property you have to prove across every pair of concurrent op types,
and the classic result (going back to Ellis & Gibbs 1989, refined for
decades since) is that naive transform functions are wrong in subtle ways
once 3+ sites are concurrently editing. Production OT systems mostly cope by
funneling every op through a central sequencer before transforming, which
weakens the "genuinely offline, genuinely peer-to-peer" story.

A CRDT pushes the guarantee into the data structure instead: every insert
gets a globally unique id and a merge rule that's commutative, associative,
and idempotent by construction, so any two replicas that have seen the same
*set* of operations converge to the same state **regardless of delivery
order** — no transform step, no central authority required to be correct
(though a relay/server is still useful for discovery and fan-out, which is
exactly the role `net/relay_server` plays here — a headless replica, not a
transform authority). The cost is embedded per-character metadata
(tombstones, unique ids) that OT avoids — see
[Tombstones and block compression](#tombstones-and-block-compression) for
what that costs and how this project attacks it.

This project needed two things from day one that fall out of a CRDT almost
for free and would need real engineering with OT: **offline-first editing**
(`editor --offline`, `crdt/storage.h` local persistence) and a **relay
server that's a genuinely dumb pipe** (it hosts a headless replica per room
and rebroadcasts — it never resolves a conflict).

## Algorithm

`crdt::Document`/`crdt::BlockDocument` are YATA-style sequence CRDTs: every
character gets a unique `Id{agent, seq}`; each `Item`/`Block` also records
`originLeft`/`originRight` — the neighbors it had *at insertion time*,
frozen forever. `integrate()` is the conflict-resolution scan that decides
where a concurrently-inserted item lands relative to other items claiming
the same insertion point, ported faithfully from
[josephg/reference-crdts](https://github.com/josephg/reference-crdts) with
**three interchangeable rules**, selectable via `IntegrateAlgorithm`:

- **YataMod** (default) — the YATA tie-break rule, non-interleaving under
  concurrent same-position inserts in the common cases (see below).
- **RGA** — classic single-sided (`originLeft`-only) scan. Simpler, but
  provably *can* interleave concurrent runs under certain origin shapes.
- **Fugue** ([arXiv:2305.00583](https://arxiv.org/abs/2305.00583)) —
  maximal non-interleaving tie-break.

`BlockDocument` implements the storage-optimized (block/run-length
compressed) form of the same algorithm — see
[Tombstones and block compression](#tombstones-and-block-compression) — but
only for YataMod; RGA/Fugue stay as an explicit talking point on the naive
`Document`, kept in-tree unmodified as the differential-test oracle.

### The interleaving anomaly, concretely

Kleppmann, Halpin, van der Linde,
["Interleaving anomalies in collaborative text editors"](https://doi.org/10.1145/3301419.3323972)
(PaPoC 2019): if two people concurrently type two different words at the
same position, a naive list CRDT can merge them **character-by-character
interleaved** — convergent (every replica gets the same result) but
unusable garbage instead of `"HelloWorld"`/`"WorldHello"`.

`tests/crdt_properties.cpp` has a targeted regression test for exactly this,
over two origin shapes and all three algorithms:

```cpp
// "Append" pattern (ordinary sequential typing): every algorithm stays
// non-interleaved, verified over 200 shuffled-delivery trials each.
TEST_CASE("interleaving anomaly (forward/append pattern) never interleaves, any algorithm")

// "Prepend" pattern (re-anchoring at a fixed point, inserting just after
// it): YATA and Fugue stay non-interleaved (300 trials) -- but RGA's
// single-sided scan can and does interleave, reliably reproduced with a
// fixed seed:
TEST_CASE("interleaving anomaly (backward/prepend pattern): RGA CAN interleave -- "
          "documented weakness, not a bug")
```

RGA still converges in that last case (every replica gets the same
interleaved mess) — it's a valid CRDT, just an unusable one under that
origin shape, which is exactly the point: **the tie-break rule, not the
CRDT property, is what makes text editing feel right.** And no single
global tie-break rule can stay non-interleaving in *both* directions once a
third concurrent site is in play — Fugue's contribution is proving that
"maximal" (not perfect) non-interleaving is the best any single-tiebreak
algorithm can do. See `docs/INTERVIEW.md` §4 for the fuller argument.

### Tombstones and block compression

Deleting a character never removes it — `deleted` flips to `true` and the
`Item`/`Block` stays forever, because a later concurrent op might still
reference its id as an origin. `text()` filters tombstones via
`std::views::filter`, but they're permanent metadata weight, and Stage A's
naive `Document` pays for it at **one `Item` per character**: for the
259,778-op automerge-perf trace, that's 182,315 `Item`s (every insert,
tombstone or not) for a 104,852-char final document.

`BlockDocument` groups a contiguous same-origin run of characters into one
`Block` — ordinary sequential typing just extends the current block in
place instead of allocating a new node per keystroke (local inserts also
skip the YATA conflict scan entirely here: a local edit's origins are
always the current immediate neighbors, which is provably a no-op scan —
an optimization discovered during implementation, not part of the
original design). Measured on the real trace:

| | naive `Document` | `BlockDocument` | change |
|---|---|---|---|
| Item/block count | 182,315 | 83,287 | **2.2x fewer** |
| bytes/char (peak, counting allocator) | 600.0 | 407.5 | **1.5x smaller** |

The bytes/char win is smaller than the item-count win because the
still-uncompressed append-only op log is shared overhead common to both
configurations, dampening the memory number specifically — a concrete
next lever, not a wall (see [What I'd do next](#what-id-do-next)).

## Architecture

```mermaid
flowchart TB
    subgraph Client["client process (editor or agent)"]
        direction TB
        UI["editor/ — FTXUI TUI<br/>rendering, key handling, remote cursors"]
        CRDT["crdt/ — Document / BlockDocument<br/>YATA + RGA/Fugue, tombstones,<br/>state vector, diffSince"]
        NET["net/ — Client (Asio C++20 coroutines)<br/>framing, Sync / Awareness / Suggestion,<br/>reconnect + backoff, OpBuffer"]
        UI -- "local ops" --> CRDT
        CRDT -- "render text + remote cursors" --> UI
        CRDT -- "Op broadcast" --> NET
        NET -- "applyRemote" --> CRDT
    end

    subgraph Server["relay server (net::RelayServer)"]
        Room["headless Document per room<br/>rooms, broadcast, sync handshake<br/>(client-initiated; server only replies)"]
    end

    Agent["agent/ — AI participant<br/>own replicaID, Suggestion protocol,<br/>FakeBrain or LlmBrain"]

    NET <-- "TCP, hand-rolled binary frames<br/>(varints, length-prefixed)" --> Room
    Room <-- "TCP" --> Agent
```

Key rules this diagram encodes, all enforced structurally, not just by
convention:

- **`crdt/` is a pure library** — zero includes from `editor/`, `net/`,
  FTXUI, or Asio, verified directly (not just claimed) during development.
  This separation is itself an interview talking point: the same
  `Document`/`BlockDocument` is reused unmodified as the server's headless
  per-room replica, the property tests' subject, and the benchmark harness's
  subject.
- **The server is not a dumb pipe, but it's not a transform authority
  either** — it hosts a real `crdt::Document` per room (so late joiners and
  server-side persistence work naturally) and performs the sync handshake,
  but the **client always initiates** (`SyncStep1`); the server only ever
  replies. See `docs/WIRE_FORMAT.md` §5 for the exact handshake, including
  the "send the server's own `SyncStep1` right after `SyncStep2`" step that's
  easy to omit and breaks offline-edits-flowing-back-up if you do.
- **Presence and AI suggestions are deliberately NOT CRDT state** — both are
  per-client last-write-wins registers with no delta sync, structurally
  separated from `crdt::Document`/`OpBuffer` (see `net/awareness.h`/
  `net/suggestion.h`'s own file-header comments, and `docs/INTERVIEW.md` §8
  for why). Remote cursors and suggestion anchors are **CRDT-id-anchored,
  not byte-offset-anchored** (`crdt/anchor.h`), so they survive concurrent
  edits shifting everything around them.
- **The AI agent is just another `net::Client` + `crdt::Document`** — no
  special-cased replication path. When a human accepts a suggestion, the
  edit applies as an ordinary local `erase`+`insert` on the *accepting*
  client's own document and broadcasts as a completely normal `Sync
  Update` — the agent can be offline by the time this happens, and
  convergence still holds, "for free."

## Verification

**Claim: verified by extensive randomized property testing — never
"provably correct."** CRDT papers have had real peer-reviewed
conflict-resolution bugs found on implementation; claiming a proof invites
exactly that kind of embarrassment.

- **Property-based testing** (`tests/crdt_properties.cpp`, RapidCheck +
  Catch2): convergence (N=2-5 replicas, random concurrent edit scripts up
  to 40 ops each, delivered to every replica in an **independently
  shuffled order**, asserting byte-identical `text()`), order-independence,
  idempotence (redelivering already-applied ops changes nothing), and
  delta-sync correctness (`diffSince()` exchanged both ways converges) —
  each run against **both** the naive and block-compressed backends.
  Largest local run: RapidCheck `max_success=200000` across the suite's 10
  property bodies — **2,000,000 generated trials**, plus ~2,000 more from
  the fixed-count interleaving-anomaly tests, **zero divergence**,
  reproducible with `bench/run_all.sh` (see [Benchmarks](#benchmarks) for
  the as-run wall-clock).
- **Adversarial delivery**: the convergence property doesn't just permute
  order — `crdt::OpBuffer`'s causal-deferral buffer means an op can arrive
  before its own dependency and still land correctly once the dependency
  shows up, exercised by every property trial's shuffled delivery.
- **Differential oracle**: a dedicated property
  (`tests/crdt_properties.cpp`, "naive vs block differential") replays the
  *same* random script through both `Document` and `BlockDocument` and
  asserts byte-identical op logs, not just matching final text — this
  caught a real bug during development (block's position-hint walk could
  resolve to a non-leftmost block among same-boundary tombstones, giving a
  different `originRight` than the naive walk's always-leftmost rule).
- **Fuzzing**: `tests/fuzz_decode.cpp` (crdt op/snapshot decoders) and
  `net/fuzz_frame.cpp` (whole-frame wire parsing) are libFuzzer targets —
  9.37M and 13.8M execs respectively in local runs, zero crashes. Every
  decoder returns `std::expected`, never throws or hits UB on malformed
  input; a claimed length/count that exceeds the remaining input is
  rejected, not looped over.
- **Sanitizer matrix**: `debug`, `asan-ubsan`, and `tsan` CMake presets, all
  green in this project's CI matrix (GCC + Clang on Linux, AppleClang on
  macOS for `debug`/`asan-ubsan`/`release`; a dedicated `tsan` job on Linux).
  `docs/INTERVIEW.md` §6 has the real, dated list of what TSan/ASan actually
  caught across this project's history — including a real upstream-asio TSan
  finding that was root-caused, matched to a known issue, and confirmed
  non-blocking rather than "fixed" by hiding it.

## Benchmarks

Reproduce every number below in one command:

```sh
bench/run_all.sh
```

**Methodology**: Apple M4 (4P+6E cores), 16 GB RAM, macOS 26.5.1, Apple
clang 21.0.0 (`-std=c++23`), CMake `release` preset (`CMAKE_BUILD_TYPE=Release`,
no sanitizers) — never Debug, the plan's #1 pitfall for this phase.
automerge-perf's `edit-by-index/editing-trace.js` (`automerge/automerge-perf`,
fetched by `bench/fetch_trace.sh`): 259,778 edits (182,315 inserts + 77,463
deletes), final text 104,852 chars — loader-verified against the documented
counts before every run. This is a **shared personal machine, not a
dedicated benchmark box**; wall-clock numbers below varied noticeably
(observed range documented per-number) across repeated runs on this machine
depending on background load — bytes/char and peak-memory numbers are
deterministic and did not vary. Report your own machine's fingerprint
(`bench/run_all.sh` prints it first) alongside any numbers you reproduce.

### 1. Local trace replay

| | wall-clock | ops/sec | bytes/char | peak heap |
|---|---|---|---|---|
| `BlockDocument` | 301 ms | 863,968/s | 407.5 | 42.7 MB |
| naive `Document` | 38.6 s | 6,736/s | 600.0 | 62.9 MB |
| `std::string` (no CRDT metadata) | 74.6 ms | 3.49M/s | — | — |

Block is **~128x faster** than naive and cuts bytes/char **~1.5x** (see
[Tombstones and block compression](#tombstones-and-block-compression) for
why the memory win is smaller than the 2.2x item-count win). `std::string`
is ~4x faster than the block CRDT and ~511x faster than naive — the
speed-of-light reference with zero CRDT metadata at all. Naive wall-clock on
this trace ranged roughly 38-88s across repeated runs on this shared
machine (see the note above); the block-vs-naive **ratio** stayed
consistent (~125-140x) regardless.

**Honest framing, not a beat-Yjs claim**: Yjs/Automerge 2.0 are cited in
this project's own planning docs at ~600ms on this same trace — this
project's 301ms local-replay number is faster on paper, but that comparison
isn't apples-to-apples (different language, different maturity, different
what's-actually-measured), and — per this project's own "rules of
evidence" — **RGA-vs-YATA and hand-rolled-vs-mature-library performance
differences are dominated by implementation, not algorithm.** A from-scratch
C++ implementation with no allocator tuning, no SIMD, and a straightforward
`std::vector`/`std::list` storage layer beating a mature JS library on raw
ops/sec says more about JS's constant factors than about YATA being
"better" than Yjs's own algorithm.

### 2. Remote-apply path (the honest end-to-end number)

Local replay above only measures `localInsert`/`localDelete` calling
`integrate()` directly — and `BlockDocument`'s local path has a documented
fast path that skips the conflict scan entirely, since a local edit's
origins are provably always the current neighbors. That fast path **does
not apply to a remote op** — a joining or resyncing peer has to run the
full scan no matter how the op was produced. `bench_remote_apply` measures
that real path: `encodeOp` → `decodeOp` → apply via a causal-deferral
buffer, into a fresh replica that's never seen the document, full trace:

| | wall-clock | ops/sec | bytes/char | peak heap |
|---|---|---|---|---|
| `BlockDocument` remote-apply | 38.8 s | 6,723/s | 506.5 | 53.1 MB |
| naive `Document` remote-apply | 31.6 s | 8,222/s | 600.0 | 62.9 MB |

This is the most honest, least-flattering number in this table, and it's
reported for exactly that reason: **block compression's ~128x local-replay
speedup almost entirely evaporates once the receiving replica has to do the
same full YATA scan a naive replica already does** — `applyInsertRemote`'s
origin-resolution walk is O(document size) per op (same complexity class as
naive's own scan), and block-granularity bookkeeping (splits, splicing) adds
real constant-factor overhead on top, enough that block remote-apply is
consistently **~20-25% *slower*** than naive remote-apply on this trace
(observed across repeated runs on this machine) despite being ~128x faster
locally. This mirrors the exact "implementation dominates algorithm" caveat
in the local-replay section above, now backed by a number instead of just
an assertion — block compression's real, measured win is **storage and
local-typing latency**, not remote-apply throughput.

### 3. Sync payload sizes (real wire bytes, via `net::encodeSync`/`encodeFrame`)

| Peer state | `SyncStep2` size | bytes/op |
|---|---|---|
| 100 ops behind | 1,471 B | 14.71 |
| 1,000 ops behind | 13,885 B | 13.88 |
| 10,000 ops behind | 138,056 B | 13.81 |

| Update frame (one op, "per keystroke") | avg bytes |
|---|---|
| insert | 24.76 |
| delete | 17.81 |
| overall | 22.69 |

~23 bytes on the wire per keystroke, ~14 bytes/op for catch-up sync at any
scale tested (100-10,000 ops behind) — the varint/length-prefixed framing
overhead amortizes to a small, stable per-op constant regardless of how far
behind a reconnecting peer is.

### 4. Convergence scale

RapidCheck `max_success=200000` across the property suite's 10 `rc::prop`
bodies (4 properties × {naive, block} backends + 2 naive-vs-block
differential properties; N=2-5 replicas, scripts up to 40 ops each, all in
`tests/crdt_properties.cpp`) — **2,000,000 generated trials**, plus ~2,000
more from the fixed-count interleaving-anomaly `TEST_CASE`s, in **~44s**
wall-clock on this machine (observed 44-85s across repeated runs — see the
methodology note above on this being a shared, not dedicated, benchmark
machine), **zero divergence**.

### 5. Flamegraph

![Flamegraph of naive Document full-trace replay, showing integrate() and integrateYataMod() dominating the hot path](docs/flamegraph-naive-replay.svg)

`crdt::Document::integrate()` (69% of samples) and its `integrateYataMod()`
conflict-resolution scan (24% of samples) dominate the naive replay's hot
path, exactly as expected for an O(document size)-per-insert conflict scan
— `std::vector<Item>::insert()`'s own element-shifting cost is the single
largest leaf. Regenerate: `bench/run_flamegraph.sh` (macOS-only — uses
`/usr/bin/sample` + Brendan Gregg's `flamegraph.pl`/`stackcollapse-sample.awk`,
`brew install flamegraph`; not part of `run_all.sh`'s cross-platform "one
command" for that reason — `samply` was tried first per the phase plan's
tool-preference order and produces a real profile, but its own output is
Firefox-Profiler JSON viewed via a local web UI, not an SVG file, so it
doesn't produce this section's actual deliverable without a manual,
non-scriptable browser export step).

## Evaluated and rejected

From this project's own planning docs (`plans/OVERVIEW.md`'s tech-stack
table) — one line of real reasoning each, not a feature-comparison table
padded out for its own sake:

- **QUIC** (MsQuic/quiche) — multiplexed streams and built-in TLS 1.3 are
  real advantages, but they solve problems this project doesn't have (the
  bottleneck is human typing speed, not packet loss); a tuned TCP relay is
  simpler to implement, debug, and reason about, and QUIC's real edge shows
  up specifically under loss/reorder conditions this project's demo/interview
  scale never hits.
- **P2P/WebRTC** — full NAT traversal (STUN/TURN/ICE) is a large amount of
  complexity for a CLI tool with no browser sandbox to leverage; a relay
  server is the pragmatic choice and still demonstrates the interesting
  distributed-systems ideas (delta sync, reconnect, presence) without that
  overhead.
- **Protobuf / FlatBuffers / Cap'n Proto** — a hand-rolled binary format
  (varints, length-prefixed frames, one message-type byte) teaches framing
  and forward-compatibility directly and mirrors what Yjs (`lib0` varints)
  and Automerge (columnar encoding) actually do under the hood; a schema
  compiler's codegen would hide exactly the mechanics this project exists
  to demonstrate.
- **notcurses / ncurses** — notcurses' pixel-accurate rendering/blitters are
  overkill for a text editor; ncurses' C API and terminfo model add friction
  for little upside over FTXUI's modern, React-style, header-first C++ API.
- **C++20 modules** — real toolchain churn as of this project's timeline;
  mentioned as evaluated, not adopted, so CI doesn't have to fight
  still-uneven module support across the compiler matrix this project
  actually targets (GCC, Clang, AppleClang).

## What I'd do next

- **Eg-walker** (Gentle & Kleppmann, EuroSys 2025) — replay the causal graph
  of ops instead of always materializing a tombstoned item/block list;
  order-of-magnitude memory and cold-load-time win for very large
  documents/histories, at the cost of a fundamentally different
  (event-sourcing-style) architecture. The specific, measured lever this
  project's own benchmarks point at: block compression's bytes/char win is
  damped by the still-uncompressed append-only op log (see
  [Benchmarks](#benchmarks) §1) — Eg-walker attacks exactly that residual
  cost rather than the item/block storage this phase already optimized.
- **Piece table / rope** for huge files — this project's storage is still
  O(document size) per positional lookup (`findItemPos`/`charPos`); a rope
  or piece-table layer underneath the CRDT id-to-position mapping would fix
  the multi-megabyte-file case without touching the CRDT semantics above it.
- **E2E encryption** (libsodium) — was this project's own stretch-tier
  goal after the AI participant; the relay server already never needs to
  *understand* op content, only route it, so it's a relatively clean layer
  to add without touching `crdt/`.
- **Time-travel via the op log** — `diffSince`/the append-only op log
  already contain everything needed to scrub to any prior state; the
  missing piece is a UI for it, not a data-model change.
- **Branching** — git-like fork/merge of a document's CRDT state; more
  research-y than time-travel, since "merge" for a CRDT-of-a-CRDT needs
  its own careful definition.
- **Undo** — deliberately kept as a "why it's hard" discussion, not a
  deliverable: selective undo in a CRDT (undo *my* edit without undoing
  edits concurrent with it, or edits that happened to land on top of mine)
  is a genuinely research-grade problem, not a missing feature with an
  obvious implementation.

## Build, run, demo

Requires: CMake ≥ 3.25, Ninja, a C++20/23 compiler (GCC 13+, Clang 17+, or
AppleClang from a recent Xcode), and the bundled vcpkg submodule.

```sh
git clone <this repo>
cd crdt-edit
git submodule update --init --recursive

cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

Other presets: `release` (use this for anything performance-related —
never benchmark `debug`), `asan-ubsan`, `tsan`.

### Run it for real

```sh
# terminal 1: relay server
cmake --preset release && cmake --build --preset release
./build/release/net/relay_server_main 8765

# terminal 2 + 3: two collaborating editors
./build/release/editor/editor --connect 127.0.0.1:8765 --doc demo --as Alice
./build/release/editor/editor --connect 127.0.0.1:8765 --doc demo --as Bob

# optional: an AI participant (deterministic FakeBrain unless
# ANTHROPIC_API_KEY is set)
./build/release/agent/agent --connect 127.0.0.1:8765 --doc demo --brain fake

# offline mode: no server at all, still CRDT-backed and locally persisted
./build/release/editor/editor --offline --doc demo
```

### Regenerate the benchmarks and demo GIFs

```sh
bench/run_all.sh                # every number in this README (~5 min)
bench/run_flamegraph.sh         # docs/flamegraph-naive-replay.svg (macOS)
bench/demos/record_all.sh       # docs/demos/{hero,partition,ai}.gif (needs vhs + tmux)
```

All three demo scripts (`bench/demos/{hero,partition,ai}.sh`, driven by a
matching `.tape` file via [`vhs`](https://github.com/charmbracelet/vhs))
run the real `relay_server_main`/`editor`/`agent` binaries over real
`127.0.0.1` sockets inside a real tmux session — nothing hand-recorded or
faked. `bench/demos/partition.gif` specifically shows: connect, converge,
kill the relay (partition), edit independently offline on both sides
(status bar shows `[offline: reconnecting in N.Ns]` with visible backoff),
restart the relay, both sides reconnect and converge to byte-identical
text.

![Disconnect, edit offline on both sides, reconnect, converge to byte-identical text](docs/demos/partition.gif)

![A headless FakeBrain agent proposes a typo fix; the human accepts with Ctrl-A and it integrates as an ordinary CRDT edit](docs/demos/ai.gif)

## Resume bullets

- Built a collaborative terminal text editor in C++20 using a from-scratch
  sequence CRDT (YATA/RGA/Fugue), verified by property-based tests achieving
  byte-identical convergence across N replicas over **2,000,000+**
  randomized concurrent operations with **zero divergence**.
- Replayed the 259,778-operation automerge-perf benchmark trace at
  **~864,000 ops/sec** (301 ms) using block/run-length compression that cut
  CRDT metadata to **407.5 bytes/character** — a **1.5x** memory reduction
  (**2.2x** fewer stored items) over the naive per-character representation,
  and a **~128x** local-replay speedup.
- Designed a state-vector delta-sync protocol with offline reconnection and
  causal out-of-order buffering over standalone Asio C++20 coroutines,
  measuring **~23 bytes/keystroke** and **~14 bytes/op** catch-up-sync
  overhead on the wire, enabling conflict-free multi-machine editing across
  network partitions.
- Integrated an AI participant as a first-class CRDT replica that proposes
  tracked-edit suggestions via a deterministic-or-LLM-backed brain
  interface, plus an ephemeral presence layer (last-write-wins + heartbeat)
  for remote cursors deliberately decoupled from document state.

## Docs

- [`docs/WIRE_FORMAT.md`](docs/WIRE_FORMAT.md) — the wire protocol, as
  implemented (not just as planned).
- [`docs/INTERVIEW.md`](docs/INTERVIEW.md) — crib sheet: CRDT vs. OT,
  convergence intuition, state vectors, the interleaving anomaly, tombstones
  and Eg-walker, coroutines/strands and the real TSan/ASan bug history,
  partition/reconnect behavior, why presence isn't a CRDT.
- [`plans/OVERVIEW.md`](plans/OVERVIEW.md) / [`plans/STATUS.md`](plans/STATUS.md)
  — the original plan and the full, dated build log across all six phases.
- [`docs/research/blueprint.md`](docs/research/blueprint.md) — the original
  research/planning document this project was scoped from.
