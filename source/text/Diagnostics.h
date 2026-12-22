#pragma once

#include "text/SourceFile.h"

#include <string>
#include <vector>

namespace crucio {

enum class Severity { Error, Warning };

struct Diagnostic {
    Severity severity = Severity::Error;
    SourceRange range;
    std::string message;
    /// How to fix it, when the compiler can tell. May be empty.
    std::string hint;
};

/// Collects the problems found in one file.
class Diagnostics {
public:
    void error(SourceRange range, std::string message, std::string hint = {});
    /// Whether an error at the same place was reported.
    bool hasErrorAt(SourceRange range) const;
    void warning(SourceRange range, std::string message, std::string hint = {});

    bool hasErrors() const { return errorCount != 0; }
    size_t count() const { return errorCount; }
    const std::vector<Diagnostic>& all() const { return items; }

    /// Diagnostics in source order, each with its line of code and a marker.
    std::string render(const SourceFile& file) const;

    /// More errors than this help nobody, and limit the work on hostile input.
    static constexpr size_t maxErrors = 200;

private:
    std::vector<Diagnostic> items;
    size_t errorCount = 0;
};

} // namespace crucio
