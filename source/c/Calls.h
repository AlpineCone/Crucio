#pragma once

#include "semantic/Ir.h"

#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace crucio {

/// Whether C can have a value of this type.
bool existsInC(const Type* type);

/// Whether a value has a pointer in it, which C could use in any way.
bool holdsPointer(const Type* type);

/// Whether each system has its own rules for how C passes values of this type.
/// Clang knows those rules, so such values go through functions that it makes.
/// Their addresses go there and back.
bool hasRulesInC(const Type* type);

/// Whether a function of this type passes values in the way of C, which needs
/// the help of Clang. All other functions that C can call need none.
bool needsClang(const Type* function);

/// Writes functions in C that stand between this compiler and code that passes
/// values as C does.
class CallWriter {
public:
    /// `sizeOf` tells how large this compiler makes a type.
    explicit CallWriter(std::function<uint64_t(const Type*)> sizeOf);

    /// Writes `name`, which calls the function of C whose address it gets first.
    /// `more` has the types of what goes in place of '...'.
    void addCall(std::string_view name, const Type* function, std::span<const Type* const> more, bool isVariadic);

    /// Writes `name`, which C can call, and which calls `body`.
    void addFunction(std::string_view name, const Type* function, std::string_view body);

    bool isEmpty() const { return !isUsed; }
    const std::string& text() const { return written; }
    /// Whether the text needs what the C headers of the program declare.
    bool usesHeaders() const { return needsHeaders; }

private:
    std::function<uint64_t(const Type*)> sizeOf;
    std::string written;
    std::map<const Type*, std::string> names;
    bool needsHeaders = false;
    bool isUsed = false;

    std::string nameOf(const Type* type);
    std::string define(const Type* type, const StructInfo& info);
    std::string parametersOf(const Type* function, std::string_view first);
};

} // namespace crucio
