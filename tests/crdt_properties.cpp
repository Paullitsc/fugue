// Stage B -- property-based verification (plans/phase-2-crdt.md). RapidCheck
// + Catch2. Model: spin up N in-memory Documents, generate random concurrent
// edit scripts, deliver with adversarial schedules (via OpBuffer), assert
// convergence.
//
// Run with a larger local trial count via the RC_PARAMS env var, e.g.:
//   RC_PARAMS="max_success=5000" ctest --preset debug -R crdt_properties
// (each rc::prop below is one "property"; total trials = max_success times
// the number of properties run.)

#include "document.h"
#include "op_buffer.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <random>
#include <rapidcheck/catch.h>
#include <string>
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

// ---- harness --------------------------------------------------------------

std::vector<Document> makeReplicas(int n, IntegrateAlgorithm algo) {
    std::vector<Document> docs;
    docs.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i)
        docs.emplace_back(static_cast<AgentId>(i + 1), algo);
    return docs;
}

// Applies `script` to `docs`, clamping each op's raw index/len into the
// target replica's *current* valid range (visible-index semantics) so the
// generator doesn't need to track document length itself.
void runScript(std::vector<Document>& docs, const std::vector<ScriptOp>& script) {
    for (const ScriptOp& op : script) {
        Document& doc = docs[static_cast<std::size_t>(op.replica) % docs.size()];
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
void runScriptSingle(Document& doc, const std::vector<ScriptOp>& script) {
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

std::vector<Op> collectAllOps(const std::vector<Document>& docs) {
    std::vector<Op> all;
    for (const Document& doc : docs) {
        std::vector<Op> mine = doc.diffSince({});
        all.insert(all.end(), mine.begin(), mine.end());
    }
    return all;
}

// Delivers `ops` (in a freshly-shuffled order, seeded by `seed`) to a new
// Document via OpBuffer, and returns the resulting text. Asserts the buffer
// fully drained (no ops left permanently stuck) -- a stuck op would mean a
// causal dependency was never satisfiable, itself a bug.
std::string deliverShuffled(std::vector<Op> ops, IntegrateAlgorithm algo, unsigned seed) {
    std::mt19937 rng(seed);
    std::shuffle(ops.begin(), ops.end(), rng);

    Document dest(0, algo);
    OpBuffer buf(dest);
    for (const Op& op : ops)
        buf.apply(op);
    RC_ASSERT(buf.pendingCount() == 0);
    return dest.text();
}

} // namespace

TEST_CASE("crdt property suite", "[crdt][property]") {
    // ---- Property 1: convergence -----------------------------------------
    // N in {2..5} replicas, M random ops each, all ops delivered to all
    // replicas in independently shuffled orders -> byte-identical text().
    rc::prop("convergence: N replicas, random ops, independently shuffled delivery converge", []() {
        const int n = *rc::gen::inRange(2, 6); // 2..5
        const IntegrateAlgorithm algo = genAlgorithm();
        const std::vector<ScriptOp> script = genScript(n, 40);

        std::vector<Document> docs = makeReplicas(n, algo);
        runScript(docs, script);
        const std::vector<Op> allOps = collectAllOps(docs);

        std::vector<std::string> results;
        results.reserve(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            const unsigned seed = *rc::gen::arbitrary<unsigned>();
            results.push_back(deliverShuffled(allOps, algo, seed));
        }
        for (std::size_t i = 1; i < results.size(); ++i) {
            RC_ASSERT(results[i] == results[0]);
        }
    });

    // ---- Property 2: order-independence -----------------------------------
    // Same op set, two different global delivery orders -> identical result.
    // (Property 1 already exercises N independently-shuffled orders; this is
    // the narrower two-order form called out explicitly in the phase spec.)
    rc::prop("order-independence: two different delivery orders of the same ops agree", []() {
        const int n = *rc::gen::inRange(2, 6);
        const IntegrateAlgorithm algo = genAlgorithm();
        const std::vector<ScriptOp> script = genScript(n, 40);

        std::vector<Document> docs = makeReplicas(n, algo);
        runScript(docs, script);
        const std::vector<Op> allOps = collectAllOps(docs);

        const unsigned seedA = *rc::gen::arbitrary<unsigned>();
        const unsigned seedB = *rc::gen::distinctFrom(seedA);
        RC_ASSERT(deliverShuffled(allOps, algo, seedA) == deliverShuffled(allOps, algo, seedB));
    });

    // ---- Property 3: idempotence -------------------------------------------
    // Re-deliver a random subset of already-applied ops 2-3x -> no change.
    rc::prop("idempotence: redelivering a random subset of ops changes nothing", []() {
        const int n = *rc::gen::inRange(2, 6);
        const IntegrateAlgorithm algo = genAlgorithm();
        const std::vector<ScriptOp> script = genScript(n, 40);

        std::vector<Document> docs = makeReplicas(n, algo);
        runScript(docs, script);
        const std::vector<Op> allOps = collectAllOps(docs);

        Document dest(0, algo);
        OpBuffer buf(dest);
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
    });

    // ---- Property 4: delta-sync correctness via diffSince -------------------
    // Two replicas diverge independently (no shared history beyond an
    // optional common prefix), then exchange diffSince(peer.stateVector())
    // both ways and converge. Pre-verifies Phase 3's sync protocol logic
    // without a network.
    rc::prop("delta-sync: exchanging diffSince(peer.stateVector()) both ways converges", []() {
        const IntegrateAlgorithm algo = genAlgorithm();
        Document a(1, algo);
        Document b(2, algo);

        // Optional shared prefix so the two replicas aren't always
        // completely disjoint documents.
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

        OpBuffer bufA(a);
        OpBuffer bufB(b);
        for (const Op& op : toA)
            bufA.apply(op);
        for (const Op& op : toB)
            bufB.apply(op);

        RC_ASSERT(bufA.pendingCount() == 0);
        RC_ASSERT(bufB.pendingCount() == 0);
        RC_ASSERT(a.text() == b.text());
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

} // namespace

TEST_CASE("interleaving anomaly (forward/append pattern) never interleaves, any algorithm",
          "[crdt][interleaving]") {
    IntegrateAlgorithm algo =
        GENERATE(IntegrateAlgorithm::YataMod, IntegrateAlgorithm::Rga, IntegrateAlgorithm::Fugue);

    std::vector<Op> allOps = buildForwardChain(1, "Hello");
    std::vector<Op> worldOps = buildForwardChain(2, "World");
    allOps.insert(allOps.end(), worldOps.begin(), worldOps.end());

    std::mt19937 rng(1);
    for (int trial = 0; trial < 200; ++trial) {
        std::vector<Op> order = allOps;
        std::shuffle(order.begin(), order.end(), rng);

        Document doc(99, algo);
        OpBuffer buf(doc);
        for (const Op& op : order)
            buf.apply(op);

        REQUIRE(buf.pendingCount() == 0);
        REQUIRE(isContiguousHelloWorld(doc.text()));
    }
}

TEST_CASE("interleaving anomaly (backward/prepend pattern): YATA and Fugue never interleave",
          "[crdt][interleaving]") {
    IntegrateAlgorithm algo = GENERATE(IntegrateAlgorithm::YataMod, IntegrateAlgorithm::Fugue);

    std::vector<Op> allOps = buildBackwardChain(1, "Hello");
    std::vector<Op> worldOps = buildBackwardChain(2, "World");
    allOps.insert(allOps.end(), worldOps.begin(), worldOps.end());

    std::mt19937 rng(1);
    for (int trial = 0; trial < 300; ++trial) {
        std::vector<Op> order = allOps;
        std::shuffle(order.begin(), order.end(), rng);

        Document doc(99, algo);
        OpBuffer buf(doc);
        for (const Op& op : order)
            buf.apply(op);

        REQUIRE(buf.pendingCount() == 0);
        REQUIRE(isContiguousReversedHelloWorld(doc.text()));
    }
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
    // document for RGA/Automerge-family algorithms.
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
