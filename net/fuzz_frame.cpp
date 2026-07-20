// libFuzzer target for net/protocol.h's whole-frame decoder -- extends
// Phase 2's tests/fuzz_decode.cpp (which only exercised crdt/encode.h's
// Op/StateVector/Snapshot decoders) up to the transport's own framing
// layer: an arbitrary byte blob standing in for "everything after the
// 4-byte length prefix" (i.e. bytes[0] is the topType byte) must never
// crash / hit UB, no matter how malformed -- always a clean
// std::expected error instead. See plans/phase-3-network.md 3.1/3.5.
//
// This only fuzzes the PURE parsing (protocol.h has zero asio
// dependency, deliberately, so it's fuzzable without a networking stack --
// see the file-level comment there). The coroutine socket layer
// (net/framing.h) that actually does the length-prefixed reads off a real
// TCP stream is covered separately by net/framing_test.cpp's real-socket,
// partial-read/truncated-stream tests -- not fuzzable in the libFuzzer
// sense since it needs a live socket.
//
// Not part of the default CTest run (libFuzzer binaries run standalone).
// Build and run manually with clang:
//
//   cmake --preset debug -DCRDT_BUILD_FUZZERS=ON
//   cmake --build --preset debug --target fuzz_frame
//   ./build/debug/net/fuzz_frame -max_total_time=60 corpus/
//
// (create an empty corpus/ dir first; libFuzzer will populate it.)

#include "protocol.h"

#include <cstddef>
#include <cstdint>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    std::span<const std::byte> bytes{reinterpret_cast<const std::byte*>(data), size};

    (void)net::decodeFrameContents(bytes);
    // Also exercise the sub-decoders directly (decodeFrameContents already
    // reaches these for Sync/Control/Awareness/Suggestion top types, but
    // fuzzing them with the type byte NOT consumed first gives libFuzzer's
    // coverage-guided mutation a more direct path to each one's internal
    // branches).
    (void)net::decodeSync(bytes);
    (void)net::decodeControl(bytes);
    (void)net::decodeAwareness(bytes);
    (void)net::decodeSuggestion(bytes);

    return 0;
}
