#include "crdt_text.h"

#include <algorithm>

namespace editor {

namespace {

// Common-prefix/common-suffix diff between two full document snapshots --
// always yields SOME valid (pos, removedLen, insertedLen) triple such that
// `before.substr(0,pos) + before.substr(pos,removedLen) + before.substr(pos+removedLen)`
// equals `before`, and swapping the middle piece for `after`'s equivalent
// slice reproduces `after` exactly. See crdt_text.h's applyRemote() doc
// comment for what this is (and isn't) precise about.
RemoteEditDelta diff_text(const std::string& before, const std::string& after) {
    const std::size_t maxPrefix = std::min(before.size(), after.size());
    std::size_t prefix = 0;
    while (prefix < maxPrefix && before[prefix] == after[prefix]) {
        ++prefix;
    }
    const std::size_t maxSuffix = maxPrefix - prefix;
    std::size_t suffix = 0;
    while (suffix < maxSuffix &&
           before[before.size() - 1 - suffix] == after[after.size() - 1 - suffix]) {
        ++suffix;
    }
    return RemoteEditDelta{
        .pos = prefix,
        .removedLen = before.size() - prefix - suffix,
        .insertedLen = after.size() - prefix - suffix,
    };
}

} // namespace

CrdtText::CrdtText(crdt::AgentId agent, std::string_view initial) : doc_(agent), buf_(doc_) {
    if (!initial.empty()) {
        insert(0, initial);
    }
}

CrdtText::CrdtText(crdt::Document loadedDocument) : doc_(std::move(loadedDocument)), buf_(doc_) {}

void CrdtText::recordOpsSince(const crdt::StateVector& before) {
    std::vector<crdt::Op> newOps = doc_.diffSince(before);
    pendingLocalOps_.insert(pendingLocalOps_.end(),
                            std::make_move_iterator(newOps.begin()),
                            std::make_move_iterator(newOps.end()));
}

void CrdtText::insert(size_t pos, std::string_view text) {
    if (text.empty()) {
        return;
    }
    const crdt::StateVector before = doc_.stateVector();
    doc_.localInsert(pos, text);
    recordOpsSince(before);
}

void CrdtText::erase(size_t pos, size_t len) {
    if (len == 0) {
        return;
    }
    const crdt::StateVector before = doc_.stateVector();
    doc_.localDelete(pos, len);
    recordOpsSince(before);
}

size_t CrdtText::size() const {
    return doc_.text().size();
}

std::string CrdtText::str() const {
    return doc_.text();
}

size_t CrdtText::line_count() const {
    return line_count_of(doc_.text());
}

std::string CrdtText::line(size_t line) const {
    return line_of(doc_.text(), line);
}

std::optional<RemoteEditDelta> CrdtText::applyRemote(const crdt::Op& op) {
    const std::string before = doc_.text();
    const bool applied = buf_.apply(op);
    if (!applied) {
        return std::nullopt; // still causally blocked -- stashed, nothing visible changed.
    }
    const std::string after = doc_.text();
    return diff_text(before, after);
}

std::vector<crdt::Op> CrdtText::drainLocalOps() {
    std::vector<crdt::Op> out;
    std::swap(out, pendingLocalOps_);
    return out;
}

} // namespace editor
