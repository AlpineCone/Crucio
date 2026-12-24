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
extern const PackedArchive packedLinux;   ///< See tools/source/packLinux.cru.
extern const PackedArchive packedWindows; ///< See tools/source/packWindows.cru.
extern const PackedArchive packedGlibc;   ///< See tools/source/packGlibc.cru.
extern const PackedArchive packedAndroid; ///< See tools/source/packAndroid.cru.
extern const PackedArchive packedMacos;   ///< See tools/source/packMacos.cru.

/// The names and contents of the files in an archive.
using ArchiveFiles = std::vector<std::pair<std::string, llvm::StringRef>>;

/// Clang's own headers.
const ArchiveFiles& clangHeaders();
/// The sources and headers of the C library for Linux, and the functions of the
/// compiler library for all systems.
const ArchiveFiles& linuxFiles();
/// The headers, the start-up code and the names in the DLLs of Windows.
const ArchiveFiles& windowsFiles();
/// The headers of glibc and Linux, and the names in the libraries.
const ArchiveFiles& glibcFiles();
/// The headers of the libraries of Android, and the names in them.
const ArchiveFiles& androidFiles();
/// The names in the system library of macOS.
const ArchiveFiles& macosFiles();

} // namespace crucio
