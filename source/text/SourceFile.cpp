#include "text/SourceFile.h"

#include <algorithm>

namespace crucio {

SourceFile::SourceFile(std::string path, std::string text)
    : filePath(std::move(path)), contents(std::move(text)) {
    lineStarts.push_back(0);
    for (size_t i = 0; i < contents.size(); ++i) {
        if (contents[i] == '\n') {
            lineStarts.push_back(static_cast<uint32_t>(i + 1));
        }
    }
}

std::string_view SourceFile::text(SourceRange range) const {
    return std::string_view(contents).substr(range.begin, range.end - range.begin);
}

LineColumn SourceFile::lineColumn(uint32_t offset) const {
    offset = std::min(offset, static_cast<uint32_t>(contents.size()));
    const auto next = std::upper_bound(lineStarts.begin(), lineStarts.end(), offset);
    const auto line = static_cast<uint32_t>(next - lineStarts.begin());
    return {line, offset - lineStarts[line - 1] + 1};
}

std::string_view SourceFile::lineText(uint32_t line) const {
    if (line == 0 || line > lineStarts.size()) {
        return {};
    }
    const uint32_t begin = lineStarts[line - 1];
    const auto end = line < lineStarts.size() ? lineStarts[line] - 1
                                              : static_cast<uint32_t>(contents.size());
    std::string_view result = text({begin, end});
    if (result.ends_with('\r')) {
        result.remove_suffix(1);
    }
    return result;
}

} // namespace crucio
