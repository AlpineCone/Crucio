#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace crucio {

/// A half-open range of bytes in one source file.
struct SourceRange {
    uint32_t begin = 0;
    uint32_t end = 0;
};

/// One-based line, and column counted in bytes.
struct LineColumn {
    uint32_t line = 1;
    uint32_t column = 1;
};

/// The text of one module. The text never changes after construction, so views
/// into it stay valid for as long as the file does.
class SourceFile {
public:
    SourceFile(std::string path, std::string text);
    SourceFile(const SourceFile&) = delete;
    SourceFile& operator=(const SourceFile&) = delete;

    const std::string& path() const { return filePath; }
    std::string_view text() const { return contents; }
    std::string_view text(SourceRange range) const;
    LineColumn lineColumn(uint32_t offset) const;
    /// The text of a one-based line, without its line ending.
    std::string_view lineText(uint32_t line) const;

    /// Offsets are 32 bits wide, so larger files are refused when loading.
    static constexpr size_t maxSize = 0x7FFF'FFFF;

private:
    std::string filePath;
    std::string contents;
    std::vector<uint32_t> lineStarts;
};

} // namespace crucio
