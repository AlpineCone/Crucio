#pragma once

#include <llvm/ADT/StringRef.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace crucio {

/// A tar archive in the compiler, compressed with zstd.
struct PackedArchive {
    const uint64_t* bytes; ///< In the order of little-endian numbers.
    size_t packedSize;
    size_t size; ///< Of the archive, or a little more.
};
extern const PackedArchive packedClangHeaders;
extern const PackedArchive packedLinux; ///< See tools/pack_linux.py.

/// The names and contents of the files in an archive.
using ArchiveFiles = std::vector<std::pair<std::string, llvm::StringRef>>;

/// Clang's own headers.
const ArchiveFiles& clangHeaders();
/// The sources and headers of the C library for Linux.
const ArchiveFiles& linuxFiles();

} // namespace crucio
