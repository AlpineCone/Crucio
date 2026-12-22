#pragma once

#include <cstddef>
#include <cstdint>

namespace crucio {

/// A tar archive of Clang's own headers, compressed with zstd. The bytes are in
/// the order of little-endian numbers.
extern const uint64_t clangHeaders[];
extern const size_t clangHeadersPackedSize;
extern const size_t clangHeadersSize;

} // namespace crucio
