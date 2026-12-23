#pragma once

#include "backend/CodeGenerator.h"
#include "debugger/Control.h"
#include "semantic/Ir.h"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crucio {

/// Something in the program, or the result of a computation.
struct DebugValue {
    const Type* type = nullptr;
    uint64_t address = 0;         ///< Where it is in the program.
    std::vector<uint8_t> bytes{}; ///< Instead of an address, if it is not in the program.
    bool isLiteral = false;       ///< A number whose type depends on the other side.
    bool isAddress = false;       ///< A number that is shown as an address.
};

/// A part of a value, such as a field.
struct DebugPart {
    std::string name;
    DebugValue value;
};

/// Finds a variable by its name.
using FindVariable = std::function<std::optional<DebugValue>(std::string_view name)>;

/// Shows the memory of a program as values, the way people write them in Crucio.
class Values {
public:
    Values(const Program& program, const TargetOptions& target, Control& control) : program(program), layouts(program, target), control(control) {}

    /// One line. `depth` is how far to look into the parts.
    std::string show(const DebugValue& value, int depth = 2);

    /// The parts that a value can be opened to. Only the first ones of a long list.
    std::vector<DebugPart> parts(const DebugValue& value);

    /// Computes an expression, which may not call anything. Sets `problem` if that fails.
    std::optional<DebugValue> evaluate(const std::string& text, const FindVariable& find, std::string& problem);

    /// Gives a variable a new value. Returns false and sets `problem` if that fails.
    bool assign(const DebugValue& target, const std::string& text, const FindVariable& find, std::string& problem);

    /// Whether a condition is true. Nothing if the value is no bool.
    std::optional<bool> truth(const DebugValue& value);

private:
    const Program& program;
    TypeLayouts layouts;
    Control& control;

    friend class Evaluator;

    /// The elements of a slice, an array or a list.
    struct Row {
        const Type* element = nullptr;
        uint64_t address = 0;
        uint64_t count = 0;
        std::vector<uint8_t> bytes{};
    };

    uint64_t sizeOf(const Type* type);
    bool fetch(const DebugValue& value, void* to, size_t size, uint64_t offset = 0);
    uint64_t word(const DebugValue& value, uint64_t offset = 0);
    DebugValue inside(const DebugValue& value, const Type* type, uint64_t offset);
    DebugValue field(const DebugValue& value, std::string_view name);
    DebugValue at(const Row& row, uint64_t index);
    std::optional<Row> rowOf(const DebugValue& value);
    /// What is behind pointers and in optionals and results. Nothing for null and errors.
    std::optional<DebugValue> content(const DebugValue& value);
    std::optional<std::string> textOf(const DebugValue& value, uint64_t limit);
    std::string showNumber(const DebugValue& value);
    std::string showRow(const Row& row, int depth);
    std::string showEnum(const DebugValue& value, int depth);
    const Variant* variantOf(const DebugValue& value);
};

} // namespace crucio
