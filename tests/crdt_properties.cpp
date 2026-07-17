// Stage B -- property-based verification (plans/phase-2-crdt.md), extended in
// Stage C to run against both the naive Document AND the block-compressed
// BlockDocument, plus a naive-vs-block differential property (#5). RapidCheck
// + Catch2. Model: spin up N in-memory documents, generate random concurrent
// edit scripts, deliver with adversarial schedules (via a causal-deferral
// buffer), assert convergence.
//
// Run with a larger local trial count via the RC_PARAMS env var, e.g.:
//   RC_PARAMS="max_success=5000" ctest --preset debug -R crdt_properties
// (each rc::prop below is one "property"; total trials = max_success times
// the number of properties run.)
//
// Backend parameterization: every property body is a function template over
// the document type (Document or BlockDocument), instantiated once per
// backend. Document takes an IntegrateAlgorithm; BlockDocument only
// implements YataMod (see block_document.h), so the Backend<> trait below
// just ignores the algorithm parameter for that instantiation -- this keeps
// one script/generation shape shared by both rather than duplicating the
// generators. crdt::OpBuffer itself is NOT genericized (it's part of the
// frozen Document-shaped API surface per OVERVIEW.md's Shared Contracts) --
// TestOpBuffer below is a small test-local, backend-generic stand-in with
// the same causal-deferral semantics, scoped to this file only.

#include "block_document.h"
#include "document.h"
#include "op_buffer.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <random>
#include <rapidcheck/catch.h>
#include <string>
#include <unordered_map>
#include <vector>

using namespace crdt;

namespace {

// ---- structured script generator ----------------------------------------
//
// A script is a list of {replica, op-kind, index, text/len} instructions.
// Keeping the generator structured (rather than generating raw Ops directly)
// is what makes RapidCheck's shrinking produce a readable minimal
// counterexample -- shrinking drops/simplifies script entries, and each
// remaining entry is still a meaningful "replica N does X at index Y".

struct ScriptOp {
    int replica;
    bool isInsert;
    std::size_t rawIndex;
    std::size_t rawLen; // used when !isInsert
    std::string text;   // used when isInsert
};

std::string genShortText() {
    static const std::string alphabet = "abcxyz";
    const std::size_t len = *rc::gen::inRange<std::size_t>(1, 4); // 1..3 chars
    std::string s;
    s.reserve(len);
    for (std::size_t i = 0; i < len; ++i) {
        s += *rc::gen::elementOf(alphabet);
    }
    return s;
}

ScriptOp genScriptOp(int numReplicas) {
    ScriptOp op;
    op.replica = *rc::gen::inRange(0, numReplicas);
    op.isInsert = *rc::gen::weightedElement<bool>({{65, true}, {35, false}});
    op.rawIndex = *rc::gen::inRange<std::size_t>(0, 40);
    op.rawLen = *rc::gen::inRange<std::size_t>(1, 4);
    if (op.isInsert)
        op.text = genShortText();
    return op;
}

std::vector<ScriptOp> genScript(int numReplicas, std::size_t maxOps) {
    const std::size_t n = *rc::gen::inRange<std::size_t>(1, maxOps + 1);
    std::vector<ScriptOp> script;
    script.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
        script.push_back(genScriptOp(numReplicas));
    return script;
}

IntegrateAlgorithm genAlgorithm() {
    return *rc::gen::element(
        IntegrateAlgorithm::YataMod, IntegrateAlgorithm::Rga, IntegrateAlgorithm::Fugue);
}

// ---- backend trait: makes {Document, BlockDocument} generic over one set
// of property bodies, per plans/phase-2-crdt.md Stage C: "restructure the
// property-test file so the existing generators/properties can run against
// either backend ... but don't over-engineer a generic framework beyond
// what's needed for these two concrete types." ----------------------------

template <typename Doc>
struct Backend; // no generic definition -- only the two explicit specializations below exist.

template <>
struct Backend<Document> {
    static Document make(AgentId agent, IntegrateAlgorithm algo) {
        return Document(agent, algo);
    }
};

template <>
struct Backend<BlockDocument> {
    // BlockDocument only implements YataMod (see block_document.h) -- the
    // algo parameter exists purely so callers can share one code path with
    // the Document backend; it's ignored here.
    static BlockDocument make(AgentId agent, IntegrateAlgorithm /*algo*/) {
        return BlockDocument(agent);
    }
};

// A minimal, test-scoped analogue of crdt::OpBuffer (crdt/op_buffer.h),
// generic over the document backend. Same causal-deferral semantics: stash
// on Deferred, drain transitively when the missing dep lands. See the file
// header comment for why this isn't just a generic-ified crdt::OpBuffer.
template <typename Doc>
class TestOpBuffer {
public:
    explicit TestOpBuffer(Doc& doc) : doc_(&doc) {}

    bool apply(const Op& op) {
        ApplyResult result = doc_->applyRemote(op);
        if (const auto* deferred = std::get_if<Deferred>(&result)) {
            waiting_[deferred->missingDep].push_back(op);
            ++pendingCount_;
            return false;
        }
        drain(opIdentity(op));
        return true;
    }

    [[nodiscard]] std::size_t pendingCount() const {
        return pendingCount_;
    }

private:
    void drain(const Id& landed) {
        auto it = waiting_.find(landed);
        if (it == waiting_.end())
            return;
        std::vector<Op> ready = std::move(it->second);
        waiting_.erase(it);
        pendingCount_ -= ready.size();
        for (const Op& op : ready)
            apply(op);
    }

    Doc* doc_;
    std::unordered_map<Id, std::vector<Op>> waiting_;
    std::size_t pendingCount_ = 0;
};

// ---- harness (templated over the document backend) -----------------------

template <typename Doc>
std::vector<Doc> makeReplicas(int n, IntegrateAlgorithm algo) {
    std::vector<Doc> docs;
    docs.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i)
        docs.push_back(Backend<Doc>::make(static_cast<AgentId>(i + 1), algo));
    return docs;
}

// Applies `script` to `docs`, clamping each op's raw index/len into the
// target replica's *current* valid range (visible-index semantics) so the
// generator doesn't need to track document length itself.
template <typename Doc>
void runScript(std::vector<Doc>& docs, const std::vector<ScriptOp>& script) {
    for (const ScriptOp& op : script) {
        Doc& doc = docs[static_cast<std::size_t>(op.replica) % docs.size()];
        const std::size_t visibleLen = doc.text().size();
        if (op.isInsert) {
            const std::size_t index = visibleLen == 0 ? 0 : op.rawIndex % (visibleLen + 1);
            doc.localInsert(index, op.text);
        } else {
            if (visibleLen == 0)
                continue;
            const std::size_t index = op.rawIndex % visibleLen;
            const std::size_t len = std::min(op.rawLen, visibleLen - index);
            if (len == 0)
                continue;
            doc.localDelete(index, len);
        }
    }
}

// Single-document convenience wrapper around runScript, for tests that don't
// need a whole replica set (e.g. two independently-diverging replicas).
// `genScript(1, ...)` only ever generates replica == 0, so every op targets
// `doc`.
template <typename Doc>
void runScriptSingle(Doc& doc, const std::vector<ScriptOp>& script) {
    for (const ScriptOp& op : script) {
        const std::size_t visibleLen = doc.text().size();
        if (op.isInsert) {
            const std::size_t index = visibleLen == 0 ? 0 : op.rawIndex % (visibleLen + 1);
            doc.localInsert(index, op.text);
        } else {
            if (visibleLen == 0)
                continue;
            const std::size_t index = op.rawIndex % visibleLen;
            const std::size_t len = std::min(op.rawLen, visibleLen - index);
            if (len == 0)
                continue;
            doc.localDelete(index, len);
        }
    }
}

template <typename Doc>
std::vector<Op> collectAllOps(const std::vector<Doc>& docs) {
    std::vector<Op> all;
    for (const Doc& doc : docs) {
        std::vector<Op> mine = doc.diffSince({});
        all.insert(all.end(), mine.begin(), mine.end());
    }
    return all;
}

// Delivers `ops` (in a freshly-shuffled order, seeded by `seed`) to a new
// document via TestOpBuffer, and returns the resulting text. Asserts the
// buffer fully drained (no ops left permanently stuck) -- a stuck op would
// mean a causal dependency was never satisfiable, itself a bug.
template <typename Doc>
std::string deliverShuffled(std::vector<Op> ops, IntegrateAlgorithm algo, unsigned seed) {
    std::mt19937 rng(seed);
    std::shuffle(ops.begin(), ops.end(), rng);

    Doc dest = Backend<Doc>::make(0, algo);
    TestOpBuffer<Doc> buf(dest);
    for (const Op& op : ops)
        buf.apply(op);
    RC_ASSERT(buf.pendingCount() == 0);
    return dest.text();
}

// ---- property bodies (templated; instantiated per backend below) --------

// Property 1: convergence. N in {2..5} replicas, M random ops each, all ops
// delivered to all replicas in independently shuffled orders -> byte-
// identical text().
template <typename Doc>
void propConvergence() {
    const int n = *rc::gen::inRange(2, 6); // 2..5
    const IntegrateAlgorithm algo = genAlgorithm();
    const std::vector<ScriptOp> script = genScript(n, 40);

    std::vector<Doc> docs = makeReplicas<Doc>(n, algo);
    runScript(docs, script);
    const std::vector<Op> allOps = collectAllOps(docs);

    std::vector<std::string> results;
    results.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        const unsigned seed = *rc::gen::arbitrary<unsigned>();
        results.push_back(deliverShuffled<Doc>(allOps, algo, seed));
    }
    for (std::size_t i = 1; i < results.size(); ++i) {
        RC_ASSERT(results[i] == results[0]);
    }
}

// Property 2: order-independence. Same op set, two different global delivery
// orders -> identical result. (Property 1 already exercises N independently-
// shuffled orders; this is the narrower two-order form called out explicitly
// in the phase spec.)
template <typename Doc>
void propOrderIndependence() {
    const int n = *rc::gen::inRange(2, 6);
    const IntegrateAlgorithm algo = genAlgorithm();
    const std::vector<ScriptOp> script = genScript(n, 40);

    std::vector<Doc> docs = makeReplicas<Doc>(n, algo);
    runScript(docs, script);
    const std::vector<Op> allOps = collectAllOps(docs);

    const unsigned seedA = *rc::gen::arbitrary<unsigned>();
    const unsigned seedB = *rc::gen::distinctFrom(seedA);
    RC_ASSERT(deliverShuffled<Doc>(allOps, algo, seedA) == deliverShuffled<Doc>(allOps, algo, seedB));
}

// Property 3: idempotence. Re-deliver a random subset of already-applied ops
// 2-3x -> no change.
template <typename Doc>
void propIdempotence() {
    const int n = *rc::gen::inRange(2, 6);
    const IntegrateAlgorithm algo = genAlgorithm();
    const std::vector<ScriptOp> script = genScript(n, 40);

    std::vector<Doc> docs = makeReplicas<Doc>(n, algo);
    runScript(docs, script);
    const std::vector<Op> allOps = collectAllOps(docs);

    Doc dest = Backend<Doc>::make(0, algo);
    TestOpBuffer<Doc> buf(dest);
    for (const Op& op : allOps)
        buf.apply(op);
    RC_ASSERT(buf.pendingCount() == 0);
    const std::string converged = dest.text();

    const int replays = *rc::gen::inRange(1, 4); // 1..3
    for (int r = 0; r < replays; ++r) {
        for (const Op& op : allOps) {
            if (*rc::gen::arbitrary<bool>())
                buf.apply(op);
        }
        RC_ASSERT(dest.text() == converged);
    }
}

// Property 4: delta-sync correctness via diffSince. Two replicas diverge
// independently (no shared history beyond an optional common prefix), then
// exchange diffSince(peer.stateVector()) both ways and converge.
// Pre-verifies Phase 3's sync protocol logic without a network.
template <typename Doc>
void propDeltaSync() {
    const IntegrateAlgorithm algo = genAlgorithm();
    Doc a = Backend<Doc>::make(1, algo);
    Doc b = Backend<Doc>::make(2, algo);

    // Optional shared prefix so the two replicas aren't always completely
    // disjoint documents.
    if (*rc::gen::arbitrary<bool>()) {
        Op shared = a.localInsert(0, genShortText());
        RC_ASSERT(std::holds_alternative<Applied>(b.applyRemote(shared)));
    }

    runScriptSingle(a, genScript(1, 20));
    runScriptSingle(b, genScript(1, 20));

    const StateVector svA = a.stateVector();
    const StateVector svB = b.stateVector();
    const std::vector<Op> toA = b.diffSince(svA);
    const std::vector<Op> toB = a.diffSince(svB);

    TestOpBuffer<Doc> bufA(a);
    TestOpBuffer<Doc> bufB(b);
    for (const Op& op : toA)
        bufA.apply(op);
    for (const Op& op : toB)
        bufB.apply(op);

    RC_ASSERT(bufA.pendingCount() == 0);
    RC_ASSERT(bufB.pendingCount() == 0);
    RC_ASSERT(a.text() == b.text());
}

} // namespace

TEST_CASE("crdt property suite (naive Document)", "[crdt][property]") {
    rc::prop("convergence: N replicas, random ops, independently shuffled delivery converge",
              &propConvergence<Document>);
    rc::prop("order-independence: two different delivery orders of the same ops agree",
              &propOrderIndependence<Document>);
    rc::prop("idempotence: redelivering a random subset of ops changes nothing",
              &propIdempotence<Document>);
    rc::prop("delta-sync: exchanging diffSince(peer.stateVector()) both ways converges",
              &propDeltaSync<Document>);
}

// Stage C: the same four properties, unchanged in substance, run against the
// block-compressed backend -- the phase file's "block version passes
// everything" acceptance bar, not just the differential check below.
TEST_CASE("crdt property suite (BlockDocument)", "[crdt][property][block]") {
    rc::prop("convergence: N replicas, random ops, independently shuffled delivery converge",
              &propConvergence<BlockDocument>);
    rc::prop("order-independence: two different delivery orders of the same ops agree",
              &propOrderIndependence<BlockDocument>);
    rc::prop("idempotence: redelivering a random subset of ops changes nothing",
              &propIdempotence<BlockDocument>);
    rc::prop("delta-sync: exchanging diffSince(peer.stateVector()) both ways converges",
              &propDeltaSync<BlockDocument>);
}

// ---- Property 5: naive-vs-block differential -----------------------------
//
// Replays the SAME script into a naive Document and a BlockDocument, both
// pinned to YataMod (the only algorithm BlockDocument implements), and
// asserts identical text() -- and, more strongly, byte-identical op logs
// (a mismatch there pinpoints exactly which op diverges, which is a much
// more localized signal than a final-text mismatch would be; the two
// backends are expected to produce structurally identical InsertOp/DeleteOp
// sequences for the same script, since block storage only changes how
// characters are grouped internally, never what any individual op looks
// like -- see block_document.h/.cpp for why local edits, remote-insert
// integration, and multi-origin delete grouping are all designed to match
// Document op-for-op).
TEST_CASE("crdt property suite: naive vs block differential", "[crdt][property][differential]") {
    rc::prop("single-replica sequential script: naive and block agree", []() {
        const std::vector<ScriptOp> script = genScript(1, 60);

        Document naive(1, IntegrateAlgorithm::YataMod);
        BlockDocument block(1);
        runScriptSingle(naive, script);
        runScriptSingle(block, script);

        RC_ASSERT(naive.diffSince({}) == block.diffSince({}));
        RC_ASSERT(naive.text() == block.text());
    });

    rc::prop(
        "multi-replica concurrent script, random delivery order: naive and block agree", []() {
            const int n = *rc::gen::inRange(2, 6);
            const std::vector<ScriptOp> script = genScript(n, 40);

            std::vector<Document> naiveDocs =
                makeReplicas<Document>(n, IntegrateAlgorithm::YataMod);
            std::vector<BlockDocument> blockDocs =
                makeReplicas<BlockDocument>(n, IntegrateAlgorithm::YataMod);
            runScript(naiveDocs, script);
            runScript(blockDocs, script);

            const std::vector<Op> naiveOps = collectAllOps(naiveDocs);
            const std::vector<Op> blockOps = collectAllOps(blockDocs);
            RC_ASSERT(naiveOps == blockOps);

            const unsigned seed = *rc::gen::arbitrary<unsigned>();
            const std::string naiveText =
                deliverShuffled<Document>(naiveOps, IntegrateAlgorithm::YataMod, seed);
            const std::string blockText =
                deliverShuffled<BlockDocument>(blockOps, IntegrateAlgorithm::YataMod, seed);
            RC_ASSERT(naiveText == blockText);
        });
}

// ---- Targeted interleaving-anomaly tests ---------------------------------
//
// Kleppmann, Halpin, Van der Linde, "Interleaving anomalies in collaborative
// text editors" (PaPoC 2019). Two concurrent runs of characters inserted at
// the same document position must stay contiguous in the merged result
// ("HelloWorld"/"WorldHello"), never interleaved ("HWeolrllod").

namespace {

std::vector<Op> buildForwardChain(AgentId agent, const std::string& text) {
    // "Append" pattern: each char's originLeft = the previous char typed by
    // this agent, originRight = nullopt. This is ordinary sequential typing.
    std::vector<Op> ops;
    std::optional<Id> prevLeft;
    for (std::size_t i = 0; i < text.size(); ++i) {
        Id id{agent, i};
        ops.push_back(Op{InsertOp{id, prevLeft, std::nullopt, std::string(1, text[i])}});
        prevLeft = id;
    }
    return ops;
}

std::vector<Op> buildBackwardChain(AgentId agent, const std::string& text) {
    // "Prepend" pattern: each char's originLeft = nullopt (doc start),
    // originRight = the previous char typed by this agent -- e.g. a user who
    // keeps returning to a fixed anchor point and inserting just after it.
    // This is the shape josephg/reference-crdts' `interleavingBackward` test
    // uses, and the one real RGA-family algorithms (incl. Automerge) are
    // documented to fail (see crdts.ts: `automerge.ignoreTests` lists
    // 'interleavingBackward'/'interleavingBackward2').
    std::vector<Op> ops;
    std::optional<Id> prevRight;
    for (std::size_t i = 0; i < text.size(); ++i) {
        Id id{agent, i};
        ops.push_back(Op{InsertOp{id, std::nullopt, prevRight, std::string(1, text[i])}});
        prevRight = id;
    }
    return ops;
}

bool isContiguousHelloWorld(const std::string& text) {
    return text == "HelloWorld" || text == "WorldHello";
}

// buildBackwardChain anchors every character's originRight to the
// *previous* character from the same agent (originLeft always nullopt), i.e.
// each new char is inserted immediately *before* the last one -- so a
// correctly non-interleaved result has each word's characters in *reverse*
// typed order ("Hello" -> "olleH"), with the two reversed words contiguous.
bool isContiguousReversedHelloWorld(const std::string& text) {
    return text == "olleHdlroW" || text == "dlroWolleH";
}

// Delivers `allOps` (freshly shuffled each trial) to a fresh Doc via
// TestOpBuffer `trials` times and reports whether the buffer always fully
// drained and the result was always contiguous (non-interleaved), per
// `isContiguous`. Shared by the Document (multi-algorithm, via GENERATE) and
// BlockDocument (YataMod-only) test cases below.
template <typename Doc, typename IsContiguous>
bool allTrialsContiguous(const std::vector<Op>& allOps, IntegrateAlgorithm algo, int trials,
                          unsigned rngSeed, IsContiguous isContiguous) {
    std::mt19937 rng(rngSeed);
    for (int trial = 0; trial < trials; ++trial) {
        std::vector<Op> order = allOps;
        std::shuffle(order.begin(), order.end(), rng);

        Doc doc = Backend<Doc>::make(99, algo);
        TestOpBuffer<Doc> buf(doc);
        for (const Op& op : order)
            buf.apply(op);

        if (buf.pendingCount() != 0)
            return false;
        if (!isContiguous(doc.text()))
            return false;
    }
    return true;
}

} // namespace

TEST_CASE("interleaving anomaly (forward/append pattern) never interleaves, any algorithm",
          "[crdt][interleaving]") {
    IntegrateAlgorithm algo =
        GENERATE(IntegrateAlgorithm::YataMod, IntegrateAlgorithm::Rga, IntegrateAlgorithm::Fugue);

    std::vector<Op> allOps = buildForwardChain(1, "Hello");
    std::vector<Op> worldOps = buildForwardChain(2, "World");
    allOps.insert(allOps.end(), worldOps.begin(), worldOps.end());

    REQUIRE(allTrialsContiguous<Document>(allOps, algo, 200, 1, isContiguousHelloWorld));
}

TEST_CASE("interleaving anomaly (forward/append pattern) never interleaves -- BlockDocument",
          "[crdt][interleaving][block]") {
    std::vector<Op> allOps = buildForwardChain(1, "Hello");
    std::vector<Op> worldOps = buildForwardChain(2, "World");
    allOps.insert(allOps.end(), worldOps.begin(), worldOps.end());

    REQUIRE(allTrialsContiguous<BlockDocument>(
        allOps, IntegrateAlgorithm::YataMod, 200, 1, isContiguousHelloWorld));
}

TEST_CASE("interleaving anomaly (backward/prepend pattern): YATA and Fugue never interleave",
          "[crdt][interleaving]") {
    IntegrateAlgorithm algo = GENERATE(IntegrateAlgorithm::YataMod, IntegrateAlgorithm::Fugue);

    std::vector<Op> allOps = buildBackwardChain(1, "Hello");
    std::vector<Op> worldOps = buildBackwardChain(2, "World");
    allOps.insert(allOps.end(), worldOps.begin(), worldOps.end());

    REQUIRE(allTrialsContiguous<Document>(allOps, algo, 300, 1, isContiguousReversedHelloWorld));
}

TEST_CASE(
    "interleaving anomaly (backward/prepend pattern): YATA never interleaves -- BlockDocument",
    "[crdt][interleaving][block]") {
    std::vector<Op> allOps = buildBackwardChain(1, "Hello");
    std::vector<Op> worldOps = buildBackwardChain(2, "World");
    allOps.insert(allOps.end(), worldOps.begin(), worldOps.end());

    REQUIRE(allTrialsContiguous<BlockDocument>(
        allOps, IntegrateAlgorithm::YataMod, 300, 1, isContiguousReversedHelloWorld));
}

TEST_CASE("interleaving anomaly (backward/prepend pattern): RGA CAN interleave -- documented "
          "weakness, not a bug",
          "[crdt][interleaving]") {
    // This test demonstrates *why* the tiebreak logic matters (per the phase
    // spec: "document ... how a broken tiebreak yields interleaved
    // garbage"). RGA's single-sided (originLeft-only) integrate rule doesn't
    // look at originRight the way YATA/Fugue do, so under this "prepend"
    // origin shape it can genuinely interleave two concurrent runs -- while
    // still being a perfectly valid, convergent CRDT (every replica that
    // applies the same set of ops in the same order gets the same, if
    // interleaved, result). This is the exact anomaly Kleppmann et al.
    // document for RGA/Automerge-family algorithms. BlockDocument doesn't
    // implement RGA, so this demonstration stays Document-only.
    std::vector<Op> allOps = buildBackwardChain(1, "Hello");
    std::vector<Op> worldOps = buildBackwardChain(2, "World");
    allOps.insert(allOps.end(), worldOps.begin(), worldOps.end());

    // Fixed seed -- this loop is itself the frozen deterministic regression:
    // it reliably reproduces at least one interleaving delivery order for
    // the RGA variant (verified while developing this test suite).
    std::mt19937 rng(3);
    bool foundInterleaved = false;
    std::string interleavedExample;
    for (int trial = 0; trial < 300 && !foundInterleaved; ++trial) {
        std::vector<Op> order = allOps;
        std::shuffle(order.begin(), order.end(), rng);

        Document doc(99, IntegrateAlgorithm::Rga);
        OpBuffer buf(doc);
        for (const Op& op : order)
            buf.apply(op);

        REQUIRE(buf.pendingCount() == 0); // still converges -- always a valid CRDT.
        if (!isContiguousReversedHelloWorld(doc.text())) {
            foundInterleaved = true;
            interleavedExample = doc.text();
        }
    }
    INFO("interleaved example produced: " << interleavedExample);
    REQUIRE(foundInterleaved);
}
