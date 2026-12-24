#include "c/Archives.h"

#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/Compression.h>
#include <llvm/Support/Error.h>

#include <deque>
#include <mutex>

namespace crucio {

namespace {

ArchiveFiles unpack(const PackedArchive& packed, llvm::SmallVectorImpl<uint8_t>& archive) {
    const llvm::ArrayRef bytes(reinterpret_cast<const uint8_t*>(packed.bytes), packed.packedSize);
    if (llvm::Error problem = llvm::compression::zstd::decompress(bytes, archive, packed.size)) {
        llvm::report_fatal_error(std::move(problem));
    }
    // A tar file is a row of blocks: a header with the name and the size in
    // octal digits, and then the content.
    constexpr size_t blockSize = 512;
    ArchiveFiles result;
    const llvm::StringRef data(reinterpret_cast<const char*>(archive.data()), archive.size());
    for (size_t at = 0; at + blockSize <= data.size() && data[at] != '\0';) {
        const llvm::StringRef name = data.substr(at, 100).take_until([](char c) { return c == '\0'; });
        size_t size = 0;
        data.substr(at + 124, 11).trim().getAsInteger(8, size);
        llvm::StringRef content = data.substr(at + blockSize, size);
        if (size % blockSize == 0) {
            // Clang needs a zero behind each file, and this one has no padding.
            static std::deque<std::string> copies;
            static std::mutex lock;
            const std::scoped_lock guard(lock);
            content = copies.emplace_back(content);
        }
        result.emplace_back(name.str(), content);
        at += blockSize + (size + blockSize - 1) / blockSize * blockSize;
    }
    return result;
}

} // namespace

// Each is unpacked once, when it is needed.
const ArchiveFiles& clangHeaders() {
    static llvm::SmallVector<uint8_t, 0> archive;
    static const ArchiveFiles files = unpack(packedClangHeaders, archive);
    return files;
}

const ArchiveFiles& linuxFiles() {
    static llvm::SmallVector<uint8_t, 0> archive;
    static const ArchiveFiles files = unpack(packedLinux, archive);
    return files;
}

const ArchiveFiles& windowsFiles() {
    static llvm::SmallVector<uint8_t, 0> archive;
    static const ArchiveFiles files = unpack(packedWindows, archive);
    return files;
}

const ArchiveFiles& glibcFiles() {
    static llvm::SmallVector<uint8_t, 0> archive;
    static const ArchiveFiles files = unpack(packedGlibc, archive);
    return files;
}

const ArchiveFiles& androidFiles() {
    static llvm::SmallVector<uint8_t, 0> archive;
    static const ArchiveFiles files = unpack(packedAndroid, archive);
    return files;
}

const ArchiveFiles& macosFiles() {
    static llvm::SmallVector<uint8_t, 0> archive;
    static const ArchiveFiles files = unpack(packedMacos, archive);
    return files;
}

} // namespace crucio
