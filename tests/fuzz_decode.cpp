// libFuzzer target for crdt/encode.h's decoders. Malformed bytes must
// produce a std::expected error, never crash / hit UB (Stage A.5 -- this is
// Phase 3's transport-safety cornerstone).
//
// Not part of the default CTest run (libFuzzer binaries run standalone).
// Build and run manually with clang:
//
//   cmake --preset debug -DCRDT_BUILD_FUZZERS=ON
//   cmake --build --preset debug --target fuzz_decode
//   ./build/debug/tests/fuzz_decode -max_total_time=60 corpus/
//
// (create an empty corpus/ dir first; libFuzzer will populate it.)

#include "encode.h"

#include <cstddef>
#include <cstdint>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    std::span<const std::byte> bytes{reinterpret_cast<const std::byte*>(data), size};

    (void)crdt::decodeOp(bytes);
    (void)crdt::decodeStateVector(bytes);
    (void)crdt::decodeSnapshot(bytes);

    return 0;
}
