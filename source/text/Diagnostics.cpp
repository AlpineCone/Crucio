#include "text/Diagnostics.h"

#include <algorithm>
#include <format>

namespace crucio {

void Diagnostics::error(SourceRange range, std::string message, std::string hint) {
    // Code may be looked at more than once.
    if (std::ranges::any_of(items, [&](const Diagnostic& item) {
            return item.range.begin == range.begin && item.message == message;
        })) {
        return;
    }
    if (++errorCount > maxErrors) {
        return;
    }
    items.push_back({Severity::Error, range, std::move(message), std::move(hint)});
}

bool Diagnostics::hasErrorAt(SourceRange range) const {
    return std::ranges::any_of(items, [&](const Diagnostic& item) {
        return item.severity == Severity::Error && item.range.begin == range.begin;
    });
}

void Diagnostics::warning(SourceRange range, std::string message, std::string hint) {
    if (items.size() < maxErrors) {
        items.push_back({Severity::Warning, range, std::move(message), std::move(hint)});
    }
}

std::string Diagnostics::render(const SourceFile& file) const {
    std::vector<const Diagnostic*> sorted;
    for (const Diagnostic& item : items) {
        sorted.push_back(&item);
    }
    std::ranges::stable_sort(sorted, {}, [](const Diagnostic* item) { return item->range.begin; });

    std::string out;
    for (const Diagnostic* item : sorted) {
        const LineColumn place = file.lineColumn(item->range.begin);
        const std::string_view line = file.lineText(place.line);
        const char* label = item->severity == Severity::Error ? "error" : "warning";
        out += std::format("{}:{}:{}: {}: {}\n", file.path(), place.line, place.column, label,
                           item->message);

        const std::string number = std::to_string(place.line);
        out += std::format("  {} | {}\n  {} | ", number, line, std::string(number.size(), ' '));
        // Repeat tabs so that the marker lines up whatever the tab width is.
        const size_t indent = std::min<size_t>(place.column - 1, line.size());
        for (size_t i = 0; i < indent; ++i) {
            const auto byte = static_cast<unsigned char>(line[i]);
            if (byte == '\t') {
                out += '\t';
            } else if ((byte & 0xC0) != 0x80) {
                out += ' ';
            }
        }
        const size_t width = std::min<size_t>(item->range.end - item->range.begin,
                                              line.size() - indent);
        out.append(std::max<size_t>(width, 1), '^');
        out += '\n';
        if (!item->hint.empty()) {
            out += std::format("  {} = help: {}\n", std::string(number.size(), ' '), item->hint);
        }
    }
    if (errorCount > maxErrors) {
        out += std::format("{}: {} more errors not shown\n", file.path(), errorCount - maxErrors);
    }
    return out;
}

} // namespace crucio
