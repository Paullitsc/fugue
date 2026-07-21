#include "counting_allocator.h"

#include <cstdlib>
#include <new>

namespace bench {

AllocStats& allocStats() {
    static AllocStats stats;
    return stats;
}

void resetAllocStats() {
    allocStats().current.store(0, std::memory_order_relaxed);
    allocStats().peak.store(0, std::memory_order_relaxed);
}

} // namespace bench

// ThreadSanitizer's runtime installs its own strong global operator
// new/delete and doesn't support a user override the way AddressSanitizer
// does (ASan's are weak/replaceable by design; TSan's aren't, since every
// allocation has to go through its own instrumentation for happens-before
// tracking) -- defining these under -fsanitize=thread is a hard multiple-
// definition link error against libclang_rt.tsan_cxx, not just a warning.
// Skip the whole tracking mechanism there: nothing under tsan reads
// AllocStats for real numbers anyway (tsan builds are for race detection,
// not benchmarking), and current/peak just stay at 0.
//
// __has_feature is a Clang-only preprocessor builtin -- GCC doesn't define
// it at all, and (unlike a runtime check) a plain `&&` doesn't save the
// __has_feature(...) token sequence from being rejected as invalid on GCC,
// so this needs its own nested #if rather than one combined expression.
#if defined(__SANITIZE_THREAD__)
#define BENCH_TSAN_BUILD 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define BENCH_TSAN_BUILD 1
#endif
#endif
#ifndef BENCH_TSAN_BUILD
#define BENCH_TSAN_BUILD 0
#endif

#if !BENCH_TSAN_BUILD

namespace bench {
namespace {

// Every allocation gets a fixed-size header (one aligned slot) in front of
// the pointer we hand back, recording the requested size -- so delete can
// always find out how much to subtract from `current`, regardless of which
// delete overload the compiler happens to call (sized or unsized).
//
// The header size must be a multiple of the alignment plain `operator new`
// actually guarantees -- NOT necessarily alignof(std::max_align_t): on this
// toolchain (AppleClang / macOS arm64) alignof(std::max_align_t) reports 8,
// but malloc/operator new still guarantee 16-byte-aligned results (that's
// what __STDCPP_DEFAULT_NEW_ALIGNMENT__ is for). Getting this wrong is not
// theoretical -- it tripped UBSan here during development ("constructor call
// on misaligned address ... requires 16 byte alignment") the first time
// this used alignof(std::max_align_t) directly. Prefer the compiler-provided
// guarantee; fall back to a conservative 16 if it isn't defined.
#ifdef __STDCPP_DEFAULT_NEW_ALIGNMENT__
constexpr std::size_t kNewAlignment = __STDCPP_DEFAULT_NEW_ALIGNMENT__;
#else
constexpr std::size_t kNewAlignment = 16;
#endif
constexpr std::size_t kHeaderSize =
    ((sizeof(std::size_t) + kNewAlignment - 1) / kNewAlignment) * kNewAlignment;

void trackAlloc(std::int64_t delta) {
    AllocStats& s = allocStats();
    const std::int64_t newCurrent = s.current.fetch_add(delta, std::memory_order_relaxed) + delta;
    std::int64_t prevPeak = s.peak.load(std::memory_order_relaxed);
    while (newCurrent > prevPeak &&
           !s.peak.compare_exchange_weak(prevPeak, newCurrent, std::memory_order_relaxed)) {
    }
}

void* allocate(std::size_t size) {
    void* raw = std::malloc(size + kHeaderSize);
    if (!raw)
        throw std::bad_alloc();
    *static_cast<std::size_t*>(raw) = size;
    trackAlloc(static_cast<std::int64_t>(size));
    return static_cast<char*>(raw) + kHeaderSize;
}

void deallocate(void* p) noexcept {
    if (!p)
        return;
    char* raw = static_cast<char*>(p) - kHeaderSize;
    const std::size_t size = *reinterpret_cast<std::size_t*>(raw);
    trackAlloc(-static_cast<std::int64_t>(size));
    std::free(raw);
}

} // namespace
} // namespace bench

void* operator new(std::size_t size) {
    return bench::allocate(size);
}

void* operator new[](std::size_t size) {
    return bench::allocate(size);
}

void operator delete(void* p) noexcept {
    bench::deallocate(p);
}

void operator delete(void* p, std::size_t /*size*/) noexcept {
    bench::deallocate(p);
}

void operator delete[](void* p) noexcept {
    bench::deallocate(p);
}

void operator delete[](void* p, std::size_t /*size*/) noexcept {
    bench::deallocate(p);
}

#endif // !BENCH_TSAN_BUILD
#undef BENCH_TSAN_BUILD
