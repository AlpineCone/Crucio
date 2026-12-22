#include "driver/Files.h"

#include "text/SourceFile.h"

#include <fstream>
#include <iterator>

namespace crucio {

bool readSource(const std::string& path, std::string& text) {
    std::ifstream stream(path, std::ios::binary);
    if (stream) {
        text.assign(std::istreambuf_iterator<char>(stream), {});
    }
    return stream && !stream.bad() && text.size() <= SourceFile::maxSize;
}

} // namespace crucio
