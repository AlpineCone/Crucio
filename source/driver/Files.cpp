#include "driver/Files.h"

#include "text/SourceFile.h"

#include <fstream>
#include <iostream>
#include <iterator>

namespace crucio {

bool readSource(const std::string& path, std::string& text) {
    std::ifstream stream(path, std::ios::binary);
    if (stream) {
        text.assign(std::istreambuf_iterator<char>(stream), {});
    }
    if (!stream || stream.bad()) {
        std::cerr << "crucio: cannot read '" << path << "'\n";
        return false;
    }
    if (text.size() > SourceFile::maxSize) {
        std::cerr << "crucio: '" << path << "' is too large\n";
        return false;
    }
    return true;
}

} // namespace crucio
