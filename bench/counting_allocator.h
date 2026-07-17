#pragma once

// Process-wide allocation counter, used by bench_replay.cpp to turn "bytes
// per final char" into a real, measured number (Stage D memory benchmark:
// "peak RSS and/or a counting allocator"). This overrides the GLOBAL
// operator new/delete for the whole bench_replay binary (see
// counting_allocator.cpp) -- scoped to that one executable, nowhere near
// crdt/ or the other binaries in this repo.
//
// Usage: call resetAllocStats() immediately before the section you want to
// measure, then read allocStats().peak after it. peak tracks the highest
// `current` (bytes currently live, i.e. allocated-but-not-yet-freed) has
// been since the last reset -- not lifetime total bytes allocated, which
// would overcount an allocator that churns (frees and reallocates)
// aggressively.

#include <atomic>
#include <cstdint>

namespace bench {

struct AllocStats {
    std::atomic<std::int64_t> current{0}; // bytes currently live.
    std::atomic<std::int64_t> peak{0};    // high-water mark of `current` since the last reset.
};

AllocStats& allocStats();
void resetAllocStats();

} // namespace bench
